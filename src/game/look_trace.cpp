// Diagnostic, for keyboard and mouse aiming: which state of the player's object changes with what the player does
// (standing, hanging from a ledge, climbing). The object the view camera follows (0x64220) is compared frame to
// frame over its first kWatch bytes; every two seconds the dwords that changed only a few times, holding small
// integers, are logged with their first and last value in the window.
#include <algorithm>
#include <string>
#include <cstdio>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include "xdk/hle.h"

using namespace kernel;

namespace game {
bool g_look_trace = false;  // the settings menu's Debug section, not saved
}  // namespace game

namespace {
constexpr uint32_t kWatch = 0x8000;  // bytes
constexpr uint32_t kWords = kWatch / 4;
std::mutex g_lock;
uint32_t g_object = 0;
std::array<uint32_t, kWords> g_first{}, g_last{};
std::array<uint16_t, kWords> g_changes{};
uint32_t g_frames = 0;
std::chrono::steady_clock::time_point g_since;


void Watch(uint32_t object) {
    std::lock_guard lock(g_lock);
    auto now = std::chrono::steady_clock::now();
    static std::array<uint32_t, kWords> cur;
    for (uint32_t i = 0; i < kWords; i++) cur[i] = R32(object + i * 4);
    if (object != g_object) {
        LOGI("look trace: following object %08X", object);
        g_object = object;
        g_first = g_last = cur;
        g_changes.fill(0);
        g_frames = 0;
        g_since = now;
        return;
    }
    for (uint32_t i = 0; i < kWords; i++)
        if (cur[i] != g_last[i]) g_changes[i]++;
    g_last = cur;
    g_frames++;
    if (now - g_since < std::chrono::seconds(2)) return;
    uint32_t changed = 0;
    for (uint32_t i = 0; i < kWords; i++) changed += g_first[i] != g_last[i];
    LOGI("look trace: object %08X, %u frames, %u dwords differ", object, g_frames, changed);
    // state-like: changed at most a few times, small integers on both sides (as 32 and as 16 bit halves)
    uint32_t shown = 0;
    for (uint32_t i = 0; i < kWords && shown < 150; i++) {
        if (g_first[i] == g_last[i] || g_changes[i] > 3) continue;
        int32_t a = int32_t(g_first[i]), b = int32_t(g_last[i]);
        auto small = [](int32_t v) {
            int16_t lo = int16_t(v & 0xFFFF), hi = int16_t(uint32_t(v) >> 16);
            return (v > -70000 && v < 70000) || (lo > -4096 && lo < 4096 && hi > -4096 && hi < 4096);
        };
        if (!small(a) || !small(b)) continue;
        shown++;
        LOGI("  +%04X: %08X -> %08X  int %d -> %d  (%u changes)", i * 4, g_first[i], g_last[i], a, b, g_changes[i]);
    }
    g_first = g_last;
    g_changes.fill(0);
    g_frames = 0;
    g_since = now;
}
}  // namespace

namespace game {
void KbmLook(uint32_t player);  // keyboard_mouse.cpp
void NoteView();                // widescreen.cpp
void KbmMelee(uint32_t player);  // keyboard_mouse.cpp
bool KbmSceneBegin(uint32_t player, std::array<float, 12>& saved);
void KbmSceneEnd(uint32_t player, const std::array<float, 12>& saved);
}  // namespace game

// with the look trace on, the scripts setting the head's angles (0x994D0 pitch, 0x99500 the second pitch, 0x99810
// turn, 0x99840 the second turn; cdecl, degrees as a float), a few times a second each
namespace {
void TraceSet(const char* what, uint32_t esp) {
    if (!game::g_look_trace) return;
    static std::array<uint32_t, 4> count{};
    static std::array<float, 4> last{};
    int i = what[0] - '0';
    float deg;
    std::memcpy(&deg, kernel::g_base + esp + 4, 4);
    if (++count[size_t(i)] % 10 != 1 && deg == last[size_t(i)]) return;
    last[size_t(i)] = deg;
    LOGI("head trace: script sets %s %.2f (call %u)", what + 1, deg, count[size_t(i)]);
}
}  // namespace
X86_EXTERN_FUNC(__imp__sub_000994D0);
X86_FUNC(sub_000994D0) { TraceSet("0pitch", ctx.esp), __imp__sub_000994D0(ctx, base); }
X86_EXTERN_FUNC(__imp__sub_00099500);
X86_FUNC(sub_00099500) { TraceSet("1pitch2", ctx.esp), __imp__sub_00099500(ctx, base); }
X86_EXTERN_FUNC(__imp__sub_00099810);
X86_FUNC(sub_00099810) { TraceSet("2turn", ctx.esp), __imp__sub_00099810(ctx, base); }
X86_EXTERN_FUNC(__imp__sub_00099840);
X86_FUNC(sub_00099840) { TraceSet("3turn2", ctx.esp), __imp__sub_00099840(ctx, base); }

// with the look trace on, what the scripts do with the sticks: 0x96CE0 (cdecl: native number) runs a script
// native from the table at 0x24B478 (each a thunk calling the native); after a native that reads a stick
// (0x87D80..0x89140) the next few natives are logged, each new run of them once
namespace {
uint32_t NativeOf(uint32_t thunk) {  // the native a thunk calls, if it starts with a call
    if (kernel::g_base[thunk] != 0xE8) return thunk;
    int32_t rel;
    std::memcpy(&rel, kernel::g_base + thunk + 1, 4);
    return thunk + 5 + uint32_t(rel);
}
std::mutex g_native_lock;
std::vector<std::string> g_native_runs;
std::string g_native_run;
int g_native_left = 0;
}  // namespace
X86_EXTERN_FUNC(__imp__sub_00096CE0);
X86_FUNC(sub_00096CE0) {
    if (game::g_look_trace) {
        uint32_t index = R32(ctx.esp + 4);
        if (index < 1839) {
            uint32_t native = NativeOf(R32(0x24B478 + index * 4));
            std::lock_guard lock(g_native_lock);
            bool stick = native >= 0x87D80 && native < 0x89140;
            char one[24];
            std::snprintf(one, sizeof(one), " %u:%05X", index, native);
            if (stick) {
                g_native_run = std::string("stick") + one + " ->";
                g_native_left = 8;
            } else if (g_native_left > 0) {
                g_native_run += one;
                if (--g_native_left == 0 && g_native_runs.size() < 60 &&
                    std::find(g_native_runs.begin(), g_native_runs.end(), g_native_run) == g_native_runs.end()) {
                    g_native_runs.push_back(g_native_run);
                    LOGI("native trace: %s", g_native_run.c_str());
                }
            }
        }
    }
    __imp__sub_00096CE0(ctx, base);
}

// 0x64220 (cdecl: the object the camera follows, the player in play) puts the view camera on it: the mouse turns
// the player first, so the camera this frame already looks the new way
X86_EXTERN_FUNC(__imp__sub_00064220);
X86_FUNC(sub_00064220) {
    uint32_t player = R32(ctx.esp + 4);
    game::NoteView();
    game::KbmMelee(player);
    game::KbmLook(player);
    if (game::g_look_trace) Watch(player);
    std::array<float, 12> saved;
    bool turned = game::KbmSceneBegin(player, saved);
    __imp__sub_00064220(ctx, base);
    if (turned) game::KbmSceneEnd(player, saved);
}


