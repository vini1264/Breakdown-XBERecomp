#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "app/app.h"
#include "gpu/backend.h"
#include "xdk/hle.h"

using namespace kernel;

namespace game {
// settings file: widescreen = true fills a wider window with more of the scene, the interface kept at its shape
bool g_widescreen = true;
extern bool g_crop_letterbox;  // letterbox.cpp

// Widescreen, anamorphic: the game still draws its 640x480 frame, the 3D view in it wider by the window's shape
// over the picture's (Hor+, the height's view kept), and the frame is shown stretched as much. The 2D layer is
// drawn narrower by the same amount and comes out at its own shape, in the middle as on a 4:3 screen.
// The picture: 448 rows with the letterbox cropped (10:7), the whole 4:3 frame without.
// a full motion video (XMV) playing: drawn as a 4:3 quad straight in clip space, it is shown unstretched
bool g_movie = false;

// The title's menus: their pictures end at the 4:3 frame's edges, with pieces parked past them (panels waiting to
// slide in), so the frame is shown at 4:3 between black bars there: from the title's task MT_TITLE being made
// (0x11D100) until play puts its view camera on the player (0x64220, look_trace.cpp). The pause menu belongs to play
// and stays wide. The projections are remade with the stretch as they come (0x191E00 and the others go on to
// 0x191D30, 0x191A10).
std::atomic<bool> g_title_menu{false};

void NoteView() { g_title_menu = false; }

bool TitleMenu() { return g_title_menu; }

float WideStretch() {
    if (!g_widescreen || g_movie || TitleMenu()) return 1.0f;
    RECT rc{};
    if (!GetClientRect(static_cast<HWND>(app::Window()), &rc) || rc.bottom <= rc.top) return 1.0f;
    float window = float(rc.right - rc.left) / float(rc.bottom - rc.top);
    float picture = g_crop_letterbox ? 640.0f / 448.0f : 4.0f / 3.0f;
    return std::max(1.0f, window / picture);
}

// What widescreen stretches the frame by in play, the menus' and movies' 4:3 aside: the targets are rendered that
// much larger, so the stretched picture keeps a texel per screen pixel across (and is shrunk to fit down)
void ApplyRenderBoost() {
    float k = 1.0f;
    RECT rc{};
    if (g_widescreen && GetClientRect(static_cast<HWND>(app::Window()), &rc) && rc.bottom > rc.top) {
        float window = float(rc.right - rc.left) / float(rc.bottom - rc.top);
        float picture = g_crop_letterbox ? 640.0f / 448.0f : 4.0f / 3.0f;
        k = std::max(1.0f, window / picture);
    }
    gpu::SetRenderBoost(k);
}

// The frame shown k times wider than 4:3. The display takes 16:9 for the frame when the output is widescreen (the
// console is told so, for titles that draw anamorphic), but Breakdown draws 4:3 whatever it is told: k is made
// relative to the shape the display assumes.
void ShowFrameWider(float k) {
    float assumed = app::Widescreen() ? 16.0f / 9.0f : 4.0f / 3.0f;
    gpu::SetDisplayStretch(k * (4.0f / 3.0f) / assumed);
}

void ApplyLetterbox();  // letterbox.cpp

// game info's init: the crop, and the frame at 4:3 until the first projections are made
void InitDisplay() {
    ApplyLetterbox();
    ShowFrameWider(1.0f);
}
}  // namespace game

// The 2D layer. 0x191D30 makes the screen's orthographic projection 0x4355F0 (0 to 640 across, 448 down) after every
// projection change, then 0x191A10 derives the interface's from it: 0x435570 (transposed, the HUD and menus put it
// under their elements' transforms, 0x191830) and 0x4356B0. They are made from a narrower one here: x scaled about
// the middle by 1 / stretch. 0x4355F0 itself and its transpose 0x4356F0, which the full screen effects (0x1A6CFC)
// draw with, are put back so those still cover the whole frame.
namespace {
constexpr uint32_t kScreenOrtho = 0x4355F0;
constexpr uint32_t kScreenOrthoTransposed = 0x4356F0;
float g_layer_k = 1.0f;  // the stretch the projections in use were made for
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00191A10);
X86_FUNC(sub_00191A10) {
    float k = game::WideStretch();
    g_layer_k = k;
    game::ShowFrameWider(k);
    if (k <= 1.0f) {
        __imp__sub_00191A10(ctx, base);
        return;
    }
    float m[16], narrow[16];
    std::memcpy(m, base + kScreenOrtho, sizeof(m));
    std::memcpy(narrow, m, sizeof(m));
    for (int r = 0; r < 4; r++) narrow[r * 4] /= k;  // the x column: x' = x / k, 320 stays the middle
    std::memcpy(base + kScreenOrtho, narrow, sizeof(m));
    __imp__sub_00191A10(ctx, base);
    std::memcpy(base + kScreenOrtho, m, sizeof(m));
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) t[c * 4 + r] = m[r * 4 + c];
    std::memcpy(base + kScreenOrthoTransposed, t, sizeof(t));
}

X86_EXTERN_FUNC(__imp__sub_0011D100);
X86_FUNC(sub_0011D100) {
    game::g_title_menu = true;
    __imp__sub_0011D100(ctx, base);
}

