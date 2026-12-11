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

#include "encoder.h"
#include "game.h"
#include "log.h"
#include "vice_api.h"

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
#include <sstream>

#include "export_probe.h"
#include "export_channel.h"
#include "export_timer.h"
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vice::ui
{
    bool TryRegister();
}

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
    std::unordered_map<std::uint64_t, std::uint64_t> g_restoreModel; // and their models
    // The entities alive in the pools now (the world runs during playback:
    // the game removes and reuses entities, so each write checks first).
    std::unordered_set<std::uint64_t> g_alive;
    ULONGLONG g_aliveAt = 0;

    void RefreshAlive(bool force = false)
    {
        const ULONGLONG now = GetTickCount64();
        if (!force && now - g_aliveAt < 150)
            return;
        g_aliveAt = now;
        g_alive.clear();
        for (auto kind : {vice::game::Kind::Ped, vice::game::Kind::Vehicle, vice::game::Kind::Object})
            vice::game::ForEachEntity(kind, [](std::uintptr_t e) { g_alive.insert(e); });
    }

    bool StillThere(std::uint64_t entity)
    {
        if (!g_alive.count(entity))
            return false;
        const auto it = g_restoreModel.find(entity);
        return it != g_restoreModel.end() && vice::game::ModelHash(static_cast<std::uintptr_t>(entity)) == it->second;
    }
    std::uint32_t g_editingMarker = 0;
    std::string g_status = "Vice Editor ready: F4 records, Shift+F4 saves the last minute";
    std::uint32_t g_clipLoadSequence = 0;
    std::uint64_t g_clipListSequence = 0;
    std::vector<ed::ClipInfo> g_clipList;
    std::uint64_t g_inMs = 0, g_outMs = 0;
    bool g_holdWorld = false; // a pause bit freezes what is drawn (seen 2026-12-10): off by default
    std::string g_toast;
    bool g_toastGood = true;
    ULONGLONG g_toastAt = 0;

    void Toast(const std::string& text, bool good)
    {
        g_toast = text;
        g_toastGood = good;
        g_toastAt = GetTickCount64();
    }
    vice::Environment g_env;
    vice::ExportSettings g_exportSettings;

    // --- Export: one output frame is `samples` pictures, each at its own time
    // in the shutter and its own point on the lens, averaged in linear light.
    struct ExportJob
    {
        bool running = false;
        vice::ExportSettings s;
        std::uint64_t startMs = 0, endMs = 0;
        std::uint32_t frames = 0, frame = 0, sample = 0;
        std::uint32_t generation = 0;  // the sample the worker is asked to show
        std::uint32_t applied = ~0u;   // the sample the worker showed
        std::uint32_t waited = 0;      // presents since it was shown
        double sampleMs = 0.0;
        float lensX = 0.0f, lensY = 0.0f; // metres on the lens, camera right and up
        float focus = 10.0f;
        std::uint32_t x0 = 0, y0 = 0, w = 0, h = 0, srcW = 0, srcH = 0;
        std::vector<float> sum;
        std::vector<std::uint8_t> out;
        std::unique_ptr<vice::encoder::Writer> writer;
        std::wstring path;
    };
    ExportJob g_export;
    std::string g_exportMessage;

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
        vice::game::ClearPoses();
        vice::game::SetFocus(false, nullptr);
        Sleep(50); // a frame for the game's thread to finish the last poses
        RefreshAlive(true);
        for (const auto& [entity, matrix] : g_restore)
        {
            const bool alive = StillThere(entity);
            vice::game::Unfreeze(static_cast<std::uintptr_t>(entity), alive);
            if (alive)
                vice::game::WriteMatrix(static_cast<std::uintptr_t>(entity), matrix);
        }
        vice::game::ForgetFrozen();
        g_restore.clear();
        g_restoreModel.clear();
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
        g_restoreModel.clear();
        RefreshAlive(true);
        for (const Sample& s : g_clip->samples)
            if (!g_restore.count(s.entity) && g_alive.count(s.entity))
            {
                Matrix now{};
                if (vice::game::ModelHash(static_cast<std::uintptr_t>(s.entity)) == s.model &&
                    vice::game::ReadMatrix(static_cast<std::uintptr_t>(s.entity), now))
                {
                    g_restore[s.entity] = now;
                    g_restoreModel[s.entity] = s.model;
                }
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
        vice::game::Hold(g_holdWorld);
        char text[160];
        std::snprintf(text, sizeof(text), "playback: %s, %u frames, %zu entity samples, %zu entities alive to pose",
            g_clip->name.empty() ? "(buffer)" : g_clip->name.c_str(), static_cast<unsigned>(g_clip->frames.size()),
            g_clip->samples.size(), g_restore.size());
        vice::log::Line(text);
        if (!g_gameCamera.empty())
        {
            const auto& a = g_gameCamera.front();
            const auto& b = g_gameCamera.back();
            float live[4][4];
            float fov = 0.0f;
            vice::game::ReadCamera(live, fov);
            std::snprintf(text, sizeof(text), "playback: recorded camera %.1f %.1f %.1f -> %.1f %.1f %.1f; live camera %.1f %.1f %.1f; %zu markers",
                a.position.x, a.position.y, a.position.z, b.position.x, b.position.y, b.position.z, live[3][0], live[3][1], live[3][2],
                g_track.Keyframes().size());
            vice::log::Line(text);
            for (const cam::Keyframe& k : g_track.Keyframes())
            {
                std::snprintf(text, sizeof(text), "  marker at %llu ms, mode %u, pose %.1f %.1f %.1f", static_cast<unsigned long long>(k.timeMs),
                    static_cast<unsigned>(k.cameraMode), k.pose.position.x, k.pose.position.y, k.pose.position.z);
                vice::log::Line(text);
            }
        }
    }

    // The world at the playhead: entity matrices, clock and weather.
    void ApplyWorld()
    {
        RefreshAlive();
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
        std::vector<vice::game::Pose> poses;
        poses.reserve(a.count);
        for (std::uint32_t i = 0; i < a.count; ++i)
        {
            const Sample& s = g_clip->samples[a.first + i];
            if (!g_restore.count(s.entity) || !StillThere(s.entity))
                continue; // not alive (or another model) now
            if (s.kind == static_cast<std::uint8_t>(vice::game::Kind::Object))
                continue; // props: many ride on vehicles (cargo); posed apart they fly off
            const auto other = later.find(s.entity);
            const Matrix m = other != later.end() ? Blend(s.matrix, other->second->matrix, u) : s.matrix;
            vice::game::Pose p;
            p.entity = static_cast<std::uintptr_t>(s.entity);
            p.matrix = m;
            p.drawn = s.kind == static_cast<std::uint8_t>(vice::game::Kind::Vehicle);
            poses.push_back(p);
        }
        vice::game::SetPoses(std::move(poses));
        if (!g_env.overrideClock)
            vice::game::WriteClock(a.clock);
        if (!g_env.overrideWeather)
            vice::game::WriteWeather(a.weather);
    }

    // The World panel's settings, on the live game or the clip in playback.
    void ApplyEnvironment()
    {
        if (g_env.overrideClock)
        {
            const float h = std::clamp(g_env.hours, 0.0f, 23.999f);
            vice::game::Clock c;
            c.hour = static_cast<int>(h);
            c.minute = static_cast<int>((h - c.hour) * 60.0f);
            c.second = static_cast<int>(((h - c.hour) * 60.0f - c.minute) * 60.0f);
            vice::game::WriteClock(c);
        }
        if (g_env.overrideWeather)
        {
            vice::game::Weather w;
            w.prev = w.next = g_env.weather;
            w.interp = 0.0f;
            vice::game::WriteWeather(w);
        }
    }

    // --- Free camera (keyboard) ------------------------------------------------

    std::atomic<bool> g_keysFromReShade{false};
    std::atomic<bool> g_keys[256];

    // The keyboard as Windows delivers it (a low-level hook): ReShade and the
    // open editor hide keys from the game, and so from GetAsyncKeyState and
    // ReShade's own state; this sees them while the game has the focus.
    std::atomic<bool> g_llDown[256];
    std::atomic<int> g_llPresses[256];
    std::atomic<bool> g_llOn{false};

    bool GameFocused()
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        return pid == GetCurrentProcessId();
    }

    LRESULT CALLBACK KeyboardHook(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == HC_ACTION)
        {
            const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            const bool down = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
            const bool up = wParam == WM_KEYUP || wParam == WM_SYSKEYUP;
            if (k->vkCode < 256 && (down || up))
            {
                int vk = static_cast<int>(k->vkCode);
                // Left/right Shift and Ctrl count as Shift and Ctrl too.
                const int alias = (vk == VK_LSHIFT || vk == VK_RSHIFT) ? VK_SHIFT : (vk == VK_LCONTROL || vk == VK_RCONTROL) ? VK_CONTROL : 0;
                if (down && GameFocused())
                {
                    if (!g_llDown[vk].exchange(true))
                        g_llPresses[vk].fetch_add(1);
                    if (alias)
                        g_llDown[alias] = true;
                }
                else if (up)
                {
                    g_llDown[vk] = false;
                    if (alias)
                        g_llDown[alias] = false;
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    void StartKeyboardHook()
    {
        std::thread([] {
            HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, GetModuleHandleW(nullptr), 0);
            if (!hook)
            {
                vice::log::Line("keys: the keyboard hook could not be placed");
                return;
            }
            g_llOn = true;
            vice::log::Line("keys: keyboard hook in");
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
            }
            UnhookWindowsHookEx(hook);
            g_llOn = false;
        }).detach();
    }

    bool Down(int vk)
    {
        if (vk < 0 || vk >= 256)
            return false;
        if (g_llOn.load(std::memory_order_relaxed) && g_llDown[vk].load(std::memory_order_relaxed))
            return GameFocused();
        if (g_keysFromReShade.load(std::memory_order_relaxed))
            return g_keys[vk].load(std::memory_order_relaxed);
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }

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
            Toast("Nothing recorded yet", false);
            return;
        }
        if (SaveClip(*clip, nullptr))
        {
            g_savedClip = clip->name;
            g_savedClipMs = static_cast<std::uint32_t>(clip->DurationMs());
            ++g_savedClipSequence;
            g_status = "Saved " + clip->name;
            Toast("Clip saved: " + clip->name, true);
            vice::log::Line("clip saved: " + clip->name);
            RefreshClipList();
        }
        else
        {
            g_status = "The clip could not be saved";
            Toast("The clip could not be saved", false);
        }
    }

    void ToggleManual(ULONGLONG now)
    {
        if (!g_manual)
        {
            g_manual = true;
            g_manualStart = now;
            g_status = "Recording (F4 to save)";
            Toast("Recording started (F4 to stop and save)", true);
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
            Toast("Recording saved: " + clip->name, true);
            vice::log::Line("clip saved: " + clip->name);
            RefreshClipList();
        }
        else
            Toast(clip ? "The recording could not be saved" : "The recording was too short to save", false);
    }

    // --- Redemption's export (the editor's Export Video screen) -----------------
    // The export clock (export_probe.cpp, Redemption's) runs one tick per
    // presented frame: it sets the playhead, this poses the world and the
    // camera there (with the depth of field's lens point for the sample), the
    // editor's add-on captures, blends the samples and encodes.

    void LogProbe(std::ostringstream& out)
    {
        const std::string text = out.str();
        std::size_t at = 0;
        while (at < text.size())
        {
            std::size_t end = text.find('\n', at);
            if (end == std::string::npos)
                end = text.size();
            if (end > at)
                vice::log::Line(text.substr(at, end - at));
            at = end + 1;
        }
        out.str("");
        out.clear();
    }

    struct ExportRun
    {
        bool active = false;
        std::uint64_t clockLast = 0;
        std::uint32_t samples = 1;
        std::uint32_t lensIndex = 0;
        bool holdTime = false;
    };
    ExportRun g_run;

    // The export's samples per frame, from the channel the editor wrote.
    std::uint32_t ChannelSamples()
    {
        namespace ec = replay::exportchannel;
        wchar_t name[64];
        ec::Name(name, GetCurrentProcessId());
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!mapping)
            return 1;
        std::uint32_t samples = 1;
        if (const auto* channel = static_cast<const ec::Channel*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(ec::Channel))))
        {
            samples = channel->settings.samples ? channel->settings.samples : 1;
            UnmapViewOfFile(channel);
        }
        CloseHandle(mapping);
        return samples;
    }

    // --- The editor's environment rows (time of day, weather, blend, clouds) --

    std::uint32_t Joaat(const char* s)
    {
        std::uint32_t h = 0;
        for (; *s; ++s)
        {
            const char ch = (*s >= 'A' && *s <= 'Z') ? static_cast<char>(*s - 'A' + 'a') : *s;
            h += static_cast<unsigned char>(ch);
            h += h << 10;
            h ^= h >> 6;
        }
        h += h << 3;
        h ^= h >> 11;
        h += h << 15;
        return h;
    }

    // The weathers the editor steps through, by name, as the game's type indices.
    std::vector<std::uint32_t> NamedWeathers()
    {
        // The editor's order (env_override.h kWeathers); the ones this game has.
        static const char* const names[] = {"sunny", "highpressure", "clouds", "overcast", "overcastdark", "drizzle", "rain",
            "shower", "thunder", "thunderstorm", "hurricane", "fog", "misty", "sandstorm"};
        const std::vector<std::uint32_t> types = vice::game::WeatherTypes();
        std::vector<std::uint32_t> out;
        for (const char* n : names)
            for (std::size_t i = 0; i < types.size(); ++i)
                if (types[i] == Joaat(n))
                {
                    out.push_back(static_cast<std::uint32_t>(i));
                    break;
                }
        return out;
    }

    std::uint32_t g_envBlendS = 0;
    bool g_envCloudsLive = false;

    vice::game::Clock RecordedClockAt(double ms)
    {
        if (!g_clip || g_clip->frames.empty())
            return {};
        const auto& frames = g_clip->frames;
        auto it = std::upper_bound(frames.begin(), frames.end(), static_cast<std::uint32_t>(ms),
            [](std::uint32_t v, const Frame& f) { return v < f.timeMs; });
        return frames[it == frames.begin() ? 0 : static_cast<std::size_t>(it - frames.begin()) - 1].clock;
    }

    void StepEnvironment(std::uint32_t field, int direction)
    {
        using F = ed::EnvironmentField;
        switch (static_cast<F>(field))
        {
        case F::Clock:
        {
            if (!g_env.overrideClock)
            {
                const vice::game::Clock c = RecordedClockAt(g_playheadMs);
                g_env.hours = static_cast<float>(c.hour);
                g_env.overrideClock = true;
            }
            float h = std::floor(g_env.hours) + static_cast<float>(direction);
            if (h < 0.0f)
                h += 24.0f;
            if (h >= 24.0f)
                h -= 24.0f;
            g_env.hours = h;
            break;
        }
        case F::Weather:
        {
            const std::vector<std::uint32_t> list = NamedWeathers();
            if (list.empty())
                break;
            // Recorded, then each named weather in turn (and back to Recorded).
            int at = -1;
            if (g_env.overrideWeather)
                for (std::size_t i = 0; i < list.size(); ++i)
                    if (list[i] == g_env.weather)
                        at = static_cast<int>(i);
            at += direction;
            const int n = static_cast<int>(list.size());
            if (at < -1)
                at = n - 1;
            if (at >= n)
                at = -1;
            g_env.overrideWeather = at >= 0;
            if (at >= 0)
                g_env.weather = list[static_cast<std::size_t>(at)];
            break;
        }
        case F::Blend:
        {
            static const std::uint32_t steps[] = {0, 5, 10, 30, 60};
            int i = 0;
            for (int k = 0; k < 5; ++k)
                if (steps[k] == g_envBlendS)
                    i = k;
            i = std::clamp(i + direction, 0, 4);
            g_envBlendS = steps[i];
            break;
        }
        case F::Clouds:
            g_envCloudsLive = !g_envCloudsLive;
            break;
        case F::ResetAll:
            g_env.overrideClock = false;
            g_env.overrideWeather = false;
            g_envBlendS = 0;
            g_envCloudsLive = false;
            break;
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
        case T::SetEnvironment:
            if (g_playing)
                StepEnvironment(c.keyframeId, c.direction);
            break;
        case T::StartExport:
        {
            std::ostringstream out;
            if (!g_playing || !g_clip)
                g_status = "Open a clip to export it";
            else
                replay::exportprobe::Request(c.keyframeId, out, nullptr, 0);
            LogProbe(out);
            break;
        }
        case T::CancelExport:
        {
            std::ostringstream out;
            replay::exportprobe::Cancel("editor", out);
            LogProbe(out);
            break;
        }
        default:
            break; // projects, compression, environment, overlays: not yet
        }
    }


    // --- Export -------------------------------------------------------------------------

    float Halton(std::uint32_t i, std::uint32_t b)
    {
        float f = 1.0f, r = 0.0f;
        for (++i; i; i /= b)
        {
            f /= static_cast<float>(b);
            r += f * static_cast<float>(i % b);
        }
        return r;
    }

    // A point on the lens, within the unit shape, for sample i.
    void LensPoint(std::uint32_t i, vice::Bokeh bokeh, float& x, float& y)
    {
        const float u = Halton(i, 2), v = Halton(i, 3);
        if (bokeh == vice::Bokeh::Hexagon || bokeh == vice::Bokeh::Octagon)
        {
            const int n = bokeh == vice::Bokeh::Hexagon ? 6 : 8;
            const float k = std::floor(u * n);
            const float uu = u * n - k;
            const float a0 = k / n * 6.2831853f + 0.2617994f, a1 = (k + 1) / n * 6.2831853f + 0.2617994f;
            const float r = std::sqrt(uu);
            x = r * ((1.0f - v) * std::cos(a0) + v * std::cos(a1));
            y = r * ((1.0f - v) * std::sin(a0) + v * std::sin(a1));
            return;
        }
        const float r = std::sqrt(u), a = v * 6.2831853f;
        x = r * std::cos(a);
        y = r * std::sin(a);
        if (bokeh == vice::Bokeh::Anamorphic)
            x *= 0.5f; // a tall oval, as an anamorphic lens draws it
    }

    // Distance along the view to the car the camera looks at most directly, or 0.
    float CarFocusAt(double t, const ed::CameraState& view)
    {
        if (!g_clip || g_clip->frames.empty())
            return 0.0f;
        const auto& frames = g_clip->frames;
        auto it = std::upper_bound(frames.begin(), frames.end(), static_cast<std::uint32_t>(t),
            [](std::uint32_t v, const Frame& f) { return v < f.timeMs; });
        const Frame& f = frames[it == frames.begin() ? 0 : static_cast<std::size_t>(it - frames.begin()) - 1];
        float rows[4][4];
        float fov;
        StateToRows(view, rows, fov);
        float best = 0.0f, bestCos = std::cos(20.0f * 3.14159265f / 180.0f);
        for (std::uint32_t i = 0; i < f.count; ++i)
        {
            const Sample& s = g_clip->samples[f.first + i];
            if (s.kind != static_cast<std::uint8_t>(vice::game::Kind::Vehicle))
                continue;
            const float d[3] = {s.matrix.pos[0] - rows[3][0], s.matrix.pos[1] - rows[3][1], s.matrix.pos[2] - rows[3][2]};
            const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (len < 0.3f || len > 500.0f)
                continue;
            const float c = (d[0] * rows[1][0] + d[1] * rows[1][1] + d[2] * rows[1][2]) / len;
            if (c > bestCos)
            {
                bestCos = c;
                best = len * c;
            }
        }
        return best;
    }

    ed::CameraState CameraAt(double t)
    {
        ed::CameraState view{};
        bool have = false;
        if (g_trackEnabled && !g_track.Empty())
            have = cam::EvaluateMarkers(g_track, static_cast<std::uint64_t>(t), MarkerScene(), view, nullptr, 0.0f, nullptr);
        if (!have)
            cam::EvaluateGame(g_gameCamera, static_cast<std::uint64_t>(t), view);
        return view;
    }

    // The next sample's time and lens point.
    void PlanSample()
    {
        ExportJob& j = g_export;
        const double frameMs = 1000.0 / j.s.fps;
        const double open = j.s.samples > 1 ? (j.sample + 0.5) / j.s.samples * (j.s.shutterDegrees / 360.0) : 0.0;
        j.sampleMs = std::min(static_cast<double>(j.endMs), j.startMs + j.frame * frameMs + open * frameMs);
        j.lensX = j.lensY = 0.0f;
        if (j.s.depthOfField && j.s.samples > 1)
        {
            const ed::CameraState view = CameraAt(j.sampleMs);
            float focus = j.s.focusMeters;
            if (j.s.focusOnCar)
            {
                const float car = CarFocusAt(j.sampleMs, view);
                if (car > 0.0f)
                    focus = car;
            }
            j.focus = focus;
            // A 24 mm tall sensor: focal length from the field of view; the aperture's radius.
            const float fovRad = std::clamp(view.fov, 1.0f, 150.0f) * 3.14159265f / 180.0f;
            const float focalMm = 12.0f / std::tan(fovRad * 0.5f);
            const float radius = focalMm / (2.0f * std::max(0.5f, j.s.fStop)) / 1000.0f * j.s.blurScale;
            float x, y;
            LensPoint(j.sample, j.s.bokeh, x, y);
            j.lensX = x * radius;
            j.lensY = y * radius;
        }
        ++j.generation;
        j.waited = 0;
    }

    // The camera of the sample: moved across the lens, still looking at the focus point.
    void ApplyLens(float (&rows)[4][4])
    {
        const ExportJob& j = g_export;
        if (j.lensX == 0.0f && j.lensY == 0.0f)
            return;
        float focus[3], pos[3], fwd[3], right[3], up[3];
        for (int i = 0; i < 3; ++i)
        {
            focus[i] = rows[3][i] + rows[1][i] * j.focus;
            pos[i] = rows[3][i] + rows[0][i] * j.lensX + rows[2][i] * j.lensY;
            fwd[i] = focus[i] - pos[i];
        }
        Normalise(fwd);
        // right = forward x up, up = right x forward (x right, y forward, z up).
        right[0] = fwd[1] * rows[2][2] - fwd[2] * rows[2][1];
        right[1] = fwd[2] * rows[2][0] - fwd[0] * rows[2][2];
        right[2] = fwd[0] * rows[2][1] - fwd[1] * rows[2][0];
        Normalise(right);
        up[0] = right[1] * fwd[2] - right[2] * fwd[1];
        up[1] = right[2] * fwd[0] - right[0] * fwd[2];
        up[2] = right[0] * fwd[1] - right[1] * fwd[0];
        for (int i = 0; i < 3; ++i)
        {
            rows[0][i] = right[i];
            rows[1][i] = fwd[i];
            rows[2][i] = up[i];
            rows[3][i] = pos[i];
        }
    }

    void EndExport(const std::string& message)
    {
        ExportJob& j = g_export;
        if (j.writer)
            j.writer->Finish();
        j.writer.reset();
        j.running = false;
        j.sum = {};
        g_exportMessage = message;
        Toast(message, message.rfind("Saved", 0) == 0);
        g_paused = true;
        vice::log::Line("export: " + message);
    }

    std::wstring VideoFolder()
    {
        PWSTR videos = nullptr;
        std::wstring folder = vice::log::ModuleFolder() + L"Vice Editor\\Videos";
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos)) && videos)
        {
            folder = std::wstring(videos) + L"\\Vice Editor";
            CoTaskMemFree(videos);
        }
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        return folder;
    }

    void BeginExport()
    {
        if (!g_playing || !g_clip)
        {
            g_exportMessage = "Open a clip first";
            return;
        }
        ExportJob& j = g_export;
        j = ExportJob{};
        j.s = g_exportSettings;
        j.s.samples = std::clamp<std::uint32_t>(j.s.samples, 1, 256);
        j.s.fps = std::clamp<std::uint32_t>(j.s.fps, 1, 120);
        j.startMs = 0;
        j.endMs = g_clip->DurationMs();
        if (j.s.inOut && g_outMs > g_inMs)
        {
            j.startMs = g_inMs;
            j.endMs = std::min<std::uint64_t>(g_outMs, j.endMs);
        }
        j.frames = static_cast<std::uint32_t>((j.endMs - j.startMs) * j.s.fps / 1000) + 1;
        SYSTEMTIME t{};
        GetLocalTime(&t);
        wchar_t stamp[40];
        swprintf_s(stamp, L"%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        std::wstring base = Widen(g_clip->name.empty() ? std::string("buffer") : g_clip->name);
        if (base.size() > 6 && base.substr(base.size() - 6) == L".vclip")
            base.resize(base.size() - 6);
        j.path = VideoFolder() + L"\\" + base + L"-" + stamp + L".mp4";
        j.running = true;
        g_paused = true;
        g_freeCam = false;
        PlanSample();
        g_exportMessage = "Exporting...";
        char text[160];
        std::snprintf(text, sizeof(text), "export: %u frames at %u fps, %u samples, shutter %.0f, depth of field %s",
            j.frames, j.s.fps, j.s.samples, j.s.shutterDegrees, j.s.depthOfField ? "on" : "off");
        vice::log::Line(text);
    }

    // One captured picture of the current sample.
    void TakeExportPicture(const std::vector<std::uint8_t>& bgra, std::uint32_t w, std::uint32_t h)
    {
        ExportJob& j = g_export;
        if (!j.writer)
        {
            // The crop of the chosen format, centred; even sizes for the encoder.
            static const float kAspect[] = {9.0f / 16.0f, 16.0f / 9.0f, 4.0f / 5.0f, 1.0f, 2.39f, 0.0f};
            const float want = kAspect[std::clamp(j.s.aspect, 0, 5)];
            const float have = static_cast<float>(w) / static_cast<float>(h);
            std::uint32_t cw = w, ch = h;
            if (want > 0.0f && want < have)
                cw = static_cast<std::uint32_t>(h * want);
            else if (want > 0.0f)
                ch = static_cast<std::uint32_t>(w / want);
            cw &= ~1u;
            ch &= ~1u;
            j.w = cw;
            j.h = ch;
            j.x0 = (w - cw) / 2;
            j.y0 = (h - ch) / 2;
            j.srcW = w;
            j.srcH = h;
            j.sum.assign(static_cast<std::size_t>(cw) * ch * 3, 0.0f);
            j.out.resize(static_cast<std::size_t>(cw) * ch * 4);
            std::string error;
            j.writer = vice::encoder::Open(j.path, cw, ch, j.s.fps, j.s.bitrateMbps * 1'000'000u, error);
            if (!j.writer)
            {
                EndExport("Could not start the video: " + error);
                return;
            }
        }
        if (w != j.srcW || h != j.srcH)
        {
            EndExport("The game's resolution changed during the export");
            return;
        }
        static float lut[256];
        static bool lutReady = false;
        if (!lutReady)
        {
            for (int i = 0; i < 256; ++i)
            {
                const float c = i / 255.0f;
                lut[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
            }
            lutReady = true;
        }
        for (std::uint32_t y = 0; y < j.h; ++y)
        {
            const std::uint8_t* row = bgra.data() + (static_cast<std::size_t>(y + j.y0) * w + j.x0) * 4;
            float* acc = j.sum.data() + static_cast<std::size_t>(y) * j.w * 3;
            for (std::uint32_t x = 0; x < j.w; ++x, row += 4, acc += 3)
            {
                acc[0] += lut[row[0]];
                acc[1] += lut[row[1]];
                acc[2] += lut[row[2]];
            }
        }
        if (++j.sample < j.s.samples)
        {
            PlanSample();
            return;
        }
        // The frame: the average, back to sRGB.
        const float n = static_cast<float>(j.s.samples);
        static std::uint8_t enc[4097];
        static bool encReady = false;
        if (!encReady)
        {
            for (int i = 0; i <= 4096; ++i)
            {
                const float l = i / 4096.0f;
                const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
                enc[i] = static_cast<std::uint8_t>(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
            encReady = true;
        }
        const std::size_t px = static_cast<std::size_t>(j.w) * j.h;
        for (std::size_t i = 0; i < px; ++i)
        {
            for (int c = 0; c < 3; ++c)
            {
                const float l = std::clamp(j.sum[i * 3 + c] / n, 0.0f, 1.0f);
                j.out[i * 4 + c] = enc[static_cast<int>(l * 4096.0f)];
            }
            j.out[i * 4 + 3] = 255;
        }
        std::fill(j.sum.begin(), j.sum.end(), 0.0f);
        if (!j.writer->Write(j.out.data()))
        {
            EndExport("Writing the video failed");
            return;
        }
        j.sample = 0;
        if (++j.frame >= j.frames)
        {
            std::string done(j.path.begin(), j.path.end());
            EndExport("Saved " + done);
            return;
        }
        PlanSample();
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
        if (replay::exportprobe::ShowsExporting())
            flags |= ed::SnapshotExporting;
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
        if (g_playing && g_clip)
        {
            s.envFlags = ed::EnvironmentRecorded | ed::EnvironmentEditable;
            if (g_env.overrideClock)
                s.envClockMinutes = static_cast<std::int32_t>(g_env.hours * 60.0f);
            if (g_env.overrideWeather)
            {
                const std::vector<std::uint32_t> types = vice::game::WeatherTypes();
                s.envWeather = g_env.weather < types.size() ? types[g_env.weather] : 0;
            }
            s.envBlendS = g_envBlendS;
            s.envCloudsLive = g_envCloudsLive ? 1 : 0;
            if (!g_clip->frames.empty())
            {
                const vice::game::Clock c = g_clip->frames.front().clock;
                s.envRecordedStartS = static_cast<std::uint32_t>(c.hour * 3600 + c.minute * 60 + c.second);
            }
        }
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
        // F4: record; Shift+F4: save the buffer. Once ReShade is in, its overlay
        // reads these keys (reshade_ui.cpp).
        const bool f4Now = !g_keysFromReShade.load() && Down(VK_F4);
        if (f4Now && !f4 && !g_playing)
        {
            if (Down(VK_SHIFT))
                SaveBuffer();
            else
                ToggleManual(now);
        }
        f4 = f4Now;

        // The playback bar's keys (Redemption's defaults), with the editor
        // closed: the open editor sends its own commands for them.
        {
            if (g_llOn.load() && g_llPresses[VK_F9].exchange(0) > 0)
            {
                vice::game::NextTestMode();
                float rows[4][4];
                float fov;
                vice::game::ReadCamera(rows, fov);
                char b[160];
                std::snprintf(b, sizeof(b), "camera now %.1f %.1f %.1f; render frames:", rows[3][0], rows[3][1], rows[3][2]);
                vice::log::Line(b + vice::game::RenderFramesText());
            }
            struct Edge { int vk; bool was; };
            static Edge edges[] = {{'K', false}, {VK_OEM_COMMA, false}, {VK_OEM_PERIOD, false}, {VK_OEM_4, false},
                {VK_OEM_6, false}, {VK_F11, false}, {VK_F7, false}};
            for (Edge& e : edges)
            {
                const bool down = Down(e.vk);
                const bool pressed = g_llOn.load() ? g_llPresses[e.vk].exchange(0) > 0 : down && !e.was;
                e.was = down;
                if (!pressed || !g_playing || g_editorOpen)
                    continue;
                ed::Command k{};
                switch (e.vk)
                {
                case 'K': k.type = ed::CommandType::PlayPause; break;
                case VK_OEM_COMMA: k.type = ed::CommandType::StepFrame; k.direction = -1; break;
                case VK_OEM_PERIOD: k.type = ed::CommandType::StepFrame; k.direction = 1; break;
                case VK_OEM_4:
                case VK_OEM_6:
                    k.type = ed::CommandType::SetPlaybackSpeed;
                    k.enabled = e.vk == VK_OEM_4 ? (g_speedIndex ? g_speedIndex - 1 : 0) : g_speedIndex + 1;
                    break;
                case VK_F11: k.type = ed::CommandType::ToggleFreeCam; break;
                case VK_F7: k.type = ed::CommandType::Stop; break;
                }
                Process(k, now);
            }
        }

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

        ApplyEnvironment();
        if (g_export.running && !g_playing)
            EndExport("Playback stopped");
        if (g_playing && g_clip && g_export.running)
        {
            // The export's sample: its time and its lens; no smoothing.
            g_playheadMs = g_export.sampleMs;
            ApplyWorld();
            ApplyEnvironment();
            const ed::CameraState view = CameraAt(g_playheadMs);
            const float focus[3] = {view.position.x, view.position.y, view.position.z};
            vice::game::SetFocus(true, focus);
            std::lock_guard<std::mutex> cl(g_camLock);
            StateToRows(view, g_cameraRows, g_cameraFov);
            ApplyLens(g_cameraRows);
            g_cameraOverride = true;
            g_export.applied = g_export.generation;
        }
        else if (g_playing && g_clip && replay::exportprobe::Active())
        {
            // The export clock drives the playhead and the camera (ExportTick, per present).
        }
        else if (g_playing && g_clip)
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
            ApplyEnvironment();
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
            const char* source = g_freeCam ? "free" : have ? "markers" : "game";
            if (!have)
                have = cam::EvaluateGame(g_gameCamera, static_cast<std::uint64_t>(g_playheadMs), view);
            {
                static ULONGLONG lastLog = 0;
                if (now - lastLog > 1000)
                {
                    lastLog = now;
                    float live[4][4];
                    float fov = 0.0f;
                    vice::game::ReadCamera(live, fov);
                    char line[200];
                    std::snprintf(line, sizeof(line), "playback %.0f ms: %s camera %.1f %.1f %.1f (%s); drawn %.1f %.1f %.1f", g_playheadMs, source,
                        view.position.x, view.position.y, view.position.z, have ? "set" : "none", live[3][0], live[3][1], live[3][2]);
                    vice::log::Line(line);
                }
            }
            if (have)
            {
                const float focus[3] = {view.position.x, view.position.y, view.position.z};
                vice::game::SetFocus(true, focus);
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
        StartKeyboardHook();
        {
            // Redemption's export clock and its channel ([Export] Enabled=1 by default).
            const std::wstring folder = vice::log::ModuleFolder();
            const std::string ini = std::string(folder.begin(), folder.end()) + "ViceEditor.ini";
            replay::exportprobe::Configure(ini);
            vice::log::Line(std::string("export: ") + (replay::exportprobe::Enabled() ? "the clock and channel are in" : "off"));
        }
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
            static ULONGLONG lastRegister = 0;
            if (now - lastRegister > 1000)
            {
                lastRegister = now;
                vice::ui::TryRegister();
            }
            std::lock_guard<std::mutex> lock(g_lock);
            Tick(now, dt);
        }
    }
}


namespace vice
{
    PanelState GetPanelState()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        PanelState p;
        p.clipOpen = g_playing && g_clip;
        if (g_clip)
            p.clipName = g_clip->name;
        p.playheadMs = static_cast<std::uint64_t>(g_playheadMs);
        p.durationMs = PlaybackDurationMs();
        p.inMs = g_inMs;
        p.outMs = g_outMs;
        p.paused = g_paused;
        p.recording = g_manual;
        p.recordingMs = g_manual ? static_cast<std::uint32_t>(GetTickCount64() - g_manualStart) : 0;
        p.bufferOn = g_bufferEnabled && !g_playing;
        p.toast = g_toast;
        p.toastGood = g_toastGood;
        p.toastAgeMs = g_toastAt ? static_cast<std::uint32_t>(GetTickCount64() - g_toastAt) : ~0u;
        p.bufferMs = g_buffer.empty() ? 0 : static_cast<std::uint32_t>(g_buffer.back().at - g_buffer.front().at);
        if (p.clipOpen)
            p.focusMetersNow = CarFocusAt(g_playheadMs, CameraAt(g_playheadMs));
        for (const auto& c : g_clipList)
            p.clips.emplace_back(c.name);
        p.cameraCalls = vice::game::CameraCalls();
        p.holding = vice::game::Holding();
        p.holdWorld = g_holdWorld;
        p.physicsOffset = vice::game::PhysicsMatrixOffset();
        p.posed = static_cast<std::uint32_t>(g_restore.size());
        return p;
    }

    int TakePresses(int vk)
    {
        if (vk < 0 || vk >= 256 || !g_llOn.load())
            return -1;
        return g_llPresses[vk].exchange(0);
    }

    void SetKeyDown(int vk, bool down)
    {
        g_keysFromReShade.store(true, std::memory_order_relaxed);
        if (vk >= 0 && vk < 256)
            g_keys[vk].store(down, std::memory_order_relaxed);
    }

    void SetHoldWorld(bool hold)
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_holdWorld = hold;
        if (g_playing)
            vice::game::Hold(hold);
    }

    void OpenClip(const std::string& name)
    {
        std::lock_guard<std::mutex> lock(g_lock);
        ed::Command c{};
        c.type = ed::CommandType::LoadClip;
        strncpy_s(c.name, name.c_str(), _TRUNCATE);
        Process(c, GetTickCount64());
    }

    void SaveBufferNow()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        SaveBuffer();
    }

    void ToggleRecording()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        ToggleManual(GetTickCount64());
    }

    void PlayPause()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_playing && !g_export.running)
        {
            g_paused = !g_paused;
            if (!g_paused && g_playheadMs >= static_cast<double>(PlaybackDurationMs()))
                g_playheadMs = 0.0;
        }
    }

    void Seek(std::uint64_t ms)
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_playing && !g_export.running)
        {
            g_playheadMs = static_cast<double>(std::min(ms, PlaybackDurationMs()));
            g_spring = {};
        }
    }

    void SetInOut(bool in)
    {
        std::lock_guard<std::mutex> lock(g_lock);
        (in ? g_inMs : g_outMs) = static_cast<std::uint64_t>(g_playheadMs);
    }

    Environment GetEnvironment()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        Environment e = g_env;
        vice::game::Clock c;
        if (vice::game::ReadClock(c))
            e.clockNow = c.hour + c.minute / 60.0f + c.second / 3600.0f;
        vice::game::Weather w;
        if (vice::game::ReadWeather(w))
        {
            e.weatherNow = w.prev;
            e.weatherNext = w.next;
        }
        return e;
    }

    void SetEnvironment(const Environment& env)
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_env.overrideClock = env.overrideClock;
        g_env.hours = env.hours;
        g_env.overrideWeather = env.overrideWeather;
        g_env.weather = env.weather;
    }

    void ExportTick()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        std::ostringstream out;
        replay::exportprobe::TickInput input;
        input.playheadMs = static_cast<std::uint64_t>(g_playheadMs);
        input.durationMs = g_playing && g_clip ? g_clip->DurationMs() : 0;
        input.settling = false;
        input.frameTime = replay::exporttimer::Snapshot().lastGameStep;
        input.worldScale = 1.0f;
        const replay::exportprobe::TickPlan plan = replay::exportprobe::BeginTick(input, out);
        const bool active = replay::exportprobe::Active() && g_playing && g_clip;
        if (!active)
        {
            if (g_run.active)
                vice::log::Line("export: the clock let go");
            g_run = {};
            LogProbe(out);
            return;
        }
        const std::uint64_t wall = GetTickCount64();
        const std::uint64_t clock = replay::exportprobe::TransportNowMs(wall);
        if (!g_run.active)
        {
            g_run.active = true;
            g_run.clockLast = clock;
            g_run.samples = ChannelSamples();
            g_run.lensIndex = 0;
            vice::log::Line("export: the clock runs, " + std::to_string(g_run.samples) + " samples a frame");
        }
        if (plan.seekToStart)
        {
            g_playheadMs = static_cast<double>(std::min<std::uint64_t>(plan.startMs, g_clip->DurationMs()));
            g_paused = true;
        }
        if (plan.resume)
            g_paused = false;
        if (plan.pause)
            g_paused = true;
        const double step = static_cast<double>(clock >= g_run.clockLast ? clock - g_run.clockLast : 0);
        g_run.clockLast = clock;
        if (!g_paused && !plan.holdTime)
            g_playheadMs = std::min(g_playheadMs + step, static_cast<double>(g_clip->DurationMs()));
        ApplyWorld();
        ApplyEnvironment();
        const ed::CameraState view = CameraAt(g_playheadMs);
        // The depth of field: a lens point per sample, the focus on the car.
        ExportJob& j = g_export;
        j.s = g_exportSettings;
        j.lensX = j.lensY = 0.0f;
        if (j.s.depthOfField && g_run.samples > 1)
        {
            float focus = j.s.focusMeters;
            if (j.s.focusOnCar)
            {
                const float car = CarFocusAt(g_playheadMs, view);
                if (car > 0.0f)
                    focus = car;
            }
            j.focus = focus;
            const float fovRad = std::clamp(view.fov, 1.0f, 150.0f) * 3.14159265f / 180.0f;
            const float focalMm = 12.0f / std::tan(fovRad * 0.5f);
            const float radius = focalMm / (2.0f * std::max(0.5f, j.s.fStop)) / 1000.0f * j.s.blurScale;
            float x, y;
            LensPoint(g_run.lensIndex++, j.s.bokeh, x, y);
            j.lensX = x * radius;
            j.lensY = y * radius;
        }
        const float focusAt[3] = {view.position.x, view.position.y, view.position.z};
        vice::game::SetFocus(true, focusAt);
        {
            std::lock_guard<std::mutex> cl(g_camLock);
            StateToRows(view, g_cameraRows, g_cameraFov);
            ApplyLens(g_cameraRows);
            g_cameraOverride = true;
        }
        replay::exportprobe::EndTick(static_cast<std::uint64_t>(g_playheadMs), 1.0f, out);
        LogProbe(out);
    }

    ExportSettings& Settings() { return g_exportSettings; }

    void StartExport()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        BeginExport();
    }

    void CancelExport()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_export.running)
            EndExport("Cancelled (the video so far is kept)");
    }

    ExportStatus GetExportStatus()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        ExportStatus s;
        s.running = g_export.running;
        s.frame = g_export.frame;
        s.frames = g_export.frames;
        s.sample = g_export.sample;
        s.samples = g_export.s.samples;
        s.width = g_export.w;
        s.height = g_export.h;
        s.message = g_exportMessage;
        return s;
    }

    bool ExportRunning()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        return g_export.running;
    }

    void OnPresent(const std::function<bool(std::vector<std::uint8_t>&, std::uint32_t&, std::uint32_t&)>& grab)
    {
        {
            std::lock_guard<std::mutex> lock(g_lock);
            ExportJob& j = g_export;
            if (!j.running || j.applied != j.generation)
                return;
            // The picture shows the sample once it went through the game's frames in flight.
            if (++j.waited <= j.s.settlePresents)
                return;
        }
        static std::vector<std::uint8_t> pixels;
        std::uint32_t w = 0, h = 0;
        const bool ok = grab(pixels, w, h);
        std::lock_guard<std::mutex> lock(g_lock);
        if (!g_export.running)
            return;
        if (!ok)
        {
            EndExport("The picture could not be read (an HDR or 16-bit output?)");
            return;
        }
        TakeExportPicture(pixels, w, h);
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
