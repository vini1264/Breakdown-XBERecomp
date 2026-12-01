// Keyboard and mouse: keys and mouse buttons press the controller's buttons on port 1, merged with a real one on
// the same port when the game polls it. The mouse turns the player itself (KbmLook), not the right stick, except
// where the game drives the view (a turret), where it stands in for the right stick; aiming stays the game's lock-on.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include <imgui.h>
#include <toml++/toml.hpp>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "kernel/kernel.h"

namespace game {
// settings file: keyboard_mouse = false leaves the controller alone; mouse_sensitivity in percent; mouse_invert_y
bool g_kbm = true;
uint32_t g_mouse_sensitivity = 100;
bool g_mouse_invert_y = false;
// settings file: free_melee_look, the view left to the stick and the mouse while punching (the game aims it)
bool g_free_melee_look = false;
// settings file: mouse_in_menus, in the menus the left button confirms, the right goes back, the wheel moves
bool g_mouse_menus = true;
extern bool g_menu_dirty;  // menu.cpp
extern bool g_look_trace;  // look_trace.cpp
bool TitleMenu();          // widescreen.cpp
void GlyphsNoteDevice(bool kbm);  // glyphs.cpp
extern bool g_crop_letterbox;  // letterbox.cpp
// recomp_menu.cpp: the pointer over the game's lists
struct MenuMouse {
    bool known = false;  // one of the lists it knows is up
    int dpad = 0;        // a d-pad bit to press this poll, +1
    bool a = false;      // A this poll
};
MenuMouse MenuMouseStep(bool over, float gx, float gy, bool click);
bool KnownMenuUp();
bool PointerAwake();
void MenuWheelPress();
bool MenuListWaiting();
}  // namespace game

namespace {
// The controls a key can press, in the order of the settings file's [controls] table and the menus' lists. Play's
// are the game's actions: the game turns the controller's buttons into actions through a table its BUTTONS setting
// picks (0x2A8C79, 0x21 bytes a player: +0x10 the target bit of each button, d-pad up, down, left, right, Start,
// Back, the sticks' clicks, then A, B, X, Y, Black, White, the left and right triggers; 0x22A10 makes it from
// 0x241958), so a key bound to an action presses whichever button that action is on now. The menus read the
// buttons themselves (A confirms, B cancels), and have keys of their own.
enum Control : int {
    kMoveForward, kMoveBack, kMoveLeft, kMoveRight,
    kAttack1, kAttack2, kLockOn, kCancel, kAccess, kChangeWeapon, kJump, kGrenade, kGuard, kCrouch,
    kWeaponUp, kWeaponDown, kWeaponLeft, kWeaponRight, kPause, kBackButton,
    kMenuConfirm, kMenuCancel, kMenuUp, kMenuDown, kMenuLeft, kMenuRight,
    kControls
};
constexpr int kFirstMenuControl = kMenuConfirm;
constexpr int kKeysPerControl = 3;
using Keys = std::array<uint8_t, kKeysPerControl>;  // virtual key codes, 0 unused

// what a control presses: a direction of the left stick, one of the game's action bits (8-15 come through the
// table, 0-7 are the d-pad, Start, Back and the sticks' clicks on any setting), or a button for the menus
enum class Press { Stick, Action, MenuA, MenuB, MenuDpad };

struct ControlInfo {
    const char* key;   // in the settings file
    const char* name;  // in the menus
    Press press;
    int bit;           // the action bit, the d-pad bit
    Keys keys;         // the default
};
const ControlInfo kInfo[kControls] = {
    {"move_forward", "Move forward", Press::Stick, 0, {'W'}},
    {"move_back", "Move back", Press::Stick, 1, {'S'}},
    {"move_left", "Strafe left", Press::Stick, 2, {'A'}},
    {"move_right", "Strafe right", Press::Stick, 3, {'D'}},
    {"attack_1", "Attack 1", Press::Action, 15, {VK_LBUTTON}},
    {"attack_2", "Attack 2", Press::Action, 14, {VK_RBUTTON}},
    {"lock_on", "Lock-on", Press::Action, 10, {VK_LSHIFT}},
    {"cancel", "Cancel", Press::Action, 9, {'X'}},
    {"access", "Access", Press::Action, 8, {'E'}},
    {"change_weapon", "Change weapon", Press::Action, 11, {'R'}},
    {"jump", "Jump", Press::Action, 13, {VK_SPACE}},
    {"grenade", "Grenade", Press::Action, 12, {'G'}},
    {"guard", "Guard", Press::Action, 6, {VK_LCONTROL}},
    {"crouch", "Crouch", Press::Action, 7, {'C'}},
    {"weapon_up", "Weapon select up", Press::Action, 0, {'1'}},
    {"weapon_down", "Weapon select down", Press::Action, 1, {'3'}},
    {"weapon_left", "Weapon select left", Press::Action, 2, {'4'}},
    {"weapon_right", "Weapon select right", Press::Action, 3, {'2'}},
    {"pause", "Pause", Press::Action, 4, {VK_ESCAPE}},
    {"back_button", "Back button", Press::Action, 5, {VK_TAB}},
    {"menu_confirm", "Menu: confirm", Press::MenuA, 0, {VK_RETURN, VK_SPACE}},
    {"menu_cancel", "Menu: cancel", Press::MenuB, 0, {VK_ESCAPE, VK_BACK}},
    {"menu_up", "Menu: up", Press::MenuDpad, 0, {VK_UP, 'W'}},
    {"menu_down", "Menu: down", Press::MenuDpad, 1, {VK_DOWN, 'S'}},
    {"menu_left", "Menu: left", Press::MenuDpad, 2, {VK_LEFT, 'A'}},
    {"menu_right", "Menu: right", Press::MenuDpad, 3, {VK_RIGHT, 'D'}},
};

// the [controls] keys before the actions, a controller button each, and the action that button had on the first
// BUTTONS setting
struct OldControl {
    const char* key;
    Control now;
};
const OldControl kOld[] = {
    {"a", kLockOn}, {"b", kCancel}, {"x", kAccess}, {"y", kChangeWeapon}, {"black", kJump}, {"white", kGrenade},
    {"left_trigger", kAttack2}, {"right_trigger", kAttack1}, {"left_thumb", kGuard}, {"right_thumb", kCrouch},
    {"dpad_up", kWeaponUp}, {"dpad_down", kWeaponDown}, {"dpad_left", kWeaponLeft}, {"dpad_right", kWeaponRight},
    {"start", kPause}, {"back", kBackButton},
};

std::mutex g_lock;  // g_keys: the menu writes, the game's polls read
std::array<Keys, kControls> g_keys = [] {
    std::array<Keys, kControls> k{};
    for (int i = 0; i < kControls; i++) k[size_t(i)] = kInfo[i].keys;
    return k;
}();

// names in the settings file and the menu
struct KeyName {
    uint8_t vk;
    const char* name;
};
const KeyName kNames[] = {
    {VK_LBUTTON, "Mouse1"}, {VK_RBUTTON, "Mouse2"}, {VK_MBUTTON, "Mouse3"}, {VK_XBUTTON1, "Mouse4"},
    {VK_XBUTTON2, "Mouse5"}, {VK_BACK, "Backspace"}, {VK_TAB, "Tab"}, {VK_RETURN, "Enter"},
    {VK_LSHIFT, "LShift"}, {VK_RSHIFT, "RShift"}, {VK_LCONTROL, "LCtrl"}, {VK_RCONTROL, "RCtrl"},
    {VK_LMENU, "LAlt"}, {VK_RMENU, "RAlt"}, {VK_PAUSE, "Pause"}, {VK_CAPITAL, "CapsLock"},
    {VK_ESCAPE, "Escape"}, {VK_SPACE, "Space"}, {VK_PRIOR, "PageUp"}, {VK_NEXT, "PageDown"},
    {VK_END, "End"}, {VK_HOME, "Home"}, {VK_LEFT, "Left"}, {VK_UP, "Up"}, {VK_RIGHT, "Right"},
    {VK_DOWN, "Down"}, {VK_INSERT, "Insert"}, {VK_DELETE, "Delete"},
    {VK_NUMPAD0, "Num0"}, {VK_NUMPAD1, "Num1"}, {VK_NUMPAD2, "Num2"}, {VK_NUMPAD3, "Num3"},
    {VK_NUMPAD4, "Num4"}, {VK_NUMPAD5, "Num5"}, {VK_NUMPAD6, "Num6"}, {VK_NUMPAD7, "Num7"},
    {VK_NUMPAD8, "Num8"}, {VK_NUMPAD9, "Num9"}, {VK_MULTIPLY, "Num*"}, {VK_ADD, "Num+"},
    {VK_SUBTRACT, "Num-"}, {VK_DECIMAL, "Num."}, {VK_DIVIDE, "Num/"},
    {VK_F1, "F1"}, {VK_F2, "F2"}, {VK_F4, "F4"}, {VK_F5, "F5"}, {VK_F6, "F6"}, {VK_F7, "F7"},
    {VK_F8, "F8"}, {VK_F9, "F9"}, {VK_F11, "F11"}, {VK_F12, "F12"},
    {VK_OEM_1, ";"}, {VK_OEM_PLUS, "="}, {VK_OEM_COMMA, ","}, {VK_OEM_MINUS, "-"}, {VK_OEM_PERIOD, "."},
    {VK_OEM_2, "/"}, {VK_OEM_3, "`"}, {VK_OEM_4, "["}, {VK_OEM_5, "\\"}, {VK_OEM_6, "]"}, {VK_OEM_7, "'"},
};

// F3 (capture) and F10 (the menu) are the port's own
bool Bindable(int vk) {
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return true;
    for (const KeyName& k : kNames)
        if (k.vk == vk) return true;
    return false;
}

std::string Name(uint8_t vk) {
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, char(vk));
    for (const KeyName& k : kNames)
        if (k.vk == vk) return k.name;
    return "?";
}

