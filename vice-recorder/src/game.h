// Vice Recorder: the game (GTA VI 1.0.2.1 as Larp maps it).
//
// The game build's addresses are built in (independent of Menyoo and of
// Larp's own code: a Larp update changes neither). Every read of
// game memory is guarded (SEH); writes touch only entity matrices, the
// camera block, the clock, the weather and the pause byte.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>
#include <string>

namespace vice::game
{
    // An entity's matrix as the game keeps it at +0x40: right, forward, up,
    // position (three floats each; the fourth of each row is left alone).
    struct Matrix
    {
        float right[3];
        float forward[3];
        float up[3];
        float pos[3];
    };

    enum class Kind : std::uint8_t { Ped = 0, Vehicle = 1, Object = 2 };

    struct Clock
    {
        std::int32_t hour = 0, minute = 0, second = 0;
    };

    struct Weather
    {
        std::uint32_t prev = 0, next = 0;
        float interp = 0.0f;
    };

    struct Pose
    {
        std::uintptr_t entity = 0;
        Matrix matrix{};
        bool drawn = false;  // the draw handler's matrices too
        bool freeze = true;  // physics frozen while posed
    };
    // The entities to pose, applied on the game's thread once a frame (frozen
    // the first time); ClearPoses stops it. Unfreeze gives one back (alive: it
    // still exists, so the game's unfreeze is called).
    void SetPoses(std::vector<Pose> poses);
    void ClearPoses();
    void Unfreeze(std::uintptr_t entity, bool alive);
    void ForgetFrozen();
    // Detail streams in around pos (the shown camera) while on.
    void SetFocus(bool on, const float* pos);

    bool Install();             // finds the game (waits for Larp to map it) and places the camera hook
    std::uintptr_t Base();
    std::uintptr_t Address(const char* name); // base + the named RVA (0 if unknown)
    const std::wstring& AddressSource();

    // Called on the game's thread once a frame, after the game computed its
    // camera and before it is copied out. The callback may change the rows.
    using CameraFn = std::function<void(float (&rows)[4][4], float& fovDegrees)>;
    void SetCameraCallback(CameraFn fn);

    bool ReadCamera(float (&rows)[4][4], float& fov);
    std::string CameraSources(); // diagnostics: the drawn frames' and the cached block's positions

    // Every live entity of a pool.
    void ForEachEntity(Kind kind, const std::function<void(std::uintptr_t entity)>& fn);
    bool ReadMatrix(std::uintptr_t entity, Matrix& out);
    // drawn: also the draw handler's matrices (vehicles; the world may be held).
    bool WriteMatrix(std::uintptr_t entity, const Matrix& in, bool drawn = false);
    std::uint64_t ModelHash(std::uintptr_t entity);
    std::uintptr_t PlayerPed();

    bool ReadClock(Clock& out);
    bool WriteClock(const Clock& in);
    bool ReadWeather(Weather& out);
    bool WriteWeather(const Weather& in);
    // Each weather type's name hash (joaat of its name), by index.
    std::vector<std::uint32_t> WeatherTypes();

    // The world held still with a pause bit of our own (0x40; photo mode uses 0x80).
    void Hold(bool on);
    void SetHoldBit(unsigned char bit); // 0x80 (photo mode's, default) or 0x40
    unsigned char HoldBit();
    bool Holding();

    // Diagnostics: camera hook calls so far; where (if anywhere) the physics
    // instance keeps its own matrix (-1 not looked yet, -2 not found).
    std::uint64_t CameraCalls();
    std::uint64_t FrameCalls();
    std::uint64_t CopiesPatched();
    int NextTestMode();           // F9: the camera test's next mode (logged)
    std::string RenderFramesText(); // the render frames' positions (log) // copies of the live camera frame given our camera // the drawn camera's frame asked for (0: that hook is not in)
    int PhysicsMatrixOffset();
}