// 0x191DC0 (cdecl: fov down in the game's angle units, aspect, near, far), a camera object's projection
// (0x13EB3C). A screen's aspect widens with the window; square ones (0x275A8, 0x187340) draw into textures.
X86_EXTERN_FUNC(__imp__sub_00191DC0);
X86_FUNC(sub_00191DC0) {
    uint32_t arg = ctx.esp + 8;
    float aspect;
    std::memcpy(&aspect, base + arg, 4);
    if (aspect > 1.2f) {
        aspect *= game::WideStretch();
        std::memcpy(base + arg, &aspect, 4);
    }
    __imp__sub_00191DC0(ctx, base);
}

// 0x191E70 (cdecl: left, right, bottom, top, near, far), a camera object's orthographic projection (0x13EBD0): the
// menus are drawn with one, 640 by 448 about the middle. A screen's shape is widened about its middle (not in the
// title's menus, TitleMenu).
X86_EXTERN_FUNC(__imp__sub_00191E70);
X86_FUNC(sub_00191E70) {
    uint32_t arg = ctx.esp + 4;
    float v[4];  // left, right, bottom, top
    std::memcpy(v, base + arg, sizeof(v));
    float w = v[1] - v[0], h = v[3] - v[2];
    if (h != 0.0f && std::abs(w / h) > 1.2f) {
        float k = game::WideStretch(), mid = (v[0] + v[1]) * 0.5f;
        v[0] = mid - (mid - v[0]) * k;
        v[1] = mid + (v[1] - mid) * k;
        std::memcpy(base + arg, v, 2 * sizeof(float));
    }
    __imp__sub_00191E70(ctx, base);
}

// The movie player 0x277038: 0x188EB0 starts the opened video, 0x189740 stops and closes it. Both are reached only by
// the tail jumps of their wrappers, 0x17F840 and 0x17F830, which the recompiler keeps as one function each, so those
// are hooked. The frame is shown at its own shape in between; after it, the stretch the projections in use were
// made for.
X86_EXTERN_FUNC(__imp__sub_0017F840);
X86_FUNC(sub_0017F840) {
    game::g_movie = true;
    game::ShowFrameWider(1.0f);
    __imp__sub_0017F840(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0017F830);
X86_FUNC(sub_0017F830) {
    __imp__sub_0017F830(ctx, base);
    game::g_movie = false;
    game::ShowFrameWider(g_layer_k);
}

// A 2D sprite's transform reaches the vertex shader (c6 to c11, c6 to c9 its world times the interface projection,
// made narrower above) through the transform object 0x4398F0: 0x196690 and 0x196230 upload it from this + 0x90, after
// 0x1918D0, 0x191380 or the sprite objects (0x192740, 0x1928F0) put it there. A sprite as wide as the whole frame is a
// picture of it, not interface: the loading screen draws the last frame over itself that way, which narrowed shrinks
// into the middle with the 3D view still wide around it. Such a sprite (its -1..1 quad centred, c6 reaching both edges
// of the narrowed frame) is uploaded with its x row widened back, the matrix put back after.
namespace {
constexpr uint32_t kTransformMatrix = 0x90;

bool WholeFrame(const float* x, float k) {
    float reach = std::abs(x[0]) + std::abs(x[1]);
    return std::abs(x[3]) < 0.05f && std::abs(x[2]) < 0.001f && std::abs(reach - 1.0f / k) < 0.02f;
}

void UploadTransform(X86Context& ctx, uint8_t* base, X86Func* orig) {
    float k = g_layer_k;
    uint32_t m = ctx.ecx + kTransformMatrix;
    float x[4];
    std::memcpy(x, base + m, sizeof(x));
    if (k <= 1.0f || !WholeFrame(x, k)) {
        orig(ctx, base);
        return;
    }
    float wide[4];
    for (int i = 0; i < 4; i++) wide[i] = x[i] * k;
    std::memcpy(base + m, wide, sizeof(wide));
    orig(ctx, base);
    std::memcpy(base + m, x, sizeof(x));
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00196690);
X86_FUNC(sub_00196690) {
    UploadTransform(ctx, base, __imp__sub_00196690);
}

X86_EXTERN_FUNC(__imp__sub_00196230);
X86_FUNC(sub_00196230) {
    UploadTransform(ctx, base, __imp__sub_00196230);
}

// 0x138B70 draws the damage overlay: a red vignette (a ring texture over four quadrants, solid bands around it) in
// screen pixels, reaching past the edges as it fades, through 0x191230 under the interface projection 0x4356B0. Made
// narrower above, the ring lands inside the frame and the 3D view on both sides is left under the solid red; it
// belongs to the whole frame like the picture it tints, so it is drawn under 0x4356B0 widened back for that call.
X86_EXTERN_FUNC(__imp__sub_00138B70);
X86_FUNC(sub_00138B70) {
    constexpr uint32_t kInterfaceOrtho = 0x4356B0;
    float k = g_layer_k;
    if (k <= 1.0f) {
        __imp__sub_00138B70(ctx, base);
        return;
    }
    float m[16], wide[16];
    std::memcpy(m, base + kInterfaceOrtho, sizeof(m));
    std::memcpy(wide, m, sizeof(m));
    for (int r = 0; r < 4; r++) wide[r * 4] *= k;  // the x column back to the whole frame
    std::memcpy(base + kInterfaceOrtho, wide, sizeof(wide));
    __imp__sub_00138B70(ctx, base);
    std::memcpy(base + kInterfaceOrtho, m, sizeof(m));
}