uint8_t FromName(const std::string& n) {
    if (n.size() == 1) {
        char c = char(std::toupper(static_cast<unsigned char>(n[0])));
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) return uint8_t(c);
    }
    for (const KeyName& k : kNames)
        if (_stricmp(k.name, n.c_str()) == 0) return k.vk;
    return 0;
}

std::string KeysText(const Keys& keys) {
    std::string s;
    for (uint8_t vk : keys) {
        if (!vk) continue;
        if (!s.empty()) s += ", ";
        s += Name(vk);
    }
    return s.empty() ? "-" : s;
}

std::atomic<HWND> g_hwnd{nullptr};
std::atomic<bool> g_captured{false};  // the game has the mouse: the window in front, the menu closed

bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
bool Active() { return game::g_kbm && g_hwnd.load() && GetForegroundWindow() == g_hwnd.load(); }

// Mouse look: the raw counts the window thread adds up turn the player itself, taken once a frame when the view
// camera is put on the player (0x64220), so the camera follows the same frame and nothing passes through the
// right stick. The player object (the one the camera follows, CAE character):
//   +0x10 orientation, a quaternion x y z w, about y for the body; +0x30 a copy
//   +0x70 the world matrix (rows right, up, forward, position); +0xB0 a copy
//   +0xE0 where it looks, a vector 2000 long from the player
//   +0x3B0, +0x3B4 the head's pitch, 65536 a turn, and the matrix the game makes from it
//   +0x3C0, +0x3C4 the head's turn away from the body, the same way
//   +0x3A0 is the look controller (0x5C610) that moves those: it keeps the turn in [+0x490, +0x494], the pitch
//   in [+0x4A8, +0x4AC] (the game narrows these while hanging) and both within +-0x471C
//   +0x3AC (a word, the look controller's +0xC) what the head does, set by the scripts (0x5D480): 2, 3 and 6 make
//   it look at something the game picks (a soda machine being used, a turret), and then the right stick goes to
//   whatever the scripts make of it
//   +0x5FB8 what the body is doing, set by the scripts (0x97010); 5 is a jump, where the right stick only pitches
//   +0x5FDC how it moves (kModeOnFoot, kModeHanging)
std::atomic<int32_t> g_dx{0}, g_dy{0};
constexpr double kPi = 3.14159265358979323846;
constexpr double kRadiansPerCount = 0.05 * kPi / 180;  // at 100%
constexpr double kTurn = 65536.0;
constexpr uint32_t kModeOnFoot = 2;  // the player's +0x5FDC
constexpr uint32_t kModeHanging = 1;
constexpr uint32_t kModeScene = 4;  // a cutscene
constexpr int32_t kHeadLimit = 0x471C;  // the look controller's last clamp

constexpr uint32_t kActionJump = 5;   // the player's +0x5FB8
constexpr uint32_t kActionCrawl = 2;  // with +0x5FDC kModeHanging

bool GameAimsHead(int16_t look) { return look == 2 || look == 3 || look == 6; }  // 0x5C610 and 0x5D430 group them

// adds step to a pair of the look controller's angles, kept where the game keeps them
void AddLook(uint32_t player, uint32_t off, int32_t step, uint32_t lo_off, uint32_t hi_off) {
    int32_t lo = std::max(int32_t(kernel::R32(player + lo_off)), -kHeadLimit);
    int32_t hi = std::min(int32_t(kernel::R32(player + hi_off)), kHeadLimit);
    if (lo > hi) return;
    for (uint32_t o : {off, off + 4}) {
        int32_t v = int32_t(kernel::R32(player + o));
        if (step < 0 && v <= lo) continue;  // already past the edge (the game moves the edges): leave it
        if (step > 0 && v >= hi) continue;
        kernel::W32(player + o, uint32_t(std::clamp(v + step, lo, hi)));
    }
}

