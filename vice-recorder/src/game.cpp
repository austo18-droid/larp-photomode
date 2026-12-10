#include "game.h"
#include "log.h"

#include <Windows.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

extern "C" std::uintptr_t g_viceCameraOriginal = 0;

namespace vice::game::detail
{
    void ApplyPoses();
    void ApplyFocus();
    void CallFreeze(const char* name, std::uintptr_t entity);
}
extern "C" void ViceCameraHook();

namespace vice::game
{
    namespace
    {
        std::uintptr_t g_base = 0;
        std::wstring g_source = L"built-in (1.0.2.1)";
        std::map<std::string, std::uintptr_t> g_rva;

        // This build's values, as Menyoo's rvas.json v30 has them.
        const std::pair<const char*, std::uintptr_t> kDefaults[] = {
            {"cam_mat_base", 0xA02CF40},  {"cam_fov_deg", 0xA02CF90},  {"ped_pool", 0xABB6918},
            {"vehicle_pool", 0xABBE8C8},  {"object_pool", 0xABBE2E8}, {"clock_datetime", 0xAB5CDC0},
            {"weather_struct", 0xAB45E80}, {"local_player_ped", 0xAB56E38}, {"g_is_game_paused", 0x7446278},
            {"pool_storage", 0x00},       {"pool_elem_size", 0x08},   {"pool_max_count", 0x0C},
            {"pool_flags", 0x28},         {"entity_model_info_off", 0x20}, {"model_info_hash64_off", 0x60},
            {"ped_right_vec", 0x40},      {"clock_hour", 0x10},       {"clock_minute", 0x14},
            {"clock_second", 0x18},       {"weather_prev_type", 0x310}, {"weather_next_type", 0x314},
            {"weather_interp", 0x318},    {"map_focus_pos", 0xAB56F50}, {"map_focus_priority", 0xAB56F70},
            {"phys_freeze", 0x2FF4790},   {"phys_unfreeze", 0x2FF4850},
        };

        // The camera update's callee (see apps/larp-photo-mod/src/game.rs).
        constexpr std::uintptr_t kCalleeRva = 0x5489F0;
        const unsigned char kCalleeEntry[11] = {0x48, 0x83, 0xEC, 0x48, 0x83, 0x3D, 0x75, 0xE5, 0x60, 0x0A, 0x00};
        constexpr std::uintptr_t kUpdateRva = 0xA81940;
        const unsigned char kUpdateEntry[7] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53};
        // The pause reason bit the world is held with: 0x80 is the photo mode's
        // (its camera keeps moving, full detail); 0x40 froze the drawn camera.
        std::atomic<unsigned char> g_holdBit{0x80};
        unsigned char g_heldWith = 0;

        // The camera frame the game draws with comes from here (the active
        // director's frame, or the cached one): replaced while we own the camera.
        constexpr std::uintptr_t kGetFrameRva = 0x53AAF60;
        const unsigned char kGetFrameEntry[14] = {0x56, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0x3D, 0x42, 0x65, 0x51, 0x04, 0x00};
        constexpr std::size_t kFrameBytes = 0x160; // frames sit 0x160 apart in the director
        using GetFrameFn = const void* (*)(int);
        GetFrameFn g_getFrameOriginal = nullptr;
        std::atomic<bool> g_frameDetoured{false};
        std::mutex g_overrideLock;
        float g_overrideRows[4][4] = {};
        float g_overrideFov = 0.0f;
        std::atomic<ULONGLONG> g_overrideAt{0};
        std::atomic<std::uint64_t> g_frameCalls{0};
        // F9 test: which write moves the picture. 0 off; 1 the frame hooks
        // (getter, copies, cached block); 2 the render frames (four blocks
        // 0x730 apart after cam_render_frames, where the probe found copies).
        std::atomic<int> g_testMode{0};
        constexpr std::uintptr_t kRenderFrame0 = 0xA94BF80;
        constexpr std::uintptr_t kRenderFrameStride = 0x730;
        float g_testRows[4][4] = {};
        // Poses for the game's thread: applied once a frame there, the entities frozen.
        std::mutex g_poseLock;
        std::vector<Pose> g_poses;
        std::set<std::uintptr_t> g_frozen;
        // The streaming focus (detail loads around it) while we own the camera.
        std::atomic<bool> g_focusOn{false};
        float g_focusPos[3] = {};
        // The game's camera frame copy (dst, src): every snapshot of the live
        // frame (the renderer's included) goes through it; ours goes into the
        // copies of the frames the getter hands out.
        constexpr std::uintptr_t kCopyFrameRva = 0x53AF8B0;
        const unsigned char kCopyFrameEntry[10] = {0x48, 0x83, 0xEC, 0x78, 0xC5, 0x78, 0x29, 0x64, 0x24, 0x60};
        using CopyFrameFn = void* (*)(void*, const void*);
        CopyFrameFn g_copyFrameOriginal = nullptr;
        std::atomic<std::uintptr_t> g_liveFrame[2] = {};
        std::atomic<std::uint64_t> g_copiesPatched{0};
        struct Drawn
        {
            float rows[4][4] = {};
            float fov = 0.0f;
            ULONGLONG at = 0;
        };
        std::mutex g_drawnLock;
        Drawn g_drawn[2];

