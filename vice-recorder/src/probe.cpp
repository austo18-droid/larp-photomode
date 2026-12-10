#include "probe.h"
#include "game.h"
#include "log.h"

#include <Windows.h>
#include <TlHelp32.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace vice::probe
{
    namespace
    {
        struct Hit
        {
            std::uint64_t rip;
            std::uint32_t dr;
            std::uint64_t regs[16]; // rax rcx rdx rbx rsp rbp rsi rdi r8..r15
            std::uint64_t rets[8];
        };

        constexpr int kMax = 8192;
        Hit* g_hits = nullptr;
        std::atomic<int> g_count{0};
        std::atomic<bool> g_running{false};
        std::uintptr_t g_base = 0, g_textEnd = 0, g_ourLo = 0, g_ourHi = 0;
        PVOID g_veh = nullptr;

        bool Readable(std::uintptr_t p, std::size_t n)
        {
            if (p < 0x10000 || p > 0x7FFFFFFFFFFF)
                return false;
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
                return false;
            if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
                return false;
            return p + n <= reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        }

        bool InText(std::uint64_t a) { return a >= g_base + 0x1000 && a < g_textEnd; }

        // A return address: in the game's code and right after a call.
        bool LooksLikeReturn(std::uint64_t a)
        {
            if (!InText(a))
                return false;
            const auto* p = reinterpret_cast<const unsigned char*>(a);
            return p[-5] == 0xE8 || (p[-6] == 0xFF && p[-5] == 0x15) || (p[-2] == 0xFF && (p[-1] & 0xF8) == 0xD0) ||
                   (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) || (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10);
        }

        LONG CALLBACK Handler(EXCEPTION_POINTERS* e)
        {
            if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
                return EXCEPTION_CONTINUE_SEARCH;
            CONTEXT* c = e->ContextRecord;
            const std::uint64_t which = c->Dr6 & 0xF;
            if (!which)
                return EXCEPTION_CONTINUE_SEARCH;
            c->Dr6 = 0;
            const std::uint64_t rip = c->Rip;
            if (rip >= g_ourLo && rip < g_ourHi)
                return EXCEPTION_CONTINUE_EXECUTION;
            const int i = g_count.fetch_add(1);
            if (i < kMax)
            {
                Hit& h = g_hits[i];
                h.rip = rip;
                h.dr = static_cast<std::uint32_t>(which);
                const std::uint64_t r[16] = {c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsp, c->Rbp, c->Rsi, c->Rdi,
                                             c->R8,  c->R9,  c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
                std::memcpy(h.regs, r, sizeof(r));
                int n = 0;
                const auto* sp = reinterpret_cast<const std::uint64_t*>(c->Rsp);
                for (int k = 0; k < 160 && n < 8; ++k)
                    if (LooksLikeReturn(sp[k]))
                        h.rets[n++] = sp[k];
                for (; n < 8; ++n)
                    h.rets[n] = 0;
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        // DR7: enable bit (local) per slot, R/W bits (01 write, 11 read/write), length bits (11 = 4 bytes).
        void SetAll(const std::uintptr_t (&addr)[4], const int (&rw)[4])
        {
            std::uint64_t dr7 = 0;
            for (int i = 0; i < 4; ++i)
                if (addr[i])
                {
                    dr7 |= 1ull << (i * 2);
                    dr7 |= static_cast<std::uint64_t>(rw[i]) << (16 + i * 4);
                    dr7 |= 3ull << (18 + i * 4);
                }
            const DWORD self = GetCurrentThreadId();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE)
                return;
            THREADENTRY32 te{sizeof(te)};
            int done = 0;
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
            {
                if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self)
                    continue;
                HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
                if (!t)
                    continue;
                if (SuspendThread(t) != static_cast<DWORD>(-1))
                {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                    if (GetThreadContext(t, &c))
                    {
                        c.Dr0 = addr[0];
                        c.Dr1 = addr[1];
                        c.Dr2 = addr[2];
                        c.Dr3 = addr[3];
                        c.Dr6 = 0;
                        c.Dr7 = dr7;
                        if (SetThreadContext(t, &c))
                            ++done;
                    }
                    ResumeThread(t);
                }
                CloseHandle(t);
            }
            CloseHandle(snap);
            char text[96];
            std::snprintf(text, sizeof(text), "probe: debug registers %s on %d threads", dr7 ? "set" : "cleared", done);
            log::Line(text);
        }

        std::string Where(std::uint64_t a)
        {
            char b[64];
            if (a >= g_base && a < g_base + 0x10000000)
                std::snprintf(b, sizeof(b), "game+%llx", static_cast<unsigned long long>(a - g_base));
            else
                std::snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(a));
            return b;
        }

        bool Near3(const float* p, const float* q, float tol)
        {
            return std::fabs(p[0] - q[0]) < tol && std::fabs(p[1] - q[1]) < tol && std::fabs(p[2] - q[2]) < tol;
        }

        // Every copy of pos in [from, from+size) (4-byte steps), reported as label+offset.
        void ScanFor(const char* label, std::uintptr_t from, std::size_t size, const float (&pos)[3], int& budget)
        {
            for (std::size_t off = 0; off + 12 <= size && budget > 0; off += 4)
            {
                const auto* f = reinterpret_cast<const float*>(from + off);
                if (Near3(f, pos, 0.02f))
                {
                    char b[160];
                    std::snprintf(b, sizeof(b), "  copy: %s+%llx", label, static_cast<unsigned long long>(off));
                    log::Line(b);
                    --budget;
                }
            }
        }

        // The game's .data/.bss: every copy of pos.
        void ScanData(const char* what, const float (&pos)[3])
        {
            log::Line(std::string("probe: copies of the ") + what + " position in the game's data");
            const std::uintptr_t lo = g_base + 0x67E2000, hi = g_base + 0x67E2000 + 0x43EC398;
            int budget = 64;
            for (std::uintptr_t p = lo; p < hi && budget > 0; p += 0x1000)
            {
                if (!Readable(p, 0x1000))
                    continue;
                for (std::uintptr_t q = p; q + 12 <= p + 0x1000 && budget > 0; q += 4)
                    if (Near3(reinterpret_cast<const float*>(q), pos, 0.02f))
                    {
                        log::Line("  copy: " + Where(q));
                        --budget;
                    }
            }
        }

        // An object, and each object it points to (one level), for copies of pos.
        void ScanObject(const char* what, std::uintptr_t obj, std::size_t size, const float (&pos)[3])
        {
            log::Line(std::string("probe: copies of the ") + what + " position in it and what it points to");
            int budget = 96;
            if (!Readable(obj, size))
                return;
            ScanFor("obj", obj, size, pos, budget);
            for (std::size_t off = 0; off + 8 <= size && budget > 0; off += 8)
            {
                const std::uintptr_t p = *reinterpret_cast<const std::uintptr_t*>(obj + off);
                if (p == obj || !Readable(p, 0x800) || InText(p))
                    continue;
                char label[64];
                std::snprintf(label, sizeof(label), "*(obj+%llx)", static_cast<unsigned long long>(off));
                ScanFor(label, p, 0x800, pos, budget);
            }
        }

        void Dump(const char* label, std::uintptr_t at, std::size_t n)
        {
            log::Line(std::string("dump ") + label + " @ " + Where(at));
            if (!Readable(at, n))
                return;
            for (std::size_t off = 0; off < n; off += 32)
            {
                char line[160];
                int k = std::snprintf(line, sizeof(line), "  +%03llx:", static_cast<unsigned long long>(off));
                for (std::size_t i = 0; i < 32 && off + i < n; i += 4)
                    k += std::snprintf(line + k, sizeof(line) - k, " %08x", *reinterpret_cast<const std::uint32_t*>(at + off + i));
                log::Line(line);
            }
        }

        // The weather's type table, to name the types.
        void DumpWeather()
        {
            const std::uintptr_t w = game::Address("weather_struct");
            if (!w)
                return;
            Dump("weather", w, 0x80);
            Dump("weather+0x300", w + 0x300, 0x80);
            std::uintptr_t t = 0;
            if (Readable(w + 0x38, 8))
                t = *reinterpret_cast<std::uintptr_t*>(w + 0x38);
            Dump("*(weather+0x38)", t, 0x200);
            for (int i = 0; i < 3; ++i)
            {
                std::uintptr_t e = 0;
                if (Readable(t + i * 8, 8))
                    e = *reinterpret_cast<std::uintptr_t*>(t + i * 8);
                if (Readable(e, 0x80))
                    Dump("**(weather+0x38)[i]", e, 0x80);
            }
        }

        void Report(int n)
        {
            struct Agg
            {
                int count = 0;
                Hit first{};
            };
            std::map<std::pair<std::uint32_t, std::uint64_t>, Agg> by;
            for (int i = 0; i < n; ++i)
            {
                Agg& a = by[{g_hits[i].dr, g_hits[i].rip}];
                if (!a.count)
                    a.first = g_hits[i];
                ++a.count;
            }
            static const char* names[4] = {"camera pos W", "camera pos RW", "car pos W", "car pos RW"};
            static const char* regn[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                           "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
            char text[512];
            std::snprintf(text, sizeof(text), "probe: %d hits, %zu places", n, by.size());
            log::Line(text);
            for (const auto& [key, a] : by)
            {
                std::string slots;
                for (int i = 0; i < 4; ++i)
                    if (key.first & (1u << i))
                        slots += std::string(slots.empty() ? "" : "+") + names[i];
                std::string line = "hit " + slots + " x" + std::to_string(a.count) + " at " + Where(key.second) + " via";
                for (std::uint64_t r : a.first.rets)
                    if (r)
                        line += " " + Where(r);
                log::Line(line);
                std::string regs = "   ";
                for (int i = 0; i < 16; ++i)
                    if (i != 4)
                        regs += std::string(" ") + regn[i] + "=" + Where(a.first.regs[i]);
                log::Line(regs);
            }
        }

        void Run(int ms)
        {
            g_base = game::Base();
            g_textEnd = g_base + 0x5F41000;
            g_ourLo = reinterpret_cast<std::uintptr_t>(&__ImageBase);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_ourLo + __ImageBase.e_lfanew);
            g_ourHi = g_ourLo + nt->OptionalHeader.SizeOfImage;
            if (!g_hits)
                g_hits = static_cast<Hit*>(VirtualAlloc(nullptr, sizeof(Hit) * kMax, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

            const std::uintptr_t cam = game::Address("cam_mat_base");
            float rows[4][4]{};
            float fov = 0;
            game::ReadCamera(rows, fov);
            const float camPos[3] = {rows[3][0], rows[3][1], rows[3][2]};
            char text[256];
            std::snprintf(text, sizeof(text), "probe: start; camera at %.2f %.2f %.2f fov %.1f (game base %llx)", camPos[0], camPos[1],
                camPos[2], fov, static_cast<unsigned long long>(g_base));
            log::Line(text);

            // The car nearest the camera.
            std::uintptr_t car = 0;
            float best = 1e30f, carPos[3]{};
            game::ForEachEntity(game::Kind::Vehicle, [&](std::uintptr_t e) {
                game::Matrix m;
                if (!game::ReadMatrix(e, m))
                    return;
                const float dx = m.pos[0] - camPos[0], dy = m.pos[1] - camPos[1], dz = m.pos[2] - camPos[2];
                const float d = dx * dx + dy * dy + dz * dz;
                if (d < best)
                {
                    best = d;
                    car = e;
                    carPos[0] = m.pos[0];
                    carPos[1] = m.pos[1];
                    carPos[2] = m.pos[2];
                }
            });
            std::snprintf(text, sizeof(text), "probe: car %s at %.2f %.2f %.2f (%.1f m), model %llx, vtable %s", Where(car).c_str(), carPos[0],
                carPos[1], carPos[2], std::sqrt(best), static_cast<unsigned long long>(car ? game::ModelHash(car) : 0),
                car && Readable(car, 8) ? Where(*reinterpret_cast<std::uintptr_t*>(car)).c_str() : "-");
            log::Line(text);

            ScanData("camera", camPos);
            if (car)
            {
                ScanData("car", carPos);
                ScanObject("car", car, 0x1000, carPos);
            }
            for (const char* name : {"cam_director_ptr", "cam_manager_ptr"})
            {
                std::uintptr_t p = 0;
                const std::uintptr_t at = game::Address(name);
                if (at && Readable(at, 8))
                    p = *reinterpret_cast<std::uintptr_t*>(at);
                log::Line(std::string("probe: ") + name + " -> " + Where(p));
                if (Readable(p, 0x2000))
                    ScanObject("camera", p, 0x2000, camPos);
            }

            DumpWeather();
            // The debug-register watch closes the game (seen 2026-12-10): off.
            if (true)
            {
                log::Line("probe: done (memory scans only)");
                return;
            }
            g_count = 0;
            g_veh = AddVectoredExceptionHandler(1, Handler);
            const std::uintptr_t addr[4] = {cam + 0x30, cam + 0x34, car ? car + 0x70 : 0, car ? car + 0x74 : 0};
            const int rw[4] = {1, 3, 1, 3};
            SetAll(addr, rw);
            Sleep(ms);
            const std::uintptr_t none[4] = {};
            SetAll(none, rw);
            Sleep(100);
            RemoveVectoredExceptionHandler(g_veh);
            Report(std::min(g_count.load(), kMax));
            log::Line("probe: done");
        }
    }

    void Start(int ms)
    {
        bool expected = false;
        if (!game::Base() || !g_running.compare_exchange_strong(expected, true))
            return;
        std::thread([ms] {
            Run(ms);
            g_running = false;
        }).detach();
    }

    bool Running() { return g_running; }
}