float GetF(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}
void SetF(uint32_t va, float f) { std::memcpy(kernel::HostPtr(va), &f, 4); }

// a row vector x y z at va turned by the angle about y, as a row times the game's RotationY
void TurnRow(uint32_t va, double c, double s) {
    double x = GetF(va), z = GetF(va + 8);
    SetF(va, float(x * c + z * s));
    SetF(va + 8, float(-x * s + z * c));
}

// a quaternion x y z w at va followed by the turn about y
void TurnQuaternion(uint32_t va, double half) {
    double x = GetF(va), y = GetF(va + 4), z = GetF(va + 8), w = GetF(va + 12);
    double sy = std::sin(half), cy = std::cos(half);  // (0, sy, 0, cy)
    // q * r, r = (0, sy, 0, cy): w = w*cy - y*sy, v = w*rv + cy*v + v x rv
    double nx = x * cy - z * sy, ny = y * cy + w * sy, nz = z * cy + x * sy, nw = w * cy - y * sy;
    double n = std::sqrt(nx * nx + ny * ny + nz * nz + nw * nw);
    if (n <= 0) return;
    SetF(va, float(nx / n));
    SetF(va + 4, float(ny / n));
    SetF(va + 8, float(nz / n));
    SetF(va + 12, float(nw / n));
}

// a matrix row's length in a sane range: a guard against an object laid out differently
bool Unit(uint32_t va) {
    double x = GetF(va), y = GetF(va + 4), z = GetF(va + 8);
    double l = x * x + y * y + z * z;
    return l > 0.9 && l < 1.1;
}
// after the menu closes, keys held from it (Escape, a click) press nothing until let go
std::atomic<bool> g_wait_release{false};

int g_rebinding = -1;  // the control the menu waits for a key for; render thread
std::array<bool, 256> g_was{};
// Where the game drives the view itself (a turret, the head aimed at something, a mode the mouse does not turn in)
// the mouse becomes the controller's right stick (KbmPad), which the game reads more ways than one (the scripts'
// pool, 0x53CA0, and its own reads of the per-player copy, 0x15F270). The pool keeps a stick axis only in steps of
// 32 (of +-255) past +-64, so the mouse is put out in those steps, and what one frame's step does not carry waits
// for the next: a slow move comes out as a short push now and then, a long sweep turns as far as it was moved.
constexpr double kStickFull = 224.0;       // the pool's largest step
constexpr double kStickFullCounts = 30.0;  // mouse counts in one frame for a full stick at 100%
std::atomic<int32_t> g_stick_x{0}, g_stick_y{0};  // in the pool's units, read by KbmPad
double g_pool_x = 0, g_pool_y = 0;

void StickOff() {
    g_pool_x = g_pool_y = 0;
    g_stick_x = 0;
    g_stick_y = 0;
}

int32_t Step(double want) {  // the nearest the pool keeps: 0, or 96 to 224 in 32s, either way
    double a = std::fabs(want);
    int32_t q = a < 48 ? 0 : std::clamp(int32_t(std::lround(a / 32)) * 32, 96, 224);
    return want < 0 ? -q : q;
}

int32_t Drain(double& pool, double counts, double gain) {
    double cap = 3 * kStickFull / gain;  // keeps a fling from running on for long
    pool = std::clamp(pool + counts, -cap, cap);
    int32_t v = Step(pool * gain);
    pool -= v / gain;
    return v;
}


// the look trace (the menu's Debug section): where the game drives the view, the look controller's angles,
// speeds and limits a few times a second when they change, to see what the stick moves there
void TraceHead(uint32_t player, uint32_t mode, int16_t look) {
    if (!GameAimsHead(look) && mode != kModeScene) return;
    static uint32_t frame = 0;
    if (++frame % 6) return;
    constexpr uint32_t kOffs[] = {0x3B0, 0x3B4, 0x3B8, 0x3C0, 0x3C4, 0x3C8, 0x498, 0x480,
                                  0x4A8, 0x4AC, 0x490, 0x494, 0x5B1C, 0x5B20};
    constexpr size_t kN = std::size(kOffs);
    static std::array<uint32_t, kN> last{};
    std::array<uint32_t, kN> now;
    for (size_t i = 0; i < kN; i++) now[i] = kernel::R32(player + kOffs[i]);
    if (now == last) return;
    last = now;
    auto v = [&](int i) { return int32_t(now[size_t(i)]); };
    LOGI("head trace: mode %u/%d pitch %d %d %d yaw %d %d %d speed %d %d limits %d..%d %d..%d input %d %d, stick %d %d",
         mode, look, v(0), v(1), v(2), v(3), v(4), v(5), v(6), v(7), v(8), v(9), v(10), v(11), v(12), v(13),
         g_stick_x.load(), g_stick_y.load());
}

// In a cutscene the stick's look is the scene's own (none of the head's angles move with it), so the mouse turns
// the view on top: 0x64220 makes the camera from the player's world matrix (+0x70) and the head's (+0x3D0, rows
// right, up, forward in the body's frame), and for that one call the head is turned by the mouse's yaw (about
// the body's up) and pitch (about the head's right), then put back. Gone when the scene ends.
// as far as the stick looks there: it stops at 0x2AAA of 0x10000 to either side (60 degrees), up and down at
// 0x1555 (30 degrees)
constexpr double kSceneYaw = 60 * 3.14159265358979323846 / 180;
constexpr double kScenePitch = 30 * 3.14159265358979323846 / 180;
double g_scene_yaw = 0, g_scene_pitch = 0;  // radians, the game's thread

// The game swings the arms with a turn from the right stick (the scripts turn the body by +0x394 from it), not from
// the body turning: on foot the mouse also pushes the stick sideways as far as it moves, and whatever the game turned
// the body by with it since the last frame is taken back off the mouse's own turn, which stays 1:1.
int32_t g_turn_stick = 0;  // the stick the mouse gave last frame
double g_turn_fx = 0, g_turn_fz = 0;
bool g_turn_known = false;

// how far the game has turned the body since the last frame (radians, the mouse's sign), when the mouse's stick
// would have turned it that way
double TurnAlreadyMade(uint32_t player) {
    if (!g_turn_stick || !g_turn_known) return 0;
    double fx = GetF(player + 0x90), fz = GetF(player + 0x98);
    double turned = std::atan2(g_turn_fz * fx - g_turn_fx * fz, g_turn_fx * fx + g_turn_fz * fz);
    if ((turned < 0) != (g_turn_stick > 0)) return 0;  // the stick to the right turns with a falling angle
    return std::clamp(turned, -0.25, 0.25);
}

