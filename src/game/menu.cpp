// The settings menu, F10: the port's settings over the game, applied as they change and saved to the settings file

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "audio/audio.h"
#include "core/input.h"

namespace game {
extern bool g_fps60;           // frame_rate.cpp
extern uint32_t g_fov;         // fov.cpp
extern bool g_crop_letterbox;  // letterbox.cpp
extern bool g_widescreen;      // widescreen.cpp
extern bool g_free_melee_look;  // keyboard_mouse.cpp
void ApplyFrameRate();         // frame_rate.cpp
void ApplyLetterbox();         // letterbox.cpp
void ApplyRenderBoost();       // widescreen.cpp
// keyboard_mouse.cpp
void KbmMessage(uint32_t msg, intptr_t lp);
void KbmPad(int port, input::Pad& pad, bool menu_open);
bool KbmFrame(bool menu_open);
bool KbmRebinding();
bool KbmPointer();
bool KbmPointerAsleep();
void KbmRefreshCursor();
void PointerSleep();  // recomp_menu.cpp
void KbmSection();
extern bool g_look_trace;    // look_trace.cpp
// recomp_menu.cpp, RECOMP SETTINGS in the game's own menus
bool RecompMenuOpen();
void RecompMenuUi(bool settings_open);
bool RecompMenuMessage(uint32_t msg, uintptr_t wp, intptr_t lp);
bool RecompMenuPad(int port, input::Pad& pad);
void GlyphsNoteDevice(bool kbm);  // glyphs.cpp
bool g_menu_dirty = false;  // changed since the last save; render thread, UiLock held
}  // namespace game

namespace {
std::atomic<bool> g_open{false};
bool& g_dirty = game::g_menu_dirty;

constexpr uint32_t kGameFov = 65;  // the camera's own, the fov setting's 0
constexpr int kFovMin = 50, kFovMax = 120;

// the game's monitor's modes, largest first, each size once
std::vector<std::pair<uint32_t, uint32_t>> Resolutions() {
    static std::vector<std::pair<uint32_t, uint32_t>> list;
    static std::wstring device;
    std::wstring now = app::MonitorDevice();
    if (!list.empty() && now == device) return list;
    list.clear();
    device = now;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(device.empty() ? nullptr : device.c_str(), i, &dm); i++) {
        if (dm.dmPelsWidth < 640 || dm.dmPelsHeight < 480) continue;
        std::pair<uint32_t, uint32_t> m{dm.dmPelsWidth, dm.dmPelsHeight};
        if (std::find(list.begin(), list.end(), m) == list.end()) list.push_back(m);
    }
    std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first * a.second > b.first * b.second; });
    return list;
}