        std::uintptr_t R(const char* name)
        {
            const auto it = g_rva.find(name);
            return it == g_rva.end() ? 0 : it->second;
        }

        template <typename T>
        bool Read(std::uintptr_t at, T& out)
        {
            if (at < 0x10000)
                return false;
            __try
            {
                std::memcpy(&out, reinterpret_cast<const void*>(at), sizeof(T));
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        template <typename T>
        bool Write(std::uintptr_t at, const T& in)
        {
            if (at < 0x10000)
                return false;
            __try
            {
                std::memcpy(reinterpret_cast<void*>(at), &in, sizeof(T));
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool ReadBytes(std::uintptr_t at, void* out, std::size_t n)
        {
            __try
            {
                std::memcpy(out, reinterpret_cast<const void*>(at), n);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool WriteBytes(std::uintptr_t at, const void* in, std::size_t n)
        {
            __try
            {
                std::memcpy(reinterpret_cast<void*>(at), in, n);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // rvas.json: every "name": "0x..." pair, whatever its section.
        void LoadRvas()
        {
            for (const auto& d : kDefaults)
                g_rva[d.first] = d.second;
            // Standalone: this game build's addresses are built in. A file
            // ViceRecorder.addresses.json beside the DLL ("name": "0x..." pairs,
            // the same names) overrides them, for another game build.
            const std::wstring path = log::ModuleFolder() + L"ViceRecorder.addresses.json";
            std::ifstream file(path, std::ios::binary);
            if (!file)
            {
                log::Line("addresses: built in (game build 1.0.2.1)");
                return;
            }
            std::stringstream ss;
            ss << file.rdbuf();
            const std::string text = ss.str();
            std::size_t at = 0, taken = 0;
            std::set<std::string> fromFile;
            while ((at = text.find("\"0x", at)) != std::string::npos)
            {
                // the key before it: "key" :
                const std::size_t colon = text.rfind(':', at);
                const std::size_t keyEnd = colon == std::string::npos ? std::string::npos : text.rfind('"', colon);
                const std::size_t keyStart = keyEnd == std::string::npos ? std::string::npos : text.rfind('"', keyEnd - 1);
                const std::size_t valueEnd = text.find('"', at + 1);
                if (keyStart != std::string::npos && valueEnd != std::string::npos && colon > keyEnd)
                {
                    const std::string key = text.substr(keyStart + 1, keyEnd - keyStart - 1);
                    const std::string value = text.substr(at + 1, valueEnd - at - 1);
                    const std::uintptr_t v = static_cast<std::uintptr_t>(std::strtoull(value.c_str(), nullptr, 16));
                    // The first of a name in the file wins (globals and offsets come before hooks).
                    if (!key.empty() && fromFile.insert(key).second)
                    {
                        g_rva[key] = v;
                        ++taken;
                    }
                }
                at = valueEnd == std::string::npos ? at + 1 : valueEnd + 1;
            }
            g_source = path;
            log::Line("addresses: " + std::to_string(taken) + " read from ViceRecorder.addresses.json");
        }

        bool Matches(std::uintptr_t at, const unsigned char* bytes, std::size_t n)
        {
            unsigned char here[16];
            if (n > sizeof(here))
                return false;
            MEMORY_BASIC_INFORMATION m{};
            if (!VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof(m)) || m.State != MEM_COMMIT)
                return false;
            return ReadBytes(at, here, n) && std::memcmp(here, bytes, n) == 0;
        }

        std::uintptr_t Find()
        {
            MEMORY_BASIC_INFORMATION m{};
            for (std::uintptr_t at = 0x10000; at < 0x7FFFFFFF0000ull;)
            {
                if (!VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof(m)))
                    break;
                const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(m.BaseAddress);
                if (base == reinterpret_cast<std::uintptr_t>(m.AllocationBase))
                {
                    // Our hook (or photo mode's) may already sit on the callee: check the update only then.
                    unsigned char first = 0;
                    const bool callee = Matches(base + kCalleeRva, kCalleeEntry, sizeof(kCalleeEntry)) ||
                        (ReadBytes(base + kCalleeRva, &first, 1) && first == 0xE9);
                    if (callee && Matches(base + kUpdateRva, kUpdateEntry, sizeof(kUpdateEntry)))
                        return base;
                }
                at = base + (m.RegionSize ? m.RegionSize : 0x1000);
            }
            return 0;
        }

        // The callee's detour, chained: when another add-on already jumps from
        // its entry (photo mode), ours jumps first and then to theirs.
        std::atomic<std::uintptr_t> g_original{0};
        CameraFn g_camera;
        std::mutex g_cameraLock;

        bool Detour(std::uintptr_t target, const unsigned char* entry, std::size_t n, std::size_t ripAt, std::uintptr_t hook,
            std::uintptr_t& original)
        {
            if (target % 8 != 0)
                return false;
            unsigned char here[16] = {};
            if (!ReadBytes(target, here, n))
                return false;
            const bool chained = here[0] == 0xE9;
            if (!chained && std::memcmp(here, entry, n) != 0)
                return false;
            // Near the target, within a 32-bit jump.
            unsigned char* page = nullptr;
            for (std::uintptr_t at = (target & ~0xFFFFull) - 0x10000; at > target - 0x70000000ull && !page; at -= 0x10000)
                page = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_RESERVE | MEM_COMMIT,
                    PAGE_EXECUTE_READWRITE));
            if (!page)
                return false;
            auto absJump = [](unsigned char* at, std::uintptr_t to) {
                at[0] = 0xFF; at[1] = 0x25; std::memset(at + 2, 0, 4);
                std::memcpy(at + 6, &to, 8);
            };
            absJump(page, hook); // relay
            unsigned char* copy = page + 16;
            if (chained)
            {
                std::int32_t rel = 0;
                std::memcpy(&rel, here + 1, 4);
                absJump(copy, target + 5 + rel); // to the hook already there
            }
            else
            {
                std::memcpy(copy, entry, n);
                if (ripAt)
                {
                    std::int32_t disp = 0;
                    std::memcpy(&disp, copy + ripAt, 4);
                    const std::int64_t moved = static_cast<std::int64_t>(disp) + static_cast<std::int64_t>(target) -
                        static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(copy));
                    if (moved < INT32_MIN || moved > INT32_MAX)
                        return false;
                    disp = static_cast<std::int32_t>(moved);
                    std::memcpy(copy + ripAt, &disp, 4);
                }
                absJump(copy + n, target + n);
            }
            const std::int64_t rel = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(page)) - static_cast<std::int64_t>(target + 5);
            if (rel < INT32_MIN || rel > INT32_MAX)
                return false;
            unsigned char first[8];
            std::memcpy(first, here, 8);
            first[0] = 0xE9;
            const std::int32_t rel32 = static_cast<std::int32_t>(rel);
            std::memcpy(first + 1, &rel32, 4);
            DWORD old = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(target), 8, PAGE_EXECUTE_READWRITE, &old))
                return false;
            std::uint64_t word = 0;
            std::memcpy(&word, first, 8);
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(target), static_cast<LONG64>(word));
            VirtualProtect(reinterpret_cast<void*>(target), 8, old, &old);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target), 8);
            original = reinterpret_cast<std::uintptr_t>(copy);
            return true;
        }
    }

        std::atomic<std::uint64_t> g_cameraCalls{0};

        void CameraAfter()
        {
            g_cameraCalls.fetch_add(1, std::memory_order_relaxed);
            detail::ApplyPoses();
            detail::ApplyFocus();
            const int test = g_testMode.load();
            if (test)
            {
                float live[4][4];
                if (Read(g_base + R("cam_mat_base"), live))
                {
                    live[3][2] += 5.0f;
                    if (test == 1)
                    {
                        std::lock_guard<std::mutex> lock(g_overrideLock);
                        std::memcpy(g_overrideRows, live, sizeof(live));
                        Read(g_base + R("cam_fov_deg"), g_overrideFov);
                        g_overrideAt = GetTickCount64();
                    }
                    else
                    {
                        std::memcpy(g_testRows, live, sizeof(live));
                        for (int k = 0; k < 4; ++k)
                        {
                            const std::uintptr_t at = g_base + kRenderFrame0 + k * kRenderFrameStride;
                            float theirs[4][4];
                            if (Read(at, theirs))
                            {
                                // Only where it still looks like a camera at the live position.
                                const float dz = theirs[3][2] - (live[3][2] - 5.0f);
                                if (std::fabs(theirs[3][0] - live[3][0]) < 3.0f && std::fabs(theirs[3][1] - live[3][1]) < 3.0f &&
                                    std::fabs(dz) < 6.0f)
                                    Write(at, live);
                            }
                        }
                    }
                }
            }
            const std::uintptr_t mat = g_base + R("cam_mat_base");
            const std::uintptr_t fovAt = g_base + R("cam_fov_deg");
            CameraFn fn;
            {
                std::lock_guard<std::mutex> lock(g_cameraLock);
                fn = g_camera;
            }
            if (!fn)
                return;
            float rows[4][4];
            float fov = 0.0f;
            if (!Read(mat, rows) || !Read(fovAt, fov))
                return;
            float before[4][4];
            std::memcpy(before, rows, sizeof(rows));
            const float fovBefore = fov;
            fn(rows, fov);
            const bool moved = std::memcmp(before, rows, sizeof(rows)) != 0 || fov != fovBefore;
            if (moved)
            {
                std::lock_guard<std::mutex> lock(g_overrideLock);
                std::memcpy(g_overrideRows, rows, sizeof(rows));
                g_overrideFov = fov;
                g_overrideAt = GetTickCount64();
            }
            if (std::memcmp(before, rows, sizeof(rows)) != 0)
                Write(mat, rows);
            if (fov != fovBefore)
                Write(fovAt, fov);
        }

    // In place of the callee: runs it, keeps its results, then ViceCameraAfter.
    // (MSVC has no inline assembly on x64: this is in hook.asm.)

    namespace
    {
        // In place of the game's frame getter: its frame, with our matrix and FOV
        // while the recorder owns the camera (set in the last quarter second).
        const void* ViceGetFrame(int which)
        {
            const void* frame = g_getFrameOriginal(which);
            g_frameCalls.fetch_add(1, std::memory_order_relaxed);
            g_liveFrame[which ? 1 : 0].store(reinterpret_cast<std::uintptr_t>(frame), std::memory_order_relaxed);
            // The game's own drawn camera, kept for recording (before ours goes in).
            if (frame)
            {
                float rows[4][4];
                float fov = 0.0f;
                if (ReadBytes(reinterpret_cast<std::uintptr_t>(frame), rows, sizeof(rows)) &&
                    ReadBytes(reinterpret_cast<std::uintptr_t>(frame) + 0x50, &fov, 4))
                {
                    std::lock_guard<std::mutex> lock(g_drawnLock);
                    Drawn& d = g_drawn[which ? 1 : 0];
                    std::memcpy(d.rows, rows, sizeof(rows));
                    d.fov = fov;
                    d.at = GetTickCount64();
                }
            }
            const ULONGLONG at = g_overrideAt.load(std::memory_order_relaxed);
            if (!at || GetTickCount64() - at > 250 || !frame)
                return frame;
            // Ours goes into the game's own frame: some readers keep the frame's
            // address and read it later, so a copy would not reach them.
            float rows[4][4];
            float fov;
            {
                std::lock_guard<std::mutex> lock(g_overrideLock);
                std::memcpy(rows, g_overrideRows, sizeof(rows));
                fov = g_overrideFov;
            }
            WriteBytes(reinterpret_cast<std::uintptr_t>(frame), rows, sizeof(rows));
            if (fov > 1.0f)
                WriteBytes(reinterpret_cast<std::uintptr_t>(frame) + 0x50, &fov, 4);
            return frame;
        }
    }

    namespace
    {
        bool OverrideNow(float (&rows)[4][4], float& fov)
        {
            const ULONGLONG at = g_overrideAt.load(std::memory_order_relaxed);
            if (!at || GetTickCount64() - at > 250)
                return false;
            std::lock_guard<std::mutex> lock(g_overrideLock);
            std::memcpy(rows, g_overrideRows, sizeof(rows));
            fov = g_overrideFov;
            return true;
        }

        void* ViceCopyFrame(void* dst, const void* src)
        {
            void* out = g_copyFrameOriginal(dst, src);
            const auto from = reinterpret_cast<std::uintptr_t>(src);
            if (!dst || !from)
                return out;
            const bool live = from == g_liveFrame[0].load(std::memory_order_relaxed) ||
                from == g_liveFrame[1].load(std::memory_order_relaxed) || (g_base && from == g_base + R("cam_mat_base"));
            float rows[4][4];
            float fov = 0.0f;
            if (live && OverrideNow(rows, fov))
            {
                WriteBytes(reinterpret_cast<std::uintptr_t>(dst), rows, sizeof(rows));
                if (fov > 1.0f)
                    WriteBytes(reinterpret_cast<std::uintptr_t>(dst) + 0x50, &fov, 4);
                g_copiesPatched.fetch_add(1, std::memory_order_relaxed);
            }
            return out;
        }
    }

    std::uint64_t CopiesPatched() { return g_copiesPatched.load(); }

    int NextTestMode()
    {
        const int m = (g_testMode.load() + 1) % 3;
        g_testMode = m;
        static const char* const names[] = {"off", "frame hooks (getter, copies, cached)", "render frames"};
        log::Line(std::string("camera test (camera lifted 5 m): ") + names[m]);
        if (!m)
            g_overrideAt = 0;
        return m;
    }

    std::string RenderFramesText()
    {
        std::string out;
        for (int k = 0; k < 4; ++k)
        {
            float f[4][4] = {};
            Read(g_base + kRenderFrame0 + k * kRenderFrameStride, f);
            char b[96];
            std::snprintf(b, sizeof(b), " [%d] %.1f %.1f %.1f", k, f[3][0], f[3][1], f[3][2]);
            out += b;
        }
        return out;
    }

    namespace detail
    {
        using FreezeFn = void (*)(std::uintptr_t);

        void CallFreeze(const char* name, std::uintptr_t entity)
        {
            const std::uintptr_t f = R(name);
            if (!g_base || !f || entity < 0x10000)
                return;
            __try
            {
                reinterpret_cast<FreezeFn>(g_base + f)(entity);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }

        void ApplyPoses()
        {
            std::lock_guard<std::mutex> lock(g_poseLock);
            for (const Pose& p : g_poses)
            {
                if (p.freeze && !g_frozen.count(p.entity))
                {
                    CallFreeze("phys_freeze", p.entity);
                    g_frozen.insert(p.entity);
                }
                WriteMatrix(p.entity, p.matrix, p.drawn);
            }
        }

        void ApplyFocus()
        {
            if (!g_base || !g_focusOn.load())
                return;
            float pos[4], vel[4] = {};
            {
                std::lock_guard<std::mutex> lock(g_poseLock);
                pos[0] = g_focusPos[0];
                pos[1] = g_focusPos[1];
                pos[2] = g_focusPos[2];
                pos[3] = 0.0f;
            }
            Write(g_base + R("map_focus_pos"), pos);
            Write(g_base + R("map_focus_pos") + 0x10, vel);
            const std::uint32_t on = 1;
            Write(g_base + R("map_focus_priority"), on);
        }
    }

    void SetPoses(std::vector<Pose> poses)
    {
        std::lock_guard<std::mutex> lock(g_poseLock);
        g_poses = std::move(poses);
    }

    void ClearPoses()
    {
        std::lock_guard<std::mutex> lock(g_poseLock);
        g_poses.clear();
    }

    void Unfreeze(std::uintptr_t entity, bool alive)
    {
        std::lock_guard<std::mutex> lock(g_poseLock);
        if (g_frozen.erase(entity) && alive)
            detail::CallFreeze("phys_unfreeze", entity);
    }

    void ForgetFrozen()
    {
        std::lock_guard<std::mutex> lock(g_poseLock);
        g_frozen.clear();
    }

    void SetFocus(bool on, const float* pos)
    {
        {
            std::lock_guard<std::mutex> lock(g_poseLock);
            if (pos)
                std::memcpy(g_focusPos, pos, sizeof(g_focusPos));
        }
        const bool was = g_focusOn.exchange(on);
        if (was && !on && g_base)
        {
            const std::uint32_t off = 0;
            Write(g_base + R("map_focus_priority"), off);
        }
    }

    bool Install()
    {
        LoadRvas();
        for (int i = 0; i < 3000 && !g_base; ++i)
        {
            g_base = Find();
            if (!g_base)
                Sleep(200);
        }
        if (!g_base)
        {
            log::Line("game: not found (not build 1.0.2.1?)");
            return false;
        }
        std::uintptr_t original = 0;
        if (!Detour(g_base + kCalleeRva, kCalleeEntry, sizeof(kCalleeEntry), 6, reinterpret_cast<std::uintptr_t>(&ViceCameraHook), original))
        {
            log::Line("game: found, but the camera hook could not be placed");
            return false;
        }
        g_viceCameraOriginal = original;
        std::uintptr_t frameOriginal = 0;
        if (Detour(g_base + kGetFrameRva, kGetFrameEntry, sizeof(kGetFrameEntry), 9, reinterpret_cast<std::uintptr_t>(&ViceGetFrame), frameOriginal))
        {
            g_getFrameOriginal = reinterpret_cast<GetFrameFn>(frameOriginal);
            g_frameDetoured = true;
            log::Line("game: camera frame hook placed (the drawn camera)");
        }
        else
            log::Line("game: the camera frame hook could not be placed; the drawn camera will not follow");
        std::uintptr_t copyOriginal = 0;
        if (Detour(g_base + kCopyFrameRva, kCopyFrameEntry, sizeof(kCopyFrameEntry), 0, reinterpret_cast<std::uintptr_t>(&ViceCopyFrame), copyOriginal))
        {
            g_copyFrameOriginal = reinterpret_cast<CopyFrameFn>(copyOriginal);
            log::Line("game: camera frame copy hook placed");
        }
        else
            log::Line("game: the camera frame copy hook could not be placed");
        char text[128];
        std::snprintf(text, sizeof(text), "game: found at 0x%llx; camera hook placed", static_cast<unsigned long long>(g_base));
        log::Line(text);
        return true;
    }

    std::uintptr_t Base() { return g_base; }
    std::uintptr_t Address(const char* name) { const auto r = R(name); return g_base && r ? g_base + r : 0; }
    const std::wstring& AddressSource() { return g_source; }

    void SetCameraCallback(CameraFn fn)
    {
        std::lock_guard<std::mutex> lock(g_cameraLock);
        g_camera = std::move(fn);
    }

    // The camera the game draws with (its frame getter's frame), else the cached block.
    bool ReadCamera(float (&rows)[4][4], float& fov)
    {
        {
            std::lock_guard<std::mutex> lock(g_drawnLock);
            const ULONGLONG now = GetTickCount64();
            for (const Drawn& d : g_drawn)
                if (d.at && now - d.at < 500 && d.fov > 1.0f && d.fov < 170.0f)
                {
                    std::memcpy(rows, d.rows, sizeof(rows));
                    fov = d.fov;
                    return true;
                }
        }
        return g_base && Read(g_base + R("cam_mat_base"), rows) && Read(g_base + R("cam_fov_deg"), fov);
    }

    std::string CameraSources()
    {
        char b[256];
        float cached[4][4] = {};
        Read(g_base + R("cam_mat_base"), cached);
        std::lock_guard<std::mutex> lock(g_drawnLock);
        std::snprintf(b, sizeof(b), "drawn A %.1f %.1f %.1f (fov %.0f)  B %.1f %.1f %.1f  cached %.1f %.1f %.1f",
            g_drawn[0].rows[3][0], g_drawn[0].rows[3][1], g_drawn[0].rows[3][2], g_drawn[0].fov, g_drawn[1].rows[3][0],
            g_drawn[1].rows[3][1], g_drawn[1].rows[3][2], cached[3][0], cached[3][1], cached[3][2]);
        return b;
    }

    void ForEachEntity(Kind kind, const std::function<void(std::uintptr_t)>& fn)
    {
        if (!g_base)
            return;
        const char* name = kind == Kind::Ped ? "ped_pool" : kind == Kind::Vehicle ? "vehicle_pool" : "object_pool";
        std::uintptr_t pool = 0;
        if (!Read(g_base + R(name), pool) || pool < 0x10000)
            return;
        std::uintptr_t storage = 0, flags = 0;
        std::uint32_t elem = 0, max = 0;
        if (!Read(pool + R("pool_storage"), storage) || !Read(pool + R("pool_elem_size"), elem) ||
            !Read(pool + R("pool_max_count"), max) || !Read(pool + R("pool_flags"), flags))
            return;
        if (storage < 0x10000 || flags < 0x10000 || elem < 0x40 || elem > 0x20000 || max == 0 || max > 20000)
            return;
        static thread_local std::uint8_t bytes[20000];
        if (!ReadBytes(flags, bytes, max))
            return;
        for (std::uint32_t i = 0; i < max; ++i)
            if ((bytes[i] & 0x80) == 0)
                fn(storage + static_cast<std::uintptr_t>(i) * elem);
    }

    bool ReadMatrix(std::uintptr_t entity, Matrix& out)
    {
        float raw[16];
        if (!Read(entity + R("ped_right_vec"), raw))
            return false;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                (&out.right)[r][c] = raw[r * 4 + c];
        // A live entity's position is finite and inside the map.
        for (float v : out.pos)
            if (!(v > -100000.0f && v < 100000.0f))
                return false;
        return true;
    }

    // Physical entities (vehicles above all) are drawn where their physics
    // instance (entity+0x38) says: its matrix is found once, by matching the
    // entity's own, and written too.
    std::atomic<int> g_physOffset{-1};

    int FindPhysicsOffset(std::uintptr_t inst, const float (&raw)[16])
    {
        float block[0x200 / 4];
        if (!ReadBytes(inst, block, sizeof(block)))
            return -2;
        for (int o = 0; o + 16 <= 0x200 / 4; o += 4)
        {
            bool same = true;
            for (int i = 0; i < 16 && same; ++i)
                if ((i % 4) != 3 && std::fabs(block[o + i] - raw[i]) > 0.01f)
                    same = false;
            if (same)
                return o * 4;
        }
        return -2;
    }

    bool WriteMatrix(std::uintptr_t entity, const Matrix& in, bool drawn)
    {
        float raw[16];
        if (!Read(entity + R("ped_right_vec"), raw))
            return false;
        std::uintptr_t inst = 0;
        Read(entity + 0x38, inst);
        if (inst > 0x10000 && g_physOffset.load() == -1)
        {
            const int found = FindPhysicsOffset(inst, raw);
            if (found >= 0)
            {
                g_physOffset = found;
                log::Line("game: the physics instance keeps its matrix at +0x" + std::to_string(found));
            }
        }
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                raw[r * 4 + c] = (&in.right)[r][c];
        const int phys = g_physOffset.load();
        if (inst > 0x10000 && phys >= 0)
        {
            float theirs[16];
            if (Read(inst + phys, theirs))
            {
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 3; ++c)
                        theirs[r * 4 + c] = (&in.right)[r][c];
                Write(inst + phys, theirs);
            }
        }
        // The draw handler keeps the matrices the entity is drawn with (+0x40,
        // and +0x80, the frame before): while the world is held nothing copies
        // ours there, so they are written too, if they are where the entity was.
        std::uintptr_t draw = 0;
        float was[16];
        if (drawn && Read(entity + 0x28, draw) && draw > 0x10000 && Read(entity + R("ped_right_vec"), was))
            for (std::uintptr_t at : {draw + 0x40, draw + 0x80})
            {
                float theirs[16];
                if (!Read(at, theirs))
                    continue;
                const float dx = theirs[12] - was[12], dy = theirs[13] - was[13], dz = theirs[14] - was[14];
                if (dx * dx + dy * dy + dz * dz > 4.0f)
                    continue;
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 3; ++c)
                        theirs[r * 4 + c] = (&in.right)[r][c];
                Write(at, theirs);
            }
        return Write(entity + R("ped_right_vec"), raw);
    }

    std::vector<std::uint32_t> WeatherTypes()
    {
        std::vector<std::uint32_t> out;
        const std::uintptr_t w = g_base + R("weather_struct");
        std::uint32_t count = 0;
        std::uintptr_t types = 0;
        if (!g_base || !Read(w, count) || !Read(w + 0x38, types) || count == 0 || count > 1024 || types < 0x10000)
            return out;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            std::uint32_t h = 0;
            if (!Read(types + i * 0x38ull, h))
                break;
            out.push_back(h);
        }
        return out;
    }

    std::uint64_t FrameCalls() { return g_frameCalls.load(); }
    std::uint64_t CameraCalls() { return g_cameraCalls.load(); }
    int PhysicsMatrixOffset() { return g_physOffset.load(); }

    std::uint64_t ModelHash(std::uintptr_t entity)
    {
        std::uintptr_t info = 0;
        std::uint64_t hash = 0;
        if (!Read(entity + R("entity_model_info_off"), info) || info < 0x10000)
            return 0;
        return Read(info + R("model_info_hash64_off"), hash) ? hash : 0;
    }

    std::uintptr_t PlayerPed()
    {
        std::uintptr_t ped = 0;
        return g_base && Read(g_base + R("local_player_ped"), ped) ? ped : 0;
    }

    bool ReadClock(Clock& out)
    {
        const std::uintptr_t c = g_base + R("clock_datetime");
        return g_base && Read(c + R("clock_hour"), out.hour) && Read(c + R("clock_minute"), out.minute) &&
            Read(c + R("clock_second"), out.second);
    }

    bool WriteClock(const Clock& in)
    {
        const std::uintptr_t c = g_base + R("clock_datetime");
        return g_base && Write(c + R("clock_hour"), in.hour) && Write(c + R("clock_minute"), in.minute) &&
            Write(c + R("clock_second"), in.second);
    }

    bool ReadWeather(Weather& out)
    {
        const std::uintptr_t w = g_base + R("weather_struct");
        return g_base && Read(w + R("weather_prev_type"), out.prev) && Read(w + R("weather_next_type"), out.next) &&
            Read(w + R("weather_interp"), out.interp);
    }

    bool WriteWeather(const Weather& in)
    {
        const std::uintptr_t w = g_base + R("weather_struct");
        return g_base && Write(w + R("weather_prev_type"), in.prev) && Write(w + R("weather_next_type"), in.next) &&
            Write(w + R("weather_interp"), in.interp);
    }

    static bool g_holding = false;
    bool Holding() { return g_holding; }

    void SetHoldBit(unsigned char bit) { g_holdBit = bit; }
    unsigned char HoldBit() { return g_holdBit.load(); }

    void Hold(bool on)
    {
        bool& holding = g_holding;
        if (!g_base || holding == on)
            return;
        holding = on;
        auto* byte = reinterpret_cast<volatile char*>(g_base + R("g_is_game_paused"));
        if (on)
        {
            g_heldWith = g_holdBit.load();
            _InterlockedOr8(byte, static_cast<char>(g_heldWith));
        }
        else
            _InterlockedAnd8(byte, static_cast<char>(~g_heldWith));
        log::Line(on ? "game: world held" : "game: world let go");
    }
}

extern "C" void ViceCameraAfter()
{
    vice::game::CameraAfter();
}