// the stick for the swing: in the pool's steps, as far as the mouse moved this frame
void SetTurnStick(uint32_t player, int32_t dx) {
    double gain = kStickFull / kStickFullCounts * (game::g_mouse_sensitivity / 100.0);
    int32_t v = gain > 0 ? Step(dx * gain) : 0;
    g_turn_stick = v;
    g_stick_x = v;
    g_stick_y = 0;
    g_turn_fx = GetF(player + 0x90);
    g_turn_fz = GetF(player + 0x98);
    g_turn_known = true;
}

void EndTurnStick(uint32_t) {
    g_turn_stick = 0;
    g_turn_known = false;
}

void StickFrom(int32_t dx, int32_t dy) {
    double gain = kStickFull / kStickFullCounts * (game::g_mouse_sensitivity / 100.0);
    if (gain <= 0) return StickOff();
    int32_t sy = -dy;  // the mouse forward pushes the stick up (raw mouse y grows toward you)
    if (game::g_mouse_invert_y) sy = -sy;
    g_stick_x = Drain(g_pool_x, dx, gain);
    g_stick_y = Drain(g_pool_y, sy, gain);
}


// The look of head mode 3 (0x5CEDC): the head's look controller (+0x3A0) names (+0xDC, a handle into the pool at
// 0x2A9EE0, looked up as 0x493F0 does) a pair of angles the stick turns (0x5C270): +0 up and down, +4 to the sides,
// each between a top and a bottom the scripts set (0x5DC00: +8 and +0xC for +0, +0x10 and +0x14 for +4)
constexpr int16_t kHeadLookAround = 3;
double g_look_pitch_rest = 0, g_look_yaw_rest = 0;  // what a frame's move left below one unit

uint32_t LookAngles(uint32_t player) {
    int16_t handle = int16_t(kernel::R16(player + 0x3A0 + 0xDC));
    constexpr uint32_t kPool = 0x2A9EE0;
    if (handle < 0 || int16_t(kernel::R16(kPool + 2)) <= 0) return 0;
    uint32_t items = kernel::R32(kernel::R32(kPool + 0x14));
    uint32_t at = items + kernel::R32(kPool + 8) * uint32_t(handle);
    return items && at ? at : 0;
}

// one of the pair's angles (at +angle) moved by step and kept between its top (+hi) and bottom (+lo), as 0x5C270 keeps it
void AddAngle(uint32_t pair, uint32_t angle, uint32_t hi, uint32_t lo, int32_t step) {
    if (!step) return;
    int32_t top = int32_t(kernel::R32(pair + hi)), bottom = int32_t(kernel::R32(pair + lo));
    int32_t v = int32_t(kernel::R32(pair + angle)) + step;
    if (v <= bottom) v = bottom;
    else if (v >= top) v = top;
    kernel::W32(pair + angle, uint32_t(v));
}
}  // namespace

