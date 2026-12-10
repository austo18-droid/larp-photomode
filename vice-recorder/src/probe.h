// Vice Recorder: a probe that finds, with the CPU's debug registers, which
// game code writes and reads the camera and a car's position, and where else
// in memory those positions are kept. Results go to ViceRecorder.log.
#pragma once
#include <cstdint>

namespace vice::probe
{
    // Watches for `ms` milliseconds on a thread of its own. The car is the one
    // nearest the camera (0 if none).
    void Start(int ms = 3000);
    bool Running();
}