// a combo over (value, label) pairs; true when the pick changed v
template <typename T>
bool Pick(const char* label, T& v, const std::vector<std::pair<T, const char*>>& items, const char* other = nullptr) {
    const char* shown = other;
    for (auto& [value, text] : items)
        if (value == v) shown = text;
    bool changed = false;
    if (ImGui::BeginCombo(label, shown ? shown : "")) {
        for (auto& [value, text] : items) {
            bool on = value == v;
            if (ImGui::Selectable(text, on) && !on) {
                v = value;
                changed = true;
            }
            if (on) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

void Hint(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", text);
}

void GameSection() {
    if (!ImGui::CollapsingHeader("Game", ImGuiTreeNodeFlags_DefaultOpen)) return;
    if (ImGui::Checkbox("60 FPS", &game::g_fps60)) {
        game::ApplyFrameRate();
        g_dirty = true;
    }
    Hint("Gameplay at 60 frames a second instead of the console's 30.");
    int fov = game::g_fov ? int(game::g_fov) : int(kGameFov);
    if (ImGui::SliderInt("Field of view", &fov, kFovMin, kFovMax, "%d degrees")) {
        game::g_fov = uint32_t(fov) == kGameFov ? 0 : uint32_t(fov);
        g_dirty = true;
    }
    Hint("Horizontal, at 4:3. The game's own is 65.");
    if (ImGui::Checkbox("Widescreen", &game::g_widescreen)) g_dirty = true;
    Hint("Fills a wider window with more of the scene; the interface keeps its shape.");
    if (ImGui::Checkbox("Crop letterbox", &game::g_crop_letterbox)) {
        game::ApplyLetterbox();
        g_dirty = true;
    }
    Hint("Leaves out the black bars above and below the picture, which a TV's overscan hid.");
    if (ImGui::Checkbox("Free look while punching", &game::g_free_melee_look)) g_dirty = true;
    Hint("The stick and the mouse keep turning the view during punches, which the game otherwise aims itself.");
}

void DisplaySection(app::Settings& s) {
    if (!ImGui::CollapsingHeader("Display", ImGuiTreeNodeFlags_DefaultOpen)) return;
    bool display = false;
    {
        std::vector<app::Monitor> monitors = app::Monitors();
        void* on = app::GameMonitor();
        auto text = [](const app::Monitor& m) {
            char b[64];
            std::snprintf(b, sizeof(b), "%u: %ux%u%s", m.number, m.width, m.height, m.primary ? " (primary)" : "");
            return std::string(b);
        };
        std::string current = "Primary";
        for (const app::Monitor& m : monitors)
            if (m.handle == on) current = text(m);
        if (ImGui::BeginCombo("Monitor", current.c_str())) {
            for (const app::Monitor& m : monitors)
                if (ImGui::Selectable(text(m).c_str(), m.handle == on) && m.handle != on) {
                    s.monitor = m.number;
                    display = true;
                }
            ImGui::EndCombo();
        }
        Hint("The monitor the game shows on in Fullscreen and Borderless, and where Windowed opens.");
    }
    display |= Pick<app::DisplayMode>("Mode", s.display_mode,
                                          {{app::DisplayMode::Fullscreen, "Fullscreen"},
                                           {app::DisplayMode::Borderless, "Borderless"},
                                           {app::DisplayMode::Windowed, "Windowed"}});
    char current[32];
    if (s.width && s.height) std::snprintf(current, sizeof(current), "%ux%u", s.width, s.height);
    else std::snprintf(current, sizeof(current), "Desktop");
    if (ImGui::BeginCombo("Resolution", current)) {
        if (ImGui::Selectable("Desktop", !s.width || !s.height) && (s.width || s.height)) {
            s.width = s.height = 0;
            display = true;
        }
        for (auto [w, h] : Resolutions()) {
            char text[32];
            std::snprintf(text, sizeof(text), "%ux%u", w, h);
            bool on = s.width == w && s.height == h;
            if (ImGui::Selectable(text, on) && !on) {
                s.width = w;
                s.height = h;
                display = true;
            }
        }
        ImGui::EndCombo();
    }
    if (display) {
        app::ApplyDisplay();
        g_dirty = true;
    }
    // taken when the slider is let go: each change rebuilds the render targets
    static int percent = 0;
    if (!ImGui::IsAnyItemActive()) percent = int(s.render_percent);
    ImGui::SliderInt("Render scale", &percent, 25, 200, "%d%%");
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        s.render_percent = uint32_t(percent);
        g_dirty = true;
    }
    Hint("Of the output's height, 100% renders at the screen's own resolution.");
    if (ImGui::Checkbox("Vsync", &s.vsync)) g_dirty = true;
    std::vector<std::pair<uint32_t, const char*>> caps = {{0, "Unlimited"},
                                                         {app::kFpsCapRefresh, "Refresh rate"},
                                                         {30, "30"},
                                                         {60, "60"},
                                                         {120, "120"},
                                                         {144, "144"},
                                                         {240, "240"}};
    char other[16];
    std::snprintf(other, sizeof(other), "%u", s.fps_cap);
    if (Pick("FPS cap", s.fps_cap, caps, other)) g_dirty = true;
}

void GraphicsSection(app::Settings& s) {
    if (!ImGui::CollapsingHeader("Graphics", ImGuiTreeNodeFlags_DefaultOpen)) return;
    // swapped at the next frame; one that fails to start gives way back to the one before
    if (Pick<app::Renderer>("Renderer", s.renderer,
                            {{app::Renderer::D3D12, "Direct3D 12"},
                             {app::Renderer::D3D11, "Direct3D 11"},
                             {app::Renderer::Vulkan, "Vulkan"}}))
        g_dirty = true;
    Hint("Direct3D 12, Direct3D 11 or Vulkan, swapped while the game runs.");
    if (Pick<uint32_t>("Anisotropic filtering", s.aniso, {{0, "As the game asks"}, {2, "2x"}, {4, "4x"}, {8, "8x"},
                                                        {16, "16x"}}))
        g_dirty = true;
    if (ImGui::Checkbox("Async shaders", &s.async_shaders)) g_dirty = true;
    Hint("Builds shaders and pipelines on background threads.");
    if (ImGui::Checkbox("Custom textures", &s.custom_textures)) g_dirty = true;
    Hint("Images in textures\\replacement\\ beside the exe replace the game's.");
}

void AudioSection(app::Settings& s) {
    if (!ImGui::CollapsingHeader("Audio", ImGuiTreeNodeFlags_DefaultOpen)) return;
    if (Pick<uint32_t>("Output", s.audio_output,
                       {{audio::kOutputAuto, "Automatic"}, {audio::kOutputStereo, "Stereo"},
                        {audio::kOutputSurround, "Surround"}, {audio::kOutputMono, "Mono"}})) {
        audio::SetOutputMode(s.audio_output);
        g_dirty = true;
    }
}
}  // namespace

namespace game {
// GameInfo::ui: each frame inside the ImGui frame
void MenuUi(double fps) {
    ApplyRenderBoost();
    ImGuiIO& io = ImGui::GetIO();
    app::Settings& s = app::Get();
    bool open = g_open;
    // the cursor only while the menu is up: hidden while the game has the mouse, and in a window the player can
    // move it out of when the mouse is not the game's
    bool captured = KbmFrame(open || RecompMenuOpen());
    RecompMenuUi(open);
    // shown too over RECOMP SETTINGS and, with mouse_in_menus, over the game's menus
    bool pointer = RecompMenuOpen() || KbmPointer();
    bool hidden = captured || (!open && !pointer && (s.display_mode != app::DisplayMode::Windowed || KbmPointerAsleep()));
    if (hidden) ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    static bool hidden_was = false;
    static int refresh = 0;
    if (hidden != hidden_was) hidden_was = hidden, refresh = 4;
    if (refresh > 0) refresh--, KbmRefreshCursor();  // shown or hidden at once, not at the mouse's next move
    if (open) {
        io.FontGlobalScale = std::max(1.0f, io.DisplaySize.y / 720.0f);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing,
                                ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(480 * io.FontGlobalScale, 0), ImGuiCond_Appearing);
        bool keep = true;
        if (ImGui::Begin("Breakdown settings (F10)", &keep, ImGuiWindowFlags_NoCollapse)) {
            ImGui::PushItemWidth(-ImGui::GetFontSize() * 11);
            GameSection();
            DisplaySection(s);
            GraphicsSection(s);
            AudioSection(s);
            KbmSection();
            if (ImGui::CollapsingHeader("Debug")) {
                ImGui::Checkbox("Trace view angles to the log", &game::g_look_trace);
                Hint("For aiming work: logs what changes in the player as you turn and look.");
            }
            ImGui::PopItemWidth();
            ImGui::Separator();
            ImGui::TextDisabled("%.0f FPS. Changes are saved to the settings file.", fps);
        }
        ImGui::End();
        if (!keep) g_open = open = false;
    }
    // saved once nothing is held, so a slider's drag is one save
    if (g_dirty && (!open || !ImGui::IsAnyItemActive())) {
        app::Save();
        g_dirty = false;
    }
}

// GameInfo::message: F10 opens and closes the menu, Escape closes it
bool MenuMessage(void*, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    KbmMessage(msg, lp);
    if (!g_open && RecompMenuMessage(msg, wp, lp)) {
        *result = 0;
        return true;
    }
    if ((msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) && wp == VK_F10) {
        if (!(lp & (1 << 30))) g_open = !g_open;  // not again while held
        *result = 0;
        return true;
    }
    // F10 alone is the window menu's key: its key up would take the focus to a menu the window does not have
    if ((msg == WM_SYSKEYUP || msg == WM_KEYUP) && wp == VK_F10) {
        *result = 0;
        return true;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE && g_open && !KbmRebinding()) {  // Escape may be the key being bound
        g_open = false;
        *result = 0;
        return true;
    }
    return false;
}

// GameInfo::pad: the game gets no input while the menu is up, the controller moves through the menu instead; the
// keyboard and mouse otherwise
void MenuPad(int port, input::Pad& pad) {
    bool open = g_open;
    // the controller used: the game's own button pictures (glyphs.cpp)
    if (pad.connected) {
        bool used = pad.buttons != 0 || std::abs(pad.lx) > 9000 || std::abs(pad.ly) > 9000 || std::abs(pad.rx) > 9000 ||
                    std::abs(pad.ry) > 9000;
        for (uint8_t a : pad.analog) used |= a > 40;
        if (used) {
            GlyphsNoteDevice(false);
            PointerSleep();  // recomp_menu.cpp: the mouse's pointer hidden while the controller is in use
        }
    }
    if (!open && RecompMenuPad(port, pad)) return;
    if (open) {
        bool connected = pad.connected;
        pad = input::Pad{};
        pad.connected = connected;
    }
    KbmPad(port, pad, open);
}
}  // namespace game
