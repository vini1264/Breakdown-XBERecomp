#include "app/app.h"
#include "core/input.h"

namespace game {
extern bool g_fps60;   // frame_rate.cpp
extern uint32_t g_fov;  // fov.cpp
extern bool g_crop_letterbox;  // letterbox.cpp
extern bool g_widescreen;      // widescreen.cpp
// keyboard_mouse.cpp
extern bool g_kbm;
extern uint32_t g_mouse_sensitivity;
extern bool g_mouse_invert_y;
extern bool g_free_melee_look;
extern bool g_mouse_menus;
void KbmWindow(void* hwnd);
void ControlsLoad(const void* table);
void ControlsSave(void* table);
void InitDisplay();
// menu.cpp, the settings menu
void MenuUi(double fps);
bool MenuMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
void MenuPad(int port, input::Pad& pad);
}  // namespace game

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = L"Breakdown",                // window and splash
    .short_title = L"Breakdown",          // message boxes
    .name = L"Breakdown",                 // window classes, crash dumps, handover event
    .log = "breakdown",                   // log file prefix
    .settings = "settings.toml",          // settings file beside the exe
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "Breakdown"}},  // each recompiled xbe and its exe, for title launches
    .options = {{"fps60", &game::g_fps60, nullptr}, {"fov", nullptr, &game::g_fov},
                {"crop_letterbox", &game::g_crop_letterbox, nullptr},
                {"widescreen", &game::g_widescreen, nullptr},
                {"keyboard_mouse", &game::g_kbm, nullptr},
                {"mouse_sensitivity", nullptr, &game::g_mouse_sensitivity},
                {"mouse_invert_y", &game::g_mouse_invert_y, nullptr},
                {"free_melee_look", &game::g_free_melee_look, nullptr},
                {"mouse_in_menus", &game::g_mouse_menus, nullptr}},  // game settings kept in the settings file
    .load = game::ControlsLoad,           // the [controls] key bindings
    .save = game::ControlsSave,           // writes them back
    .init = game::InitDisplay,            // after the settings load, before the window and boot
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = game::KbmWindow,            // the game window is up: raw mouse input
    .message = game::MenuMessage,         // F10 opens the settings menu (menu.cpp)
    .ui = game::MenuUi,                   // the settings menu
    .pad = game::MenuPad,                 // no game input while the menu is up
    .rumble = nullptr,                    // changes a rumble before it is set
};