namespace game {

// from the camera hook, the game's thread: the frame's mouse move into the player's yaw and pitch
// Melee (the free_melee_look setting): a punch on foot with no weapon out (the right or left trigger, port 0's game
// buttons 0x29BEB0 0x8000 and 0x4000, with +0x4F58 0) puts the head in mode 2 for the combo, the game aiming it and
// the view with it, and the scripts stop turning the body from the right stick. While punches keep coming the head
// is taken back to mode 0 (the mouse then turns as when walking) and the stick turns the body here, as fast as the
// scripts turn it when walking (the game's turn speed option), learned from the walking frames, and pitches the
// head (+0x3B0) as fast as it does when walking.
constexpr uint32_t kGameButtons = 0x29BEB0;
constexpr uint32_t kPunches = 0x8000 | 0x4000;
constexpr int kMeleeFrames = 90;          // after the last punch
constexpr uint32_t kRightStickX = 0x29BE78;  // port 0, about +-128
constexpr uint32_t kRightStickY = 0x29BE7C;  // up positive
constexpr int32_t kStickDead = 32;
double g_stick_turn = 0.05;  // radians a frame at a full push, until a walking frame shows the game's
double g_stick_pitch = -390;  // the head's pitch (+0x3B0) a frame at a full push up, signed (the game's invert option)
bool g_mouse_turned = false;  // KbmLook turned the body last frame
bool g_mouse_pitched = false;  // or pitched the head

// the body turned by a (radians, falling to the right) about y, as KbmLook turns it
void TurnBody(uint32_t player, double a) {
    if (!Unit(player + 0x70) || !Unit(player + 0x80) || !Unit(player + 0x90)) return;
    double c = std::cos(a), s = std::sin(a);
    for (uint32_t m : {0x70u, 0xB0u})
        for (uint32_t row = 0; row < 3; row++) TurnRow(player + m + row * 0x10, c, s);
    TurnRow(player + 0xE0, c, s);
    TurnQuaternion(player + 0x10, a / 2);
    TurnQuaternion(player + 0x30, a / 2);
}

void KbmMelee(uint32_t player) {
    static int since = kMeleeFrames;
    static bool logged = false;
    static double fx = 0, fz = 0;
    static bool known = false;
    if (!player) {
        known = false;
        return;
    }
    auto Push = [](int32_t v) {
        double p = std::abs(v) <= kStickDead ? 0 : std::clamp((std::abs(v) - kStickDead) / double(127 - kStickDead), 0.0, 1.0);
        return v < 0 ? -p : p;
    };
    double push = Push(int32_t(kernel::R32(kRightStickX))), lift = Push(int32_t(kernel::R32(kRightStickY)));
    static int32_t last_pitch = 0;
    int32_t pitch_now = int32_t(kernel::R32(player + 0x3B0));
    bool foot = kernel::R32(player + 0x5FDC) == kModeOnFoot;
    if (kernel::R32(kGameButtons) & kPunches) since = 0;
    else if (since < kMeleeFrames) since++;
    bool melee = g_free_melee_look && since < kMeleeFrames && foot && !kernel::R32(player + 0x4F58);
    int16_t look = int16_t(kernel::R16(player + 0x3AC));
    // walking with the stick pushed all the way: how far the scripts turn the body a frame
    double nx = GetF(player + 0x90), nz = GetF(player + 0x98);
    bool mouse_stick = g_turn_stick != 0;  // the push is the mouse's (SetTurnStick), not the controller's
    if (known && !melee && foot && look == 0 && !g_mouse_turned && !mouse_stick && std::abs(push) > 0.95) {
        double turned = std::abs(std::atan2(fz * nx - fx * nz, fx * nx + fz * nz));
        if (turned > 0.001 && turned < 0.3) g_stick_turn += (turned - g_stick_turn) * 0.1;
    }
    // and pushed all the way up or down: how far the head pitches a frame
    if (known && !melee && foot && look == 0 && !g_mouse_pitched && std::abs(lift) > 0.95) {
        double moved = double(pitch_now - last_pitch) / (lift > 0 ? 1 : -1);
        if (std::abs(moved) > 10 && std::abs(moved) < 3000) g_stick_pitch += (moved - g_stick_pitch) * 0.1;
    }
    // once the punch is over the scripts turn and pitch with the stick again, before our window runs out: seen as
    // the body or the head moving on its own by at least half of what the stick would do, the window ends there
    // and the game's turn is not doubled with ours
    if (known && melee && foot && look == 0 && !g_mouse_turned && !g_mouse_pitched && !mouse_stick) {
        double turned = std::abs(std::atan2(fz * nx - fx * nz, fx * nx + fz * nz));
        double moved = std::abs(double(pitch_now - last_pitch));
        bool turning = push && turned > 0.5 * std::abs(push) * g_stick_turn;
        bool pitching = lift && moved > 0.5 * std::abs(lift * g_stick_pitch);
        if (turning || pitching) {
            LOGI("mouse look: melee over, the game %s the view itself again", turning ? "turns" : "pitches");
            since = kMeleeFrames;
            melee = false;
        }
    }
    fx = nx;
    fz = nz;
    last_pitch = pitch_now;
    known = true;
    g_mouse_turned = false;
    g_mouse_pitched = false;
    if (!melee) {
        logged = false;
        return;
    }
    if (look == 2) {
        if (!logged)
            LOGI("mouse look: melee, the view left free (the stick turns %.3f, pitches %.0f a frame)", g_stick_turn,
                 g_stick_pitch);
        logged = true;
        kernel::W16(player + 0x3AC, 0);
        look = 0;
    }
    if (look == 0 && push && !mouse_stick) {
        TurnBody(player, -push * g_stick_turn);
        double tx = GetF(player + 0x90), tz = GetF(player + 0x98);
        fx = tx;  // not a walking turn
        fz = tz;
    }
    if (look == 0 && lift) {
        int32_t step = int32_t(std::lround(lift * g_stick_pitch));
        if (step) AddLook(player, 0x3B0, step, 0x4A8, 0x4AC);
        last_pitch = int32_t(kernel::R32(player + 0x3B0));
    }
}

std::atomic<int64_t> g_view_ms{0};  // the last 0x64220, steady clock
std::atomic<int32_t> g_wheel{0};      // the wheel, WHEEL_DELTA a notch forward
std::atomic<bool> g_pointer{false};    // the pointer shown over the game's menus

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void KbmLook(uint32_t player) {
    if (player) g_view_ms = NowMs();
    int32_t dx = g_dx.exchange(0), dy = g_dy.exchange(0);
    if (!g_captured || !player) {
        g_scene_yaw = g_scene_pitch = 0;
        EndTurnStick(player);
        return StickOff();
    }
    // +0x5FDC, how the player moves: 2 on foot, 1 hanging from a ledge. On foot the mouse turns the body; hanging
    // the body stays and the mouse moves the head only, as the right stick does there
    static uint32_t last_mode = ~0u;
    uint32_t mode = kernel::R32(player + 0x5FDC);
    if (mode != last_mode) {
        LOGI("mouse look: player mode %u%s", mode,
             mode == kModeOnFoot                    ? ""
             : mode == kModeHanging || mode == kModeScene ? ", the mouse moves the head"
                                                          : ", the mouse is the right stick");
        last_mode = mode;
    }
    // +0x5FB8, what the body is doing: 5 a jump; with +0x5FDC 1, 2 is crawling on the ground (the body turns as on
    // foot), otherwise hanging from a ledge (the head turns)
    static uint32_t last_action = ~0u;
    uint32_t action = kernel::R32(player + 0x5FB8);
    if (action != last_action) {
        LOGI("mouse look: action %u%s", action,
             action == kActionJump                                ? ", a jump, the mouse only pitches"
             : mode == kModeHanging && action == kActionCrawl ? ", crawling, the mouse turns the body"
                                                              : "");
        last_action = action;
    }
    bool body = mode == kModeOnFoot || (mode == kModeHanging && action == kActionCrawl);
    // the game turning the head toward something itself: the mouse waits, as the stick does
    static int16_t last_look = -1;
    int16_t look = int16_t(kernel::R16(player + 0x3AC));
    if (look != last_look) {
        LOGI("mouse look: head mode %d%s", look,
             look == kHeadLookAround ? ", the game aims it, the mouse turns the look on top"
             : GameAimsHead(look)    ? ", the game aims it, the mouse is the right stick"
                                     : "");
        last_look = look;
    }
    if (g_look_trace) TraceHead(player, mode, look);
    if (!body || GameAimsHead(look)) EndTurnStick(player);
    // the head in mode 3 (in the second scene, once the player is up): the stick turns the look on top of the head
    // the game aims, in the look's own pair of angles (LookAngles), within limits the scene sets; the mouse turns the
    // same angles, 1:1, so it reaches exactly as far as the stick
    if (look == kHeadLookAround) {
        g_scene_yaw = g_scene_pitch = 0;
        uint32_t angles = LookAngles(player);
        if (angles) {
            StickOff();
            double k = kRadiansPerCount * (g_mouse_sensitivity / 100.0) * kTurn / (2 * kPi);
            double up = dy * k;  // the stick up lowers +0 (the mouse forward looks up)
            if (g_mouse_invert_y) up = -up;
            g_look_pitch_rest += up;
            g_look_yaw_rest -= dx * k;  // the stick to the right lowers +4
            int32_t pitch = int32_t(g_look_pitch_rest), yaw = int32_t(g_look_yaw_rest);
            g_look_pitch_rest -= pitch;
            g_look_yaw_rest -= yaw;
            AddAngle(angles, 0x0, 0x8, 0xC, pitch);
            AddAngle(angles, 0x4, 0x10, 0x14, yaw);
            return;
        }
    }
    g_look_pitch_rest = g_look_yaw_rest = 0;
    // other cutscenes: the mouse is the right stick, so it looks around exactly where and as far as the stick does
    // (the opening, head mode 2, ignores it)
    if (mode == kModeScene) {
        g_scene_yaw = g_scene_pitch = 0;
        return StickFrom(dx, dy);
    }
    g_scene_yaw = g_scene_pitch = 0;
    // where else the game drives the view (a turret, read by its own code from the stick) the mouse is the right
    // stick
    if (GameAimsHead(look) || (mode != kModeOnFoot && mode != kModeHanging)) return StickFrom(dx, dy);
    StickOff();
    if (!dx && !dy && !g_turn_stick) return;  // a turn the stick gave last frame still has to be taken back
    double k = kRadiansPerCount * (g_mouse_sensitivity / 100.0);
    int32_t pitch = int32_t(std::lround(dy * k * kTurn / (2 * kPi)));  // the mouse forward looks up
    if (g_mouse_invert_y) pitch = -pitch;
    if (mode == kModeHanging && !body) {
        // letting go of a ladder or a ledge is a jump still hanging (+0x5FDC 1, +0x5FB8 5): the stick only pitches
        // there, a turn of the head then would be left on it, the view off the body once it lands
        int32_t turn = action != kActionJump ? int32_t(std::lround(-dx * k * kTurn / (2 * kPi))) : 0;  // to the right is a falling angle
        if (turn) AddLook(player, 0x3C0, turn, 0x490, 0x494);
        if (pitch) AddLook(player, 0x3B0, pitch, 0x4A8, 0x4AC);
        return;
    }
    if (!body) return;
    // in a jump the stick turns nothing, the mouse only pitches
    double a = action != kActionJump ? -dx * k : 0;  // the mouse to the right turns right (a falling angle)
    a -= TurnAlreadyMade(player);  // the stick's turn, see SetTurnStick
    if (a) {
        TurnBody(player, a);
        g_mouse_turned = true;
    }
    SetTurnStick(player, action != kActionJump ? dx : 0);
    if (pitch) {
        AddLook(player, 0x3B0, pitch, 0x4A8, 0x4AC);  // as far as the stick reaches
        g_mouse_pitched = true;
    }
}

// around 0x64220 (look_trace.cpp): the head turned by the cutscene's mouse look, saved to be put back
bool KbmSceneBegin(uint32_t player, std::array<float, 12>& saved) {
    if (!player || (!g_scene_yaw && !g_scene_pitch)) return false;
    uint32_t head = player + 0x3D0;
    if (!Unit(head) || !Unit(head + 0x10) || !Unit(head + 0x20)) return false;
    for (int i = 0; i < 12; i++) saved[size_t(i)] = GetF(head + (i / 3) * 0x10 + (i % 3) * 4);
    // pitch about the head's own right: up and forward lean into each other
    double c = std::cos(g_scene_pitch), s = std::sin(g_scene_pitch);
    for (int j = 0; j < 3; j++) {
        double u = saved[size_t(3 + j)], f = saved[size_t(6 + j)];
        SetF(head + 0x10 + j * 4, float(u * c - f * s));
        SetF(head + 0x20 + j * 4, float(f * c + u * s));
    }
    // yaw about the body's up, as the player turns on foot
    double cy = std::cos(g_scene_yaw), sy = std::sin(g_scene_yaw);
    for (uint32_t row = 0; row < 3; row++) TurnRow(head + row * 0x10, cy, sy);
    return true;
}

void KbmSceneEnd(uint32_t player, const std::array<float, 12>& saved) {
    uint32_t head = player + 0x3D0;
    for (int i = 0; i < 12; i++) SetF(head + (i / 3) * 0x10 + (i % 3) * 4, saved[size_t(i)]);
}

// GameInfo::window: raw mouse moves come to the window as WM_INPUT
void KbmWindow(void* hwnd) {
    g_hwnd = static_cast<HWND>(hwnd);
    RAWINPUTDEVICE rid{0x01, 0x02, 0, static_cast<HWND>(hwnd)};  // generic desktop, mouse
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
}

// window thread, from MenuMessage
void KbmMessage(uint32_t msg, intptr_t lp) {
    if (msg != WM_INPUT) return;
    RAWINPUT ri;
    UINT size = sizeof(ri);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) == UINT(-1))
        return;
    if (ri.header.dwType != RIM_TYPEMOUSE) return;
    if ((ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL) && (g_captured || g_pointer))
        g_wheel += int16_t(ri.data.mouse.usButtonData);
    if ((ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
    if (std::abs(ri.data.mouse.lLastX) + std::abs(ri.data.mouse.lLastY) > 3 && Active()) game::GlyphsNoteDevice(true);
    if (!g_captured) return;
    g_dx += ri.data.mouse.lLastX;
    g_dy += ri.data.mouse.lLastY;
}

// The menus or play: the menus' keys apply in the title's menus and wherever play has stopped putting its view on
// the player (0x64220 not run lately: the pause menu, the screens it opens, loading); play's keys elsewhere. In the
// menus play's keys still press their actions, but not with a key the menus use.
// a list the pointer knows waiting counts too: GAME OVER comes up while play's view still draws
bool InMenus() { return game::TitleMenu() || NowMs() - g_view_ms.load() > 150 || game::MenuListWaiting(); }

// which of A, B, X, Y, Black, White, the left and the right trigger (0-7) the BUTTONS setting puts an action bit
// (8-15) on now, from the table of the player the keyboard's controller is
int ButtonFor(int bit) {
    static const uint8_t kFirst[8] = {10, 9, 8, 11, 13, 12, 14, 15};  // the first setting's
    uint32_t table = 0x2A8C79;
    for (uint32_t p = 0; p < 4; p++)
        if (kernel::g_base[0x2A8C75 + p] == 0) {
            table = 0x2A8C79 + p * 0x21;
            break;
        }
    uint8_t t[8];
    uint32_t seen = 0;
    for (int i = 0; i < 8; i++) {
        t[i] = kernel::g_base[table + 0x18 + i];
        if (t[i] >= 8 && t[i] < 16) seen |= 1u << t[i];
    }
    const uint8_t* use = seen == 0xFF00 ? t : kFirst;  // not set up yet: the first setting
    for (int i = 0; i < 8; i++)
        if (use[i] == bit) return i;
    return -1;
}

// the pointer in the game's 640x448 interface layer (recomp_menu.cpp draws in the same): as high as the picture,
// 448 rows with the letterbox cropped or the 480 row frame with the layer from row 16, in the middle
bool PointerInLayer(float& gx, float& gy) {
    HWND hwnd = g_hwnd;
    POINT p;
    RECT rc;
    if (!hwnd || !GetCursorPos(&p) || !ScreenToClient(hwnd, &p) || !GetClientRect(hwnd, &rc)) return false;
    float w = float(rc.right - rc.left), h = float(rc.bottom - rc.top);
    if (w <= 0 || h <= 0) return false;
    float rows = game::g_crop_letterbox ? 448.0f : 480.0f;
    float s = std::min(w / 640.0f, h / rows);
    float x0 = (w - 640.0f * s) * 0.5f, y0 = (h - rows * s) * 0.5f + (game::g_crop_letterbox ? 0.0f : 16.0f * s);
    gx = (float(p.x) - x0) / s;
    gy = (float(p.y) - y0) / s;
    return true;
}

// glyphs.cpp: the first key of what a button does now (A B X Y Black White LT RT, 0-7), and of the menus'
int KbmKeyForButton(int button) {
    if (button < 0 || button > 7) return 0;
    int bit = -1;
    for (int b = 8; b < 16; b++)
        if (ButtonFor(b) == button) bit = b;
    std::lock_guard lock(g_lock);
    for (int i = 0; i < kFirstMenuControl; i++)
        if (kInfo[i].press == Press::Action && kInfo[i].bit == bit)
            for (uint8_t vk : g_keys[size_t(i)])
                if (vk) return vk;
    return 0;
}
// glyphs.cpp: the first key of a pad bit's control (the d-pad, Start, Back, the sticks' clicks: Guard, Crouch)
int KbmKeyForPadBit(int bit) {
    std::lock_guard lock(g_lock);
    for (int i = 0; i < kFirstMenuControl; i++)
        if (kInfo[i].press == Press::Action && kInfo[i].bit == bit)
            for (uint8_t vk : g_keys[size_t(i)])
                if (vk) return vk;
    return 0;
}
int KbmMenuKey(bool confirm) {
    std::lock_guard lock(g_lock);
    for (uint8_t vk : g_keys[size_t(confirm ? kMenuConfirm : kMenuCancel)])
        if (vk) return vk;
    return 0;
}

// from MenuPad, the menu closed
void KbmPad(int port, input::Pad& pad, bool menu_open) {
    if (port != 0 || !game::g_kbm) return;
    pad.connected = true;  // the keyboard is controller 1 when no controller is
    if (menu_open || !Active()) return;
    std::array<Keys, kControls> keys;
    {
        std::lock_guard lock(g_lock);
        keys = g_keys;
    }
    bool menus = InMenus();
    // a key held when the menus give way to play or back (Escape closing the pause menu) means nothing on the other
    // side until it is let go: else it pauses again at once
    static int last_menus = -1;
    static std::array<bool, 256> stale{};
    if (int(menus) != last_menus) {
        LOGI("keyboard: the %s keys", menus ? "menus'" : "play's");
        if (last_menus >= 0)
            for (int vk = 1; vk < 256; vk++) stale[size_t(vk)] = Down(vk);
        last_menus = menus;
    }
    for (int vk = 1; vk < 256; vk++)
        if (stale[size_t(vk)] && !Down(vk)) stale[size_t(vk)] = false;
    // the keys the menus use, which play's controls give up there; the mouse's buttons too, with mouse_in_menus
    std::array<bool, 256> menu_key{};
    bool mouse = menus && game::g_mouse_menus;
    if (menus)
        for (int i = kFirstMenuControl; i < kControls; i++)
            for (uint8_t vk : keys[size_t(i)]) menu_key[vk] = vk != 0;
    if (mouse) menu_key[VK_LBUTTON] = menu_key[VK_RBUTTON] = true;
    bool held[kControls] = {};
    bool any = false;
    for (int i = 0; i < kControls; i++) {
        bool menu_control = i >= kFirstMenuControl;
        if (menu_control && !menus) continue;
        // a held key keeps moving the player across the change (through a loading screen); only presses wait
        bool press = kInfo[i].press != Press::Stick;
        for (uint8_t vk : keys[size_t(i)])
            if (vk && !(press && stale[vk]) && Down(vk)) {
                any = true;
                if (menu_control || !menu_key[vk]) held[i] = true;
            }
    }
    if (any || Down(VK_LBUTTON) || Down(VK_RBUTTON)) game::GlyphsNoteDevice(true);
    if (g_wait_release) {
        if (any) return;
        g_wait_release = false;
    }
    // the mouse as the right stick, where the game drives the view (an axis it moves replaces the controller's)
    if (int32_t x = g_stick_x.load()) pad.rx = int16_t(std::clamp(x * 128, -32768, 32767));
    if (int32_t y = g_stick_y.load()) pad.ry = int16_t(std::clamp(y * 128, -32768, 32767));
    int lx = (held[kMoveRight] ? 1 : 0) - (held[kMoveLeft] ? 1 : 0);
    int ly = (held[kMoveForward] ? 1 : 0) - (held[kMoveBack] ? 1 : 0);
    if (lx || ly) {
        double scale = lx && ly ? 0.7071 : 1.0;  // diagonals as far as straight
        pad.lx = int16_t(std::lround(lx * scale * 32767));
        pad.ly = int16_t(std::lround(ly * scale * 32767));
    }
    for (int i = 0; i < kControls; i++) {
        if (!held[i]) continue;
        const ControlInfo& c = kInfo[i];
        switch (c.press) {
        case Press::Stick: break;
        case Press::Action:
            if (c.bit < 8) pad.buttons |= uint16_t(1u << c.bit);
            else if (int b = ButtonFor(c.bit); b >= 0) pad.analog[b] = 0xFF;
            break;
        case Press::MenuA:
            pad.analog[0] = 0xFF;
            if (game::TitleMenu()) pad.buttons |= 1u << 4;  // the title's screens take Start as well (PRESS START)
            break;
        case Press::MenuB: pad.analog[1] = 0xFF; break;
        case Press::MenuDpad: pad.buttons |= uint16_t(1u << c.bit); break;
        }
    }
    // the mouse in the menus: the buttons as A and B, each wheel notch a press of the d-pad, up or down, held for one
    // poll and let go for the next, so the game sees each
    static int wheel_held = 0;  // the d-pad bit held this poll, +1
    if (!mouse) {
        g_wheel = 0;
        wheel_held = 0;
        return;
    }
    // the pointer over one of the lists the port knows moves its cursor there, and a click on an entry chooses it;
    // elsewhere the left button is A wherever it is
    bool left = !stale[VK_LBUTTON] && Down(VK_LBUTTON);
    static bool left_was = false;
    bool click = left && !left_was;
    left_was = left;
    float gx = 0, gy = 0;
    bool over = PointerInLayer(gx, gy);
    game::MenuMouse m = game::MenuMouseStep(over, gx, gy, click);
    if (m.known) {
        if (m.a) {
            pad.analog[0] = 0xFF;
            if (game::TitleMenu()) pad.buttons |= 1u << 4;
        }
        if (m.dpad) pad.buttons |= uint16_t(1u << (m.dpad - 1));
    } else if (left) {
        pad.analog[0] = 0xFF;
        if (game::TitleMenu()) pad.buttons |= 1u << 4;
    }
    if (!stale[VK_RBUTTON] && Down(VK_RBUTTON)) pad.analog[1] = 0xFF;
    if (m.dpad) {
        // the pointer's move this poll; the wheel waits
    } else if (wheel_held) {
        wheel_held = 0;  // let go
    } else if (int32_t w = g_wheel.load(); std::abs(w) >= WHEEL_DELTA) {
        int up = w > 0;
        g_wheel -= up ? WHEEL_DELTA : -WHEEL_DELTA;
        wheel_held = 1 + (up ? 0 : 1);
        pad.buttons |= uint16_t(1u << (wheel_held - 1));
        game::MenuWheelPress();
    }
    if (std::abs(g_wheel.load()) > 4 * WHEEL_DELTA) g_wheel = 0;  // a fast spin does not run on
}

// each frame from MenuUi: the mouse is the game's while its window is in front and the menu is closed, held in
// the window and its moves taken
bool KbmFrame(bool menu_open) {
    static bool was_open = false;
    if (was_open && !menu_open) g_wait_release = true;
    was_open = menu_open;
    HWND hwnd = g_hwnd;
    // over the game's lists the port knows, with mouse_in_menus, the pointer is shown and moves over them (KbmPad),
    // still kept in the window; elsewhere (a loading screen, a menu it does not know) it stays hidden
    bool pointer = !menu_open && Active() && game::g_mouse_menus && InMenus() && game::KnownMenuUp();
    bool capture = !menu_open && Active() && !pointer;
    g_pointer = pointer;
    static RECT clipped{};
    static bool clipping = false;
    if (capture || pointer) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
        if (!clipping || std::memcmp(&rc, &clipped, sizeof(rc))) ClipCursor(&rc);
        clipped = rc;
        clipping = true;
    } else if (clipping) {
        ClipCursor(nullptr);
        clipping = false;
    }
    if (!capture) g_dx = g_dy = 0;
    g_captured = capture;
    return capture;
}

