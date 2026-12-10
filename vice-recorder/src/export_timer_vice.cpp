// Vice Editor: the export timer for GTA VI. Redemption's export clock
// (export_probe.cpp) locks the game's timer so the world steps one export
// sample per frame. Vice's playback does not run the world: it poses the
// recorded one at the playhead, whatever time it is, so there is no timer to
// lock: the lock always holds and the step is only remembered (the frame time
// check reads it back).
#include "export_timer.h"

#include <atomic>

namespace replay::exporttimer
{
    namespace
    {
        std::atomic<bool> g_locked{false};
        std::atomic<std::int64_t> g_stepNs{0};
        std::atomic<std::uint64_t> g_updates{0};
    }

    bool Install(std::string&) { return true; }
    bool Installed() { return true; }

    bool Lock(std::string&)
    {
        g_locked = true;
        return true;
    }

    void SetStepNs(std::int64_t stepNs)
    {
        g_stepNs = stepNs;
        g_updates.fetch_add(1);
    }

    void Release() { g_locked = false; }
    bool Locked() { return g_locked.load(); }

    Stats Snapshot()
    {
        Stats s;
        s.installed = true;
        s.locked = g_locked.load();
        s.updates = g_updates.load();
        s.lockedUpdates = s.locked ? s.updates : 0;
        s.lastStepNs = g_stepNs.load();
        s.lastSystemStep = static_cast<float>(static_cast<double>(s.lastStepNs) * 1e-9);
        s.lastGameStep = s.lastSystemStep;
        s.period = 1e-9f;
        return s;
    }

    void Shutdown() { g_locked = false; }
}
