// Vice Recorder: records GTA VI on Larp and plays it back for Redemption
// Editor's editor core (vice-editor/), through its editor bridge.
//
// What a recording holds, 30 times a second: the game camera, the clock,
// the weather, and the matrix of every ped, vehicle and object alive.
// Playback holds the world still (a pause bit) and puts the recorded
// matrices back on the same entities, as long as they are still alive with
// the same model: a replay of the last minutes, where the world still has
// them. (People are not animated in playback yet: they keep the pose they
// had when the world was held.) The camera is the editor's markers, else
// the recorded game camera, else the free camera.
//
// GPL-3.0, like Redemption Editor, whose camera track and editor bridge it
// links unchanged.

#include "game.h"
#include "log.h"

#include "camera_marker_shake.h"
#include "camera_track.h"
#include "editor_bridge.h"
#include "editor_protocol.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
    namespace ed = replay::editor;
    namespace cam = replay::camera;
    using vice::game::Matrix;

    static_assert(std::is_trivially_copyable_v<cam::Keyframe>, "markers are saved as their bytes");

    constexpr double kSpeeds[] = {0.05, 0.20, 0.35, 0.50, 1.00, 1.25, 1.50, 1.75, 2.00};
    constexpr std::uint32_t kSampleMs = 33; // 30 a second
    constexpr std::uint32_t kFileMagic = 0x50494C43; // "CLIP"
    constexpr std::uint32_t kFileVersion = 1;

    struct Sample
    {
        std::uint64_t entity;
        std::uint64_t model;
        std::uint8_t kind;
        Matrix matrix;
    };

    struct Frame
    {
        std::uint32_t timeMs = 0;
        float camera[4][4] = {};
        float fov = 50.0f;
        vice::game::Clock clock;
        vice::game::Weather weather;
        std::uint32_t first = 0; // into the clip's samples
        std::uint32_t count = 0;
    };

    struct Clip
    {
        std::string name; // file name, empty until saved
        std::vector<Frame> frames;
        std::vector<Sample> samples;
        std::uint64_t DurationMs() const { return frames.empty() ? 0 : frames.back().timeMs; }
    };

    // The replay buffer: frames with their own samples, the oldest dropped.
    struct BufferedFrame
    {
        Frame frame;
        std::vector<Sample> samples;
        ULONGLONG at = 0;
    };

    std::mutex g_lock; // everything below, between the worker and the camera hook
    std::deque<BufferedFrame> g_buffer;
    bool g_bufferEnabled = true;
    std::uint32_t g_bufferSeconds = 60;
    bool g_manual = false;          // F4 recording
    ULONGLONG g_manualStart = 0;
    std::uint32_t g_savedClipMs = 0;
    std::uint64_t g_savedClipSequence = 0;
    std::string g_savedClip;

    std::unique_ptr<Clip> g_clip;   // the clip in playback
    bool g_playing = false;         // a clip is open in playback
    bool g_paused = true;
    double g_playheadMs = 0.0;
    std::uint32_t g_speedIndex = 4;
    bool g_editorOpen = false;
    cam::Track g_track;
    bool g_trackEnabled = true;
    cam::SpringState g_spring;
    std::vector<cam::GameSample> g_gameCamera;
    bool g_freeCam = false;
    ed::CameraState g_freeCamState{};
    std::unordered_map<std::uint64_t, Matrix> g_restore; // entity matrices as they were when playback began
    std::uint32_t g_editingMarker = 0;
    std::string g_status = "Vice Editor ready: F4 records, Shift+F4 saves the last minute";
    std::uint32_t g_clipLoadSequence = 0;
    std::uint64_t g_clipListSequence = 0;
    std::vector<ed::ClipInfo> g_clipList;

    // What the camera hook writes this frame (playback or free camera), under
    // its own lock: the game's thread never waits for a sample being taken.
    std::mutex g_camLock;
    bool g_cameraOverride = false;
    float g_cameraRows[4][4] = {};
    float g_cameraFov = 50.0f;

    std::wstring ClipFolder()
    {
        PWSTR documents = nullptr;
        std::wstring folder = vice::log::ModuleFolder() + L"Vice Editor\\Clips";
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)) && documents)
        {
            folder = std::wstring(documents) + L"\\Vice Editor\\Clips";
            CoTaskMemFree(documents);
        }
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        return folder;
    }

    std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

    // --- Matrices, rotations ------------------------------------------------

    void RowsToState(const float (&rows)[4][4], float fov, ed::CameraState& out)
    {
        // Rows: right, forward, up, position. The quaternion of the basis whose
        // columns are right (x), forward (y), up (z).
        const float m00 = rows[0][0], m10 = rows[0][1], m20 = rows[0][2];
        const float m01 = rows[1][0], m11 = rows[1][1], m21 = rows[1][2];
        const float m02 = rows[2][0], m12 = rows[2][1], m22 = rows[2][2];
        cam::Quaternion q;
        const float trace = m00 + m11 + m22;
        if (trace > 0.0f)
        {
            const float s = std::sqrt(trace + 1.0f) * 2.0f;
            q.w = 0.25f * s;
            q.x = (m21 - m12) / s;
            q.y = (m02 - m20) / s;
            q.z = (m10 - m01) / s;
        }
        else if (m00 > m11 && m00 > m22)
        {
            const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
            q.w = (m21 - m12) / s;
            q.x = 0.25f * s;
            q.y = (m01 + m10) / s;
            q.z = (m02 + m20) / s;
        }
        else if (m11 > m22)
        {
            const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
            q.w = (m02 - m20) / s;
            q.x = (m01 + m10) / s;
            q.y = 0.25f * s;
            q.z = (m12 + m21) / s;
        }
        else
        {
            const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
            q.w = (m10 - m01) / s;
            q.x = (m02 + m20) / s;
            q.y = (m12 + m21) / s;
            q.z = 0.25f * s;
        }
        out.position = {rows[3][0], rows[3][1], rows[3][2]};
        out.rotation = cam::Track::ToEulerDegrees(q);
        out.fov = fov;
    }

    void Rotate(const cam::Quaternion& q, const float v[3], float out[3])
    {
        // q v q*
        const float ix = q.w * v[0] + q.y * v[2] - q.z * v[1];
        const float iy = q.w * v[1] + q.z * v[0] - q.x * v[2];
        const float iz = q.w * v[2] + q.x * v[1] - q.y * v[0];
        const float iw = -q.x * v[0] - q.y * v[1] - q.z * v[2];
        out[0] = ix * q.w + iw * -q.x + iy * -q.z - iz * -q.y;
        out[1] = iy * q.w + iw * -q.y + iz * -q.x - ix * -q.z;
        out[2] = iz * q.w + iw * -q.z + ix * -q.y - iy * -q.x;
    }

    void StateToRows(const ed::CameraState& state, float (&rows)[4][4], float& fov)
    {
        const cam::Quaternion q = cam::Track::FromEulerDegrees(state.rotation);
        const float ux[3] = {1, 0, 0}, uy[3] = {0, 1, 0}, uz[3] = {0, 0, 1};
        Rotate(q, ux, rows[0]);
        Rotate(q, uy, rows[1]);
        Rotate(q, uz, rows[2]);
        rows[0][3] = rows[1][3] = rows[2][3] = 0.0f;
        rows[3][0] = state.position.x;
        rows[3][1] = state.position.y;
        rows[3][2] = state.position.z;
        rows[3][3] = 1.0f;
        fov = state.fov;
    }

    void Normalise(float v[3])
    {
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l > 1e-6f)
            for (int i = 0; i < 3; ++i)
                v[i] /= l;
    }

    Matrix Blend(const Matrix& a, const Matrix& b, float t)
    {
        Matrix m;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                (&m.right)[r][c] = (&a.right)[r][c] + ((&b.right)[r][c] - (&a.right)[r][c]) * t;
        Normalise(m.right);
        Normalise(m.forward);
        Normalise(m.up);
        return m;
    }

    // --- Recording ------------------------------------------------------------

    void TakeSample(BufferedFrame& out)
    {
        vice::game::ReadCamera(out.frame.camera, out.frame.fov);
        vice::game::ReadClock(out.frame.clock);
        vice::game::ReadWeather(out.frame.weather);
        const vice::game::Kind kinds[] = {vice::game::Kind::Ped, vice::game::Kind::Vehicle, vice::game::Kind::Object};
        for (vice::game::Kind kind : kinds)
            vice::game::ForEachEntity(kind, [&](std::uintptr_t entity) {
                Sample s{};
                s.entity = entity;
                s.kind = static_cast<std::uint8_t>(kind);
                if (!vice::game::ReadMatrix(entity, s.matrix))
                    return;
                s.model = vice::game::ModelHash(entity);
                out.samples.push_back(s);
            });
    }

    std::unique_ptr<Clip> ClipFromBuffer(ULONGLONG since)
    {
        auto clip = std::make_unique<Clip>();
        ULONGLONG origin = 0;
        for (const BufferedFrame& b : g_buffer)
        {
            if (b.at < since)
                continue;
            if (!origin)
                origin = b.at;
            Frame f = b.frame;
            f.timeMs = static_cast<std::uint32_t>(b.at - origin);
            f.first = static_cast<std::uint32_t>(clip->samples.size());
            f.count = static_cast<std::uint32_t>(b.samples.size());
            clip->samples.insert(clip->samples.end(), b.samples.begin(), b.samples.end());
            clip->frames.push_back(f);
        }
        return clip->frames.size() >= 2 ? std::move(clip) : nullptr;
    }

    // --- Clip files -----------------------------------------------------------

    template <typename T>
    void Put(std::ofstream& f, const T& v) { f.write(reinterpret_cast<const char*>(&v), sizeof(T)); }
    template <typename T>
    bool Get(std::ifstream& f, T& v) { return static_cast<bool>(f.read(reinterpret_cast<char*>(&v), sizeof(T))); }

    bool SaveClip(Clip& clip, const cam::Track* markers)
    {
        const std::wstring folder = ClipFolder();
        if (clip.name.empty())
        {
            SYSTEMTIME t{};
            GetLocalTime(&t);
            char name[64];
            std::snprintf(name, sizeof(name), "%04d%02d%02d-%02d%02d%02d.vclip", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            clip.name = name;
        }
        const std::wstring path = folder + L"\\" + Widen(clip.name);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f)
            return false;
        Put(f, kFileMagic);
        Put(f, kFileVersion);
        Put(f, static_cast<std::uint32_t>(clip.frames.size()));
        Put(f, static_cast<std::uint32_t>(clip.samples.size()));
        f.write(reinterpret_cast<const char*>(clip.frames.data()), clip.frames.size() * sizeof(Frame));
        f.write(reinterpret_cast<const char*>(clip.samples.data()), clip.samples.size() * sizeof(Sample));
        const std::uint32_t markerCount = markers ? static_cast<std::uint32_t>(markers->Keyframes().size()) : 0;
        Put(f, markerCount);
        if (markers)
            for (const cam::Keyframe& k : markers->Keyframes())
                Put(f, k);
        return static_cast<bool>(f);
    }

    std::unique_ptr<Clip> ReadClip(const std::string& name, cam::Track* markers)
    {
        std::ifstream f(ClipFolder() + L"\\" + Widen(name), std::ios::binary);
        std::uint32_t magic = 0, version = 0, frames = 0, samples = 0;
        if (!Get(f, magic) || !Get(f, version) || magic != kFileMagic || version != kFileVersion || !Get(f, frames) || !Get(f, samples))
            return nullptr;
        if (frames > 10'000'000 || samples > 500'000'000)
            return nullptr;
        auto clip = std::make_unique<Clip>();
        clip->name = name;
        clip->frames.resize(frames);
        clip->samples.resize(samples);
        f.read(reinterpret_cast<char*>(clip->frames.data()), frames * sizeof(Frame));
        f.read(reinterpret_cast<char*>(clip->samples.data()), static_cast<std::streamsize>(samples) * sizeof(Sample));
        if (!f)
            return nullptr;
        std::uint32_t markerCount = 0;
        if (markers && Get(f, markerCount) && markerCount < 10000)
        {
            markers->Clear();
            for (std::uint32_t i = 0; i < markerCount; ++i)
            {
                cam::Keyframe k;
                if (!Get(f, k))
                    break;
                markers->AddMarker(k);
            }
        }
        return clip;
    }

    void RefreshClipList()
    {
        g_clipList.clear();
        std::error_code ec;
        std::vector<std::filesystem::directory_entry> files;
        for (const auto& e : std::filesystem::directory_iterator(ClipFolder(), ec))
            if (e.is_regular_file() && e.path().extension() == L".vclip")
                files.push_back(e);
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.path().filename() > b.path().filename(); });
        for (const auto& e : files)
        {
            if (g_clipList.size() >= ed::kMaxClipsInSnapshot)
                break;
            ed::ClipInfo info{};
            const std::string name = e.path().filename().string();
            strncpy_s(info.name, name.c_str(), _TRUNCATE);
            info.bytes = e.file_size(ec);
            info.clipBytes = info.bytes;
            info.formatVersion = kFileVersion;
            std::ifstream f(e.path(), std::ios::binary);
            std::uint32_t magic = 0, version = 0, frames = 0, samples = 0;
            if (Get(f, magic) && Get(f, version) && magic == kFileMagic && version == kFileVersion && Get(f, frames) && Get(f, samples) && frames)
            {
                Frame first{}, last{};
                Get(f, first);
                f.seekg(static_cast<std::streamoff>(16 + (frames - 1) * sizeof(Frame)));
                Get(f, last);
                info.durationMs = last.timeMs;
                info.loadable = 1;
                info.hasClock = 1;
                info.clockStartS = first.clock.hour * 3600 + first.clock.minute * 60 + first.clock.second;
                strncpy_s(info.region, "Leonida", _TRUNCATE);
            }
            info.listIndex = static_cast<std::uint32_t>(g_clipList.size());
            g_clipList.push_back(info);
        }
        ++g_clipListSequence;
    }

    // --- Playback -------------------------------------------------------------

    void BuildGameCamera()
    {
        g_gameCamera.clear();
        if (!g_clip)
            return;
        for (const Frame& f : g_clip->frames)
        {
            ed::CameraState s{};
            RowsToState(f.camera, f.fov, s);
            g_gameCamera.push_back({f.timeMs, s.position, s.rotation, s.fov});
        }
    }

    cam::Keyframe GameBoundMarker(std::uint64_t timeMs)
    {
        cam::Keyframe key;
        key.cameraMode = ed::CameraMode::Game;
        key.timeMs = timeMs;
        ed::CameraState game{};
        if (cam::EvaluateGame(g_gameCamera, timeMs, game))
            key.pose = {game.position, cam::Track::FromEulerDegrees(game.rotation), game.fov};
        return key;
    }

    cam::Scene MarkerScene()
    {
        cam::Scene scene;
        scene.game = &g_gameCamera;
        scene.lookup = [](std::uint32_t, std::uint64_t, cam::EntityState&) { return false; };
        scene.splineWeight = g_playing && !g_paused;
        return scene;
    }

    void RestoreWorld()
    {
        for (const auto& [entity, matrix] : g_restore)
            vice::game::WriteMatrix(static_cast<std::uintptr_t>(entity), matrix);
        g_restore.clear();
    }

    void StopPlayback(const char* why)
    {
        if (!g_playing)
            return;
        RestoreWorld();
        g_playing = false;
        g_paused = true;
        {
            std::lock_guard<std::mutex> cl(g_camLock);
            g_cameraOverride = false;
        }
        g_freeCam = false;
        vice::game::Hold(false);
        vice::log::Line(std::string("playback: stopped (") + why + ")");
    }

    void StartPlayback(std::unique_ptr<Clip> clip)
    {
        StopPlayback("another clip");
        g_clip = std::move(clip);
        BuildGameCamera();
        // Every entity of the clip that is alive now, as it is now: given back on exit.
        g_restore.clear();
        for (const Sample& s : g_clip->samples)
            if (!g_restore.count(s.entity))
            {
                Matrix now{};
                if (vice::game::ModelHash(static_cast<std::uintptr_t>(s.entity)) == s.model &&
                    vice::game::ReadMatrix(static_cast<std::uintptr_t>(s.entity), now))
                    g_restore[s.entity] = now;
            }
        if (g_track.Keyframes().size() < 2)
        {
            g_track.AddMarker(GameBoundMarker(0));
            g_track.AddMarker(GameBoundMarker(g_clip->DurationMs()));
            cam::ApplyLastMarkerRule(g_track);
        }
        g_spring = {};
        g_playing = true;
        g_paused = true;
        g_playheadMs = 0.0;
        ++g_clipLoadSequence;
        vice::game::Hold(true);
        char text[160];
        std::snprintf(text, sizeof(text), "playback: %s, %u frames, %zu entity samples, %zu entities alive to pose",
            g_clip->name.empty() ? "(buffer)" : g_clip->name.c_str(), static_cast<unsigned>(g_clip->frames.size()),
            g_clip->samples.size(), g_restore.size());
        vice::log::Line(text);
    }

    // The world at the playhead: entity matrices, clock and weather.
    void ApplyWorld()
    {
        const auto& frames = g_clip->frames;
        const std::uint32_t t = static_cast<std::uint32_t>(g_playheadMs);
        auto it = std::upper_bound(frames.begin(), frames.end(), t, [](std::uint32_t v, const Frame& f) { return v < f.timeMs; });
        const std::size_t next = static_cast<std::size_t>(it - frames.begin());
        const std::size_t prev = next == 0 ? 0 : next - 1;
        const Frame& a = frames[prev];
        const Frame& b = frames[std::min(next, frames.size() - 1)];
        const float u = b.timeMs > a.timeMs ? std::clamp(static_cast<float>(t - a.timeMs) / static_cast<float>(b.timeMs - a.timeMs), 0.0f, 1.0f) : 0.0f;
        std::unordered_map<std::uint64_t, const Sample*> later;
        later.reserve(b.count);
        for (std::uint32_t i = 0; i < b.count; ++i)
            later[g_clip->samples[b.first + i].entity] = &g_clip->samples[b.first + i];
        for (std::uint32_t i = 0; i < a.count; ++i)
        {
            const Sample& s = g_clip->samples[a.first + i];
            if (!g_restore.count(s.entity))
                continue; // not alive (or another model) now
            const auto other = later.find(s.entity);
            const Matrix m = other != later.end() ? Blend(s.matrix, other->second->matrix, u) : s.matrix;
            vice::game::WriteMatrix(static_cast<std::uintptr_t>(s.entity), m);
        }
        vice::game::WriteClock(a.clock);
        vice::game::WriteWeather(a.weather);
    }

    // --- Free camera (keyboard) ------------------------------------------------

    bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

    void FlyFreeCam(float dt)
    {
        ed::CameraState& c = g_freeCamState;
        const float speed = (Down(VK_SHIFT) ? 24.0f : 6.0f) * dt;
        const float turn = 70.0f * dt;
        c.rotation.z += (Down(VK_LEFT) ? turn : 0.0f) - (Down(VK_RIGHT) ? turn : 0.0f);
        c.rotation.x = std::clamp(c.rotation.x + (Down(VK_UP) ? turn : 0.0f) - (Down(VK_DOWN) ? turn : 0.0f), -89.0f, 89.0f);
        const float yaw = c.rotation.z * 3.14159265f / 180.0f;
        const float fx = -std::sin(yaw), fy = std::cos(yaw);
        const float fwd = (Down('W') ? 1.0f : 0.0f) - (Down('S') ? 1.0f : 0.0f);
        const float side = (Down('D') ? 1.0f : 0.0f) - (Down('A') ? 1.0f : 0.0f);
        c.position.x += (fx * fwd + fy * side) * speed;
        c.position.y += (fy * fwd - fx * side) * speed;
        c.position.z += ((Down('E') ? 1.0f : 0.0f) - (Down('Q') ? 1.0f : 0.0f)) * speed;
        c.fov = std::clamp(c.fov + ((Down('F') ? 1.0f : 0.0f) - (Down('R') ? 1.0f : 0.0f)) * 30.0f * dt, 10.0f, 100.0f);
    }

    ed::CameraState ShownCamera()
    {
        ed::CameraState s{};
        if (g_freeCam)
            return g_freeCamState;
        {
            std::lock_guard<std::mutex> cl(g_camLock);
            if (g_cameraOverride)
            {
                RowsToState(g_cameraRows, g_cameraFov, s);
                return s;
            }
        }
        float rows[4][4];
        float fov = 50.0f;
        if (vice::game::ReadCamera(rows, fov))
            RowsToState(rows, fov, s);
        return s;
    }

    // --- Markers ----------------------------------------------------------------

    void AddMarkerAtPlayhead()
    {
        const std::uint64_t at = static_cast<std::uint64_t>(g_playheadMs);
        if (!cam::WithinClipBounds(g_track, at) || !cam::CanPlace(g_track, at))
        {
            g_status = "Markers go between the clip's start and end, not too close to another";
            return;
        }
        cam::Keyframe fresh;
        fresh.timeMs = at;
        const cam::Keyframe* previous = nullptr;
        for (const cam::Keyframe& key : g_track.Keyframes())
            if (key.timeMs <= at)
                previous = &key;
        if (previous)
            cam::InheritFrom(fresh, *previous, cam::InsideBlend(g_track, at));
        fresh.shake = cam::mshake::HeldAt(g_track, at);
        const ed::CameraState view = ShownCamera();
        if (g_freeCam)
            fresh.cameraMode = ed::CameraMode::Free;
        fresh.pose = {view.position, cam::Track::FromEulerDegrees(view.rotation), std::clamp(view.fov, ed::kMarkerFovMin, ed::kMarkerFovMax)};
        if (g_track.AddMarker(fresh))
            cam::ApplyLastMarkerRule(g_track);
    }

    std::uint64_t PlaybackDurationMs() { return g_clip ? g_clip->DurationMs() : 0; }

    // --- Commands -----------------------------------------------------------------

    void SaveBuffer()
    {
        auto clip = ClipFromBuffer(0);
        if (!clip)
        {
            g_status = "Nothing recorded yet";
            return;
        }
        if (SaveClip(*clip, nullptr))
        {
            g_savedClip = clip->name;
            g_savedClipMs = static_cast<std::uint32_t>(clip->DurationMs());
            ++g_savedClipSequence;
            g_status = "Saved " + clip->name;
            vice::log::Line("clip saved: " + clip->name);
            RefreshClipList();
        }
        else
            g_status = "The clip could not be saved";
    }

    void ToggleManual(ULONGLONG now)
    {
        if (!g_manual)
        {
            g_manual = true;
            g_manualStart = now;
            g_status = "Recording (F4 to save)";
            return;
        }
        g_manual = false;
        auto clip = ClipFromBuffer(g_manualStart);
        if (clip && SaveClip(*clip, nullptr))
        {
            g_savedClip = clip->name;
            g_savedClipMs = static_cast<std::uint32_t>(clip->DurationMs());
            ++g_savedClipSequence;
            g_status = "Saved " + clip->name;
            vice::log::Line("clip saved: " + clip->name);
            RefreshClipList();
        }
    }

    void Process(ed::Command& c, ULONGLONG now)
    {
        using T = ed::CommandType;
        const std::uint64_t limit = PlaybackDurationMs();
        switch (c.type)
        {
        case T::PlayPause:
            if (g_playing)
            {
                g_paused = !g_paused;
                if (!g_paused && g_playheadMs >= static_cast<double>(limit))
                    g_playheadMs = 0.0;
            }
            break;
        case T::Stop:
            StopPlayback("stop");
            break;
        case T::SeekAbsolute:
            if (g_playing)
            {
                g_playheadMs = static_cast<double>(std::min<std::uint64_t>(c.timeMs, limit));
                if (c.enabled == ed::kSeekPlain)
                    g_paused = true;
                g_spring = {};
            }
            break;
        case T::StepFrame:
            if (g_playing)
            {
                g_paused = true;
                g_playheadMs = std::clamp(g_playheadMs + c.direction * 1000.0 / 30.0, 0.0, static_cast<double>(limit));
            }
            break;
        case T::SetPlaybackSpeed:
            g_speedIndex = std::min<std::uint32_t>(c.enabled, static_cast<std::uint32_t>(std::size(kSpeeds) - 1));
            break;
        case T::ToggleRecording:
            ToggleManual(now);
            break;
        case T::SaveBuffer:
            SaveBuffer();
            break;
        case T::SetReplayBuffer:
            g_bufferEnabled = c.enabled != 0;
            if (c.timeMs >= 10 && c.timeMs <= 600)
                g_bufferSeconds = static_cast<std::uint32_t>(c.timeMs);
            if (!g_bufferEnabled)
                g_buffer.clear();
            break;
        case T::RefreshClips:
            RefreshClipList();
            break;
        case T::LoadClip:
        {
            cam::Track markers;
            auto clip = ReadClip(c.name, &markers);
            if (!clip)
            {
                g_status = std::string("Could not open ") + c.name;
                break;
            }
            g_track = markers;
            StartPlayback(std::move(clip));
            break;
        }
        case T::DeleteClip:
        {
            if (g_clip && g_clip->name == c.name)
                StopPlayback("deleted");
            std::error_code ec;
            std::filesystem::remove(ClipFolder() + L"\\" + Widen(c.name), ec);
            RefreshClipList();
            break;
        }
        case T::RenameClip:
        {
            const std::string both = c.name;
            const std::size_t bar = both.find('|');
            if (bar != std::string::npos)
            {
                std::string to = both.substr(bar + 1);
                if (to.size() < 6 || to.substr(to.size() - 6) != ".vclip")
                    to += ".vclip";
                std::error_code ec;
                std::filesystem::rename(ClipFolder() + L"\\" + Widen(both.substr(0, bar)), ClipFolder() + L"\\" + Widen(to), ec);
                if (!ec && g_clip && g_clip->name == both.substr(0, bar))
                    g_clip->name = to;
                RefreshClipList();
            }
            break;
        }
        case T::SaveOpenClip:
            if (g_clip && SaveClip(*g_clip, &g_track))
            {
                g_status = "Saved " + g_clip->name;
                RefreshClipList();
            }
            break;
        case T::SetEditorOpen:
            g_editorOpen = c.enabled != 0;
            break;
        case T::ToggleFreeCam:
            g_freeCam = !g_freeCam;
            if (g_freeCam)
                g_freeCamState = ShownCamera();
            break;
        case T::SetCameraTrackEnabled:
            g_trackEnabled = c.enabled != 0;
            break;
        case T::CaptureCameraKeyframe:
            if (g_playing)
                AddMarkerAtPlayhead();
            break;
        case T::DeleteCameraKeyframe:
            if (!cam::IsClipBound(g_track, c.keyframeId) && g_track.RemoveMarker(c.keyframeId))
                cam::ApplyLastMarkerRule(g_track);
            break;
        case T::MoveCameraKeyframe:
        {
            const std::uint64_t to = cam::ClampMoveTime(g_track, c.keyframeId, std::min(c.timeMs, limit));
            if (cam::CanPlace(g_track, to, c.keyframeId) && g_track.MoveMarker(c.keyframeId, to))
            {
                cam::ApplyLastMarkerRule(g_track);
                if (g_paused)
                    g_playheadMs = static_cast<double>(to);
            }
            break;
        }
        case T::UpdateCameraKeyframe:
        {
            ed::CameraState v = c.camera;
            v.fov = std::clamp(v.fov, 10.0f, 120.0f);
            g_track.Update(c.keyframeId, v, c.easing, c.path);
            break;
        }
        case T::SetCameraKeyframeOptions:
            if ((c.options.mask & ed::CameraOptionMode) != 0 && cam::IsLastMarker(g_track, c.keyframeId))
                c.options.mask &= ~static_cast<std::uint32_t>(ed::CameraOptionMode);
            if (c.options.mask && g_track.SetOptions(c.keyframeId, c.options, limit))
            {
                if (cam::Keyframe* key = g_track.FindMutable(c.keyframeId))
                {
                    if ((c.options.mask & ed::CameraOptionExtra) != 0)
                        cam::SetMarkerExtra(*key, c.extra);
                    if ((c.options.mask & ed::CameraOptionShake) != 0)
                        cam::SetShake(*key, c.shake);
                    if ((c.options.mask & ed::CameraOptionSpline) != 0)
                        cam::SetSplineTuning(*key, c.spline);
                }
                cam::ApplyLastMarkerRule(g_track);
                g_spring = {};
            }
            break;
        case T::ResetCameraKeyframe:
            g_track.ResetMarker(c.keyframeId, limit);
            cam::ApplyLastMarkerRule(g_track);
            break;
        case T::DuplicateCameraKeyframe:
            cam::DuplicateMarker(g_track, c.keyframeId, limit);
            break;
        case T::DistributeCameraKeyframes:
            cam::DistributeMove(g_track, c.keyframeId, c.enabled != 0, MarkerScene());
            break;
        case T::StretchCameraKeyframes:
            cam::StretchMove(g_track, c.keyframeId, c.enabled, limit, MarkerScene());
            break;
        case T::EditCameraKeyframe:
            if (c.enabled)
            {
                g_editingMarker = c.keyframeId;
                g_freeCam = true;
                if (const cam::Keyframe* key = g_track.Find(c.keyframeId))
                    g_freeCamState = {key->pose.position, cam::Track::ToEulerDegrees(key->pose.orientation), key->pose.fov};
            }
            else
            {
                if (g_editingMarker && c.direction >= 0)
                    if (cam::Keyframe* key = g_track.FindMutable(g_editingMarker))
                    {
                        key->pose = {g_freeCamState.position, cam::Track::FromEulerDegrees(g_freeCamState.rotation), g_freeCamState.fov};
                        key->cameraMode = ed::CameraMode::Free;
                    }
                g_editingMarker = 0;
                g_freeCam = false;
            }
            break;
        case T::StartExport:
            g_status = "Video export is not in Vice Editor yet: record the screen while the clip plays";
            break;
        default:
            break; // projects, compression, environment, overlays: not yet
        }
    }

    // --- Snapshot -------------------------------------------------------------------

    ed::Snapshot& Snap()
    {
        static ed::Snapshot* s = new ed::Snapshot{};
        return *s;
    }

    void Publish()
    {
        static std::uint64_t sequence = 0;
        ed::Snapshot& s = Snap();
        std::memset(&s, 0, sizeof(s));
        s.structSize = sizeof(ed::Snapshot);
        s.version = ed::kApiVersion;
        s.sequence = ++sequence;
        std::uint32_t flags = ed::SnapshotCoreReady;
        if (g_manual)
            flags |= ed::SnapshotRecording | ed::SnapshotBufferManual;
        if (g_bufferEnabled && !g_playing)
            flags |= ed::SnapshotBufferRunning;
        if (g_playing)
            flags |= ed::SnapshotPlaying | (g_paused ? ed::SnapshotPaused : 0u) | ed::SnapshotClipFromDisk | ed::SnapshotFreezeOnPause;
        if (g_freeCam)
            flags |= ed::SnapshotFreeCamEnabled;
        if (g_trackEnabled)
            flags |= ed::SnapshotCameraTrackEnabled;
        if (g_editingMarker)
            flags |= ed::SnapshotEditingCamera;
        s.flags = flags;
        s.playheadMs = static_cast<std::uint64_t>(g_playheadMs);
        s.durationMs = PlaybackDurationMs();
        s.playbackFrameCount = g_clip ? static_cast<std::uint32_t>(g_clip->frames.size()) : 0;
        s.playbackFrameIndex = static_cast<std::uint32_t>(s.playheadMs / kSampleMs);
        s.camera = ShownCamera();
        const auto& keys = g_track.Keyframes();
        s.cameraKeyframeTotal = static_cast<std::uint32_t>(keys.size());
        s.cameraKeyframeCount = std::min<std::uint32_t>(s.cameraKeyframeTotal, ed::kMaxCameraKeyframesInSnapshot);
        for (std::uint32_t i = 0; i < s.cameraKeyframeCount; ++i)
        {
            cam::FillSnapshotKeyframe(keys[i], s.cameraKeyframes[i]);
            s.cameraKeyframeShake[i] = keys[i].shake;
            s.cameraKeyframeSpline[i] = keys[i].spline;
            cam::FillSnapshotExtra(keys[i], s.cameraKeyframeExtra[i]);
        }
        strncpy_s(s.status, g_status.c_str(), _TRUNCATE);
        s.speedIndex = g_speedIndex;
        s.speedPercent = static_cast<std::uint32_t>(kSpeeds[g_speedIndex] * 100.0 + 0.5);
        s.clipCount = static_cast<std::uint32_t>(g_clipList.size());
        s.clipTotal = s.clipCount;
        s.clipListSequence = g_clipListSequence;
        for (std::uint32_t i = 0; i < s.clipCount; ++i)
            s.clips[i] = g_clipList[i];
        if (g_clip)
            strncpy_s(s.currentClip, g_clip->name.c_str(), _TRUNCATE);
        s.bufferHeldMs = g_buffer.empty() ? 0 : static_cast<std::uint32_t>(g_buffer.back().at - g_buffer.front().at);
        s.savedClipSequence = g_savedClipSequence;
        strncpy_s(s.savedClip, g_savedClip.c_str(), _TRUNCATE);
        s.bufferEnabled = g_bufferEnabled ? 1 : 0;
        s.bufferSeconds = g_bufferSeconds;
        s.bufferMB = 512;
        s.recordingMs = g_manual ? static_cast<std::uint32_t>(GetTickCount64() - g_manualStart) : 0;
        s.savedClipMs = g_savedClipMs;
        s.editingMarker = g_editingMarker;
        s.clipLoadSequence = g_clipLoadSequence;
        s.projectActiveClip = ~0u;
        s.envClockMinutes = -1;
        s.shakeAtPlayhead = cam::mshake::HeldAt(g_track, s.playheadMs);
        s.splineDefaults = ed::DefaultSplineTuning();
        s.splineWeightActive = g_playing && !g_paused ? 1 : 0;
        s.recordingIndicator = 1;
        s.poseDetail = 1;
        ed::Publish(s);
    }

    // --- The worker -------------------------------------------------------------------

    void Tick(ULONGLONG now, float dt)
    {
        static ULONGLONG lastSample = 0;
        static bool f4 = false;
        // F4: record; Shift+F4: save the buffer (the editor's own keys go through it).
        const bool f4Now = Down(VK_F4);
        if (f4Now && !f4 && !g_playing)
        {
            if (Down(VK_SHIFT))
                SaveBuffer();
            else
                ToggleManual(now);
        }
        f4 = f4Now;

        ed::Command command{};
        int handled = 0;
        while (handled++ < 64 && ed::TryPopCommand(command))
            Process(command, now);

        if (!g_playing && (g_bufferEnabled || g_manual) && now - lastSample >= kSampleMs)
        {
            lastSample = now;
            BufferedFrame b;
            b.at = now;
            TakeSample(b);
            g_buffer.push_back(std::move(b));
            const ULONGLONG keep = g_manual ? 30ull * 60 * 1000 : static_cast<ULONGLONG>(g_bufferSeconds) * 1000;
            while (!g_buffer.empty() && now - g_buffer.front().at > keep)
                g_buffer.pop_front();
        }

        if (g_playing && g_clip)
        {
            const double limit = static_cast<double>(g_clip->DurationMs());
            if (!g_paused)
            {
                g_playheadMs += dt * 1000.0 * kSpeeds[g_speedIndex];
                if (g_playheadMs >= limit)
                {
                    g_playheadMs = limit;
                    g_paused = true;
                }
            }
            ApplyWorld();
            ed::CameraState view{};
            bool have = false;
            if (g_freeCam)
            {
                FlyFreeCam(dt);
                view = g_freeCamState;
                have = true;
            }
            else if (g_trackEnabled && !g_track.Empty())
                have = cam::EvaluateMarkers(g_track, static_cast<std::uint64_t>(g_playheadMs), MarkerScene(), view, &g_spring, dt, nullptr);
            if (!have)
                have = cam::EvaluateGame(g_gameCamera, static_cast<std::uint64_t>(g_playheadMs), view);
            if (have)
            {
                std::lock_guard<std::mutex> cl(g_camLock);
                StateToRows(view, g_cameraRows, g_cameraFov);
                g_cameraOverride = true;
            }
        }
        else
        {
            std::lock_guard<std::mutex> cl(g_camLock);
            g_cameraOverride = false;
        }

        Publish();
    }

    void Worker()
    {
        if (!vice::game::Install())
            return;
        vice::game::SetCameraCallback([](float (&rows)[4][4], float& fov) {
            std::lock_guard<std::mutex> lock(g_camLock);
            if (!g_cameraOverride)
                return;
            std::memcpy(rows, g_cameraRows, sizeof(rows));
            fov = g_cameraFov;
        });
        {
            std::lock_guard<std::mutex> lock(g_lock);
            RefreshClipList();
        }
        vice::log::Line("ready: F4 records, Shift+F4 saves the last minute; the editor (ReShade add-on) opens with its own key");
        ULONGLONG last = GetTickCount64();
        for (;;)
        {
            Sleep(8);
            const ULONGLONG now = GetTickCount64();
            const float dt = std::min(0.1f, static_cast<float>(now - last) / 1000.0f);
            last = now;
            std::lock_guard<std::mutex> lock(g_lock);
            Tick(now, dt);
        }
    }
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        vice::log::Line("Vice Recorder loaded (Vice Editor's GTA VI side)");
        std::thread(Worker).detach();
    }
    return TRUE;
}