bool KbmRebinding() { return g_rebinding >= 0; }
bool KbmPointer() { return g_pointer && game::PointerAwake(); }  // MenuUi shows the pointer, unless asleep
// MenuUi, the cursor shown or hidden: the window's thread told to set it again (the frame's SetCursor, on another
// thread, takes effect there only at the mouse's next move), a few frames so it sees the frame's choice
void KbmRefreshCursor() {
    HWND hwnd = g_hwnd;
    POINT p;
    RECT rc;
    if (!hwnd || !GetCursorPos(&p) || !ScreenToClient(hwnd, &p) || !GetClientRect(hwnd, &rc) || !PtInRect(&rc, p))
        return;
    PostMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}
bool KbmPointerAsleep() { return g_pointer && !game::PointerAwake(); }  // over a list, hidden till the mouse moves

// the RECOMP SETTINGS screen's and the menu's: the controls, a key for one waited for
int KbmControlCount() { return kControls; }
const char* KbmControlName(int i) { return i >= 0 && i < kControls ? kInfo[i].name : ""; }
bool KbmControlForMenus(int i) { return i >= kFirstMenuControl; }
std::string KbmControlKeys(int i) {
    std::lock_guard lock(g_lock);
    return i >= 0 && i < kControls ? KeysText(g_keys[size_t(i)]) : std::string();
}
int KbmRebindingControl() { return g_rebinding; }
void KbmStartRebind(int i) {
    if (i < 0 || i >= kControls) return;
    g_rebinding = i;
    for (int vk = 1; vk < 256; vk++) g_was[size_t(vk)] = Down(vk);  // what is down now (the click itself) binds nothing
}
void KbmCancelRebind() { g_rebinding = -1; }
void KbmResetControls() {
    std::lock_guard lock(g_lock);
    for (int i = 0; i < kControls; i++) g_keys[size_t(i)] = kInfo[i].keys;
    g_rebinding = -1;
    g_menu_dirty = true;
}
// render thread, each frame: the first key or mouse button pressed since the wait began is the control's; Delete
// leaves it without any. True when the wait ended.
bool KbmPollRebind() {
    if (g_rebinding < 0) return false;
    for (int vk = 1; vk < 256; vk++) {
        bool now = Down(vk);
        bool pressed = now && !g_was[size_t(vk)];
        g_was[size_t(vk)] = now;
        if (!pressed) continue;
        if (vk == VK_DELETE) {
            std::lock_guard lock(g_lock);
            g_keys[size_t(g_rebinding)] = Keys{};
        } else if (Bindable(vk)) {
            std::lock_guard lock(g_lock);
            g_keys[size_t(g_rebinding)] = Keys{uint8_t(vk)};
        } else {
            continue;
        }
        g_rebinding = -1;
        g_menu_dirty = true;
        g_wait_release = true;  // the key just bound does not press its control too
        return true;
    }
    return false;
}

