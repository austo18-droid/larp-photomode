// Vice Recorder: what the panel (reshade_ui.cpp) asks of the recorder.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace vice
{
    enum class Bokeh : int { Circle = 0, Hexagon = 1, Octagon = 2, Anamorphic = 3 };

    struct ExportSettings
    {
        int aspect = 0;            // 0 9:16, 1 16:9, 2 4:5, 3 1:1, 4 2.39:1, 5 full (as shown)
        std::uint32_t fps = 30;
        std::uint32_t samples = 16; // per output frame (motion blur and depth of field share them)
        float shutterDegrees = 180.0f;
        bool depthOfField = true;
        bool focusOnCar = true;     // focus distance = the car the camera looks at
        float focusMeters = 10.0f;
        float fStop = 2.0f;
        float blurScale = 1.0f;     // on top of the f-stop
        Bokeh bokeh = Bokeh::Circle;
        std::uint32_t settlePresents = 4; // presents between a change and its capture
        std::uint32_t bitrateMbps = 80;
        bool inOut = false;         // only between the in and out points
    };

    struct ExportStatus
    {
        bool running = false;
        std::uint32_t frame = 0, frames = 0;
        std::uint32_t sample = 0, samples = 0;
        std::uint32_t width = 0, height = 0;
        std::string message;
    };

    struct Environment
    {
        bool overrideClock = false;
        float hours = 12.0f;        // 0..24
        bool overrideWeather = false;
        std::uint32_t weather = 0;  // the game's weather type index
        std::uint32_t weatherNow = 0, weatherNext = 0;
        float clockNow = 12.0f;
    };

    struct PanelState
    {
        bool clipOpen = false;
        std::string clipName;
        std::uint64_t playheadMs = 0, durationMs = 0, inMs = 0, outMs = 0;
        bool paused = true;
        bool recording = false;
        std::uint32_t recordingMs = 0; // how long the F4 recording runs
        std::uint32_t bufferMs = 0;
        bool bufferOn = false;
        std::string toast;             // the last save (or failure), for the on-screen indicator
        bool toastGood = true;
        std::uint32_t toastAgeMs = ~0u;
        float focusMetersNow = 0.0f; // what autofocus finds at the playhead (0: no car)
        std::vector<std::string> clips;
        // Diagnostics
        std::uint64_t cameraCalls = 0;
        bool holding = false;
        bool holdWorld = true;
        int physicsOffset = -1;
        std::uint32_t posed = 0;  // entities alive to put back
    };

    void SetHoldWorld(bool hold);
    // A key's state as ReShade reads it (once ReShade is in, the recorder's keys come from here).
    void SetKeyDown(int vk, bool down);
    // Presses of a key since the last call (from the keyboard hook), -1 if that hook is not in.
    int TakePresses(int vk);

    // All of these take the recorder's lock themselves.
    PanelState GetPanelState();
    void OpenClip(const std::string& name);
    void SaveBufferNow();
    void ToggleRecording();
    void PlayPause();
    void Seek(std::uint64_t ms);
    void SetInOut(bool in);

    Environment GetEnvironment();
    void SetEnvironment(const Environment& env);

    ExportSettings& Settings();
    // Redemption's export clock: one tick per presented frame (reshade_ui.cpp).
    void ExportTick();
    void StartExport();
    void CancelExport();
    ExportStatus GetExportStatus();

    // At each present, from the ReShade add-on: `grab` fills BGRA8 pixels of
    // the picture as it is now (before any overlay), top row first.
    void OnPresent(const std::function<bool(std::vector<std::uint8_t>& bgra, std::uint32_t& width, std::uint32_t& height)>& grab);
    bool ExportRunning();
}
