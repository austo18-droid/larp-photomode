// Vice Recorder's own panel and its picture capture, as a ReShade add-on:
// ViceRecorder.dll registers itself once ReShade is in the process (Larp
// loads the DLL first, ReShade comes with the game's Direct3D 12).
//
// F6 shows or hides the panel. Its sections: Clips (record, save, open),
// World (time of day, weather), Lens (depth of field, focus on the car),
// Export (format, motion blur, video). Redemption Editor's editor (F1) keeps
// the timeline, the camera markers, their blends and shakes.

#define IMGUI_DISABLE_INCLUDE_IMCONFIG_H
#include <imgui.h>
#include <reshade.hpp>

#include "log.h"
#include "vice_api.h"
#include "probe.h"
#include <string>
#include "game.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace
{
    using namespace reshade::api;

    std::atomic<bool> g_shown{false}; // F6: the panel, which then has the mouse

    // The weathers by name: the game keys its types by the joaat hash of the
    // name, so each button looks its type up (spellings tried in turn).
    struct NamedWeather
    {
        const char* label;
        const char* names[4];
    };
    const NamedWeather kWeather[] = {
        {"High pressure", {"highpressure"}}, {"Sunny", {"sunny", "extrasunny", "clear"}}, {"Misty", {"misty"}},
        {"Fog", {"fog", "foggy"}}, {"Clouds", {"clouds", "cloudy"}}, {"Overcast", {"overcast"}},
        {"Dark overcast", {"overcastdark", "dark_overcast", "darkovercast", "overcast_dark"}}, {"Drizzle", {"drizzle"}},
        {"Rain", {"rain"}}, {"Thunder", {"thunder"}}, {"Thunderstorm", {"thunderstorm", "thunder_storm", "storm"}},
        {"Hurricane", {"hurricane"}}, {"Shower", {"shower", "showers"}}, {"Sandstorm", {"sandstorm", "sand_storm"}},
        {"Smog", {"smog"}}, {"Clearing", {"clearing"}}, {"Haze", {"haze"}}};

    std::uint32_t Joaat(const char* s)
    {
        std::uint32_t h = 0;
        for (; *s; ++s)
        {
            const char c = (*s >= 'A' && *s <= 'Z') ? static_cast<char>(*s - 'A' + 'a') : *s;
            h += static_cast<unsigned char>(c);
            h += h << 10;
            h ^= h >> 6;
        }
        h += h << 3;
        h ^= h >> 11;
        h += h << 15;
        return h;
    }

    // A type's name, if it is one of ours.
    std::string WeatherName(std::uint32_t hash)
    {
        for (const NamedWeather& w : kWeather)
            for (const char* n : w.names)
                if (n && Joaat(n) == hash)
                    return w.label;
        char b[16];
        std::snprintf(b, sizeof(b), "%08x", hash);
        return b;
    }

    const char* const kAspects[] = {"9:16 (vertical)", "16:9", "4:5", "1:1", "2.39:1 (scope)", "Full (as shown)"};
    const char* const kBokeh[] = {"Circle", "Hexagon", "Octagon", "Anamorphic oval"};

    void Section(const char* title)
    {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.36f, 0.62f, 1.0f));
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::Separator();
    }

    std::string Clock(std::uint64_t ms)
    {
        char t[32];
        std::snprintf(t, sizeof(t), "%llu:%02llu.%01llu", static_cast<unsigned long long>(ms / 60000),
            static_cast<unsigned long long>(ms / 1000 % 60), static_cast<unsigned long long>(ms / 100 % 10));
        return t;
    }

    // Keys through ReShade: with its overlay open ReShade hides them from
    // GetAsyncKeyState, so the recorder's keys are read here, once a frame.
    void ReadKeys(effect_runtime* runtime)
    {
        // The keyboard hook's presses when it is in (it sees every press, with
        // the menu open or not); ReShade's own state otherwise.
        const int f6Hook = vice::TakePresses(VK_F6), f4Hook = vice::TakePresses(VK_F4);
        const bool f6 = f6Hook >= 0 ? f6Hook > 0 : runtime->is_key_pressed(VK_F6);
        const bool f4 = f4Hook >= 0 ? f4Hook > 0 : runtime->is_key_pressed(VK_F4);
        static ULONGLONG f6At = 0, f4At = 0;
        const ULONGLONG nowMs = GetTickCount64();
        (void)f6;
        (void)f6At;
        if (f4 && nowMs - f4At > 200 && (f4At = nowMs, true))
        {
            if (runtime->is_key_down(VK_SHIFT))
                vice::SaveBufferNow();
            else
                vice::ToggleRecording();
        }
        const int keys[] = {'W', 'A', 'S', 'D', 'Q', 'E', 'R', 'F', 'K', VK_SHIFT, VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN,
            VK_OEM_COMMA, VK_OEM_PERIOD, VK_OEM_4, VK_OEM_6, VK_F11, VK_F7};
        for (int k : keys)
            vice::SetKeyDown(k, runtime->is_key_down(k));
    }

    void DrawPanel(effect_runtime*)
    {
        if (!g_shown || vice::ExportRunning() && !ImGui::GetIO().WantCaptureMouse)
        {
            // While exporting the panel stays out of the way, except its progress.
            if (vice::ExportRunning())
            {
                const vice::ExportStatus s = vice::GetExportStatus();
                ImGui::SetNextWindowPos(ImVec2(20, 20), ImGuiCond_Always);
                ImGui::SetNextWindowBgAlpha(0.6f);
                ImGui::Begin("Vice export", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
                ImGui::Text("Exporting frame %u / %u  (sample %u / %u)  %ux%u", s.frame + 1, s.frames, s.sample + 1, s.samples, s.width, s.height);
                ImGui::ProgressBar(s.frames ? static_cast<float>(s.frame) / s.frames : 0.0f, ImVec2(360, 0));
                if (ImGui::Button("Cancel export"))
                    vice::CancelExport();
                ImGui::End();
            }
            return;
        }

        ImGui::SetNextWindowPos(ImVec2(20, 60), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(380, 720), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("Vice Editor  (F6)", nullptr))
        {
            ImGui::End();
            return;
        }
        const vice::PanelState p = vice::GetPanelState();

        if (ImGui::CollapsingHeader("Clips", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (ImGui::Button(p.recording ? "Stop recording (F4)" : "Record (F4)"))
                vice::ToggleRecording();
            ImGui::SameLine();
            if (ImGui::Button("Save last minute (Shift+F4)"))
                vice::SaveBufferNow();
            ImGui::TextDisabled("Replay buffer: %s held", Clock(p.bufferMs).c_str());
            ImGui::BeginChild("clips", ImVec2(0, 120), true);
            for (const std::string& name : p.clips)
                if (ImGui::Selectable(name.c_str(), name == p.clipName))
                    vice::OpenClip(name);
            ImGui::EndChild();
            if (p.clipOpen)
            {
                ImGui::Text("%s  %s / %s", p.clipName.c_str(), Clock(p.playheadMs).c_str(), Clock(p.durationMs).c_str());
                if (ImGui::Button(p.paused ? "Play" : "Pause"))
                    vice::PlayPause();
                ImGui::SameLine();
                if (ImGui::Button("From start"))
                    vice::Seek(0);
                ImGui::SameLine();
                if (ImGui::Button("[ In"))
                    vice::SetInOut(true);
                ImGui::SameLine();
                if (ImGui::Button("Out ]"))
                    vice::SetInOut(false);
                if (p.outMs > p.inMs)
                    ImGui::TextDisabled("In %s, out %s", Clock(p.inMs).c_str(), Clock(p.outMs).c_str());
                int at = static_cast<int>(p.playheadMs);
                if (ImGui::SliderInt("##playhead", &at, 0, static_cast<int>(p.durationMs), ""))
                    vice::Seek(static_cast<std::uint64_t>(at));
                ImGui::TextDisabled("F2: the editor (timeline, camera markers, blends, shakes)");
            }
        }

        if (ImGui::CollapsingHeader("World", ImGuiTreeNodeFlags_DefaultOpen))
        {
            vice::Environment env = vice::GetEnvironment();
            bool changed = ImGui::Checkbox("Time of day", &env.overrideClock);
            ImGui::SameLine();
            changed |= ImGui::SliderFloat("##hours", &env.hours, 0.0f, 23.99f, "%.2f h");
            if (!env.overrideClock)
                ImGui::TextDisabled("Recorded: %.2f h", env.clockNow);
            changed |= ImGui::Checkbox("Weather", &env.overrideWeather);
            static std::vector<std::uint32_t> types;
            static ULONGLONG typesAt = 0;
            if (types.empty() && GetTickCount64() - typesAt > 2000)
            {
                typesAt = GetTickCount64();
                types = vice::game::WeatherTypes();
                if (!types.empty())
                {
                    std::string line = "weather types (" + std::to_string(types.size()) + "):";
                    for (std::size_t i = 0; i < types.size(); ++i)
                        line += " " + std::to_string(i) + "=" + WeatherName(types[i]);
                    vice::log::Line(line);
                }
            }
            auto nameOf = [&](std::uint32_t index) {
                return index < types.size() ? WeatherName(types[index]) : std::string("#") + std::to_string(index);
            };
            ImGui::TextDisabled("Now: %s -> %s", nameOf(env.weatherNow).c_str(), nameOf(env.weatherNext).c_str());
            int shown = 0;
            for (const NamedWeather& w : kWeather)
            {
                int index = -1;
                for (const char* n : w.names)
                    for (std::size_t i = 0; n && index < 0 && i < types.size(); ++i)
                        if (types[i] == Joaat(n))
                            index = static_cast<int>(i);
                if (index < 0)
                    continue;
                if (shown++ % 3)
                    ImGui::SameLine();
                const bool on = env.overrideWeather && env.weather == static_cast<std::uint32_t>(index);
                if (on)
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.7f, 0.4f, 1.0f));
                if (ImGui::Button(w.label, ImVec2(120, 0)))
                {
                    env.overrideWeather = true;
                    env.weather = static_cast<std::uint32_t>(index);
                    changed = true;
                }
                if (on)
                    ImGui::PopStyleColor();
            }
            int index = static_cast<int>(env.weather);
            const int last = types.empty() ? 255 : static_cast<int>(types.size()) - 1;
            if (ImGui::SliderInt("Any type", &index, 0, last, nameOf(static_cast<std::uint32_t>(index)).c_str()))
            {
                env.weather = static_cast<std::uint32_t>(index);
                env.overrideWeather = true;
                changed = true;
            }
            if (changed)
                vice::SetEnvironment(env);
        }

        if (ImGui::CollapsingHeader("Diagnostics"))
        {
            static std::uint64_t lastCalls = 0;
            static ULONGLONG lastAt = 0;
            static float rate = 0.0f;
            const ULONGLONG now = GetTickCount64();
            if (now - lastAt >= 1000)
            {
                rate = lastAt ? (p.cameraCalls - lastCalls) * 1000.0f / static_cast<float>(now - lastAt) : 0.0f;
                lastCalls = p.cameraCalls;
                lastAt = now;
            }
            ImGui::Text("Camera hook: %.0f calls/s (%llu in all)", rate, static_cast<unsigned long long>(p.cameraCalls));
            {
                static std::uint64_t lastFrames = 0;
                static ULONGLONG lastFrameAt = 0;
                static float frameRate = 0.0f;
                const std::uint64_t frames = vice::game::FrameCalls();
                if (now - lastFrameAt >= 1000)
                {
                    frameRate = lastFrameAt ? (frames - lastFrames) * 1000.0f / static_cast<float>(now - lastFrameAt) : 0.0f;
                    lastFrames = frames;
                    lastFrameAt = now;
                }
                ImGui::Text("Drawn camera asked: %.0f /s, copies given ours: %llu", frameRate,
                    static_cast<unsigned long long>(vice::game::CopiesPatched()));
                ImGui::TextWrapped("%s", vice::game::CameraSources().c_str());
            }
            ImGui::Text("World held: %s   entities to pose: %u", p.holding ? "yes" : "no", p.posed);
            ImGui::Text("Physics matrix: %s", p.physicsOffset >= 0 ? "found" : p.physicsOffset == -1 ? "not looked yet" : "not found");
            bool hold = p.holdWorld;
            if (ImGui::Checkbox("Hold the world in playback", &hold))
                vice::SetHoldWorld(hold);
            int bit = vice::game::HoldBit() == 0x40 ? 1 : 0;
            const char* bits[] = {"with the photo mode's pause (0x80)", "with pause bit 0x40 (froze the camera)"};
            if (ImGui::Combo("##holdbit", &bit, bits, 2))
                vice::game::SetHoldBit(bit ? 0x40 : 0x80);
            if (vice::probe::Running())
                ImGui::TextDisabled("Probing... (results in ViceRecorder.log)");
            else if (ImGui::Button("Probe camera and nearest car"))
                vice::probe::Start(3000);
        }

        vice::ExportSettings& s = vice::Settings();
        if (ImGui::CollapsingHeader("Lens / depth of field", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Checkbox("Depth of field (in the export)", &s.depthOfField);
            ImGui::Checkbox("Focus on the car in view", &s.focusOnCar);
            if (s.focusOnCar)
                ImGui::TextDisabled(p.focusMetersNow > 0 ? "Car at %.1f m" : "No car in view: %.1f m used", p.focusMetersNow > 0 ? p.focusMetersNow : s.focusMeters);
            ImGui::SliderFloat("Focus (m)", &s.focusMeters, 0.5f, 200.0f, "%.1f", ImGuiSliderFlags_Logarithmic);
            ImGui::SliderFloat("f-stop", &s.fStop, 0.95f, 22.0f, "f/%.1f", ImGuiSliderFlags_Logarithmic);
            ImGui::SliderFloat("Blur strength", &s.blurScale, 0.1f, 4.0f, "%.2fx");
            int bokeh = static_cast<int>(s.bokeh);
            if (ImGui::Combo("Bokeh", &bokeh, kBokeh, static_cast<int>(std::size(kBokeh))))
                s.bokeh = static_cast<vice::Bokeh>(bokeh);
        }

        if (ImGui::CollapsingHeader("Export", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Combo("Format", &s.aspect, kAspects, static_cast<int>(std::size(kAspects)));
            int fps = static_cast<int>(s.fps);
            if (ImGui::SliderInt("Frame rate", &fps, 24, 60))
                s.fps = static_cast<std::uint32_t>(fps);
            int samples = static_cast<int>(s.samples);
            if (ImGui::SliderInt("Samples per frame", &samples, 1, 64))
                s.samples = static_cast<std::uint32_t>(samples);
            ImGui::SliderFloat("Shutter (deg)", &s.shutterDegrees, 0.0f, 360.0f, "%.0f");
            int settle = static_cast<int>(s.settlePresents);
            if (ImGui::SliderInt("Settle frames", &settle, 2, 10))
                s.settlePresents = static_cast<std::uint32_t>(settle);
            int mbps = static_cast<int>(s.bitrateMbps);
            if (ImGui::SliderInt("Bitrate (Mbit/s)", &mbps, 10, 200))
                s.bitrateMbps = static_cast<std::uint32_t>(mbps);
            ImGui::Checkbox("Only between In and Out", &s.inOut);
            ImGui::TextDisabled("Higher settle frames if the export shows smears");
            if (!p.clipOpen)
                ImGui::TextDisabled("Open a clip to export it");
            else if (ImGui::Button("Export video (motion blur)", ImVec2(-1, 0)))
                vice::StartExport();
            const vice::ExportStatus st = vice::GetExportStatus();
            if (!st.message.empty())
                ImGui::TextWrapped("%s", st.message.c_str());
        }
        ImGui::End();
    }

    void OnFinishEffects(effect_runtime* runtime, command_list*, resource_view, resource_view)
    {
        vice::OnPresent([runtime](std::vector<std::uint8_t>& bgra, std::uint32_t& w, std::uint32_t& h) {
            runtime->get_screenshot_width_and_height(&w, &h);
            if (!w || !h)
                return false;
            const resource_desc desc = runtime->get_device()->get_resource_desc(runtime->get_current_back_buffer());
            const format f = format_to_default_typed(desc.texture.format);
            const bool rgba = f == format::r8g8b8a8_unorm || f == format::r8g8b8x8_unorm;
            const bool bgraFmt = f == format::b8g8r8a8_unorm || f == format::b8g8r8x8_unorm;
            const bool rgb10 = f == format::r10g10b10a2_unorm;
            if (!rgba && !bgraFmt && !rgb10)
                return false;
            bgra.resize(static_cast<std::size_t>(w) * h * 4);
            if (!runtime->capture_screenshot(bgra.data()))
                return false;
            if (rgba)
                for (std::size_t i = 0; i < bgra.size(); i += 4)
                    std::swap(bgra[i], bgra[i + 2]);
            else if (rgb10)
                for (std::size_t i = 0; i < bgra.size(); i += 4)
                {
                    std::uint32_t v;
                    std::memcpy(&v, &bgra[i], 4);
                    bgra[i + 2] = static_cast<std::uint8_t>((v & 0x3FF) >> 2);
                    bgra[i + 1] = static_cast<std::uint8_t>(((v >> 10) & 0x3FF) >> 2);
                    bgra[i + 0] = static_cast<std::uint8_t>(((v >> 20) & 0x3FF) >> 2);
                    bgra[i + 3] = 255;
                }
            return true;
        });
    }

    // Always on screen, whether the panel is shown or not: a blinking red
    // REC with its time while an F4 recording runs, a quiet buffer note, and
    // for four seconds the last save (green) or failure (red). Drawn in the
    // overlay, after the export's capture: never in a video.
    void DrawIndicator()
    {
        const vice::PanelState p = vice::GetPanelState();
        const bool toast = p.toastAgeMs < 4000 && !p.toast.empty();
        if (!p.recording && !toast && !p.bufferOn)
            return;
        const ImGuiIO& io = ImGui::GetIO();
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 24.0f, 24.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(p.recording || toast ? 0.65f : 0.25f);
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings;
        if (!ImGui::Begin("##vice_rec", nullptr, flags))
        {
            ImGui::End();
            return;
        }
        const float scale = std::max(1.0f, io.DisplaySize.y / 1080.0f);
        if (p.recording)
        {
            const bool lit = (GetTickCount64() / 500) % 2 == 0;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float r = 7.0f * scale;
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + r, at.y + ImGui::GetTextLineHeight() * 0.5f), r,
                lit ? IM_COL32(235, 40, 40, 255) : IM_COL32(120, 20, 20, 255));
            ImGui::Dummy(ImVec2(r * 2.0f + 4.0f, ImGui::GetTextLineHeight()));
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1.0f));
            ImGui::Text("REC  %s", Clock(p.recordingMs).c_str());
            ImGui::PopStyleColor();
        }
        else if (p.bufferOn && !toast)
            ImGui::TextDisabled("Replay buffer %s  (Shift+F4 saves)", Clock(p.bufferMs).c_str());
        if (toast)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, p.toastGood ? ImVec4(0.35f, 0.95f, 0.5f, 1.0f) : ImVec4(1.0f, 0.4f, 0.35f, 1.0f));
            ImGui::TextUnformatted(p.toast.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::End();
    }

    // While the panel is open it has the mouse (as the editor does): the game's
    // input blocked, ImGui's cursor drawn; F6 gives it back.
    void TakeMouse(effect_runtime* runtime)
    {
        ImGuiIO& io = ImGui::GetIO();
        static bool was = false;
        static bool previousCursor = false;
        const bool want = g_shown.load();
        if (want && !was)
            previousCursor = io.MouseDrawCursor;
        if (!want && was)
            io.MouseDrawCursor = previousCursor;
        was = want;
        if (want)
        {
            io.MouseDrawCursor = true;
            runtime->block_input_next_frame();
        }
    }

    void OnOverlay(effect_runtime* runtime)
    {
        // The editor (Redemption's UI) is the interface: its own screens, notices
        // and recording indicator. Only the record keys are read here.
        ReadKeys(runtime);
        vice::ExportTick();
    }
}

namespace vice::ui
{
    // Called from the recorder's thread until it returns true.
    bool TryRegister()
    {
        static bool done = false;
        if (done)
            return true;
        if (!reshade::register_addon(reinterpret_cast<HMODULE>(&__ImageBase)))
            return false;
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(&OnFinishEffects);
        reshade::register_event<reshade::addon_event::reshade_overlay>(&OnOverlay);
        done = true;
        log::Line("ReShade: Vice Editor's panel is in (F6), and the export captures through ReShade");
        return true;
    }
}

// Shown in ReShade's add-on list.
extern "C" __declspec(dllexport) const char* NAME = "Vice Recorder"; // the editor core is "Vice Editor"
extern "C" __declspec(dllexport) const char* DESCRIPTION = "GTA VI replay recorder, world, lens and export panel (F6).";