// the menu's section
void KbmSection() {
    if (!ImGui::CollapsingHeader("Keyboard and mouse")) return;
    if (ImGui::Checkbox("Enabled", &g_kbm)) g_menu_dirty = true;
    int sens = int(g_mouse_sensitivity);
    if (ImGui::SliderInt("Mouse sensitivity", &sens, 10, 400, "%d%%")) {
        g_mouse_sensitivity = uint32_t(sens);
        g_menu_dirty = true;
    }
    if (ImGui::Checkbox("Invert mouse Y", &g_mouse_invert_y)) g_menu_dirty = true;
    if (ImGui::Checkbox("Mouse in the menus", &g_mouse_menus)) g_menu_dirty = true;
    ImGui::SameLine();
    ImGui::TextDisabled("(left button confirms, right goes back, wheel moves)");
    KbmPollRebind();
    std::array<Keys, kControls> keys;
    {
        std::lock_guard lock(g_lock);
        keys = g_keys;
    }
    ImGui::TextDisabled("Click a control, then press its key or mouse button (Delete clears it).");
    if (ImGui::BeginTable("controls", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        for (int i = 0; i < kControls; i++) {
            if (i == 0 || i == kFirstMenuControl) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled(i == 0 ? "Play" : "Menus");
                ImGui::TableNextColumn();
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(kInfo[i].name);
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            std::string text = g_rebinding == i ? "Press a key..." : KeysText(keys[size_t(i)]);
            if (ImGui::Button(text.c_str(), ImVec2(-FLT_MIN, 0)) && g_rebinding < 0) KbmStartRebind(i);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Reset controls")) KbmResetControls();
}

// GameInfo::load and save: the [controls] table, each control a key name or a list of up to three
void ControlsLoad(const void* table) {
    const toml::table& t = *static_cast<const toml::table*>(table);
    const toml::table* c = t["controls"].as_table();
    if (!c) return;
    auto read = [](const toml::node& n) {
        Keys k{};
        int used = 0;
        auto take = [&](const toml::node& e) {
            if (auto s = e.value<std::string>(); s && used < kKeysPerControl)
                if (uint8_t vk = FromName(*s)) k[size_t(used++)] = vk;
        };
        if (const toml::array* a = n.as_array()) {
            for (const toml::node& e : *a) take(e);
        } else {
            take(n);
        }
        return k;
    };
    std::lock_guard lock(g_lock);
    // a file from before the actions: each button's keys go to the action it had on the first BUTTONS setting
    for (const OldControl& o : kOld)
        if (const toml::node* n = c->get(o.key); n && !c->get(kInfo[o.now].key)) g_keys[size_t(o.now)] = read(*n);
    for (int i = 0; i < kControls; i++)
        if (const toml::node* n = c->get(kInfo[i].key)) g_keys[size_t(i)] = read(*n);  // an empty list unbinds
}

void ControlsSave(void* table) {
    toml::table& t = *static_cast<toml::table*>(table);
    toml::table c;
    std::lock_guard lock(g_lock);
    for (int i = 0; i < kControls; i++) {
        toml::array a;
        for (uint8_t vk : g_keys[size_t(i)])
            if (vk) a.push_back(Name(vk));
        c.insert(kInfo[i].key, std::move(a));
    }
    t.insert("controls", std::move(c));
}
}  // namespace game
