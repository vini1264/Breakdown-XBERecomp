// Keyboard and mouse glyphs: the game's button pictures drawn again as the keys and mouse buttons bound to what
// each button does, swapped in while the keyboard or the mouse was used last and back when the controller is. With
// the controller the original Xbox's White and Black show as the LB and RB.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace game {
extern bool g_kbm;               // keyboard_mouse.cpp
int KbmKeyForButton(int button);  // keyboard_mouse.cpp: A B X Y Black White LT RT (0-7), the first key, 0 none
int KbmKeyForPadBit(int bit);     // keyboard_mouse.cpp: the d-pad, Start, Back, the sticks' clicks (0-7)
int KbmMenuKey(bool confirm);     // keyboard_mouse.cpp
}  // namespace game

namespace {

using Clock = std::chrono::steady_clock;

// ---- pictures ----

struct Rgba {
    uint8_t r = 0, g = 0, b = 0, a = 0;
};

struct Picture {
    int w = 0, h = 0;
    std::vector<Rgba> px;
    Rgba& at(int x, int y) { return px[size_t(y) * w + x]; }
};

// over: src drawn on dst with its alpha
void Over(Rgba& d, Rgba s) {
    if (s.a == 0) return;
    float a = s.a / 255.0f, da = d.a / 255.0f;
    float oa = a + da * (1 - a);
    if (oa <= 0) return;
    auto mix = [&](uint8_t sc, uint8_t dc) { return uint8_t(std::lround((sc * a + dc * da * (1 - a)) / oa)); };
    d = {mix(s.r, d.r), mix(s.g, d.g), mix(s.b, d.b), uint8_t(std::lround(oa * 255))};
}

// coverage of a rounded rectangle at a pixel's middle, 4x4 samples
float RoundRect(float x, float y, float x0, float y0, float x1, float y1, float r) {
    int in = 0;
    for (int sy = 0; sy < 4; sy++)
        for (int sx = 0; sx < 4; sx++) {
            float px = x + (sx + 0.5f) / 4, py = y + (sy + 0.5f) / 4;
            if (px < x0 || px > x1 || py < y0 || py > y1) continue;
            float cx = std::clamp(px, x0 + r, x1 - r), cy = std::clamp(py, y0 + r, y1 - r);
            float dx = px - cx, dy = py - cy;
            if (dx * dx + dy * dy <= r * r) in++;
        }
    return in / 16.0f;
}

void FillRoundRect(Picture& p, float x0, float y0, float x1, float y1, float r, const std::function<Rgba(float, float)>& col) {
    for (int y = std::max(0, int(y0)); y < std::min(p.h, int(std::ceil(y1))); y++)
        for (int x = std::max(0, int(x0)); x < std::min(p.w, int(std::ceil(x1))); x++) {
            float c = RoundRect(float(x), float(y), x0, y0, x1, y1, r);
            if (c <= 0) continue;
            Rgba s = col(float(x), float(y));
            s.a = uint8_t(s.a * c);
            Over(p.at(x, y), s);
        }
}

// text from ImGui's atlas (the label font of recomp_menu.cpp, else the first), fitted into the box and centred
ImFont* LabelFont() {
    ImGuiIO& io = ImGui::GetIO();
    for (ImFont* f : io.Fonts->Fonts)
        if (f->FontSize >= 40) return f;
    return io.Fonts->Fonts.empty() ? nullptr : io.Fonts->Fonts[0];
}

void Text(Picture& p, const std::string& s, float x0, float y0, float x1, float y1, Rgba col) {
    ImFont* f = LabelFont();
    ImGuiIO& io = ImGui::GetIO();
    unsigned char* atlas = nullptr;
    int aw = 0, ah = 0;
    io.Fonts->GetTexDataAsRGBA32(&atlas, &aw, &ah);
    if (!f || !atlas || s.empty()) return;
    const uint32_t* tex = reinterpret_cast<const uint32_t*>(atlas);
    // the string's extent at the font's size: the advances across, the capitals' height up
    float width = 0, top = 1e9f, bottom = -1e9f;
    for (char c : s) {
        const ImFontGlyph* g = f->FindGlyph(ImWchar(c));
        if (!g) continue;
        width += g->AdvanceX;
        if (g->Visible) top = std::min(top, g->Y0), bottom = std::max(bottom, g->Y1);
    }
    if (width <= 0 || bottom <= top) return;
    float bw = x1 - x0, bh = y1 - y0;
    float k = std::min(bw / width, bh / (bottom - top));
    float ox = x0 + (bw - width * k) / 2, oy = y0 + (bh - (bottom - top) * k) / 2 - top * k;
    float pen = 0;
    for (char c : s) {
        const ImFontGlyph* g = f->FindGlyph(ImWchar(c));
        if (!g) continue;
        if (g->Visible) {
            float gx0 = ox + (pen + g->X0) * k, gy0 = oy + g->Y0 * k, gx1 = ox + (pen + g->X1) * k, gy1 = oy + g->Y1 * k;
            for (int y = std::max(0, int(gy0)); y < std::min(p.h, int(std::ceil(gy1))); y++)
                for (int x = std::max(0, int(gx0)); x < std::min(p.w, int(std::ceil(gx1))); x++) {
                    // the pixel's area in the glyph, sampled 3x3 from the atlas
                    float sum = 0;
                    for (int sy = 0; sy < 3; sy++)
                        for (int sx = 0; sx < 3; sx++) {
                            float u = ((x + (sx + 0.5f) / 3) - gx0) / (gx1 - gx0), v = ((y + (sy + 0.5f) / 3) - gy0) / (gy1 - gy0);
                            if (u < 0 || u > 1 || v < 0 || v > 1) continue;
                            int tx = std::clamp(int((g->U0 + (g->U1 - g->U0) * u) * aw), 0, aw - 1);
                            int ty = std::clamp(int((g->V0 + (g->V1 - g->V0) * v) * ah), 0, ah - 1);
                            sum += float(tex[size_t(ty) * aw + tx] >> 24) / 255.0f;
                        }
                    Rgba s = col;
                    s.a = uint8_t(col.a * std::min(1.0f, sum / 9));
                    Over(p.at(x, y), s);
                }
        }
        pen += g->AdvanceX;
    }
}

// a key: a light cap with a dark rim and its name
void DrawKey(Picture& p, float x0, float y0, float x1, float y1, const std::string& label) {
    float r = std::min(x1 - x0, y1 - y0) * 0.22f;
    FillRoundRect(p, x0, y0, x1, y1, r, [](float, float) { return Rgba{25, 25, 25, 255}; });
    float b = std::max(1.0f, (y1 - y0) * 0.08f);
    FillRoundRect(p, x0 + b, y0 + b, x1 - b, y1 - b * 1.8f, r * 0.8f, [&](float, float y) {
        float t = (y - y0) / (y1 - y0);
        uint8_t v = uint8_t(235 - 60 * t);
        return Rgba{v, v, v, 255};
    });
    float pad = (x1 - x0) * 0.12f;
    float th = (y1 - y0) * (label.size() > 1 ? 0.36f : 0.5f);
    float cy = (y0 + y1 - b) / 2;
    Text(p, label, x0 + pad, cy - th / 2, x1 - pad, cy + th / 2, Rgba{20, 20, 20, 255});
}

// a mouse, a button lit: 1 left, 2 right, 3 the wheel, 0 none (moving it)
void DrawMouse(Picture& p, float x0, float y0, float x1, float y1, int button) {
    float w = x1 - x0, h = y1 - y0;
    float mw = std::min(w, h * 0.7f), mx0 = x0 + (w - mw) / 2, mx1 = mx0 + mw;
    float r = mw * 0.45f;
    FillRoundRect(p, mx0, y0, mx1, y1, r, [](float, float) { return Rgba{25, 25, 25, 255}; });
    float b = std::max(1.0f, mw * 0.09f);
    FillRoundRect(p, mx0 + b, y0 + b, mx1 - b, y1 - b, r - b, [](float, float) { return Rgba{220, 220, 220, 255}; });
    float split = y0 + h * 0.45f, mid = (mx0 + mx1) / 2;
    Rgba lit{230, 70, 30, 255}, line{25, 25, 25, 255};
    for (int y = std::max(0, int(y0)); y < std::min(p.h, int(std::ceil(y1))); y++)
        for (int x = std::max(0, int(mx0)); x < std::min(p.w, int(std::ceil(mx1))); x++) {
            float cx = x + 0.5f, cy = y + 0.5f;
            if (RoundRect(float(x), float(y), mx0 + b, y0 + b, mx1 - b, y1 - b, r - b) < 0.5f) continue;
            bool top = cy < split;
            if (top && ((button == 1 && cx < mid) || (button == 2 && cx > mid))) Over(p.at(x, y), lit);
            if (std::abs(cy - split) < b * 0.5f || (top && std::abs(cx - mid) < b * 0.5f)) Over(p.at(x, y), line);
        }
    if (button == 3 || button == 0) {
        float ww = mw * 0.16f, wh = h * 0.2f;
        FillRoundRect(p, mid - ww / 2, y0 + h * 0.12f, mid + ww / 2, y0 + h * 0.12f + wh, ww / 2,
                      [&](float, float) { return button == 3 ? lit : Rgba{90, 90, 90, 255}; });
    }
    if (button == 0) {  // moving: arrows each side
        Rgba a{240, 240, 240, 255};
        float ay = (y0 + y1) / 2, as = std::max(2.0f, w * 0.1f);
        for (int s = -1; s <= 1; s += 2) {
            float tip = s < 0 ? x0 : x1, base = tip - s * as * 1.6f;
            for (int y = int(ay - as); y <= int(ay + as); y++)
                for (int x = int(std::min(tip, base)); x <= int(std::max(tip, base)); x++) {
                    if (x < 0 || y < 0 || x >= p.w || y >= p.h) continue;
                    float t = (x + 0.5f - base) / (tip - base);
                    if (t < 0 || t > 1 || std::abs(y + 0.5f - ay) > as * (1 - t)) continue;
                    Over(p.at(x, y), a);
                }
        }
    }
}

// what a key looks like: its name in capitals, short; a mouse button drawn
std::string KeyLabel(int vk) {
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, char(vk));
    switch (vk) {
    case VK_SPACE: return "SPACE";
    case VK_RETURN: return "ENTER";
    case VK_ESCAPE: return "ESC";
    case VK_TAB: return "TAB";
    case VK_BACK: return "BKSP";
    case VK_LSHIFT: case VK_RSHIFT: case VK_SHIFT: return "SHIFT";
    case VK_LCONTROL: case VK_RCONTROL: case VK_CONTROL: return "CTRL";
    case VK_LMENU: case VK_RMENU: case VK_MENU: return "ALT";
    case VK_CAPITAL: return "CAPS";
    case VK_UP: return "UP";
    case VK_DOWN: return "DN";
    case VK_LEFT: return "LT";
    case VK_RIGHT: return "RT";
    case VK_INSERT: return "INS";
    case VK_DELETE: return "DEL";
    case VK_HOME: return "HOME";
    case VK_END: return "END";
    case VK_PRIOR: return "PGUP";
    case VK_NEXT: return "PGDN";
    case VK_XBUTTON1: return "M4";
    case VK_XBUTTON2: return "M5";
    case VK_OEM_1: return ";";
    case VK_OEM_PLUS: return "=";
    case VK_OEM_COMMA: return ",";
    case VK_OEM_MINUS: return "-";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2: return "/";
    case VK_OEM_3: return "`";
    case VK_OEM_4: return "[";
    case VK_OEM_5: return "\\";
    case VK_OEM_6: return "]";
    case VK_OEM_7: return "'";
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "N" + std::to_string(vk - VK_NUMPAD0);
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    return "?";
}

void DrawBinding(Picture& p, float x0, float y0, float x1, float y1, int vk) {
    if (vk == VK_LBUTTON) return DrawMouse(p, x0, y0, x1, y1, 1);
    if (vk == VK_RBUTTON) return DrawMouse(p, x0, y0, x1, y1, 2);
    if (vk == VK_MBUTTON) return DrawMouse(p, x0, y0, x1, y1, 3);
    float w = x1 - x0, h = y1 - y0;
    std::string label = vk ? KeyLabel(vk) : "-";
    // a long name gets a wider key than a letter's square one
    float kw = label.size() > 2 ? w : std::min(w, h), kh = label.size() > 2 ? std::min(h, w * 0.75f) : kw;
    float kx = x0 + (w - kw) / 2, ky = y0 + (h - kh) / 2;
    DrawKey(p, kx, ky, kx + kw, ky + kh, label);
}

// the left stick: W over A S D
void DrawWasd(Picture& p, float x0, float y0, float x1, float y1) {
    float w = x1 - x0, h = y1 - y0;
    float k = std::min(w / 3.1f, h / 2.1f), gap = k * 0.05f;
    float ox = x0 + (w - 3 * k - 2 * gap) / 2, oy = y0 + (h - 2 * k - gap) / 2;
    DrawKey(p, ox + k + gap, oy, ox + 2 * k + gap, oy + k, "W");
    const char* row[] = {"A", "S", "D"};
    for (int i = 0; i < 3; i++) DrawKey(p, ox + i * (k + gap), oy + k + gap, ox + i * (k + gap) + k, oy + 2 * k + gap, row[i]);
}

// a shoulder button of today's controllers: a dark bar, rounded, its name in white (White is LB there, Black RB)
void DrawBumper(Picture& p, float x0, float y0, float x1, float y1, const char* label) {
    float w = x1 - x0, h = y1 - y0;
    float bh = std::min(h, w * 0.58f), by = y0 + (h - bh) / 2;
    float r = bh * 0.45f;
    FillRoundRect(p, x0, by, x1, by + bh, r, [](float, float) { return Rgba{15, 15, 15, 255}; });
    float b = std::max(1.0f, bh * 0.1f);
    FillRoundRect(p, x0 + b, by + b, x1 - b, by + bh - b, r - b, [&](float, float y) {
        float t = (y - by) / bh;
        uint8_t v = uint8_t(95 - 55 * t);
        return Rgba{v, v, v, 255};
    });
    float th = bh * 0.5f;
    Text(p, label, x0 + w * 0.18f, by + (bh - th) / 2, x1 - w * 0.18f, by + (bh + th) / 2, Rgba{240, 240, 240, 255});
}

// ---- the textures ----

enum class Kind { Button, PadBit, Wasd, MouseMove, MenuConfirm, MenuCancel };
struct Cell {
    int x0, y0, x1, y1;  // inclusive
    Kind kind;
    int button = 0;  // A B X Y Black White LT RT; for PadBit the pad's bit (6 the left stick's click, 7 the right's)
};

enum class Format { P8, Dxt5 };

struct Texture {
    const char* file;
    const char* name;  // an .ast's picture; for base.pak its TIM2's offset
    uint32_t offset;
    Format format;
    int w, h;
    std::vector<Cell> cells;
    // read from the file
    bool ready = false;
    std::vector<uint8_t> original;  // as in memory: swizzled indices, or the DXT5 blocks
    std::vector<Rgba> palette;
    Picture picture;
    // the keyboard's set, made on the render thread when the keys change
    std::vector<uint8_t> keys, old_keys;  // the keys' set, and the one before the keys last changed
    std::vector<uint8_t> pad;             // the controller's: White and Black as LB and RB, else the game's
    uint32_t keys_for = 0;
    // where it is: guest addresses; keys, old_keys and places under the lock (the scan reads them)
    std::mutex lock;
    std::vector<uint32_t> places;
};

Texture g_textures[] = {
    // base.pak: the prompts' face buttons; with the keys, the guides' right and left triggers where the trigger was
    {"D:\\romdata\\common\\base.pak", nullptr, 0x8C3040, Format::P8, 64, 128,
     {{0, 0, 29, 29, Kind::Button, 0}, {31, 0, 60, 29, Kind::Button, 3}, {0, 31, 29, 60, Kind::Button, 1},
      {31, 31, 60, 60, Kind::Button, 2}, {23, 82, 42, 110, Kind::Button, 7}, {43, 82, 62, 110, Kind::Button, 6}}},
    // the prompts' White and Black; and, with the keys, the guides' sticks (where the sticks' pieces were, which
    // the guides then do not use, see GuideParts): the left one moved, the right one, the right and left clicked
    {"D:\\romdata\\common\\base.pak", nullptr, 0x8C5540, Format::P8, 64, 128,
     {{0, 96, 30, 126, Kind::Button, 5}, {32, 96, 62, 126, Kind::Button, 4}, {0, 0, 42, 30, Kind::Wasd},
      {0, 31, 42, 61, Kind::MouseMove}, {0, 62, 31, 93, Kind::PadBit, 7}, {32, 62, 63, 93, Kind::PadBit, 6}}},
    // the training's and SKILLS' combos: the sticks pressed in (Guard, Crouch), the triggers, A, B, Black, Y
    {"D:\\romdata\\common\\base.pak", nullptr, 0xA29C40, Format::P8, 128, 64,
     {{0, 0, 26, 26, Kind::PadBit, 6}, {28, 0, 54, 26, Kind::PadBit, 7}, {57, 3, 82, 23, Kind::Button, 6},
      {85, 3, 110, 23, Kind::Button, 7}, {0, 29, 25, 54, Kind::Button, 0}, {28, 29, 53, 54, Kind::Button, 1},
      {57, 29, 82, 54, Kind::Button, 4}, {84, 29, 109, 54, Kind::Button, 3}}},
    // the menus' footers: the pause menu's and the title's A and B
    {"D:\\romdata\\common\\r_PauseMain_USA.ast", "Paused_BTTN_ICN", 0, Format::Dxt5, 64, 32,
     {{0, 0, 25, 25, Kind::MenuConfirm}, {27, 0, 52, 25, Kind::MenuCancel}}},
    {"D:\\romdata\\common\\r_BD00_USA.ast", "AB", 0, Format::Dxt5, 64, 32,
     {{1, 0, 24, 25, Kind::MenuConfirm}, {26, 0, 49, 25, Kind::MenuCancel}}},
};
constexpr int kTextureCount = int(sizeof(g_textures) / sizeof(g_textures[0]));

uint32_t U32(const std::vector<uint8_t>& f, size_t o) {
    return o + 4 <= f.size() ? uint32_t(f[o] | f[o + 1] << 8 | f[o + 2] << 16 | uint32_t(f[o + 3]) << 24) : 0u;
}

// the Xbox's swizzle: x and y bits interleaved from the lowest, x first, while each lasts
uint32_t Swizzle(int x, int y, int w, int h) {
    uint32_t o = 0;
    int sh = 0;
    for (int ww = w, hh = h; ww > 1 || hh > 1;) {
        if (ww > 1) o |= uint32_t(x & 1) << sh++, x >>= 1, ww >>= 1;
        if (hh > 1) o |= uint32_t(y & 1) << sh++, y >>= 1, hh >>= 1;
    }
    return o;
}

void DecodeDxt5(const uint8_t* b, Picture& p) {
    auto c565 = [](uint16_t v) { return Rgba{uint8_t((v >> 11 & 31) * 255 / 31), uint8_t((v >> 5 & 63) * 255 / 63), uint8_t((v & 31) * 255 / 31), 255}; };
    for (int by = 0; by < p.h; by += 4)
        for (int bx = 0; bx < p.w; bx += 4, b += 16) {
            int a[8] = {b[0], b[1]};
            if (a[0] > a[1])
                for (int i = 0; i < 6; i++) a[2 + i] = ((6 - i) * a[0] + (i + 1) * a[1]) / 7;
            else {
                for (int i = 0; i < 4; i++) a[2 + i] = ((4 - i) * a[0] + (i + 1) * a[1]) / 5;
                a[6] = 0, a[7] = 255;
            }
            uint64_t ab = 0;
            for (int i = 0; i < 6; i++) ab |= uint64_t(b[2 + i]) << (8 * i);
            Rgba c[4] = {c565(uint16_t(b[8] | b[9] << 8)), c565(uint16_t(b[10] | b[11] << 8))};
            c[2] = {uint8_t((2 * c[0].r + c[1].r) / 3), uint8_t((2 * c[0].g + c[1].g) / 3), uint8_t((2 * c[0].b + c[1].b) / 3), 255};
            c[3] = {uint8_t((c[0].r + 2 * c[1].r) / 3), uint8_t((c[0].g + 2 * c[1].g) / 3), uint8_t((c[0].b + 2 * c[1].b) / 3), 255};
            uint32_t cb = uint32_t(b[12] | b[13] << 8 | b[14] << 16 | uint32_t(b[15]) << 24);
            for (int i = 0; i < 16; i++) {
                Rgba px = c[cb >> (2 * i) & 3];
                px.a = uint8_t(a[ab >> (3 * i) & 7]);
                p.at(bx + i % 4, by + i / 4) = px;
            }
        }
}

uint16_t To565(float r, float g, float b) {
    auto q = [](float v, int max) { return int(std::clamp(std::lround(v / 255.0f * max), 0L, long(max))); };
    return uint16_t(q(r, 31) << 11 | q(g, 63) << 5 | q(b, 31));
}

// DXT5: the colours along the line between the block's darkest and lightest visible texels, the alpha in eight
// steps between its least and most
void EncodeDxt5(const Picture& p, std::vector<uint8_t>& out) {
    out.assign(size_t(p.w / 4) * (p.h / 4) * 16, 0);
    uint8_t* b = out.data();
    for (int by = 0; by < p.h; by += 4)
        for (int bx = 0; bx < p.w; bx += 4, b += 16) {
            Rgba t[16];
            for (int i = 0; i < 16; i++) t[i] = p.px[size_t(by + i / 4) * p.w + bx + i % 4];
            int lo = 255, hi = 0;
            for (auto& c : t) lo = std::min(lo, int(c.a)), hi = std::max(hi, int(c.a));
            int a[8] = {hi, lo};
            if (hi > lo)
                for (int i = 0; i < 6; i++) a[2 + i] = ((6 - i) * a[0] + (i + 1) * a[1]) / 7;
            else
                for (int i = 2; i < 8; i++) a[i] = hi;
            uint64_t ab = 0;
            for (int i = 0; i < 16; i++) {
                int best = 0;
                for (int k = 1; k < 8; k++)
                    if (std::abs(a[k] - t[i].a) < std::abs(a[best] - t[i].a)) best = k;
                ab |= uint64_t(best) << (3 * i);
            }
            b[0] = uint8_t(hi), b[1] = uint8_t(lo);
            for (int i = 0; i < 6; i++) b[2 + i] = uint8_t(ab >> (8 * i));
            // the colour line: the visible texels' extremes by brightness
            int dark = -1, light = -1;
            float dl = 1e9f, ll = -1;
            for (int i = 0; i < 16; i++) {
                if (t[i].a < 16) continue;
                float l = t[i].r * 0.3f + t[i].g * 0.59f + t[i].b * 0.11f;
                if (l < dl) dl = l, dark = i;
                if (l > ll) ll = l, light = i;
            }
            if (dark < 0) dark = light = 0;
            uint16_t c0 = To565(t[light].r, t[light].g, t[light].b), c1 = To565(t[dark].r, t[dark].g, t[dark].b);
            if (c0 < c1) std::swap(c0, c1);
            if (c0 == c1 && c0 > 0) c1 = uint16_t(c0 - 1);  // four colours, never the three with transparency
            auto rgb = [](uint16_t v) { return Rgba{uint8_t((v >> 11 & 31) * 255 / 31), uint8_t((v >> 5 & 63) * 255 / 63), uint8_t((v & 31) * 255 / 31), 255}; };
            Rgba c[4] = {rgb(c0), rgb(c1)};
            c[2] = {uint8_t((2 * c[0].r + c[1].r) / 3), uint8_t((2 * c[0].g + c[1].g) / 3), uint8_t((2 * c[0].b + c[1].b) / 3), 255};
            c[3] = {uint8_t((c[0].r + 2 * c[1].r) / 3), uint8_t((c[0].g + 2 * c[1].g) / 3), uint8_t((c[0].b + 2 * c[1].b) / 3), 255};
            uint32_t cb = 0;
            for (int i = 0; i < 16; i++) {
                int best = 0, bd = INT32_MAX;
                for (int k = 0; k < 4; k++) {
                    int d = (c[k].r - t[i].r) * (c[k].r - t[i].r) + (c[k].g - t[i].g) * (c[k].g - t[i].g) +
                            (c[k].b - t[i].b) * (c[k].b - t[i].b);
                    if (d < bd) bd = d, best = k;
                }
                cb |= uint32_t(best) << (2 * i);
            }
            b[8] = uint8_t(c0), b[9] = uint8_t(c0 >> 8), b[10] = uint8_t(c1), b[11] = uint8_t(c1 >> 8);
            for (int i = 0; i < 4; i++) b[12 + i] = uint8_t(cb >> (8 * i));
        }
}

// the nearest of the texture's 256 colours, its alpha weighed as much as the colour
uint8_t Nearest(const std::vector<Rgba>& pal, Rgba c) {
    int best = 0;
    long bd = LONG_MAX;
    for (size_t i = 0; i < pal.size(); i++) {
        const Rgba& p = pal[i];
        long da = long(p.a) - c.a;
        long d = 3 * da * da;
        if (c.a > 16) {
            long dr = long(p.r) - c.r, dg = long(p.g) - c.g, db = long(p.b) - c.b;
            d += (dr * dr * 3 + dg * dg * 4 + db * db * 2) * c.a / 255;
        }
        if (d < bd) bd = d, best = int(i);
    }
    return uint8_t(best);
}

bool ReadTexture(Texture& t) {
    std::vector<uint8_t> f;
    if (!kernel::ReadGameFile(t.file, f)) return false;
    size_t pix = 0, bytes = size_t(t.w) * t.h;
    if (t.format == Format::P8) {
        // a TIM2 whose picture header follows the 0x80 byte file header: sizes at +0, the format at +0x13
        size_t o = t.offset;
        if (o + 0x100 > f.size() || std::memcmp(f.data() + o, "TIM2", 4) != 0) return false;
        size_t p = o + 0x80;
        uint32_t clut = U32(f, p + 4), image = U32(f, p + 8);
        uint16_t header = uint16_t(f[p + 12] | f[p + 13] << 8);
        int w = f[p + 0x14] | f[p + 0x15] << 8, h = f[p + 0x16] | f[p + 0x17] << 8;
        if (f[p + 0x13] != 5 || w != t.w || h != t.h || image != bytes || clut < 1024) return false;
        pix = p + header;
        if (pix + image + 1024 > f.size()) return false;
        t.palette.resize(256);
        for (int i = 0; i < 256; i++) {
            const uint8_t* c = f.data() + pix + image + i * 4;
            t.palette[size_t(i)] = {c[2], c[1], c[0], c[3]};  // stored B G R A
        }
        t.original.assign(f.begin() + long(pix), f.begin() + long(pix + image));
        t.picture = {t.w, t.h, std::vector<Rgba>(bytes)};
        for (int y = 0; y < t.h; y++)
            for (int x = 0; x < t.w; x++) t.picture.at(x, y) = t.palette[t.original[Swizzle(x, y, t.w, t.h)]];
    } else {
        // an .ast: "ASPT", a count, the names' offsets, the pictures' offsets; the pixels at +0x100
        if (f.size() < 8 || std::memcmp(f.data(), "ASPT", 4) != 0) return false;
        uint32_t n = U32(f, 4);
        for (uint32_t i = 0; i < n && 8 + 8 * size_t(n) <= f.size(); i++) {
            size_t no = U32(f, 8 + 4 * i), po = U32(f, 8 + 4 * (n + i));
            if (no >= f.size() || po + 0x100 > f.size()) continue;
            if (std::string(reinterpret_cast<const char*>(f.data() + no), strnlen(reinterpret_cast<const char*>(f.data() + no), f.size() - no)) != t.name) continue;
            int w = f[po + 0x94] | f[po + 0x95] << 8, h = f[po + 0x96] | f[po + 0x97] << 8;
            if (f[po + 0x93] != 0x0C || w != t.w || h != t.h || po + 0x100 + bytes > f.size()) return false;
            pix = po + 0x100;
            break;
        }
        if (!pix) return false;
        t.original.assign(f.begin() + long(pix), f.begin() + long(pix + bytes));
        t.picture = {t.w, t.h, std::vector<Rgba>(bytes)};
        DecodeDxt5(t.original.data(), t.picture);
    }
    t.ready = true;
    return true;
}

std::vector<uint8_t> Encode(Texture& t, const Picture& p) {
    std::vector<uint8_t> out;
    if (t.format == Format::P8) {
        out.assign(t.original.size(), 0);
        for (int y = 0; y < t.h; y++)
            for (int x = 0; x < t.w; x++) out[Swizzle(x, y, t.w, t.h)] = Nearest(t.palette, p.px[size_t(y) * p.w + x]);
    } else {
        EncodeDxt5(p, out);
    }
    return out;
}

// the controller's set: the game's, with White and Black drawn as the LB and RB they are on today's controllers
void MakePad(Texture& t) {
    Picture p = t.picture;
    bool any = false;
    for (const Cell& c : t.cells) {
        if (c.kind != Kind::Button || (c.button != 4 && c.button != 5)) continue;
        for (int y = c.y0; y <= c.y1; y++)
            for (int x = c.x0; x <= c.x1; x++) p.at(x, y) = {};
        DrawBumper(p, float(c.x0), float(c.y0), float(c.x1 + 1), float(c.y1 + 1), c.button == 5 ? "LB" : "RB");
        any = true;
    }
    t.pad = any ? Encode(t, p) : t.original;
}

// the keys' set for a texture: its picture with each cell cleared and drawn again
void MakeKeys(Texture& t) {
    Picture p = t.picture;
    for (const Cell& c : t.cells) {
        for (int y = c.y0; y <= c.y1; y++)
            for (int x = c.x0; x <= c.x1; x++) p.at(x, y) = {};
        float x0 = float(c.x0), y0 = float(c.y0), x1 = float(c.x1 + 1), y1 = float(c.y1 + 1);
        switch (c.kind) {
        case Kind::Button: DrawBinding(p, x0, y0, x1, y1, game::KbmKeyForButton(c.button)); break;
        case Kind::PadBit: DrawBinding(p, x0, y0, x1, y1, game::KbmKeyForPadBit(c.button)); break;
        case Kind::Wasd: DrawWasd(p, x0, y0, x1, y1); break;
        case Kind::MouseMove: DrawMouse(p, x0 + 2, y0 + 1, x1 - 2, y1 - 1, 0); break;
        case Kind::MenuConfirm: DrawBinding(p, x0, y0, x1, y1, game::KbmMenuKey(true)); break;
        case Kind::MenuCancel: DrawBinding(p, x0, y0, x1, y1, game::KbmMenuKey(false)); break;
        }
    }
    std::vector<uint8_t> keys = Encode(t, p);
    std::lock_guard lock(t.lock);
    t.old_keys = std::move(t.keys);
    t.keys = std::move(keys);
}

// what the keys' set depends on: every binding a cell shows
uint32_t KeysStamp() {
    uint32_t h = 2166136261u;
    auto mix = [&](uint32_t v) { h = (h ^ v) * 16777619u; };
    for (int b = 0; b < 8; b++) mix(uint32_t(game::KbmKeyForButton(b)));
    for (int b = 6; b < 8; b++) mix(uint32_t(game::KbmKeyForPadBit(b)));
    mix(uint32_t(game::KbmMenuKey(true)));
    mix(uint32_t(game::KbmMenuKey(false)));
    return h | 1;
}

// ---- finding them in memory: the 64 MB of physical memory textures live in, looked through off the game's
// threads every few seconds for a texture not placed yet or lost ----

std::atomic<bool> g_scanning{false};

void Scan() {
    uint8_t* mem = kernel::g_base + mem::kContiguousBase;
    const size_t size = mem::kPhysicalSize;
    for (Texture& t : g_textures) {
        if (!t.ready) continue;
        {
            std::lock_guard lock(t.lock);
            if (!t.places.empty()) continue;
        }
        std::vector<uint32_t> found;
        std::vector<uint8_t> keys;
        {
            std::lock_guard lock(t.lock);
            keys = t.keys;
        }
        const std::vector<uint8_t>* sets[3] = {&t.original, &keys, &t.pad};
        for (int s = 0; s < 3; s++) {
            if (s == 2 && t.pad == t.original) continue;
            const std::vector<uint8_t>& want = *sets[s];
            if (want.size() < 64) continue;
            auto searcher = std::boyer_moore_horspool_searcher(want.begin(), want.begin() + 64);
            const uint8_t* at = mem;
            const uint8_t* end = mem + size;
            while (true) {
                const uint8_t* hit = std::search(at, end, searcher);
                if (hit == end) break;
                size_t o = size_t(hit - mem);
                if (o + want.size() <= size && std::memcmp(hit, want.data(), want.size()) == 0)
                    found.push_back(uint32_t(mem::kContiguousBase + o));
                at = hit + 1;
            }
        }
        if (!found.empty()) {
            LOGI("glyphs: %s %s at %08X%s", t.file, t.name ? t.name : "", found[0], found.size() > 1 ? " and more" : "");
            std::lock_guard lock(t.lock);
            t.places = std::move(found);
        }
    }
}

std::atomic<int> g_device{-1};  // 0 the controller, 1 the keyboard and mouse, -1 not yet known

// ---- the guides' sticks and triggers ----
//
// The guides (MT_GUIDE, the prompts shown in play: "move", "crouch", "fire") are put together from parts, each a
// copy of the HUD layout's pieces (0x1292F0: TXET elements of 0x54 bytes, x y at +4 +8, the texels u v w h at
// +0x14..+0x20, the scale at +0x24 +0x28). A stick is its body, its cap and its letter, a trigger two pieces and a
// letter: one picture each in the keys' set can't tell L from R or a move from a click, so with the keys each such
// part shows the one cell drawn for it (above) and hides the rest; with the controller it is put back.

struct ElemWant {
    int index;
    float u, v, w, h;  // the original's texels, to know the part
    bool hide;
    float nu, nv, nw, nh, dx;  // the keys': the texels and a move right
    float x = -1;              // or a place across, unmirrored (the triggers)
    float dy = 0;              // and a move down
    bool keep = false;         // the texels kept, only moved (the down arrow, out from over the keys)
};

struct PartWant {
    int id, elements;
    std::vector<ElemWant> e;
};

const PartWant kParts[] = {
    // 0: the left stick moved (arrows 1-4 kept, the way lit), 1: the right
    {0, 7, {{0, 0, 19, 43, 33, false, 0, 0, 43, 31, 0}, {2, 0, 72, 23, 10, false, 0, 0, 0, 0, 0, -1, 23, true},
            {5, 0, 0, 33, 19, true}, {6, 13, 101, 10, 11, true}}},
    {1, 7, {{0, 0, 19, 43, 33, false, 0, 31, 43, 31, 0}, {2, 0, 72, 23, 10, false, 0, 0, 0, 0, 0, -1, 23, true},
            {5, 0, 0, 33, 19, true}, {6, 0, 101, 10, 11, true}}},
    // 2: the right stick clicked (Crouch), 3: the left (Guard)
    {2, 3, {{0, 0, 19, 43, 33, false, 0, 62, 32, 32, 5.5f}, {1, 0, 0, 33, 19, true}, {2, 0, 101, 10, 11, true}}},
    {3, 3, {{0, 0, 19, 43, 33, false, 32, 62, 32, 32, 5.5f}, {1, 0, 0, 33, 19, true}, {2, 13, 101, 10, 11, true}}},
    // 10: the right trigger, 11: the left
    {10, 3, {{0, 0, 52, 22, 25, true}, {1, 23, 82, 41, 29, false, 23, 82, 20, 29, 0, 312.5f}, {2, 0, 101, 10, 11, true}}},
    {11, 3, {{0, 0, 52, 22, 25, true}, {1, 23, 82, 41, 29, false, 43, 82, 20, 29, 0, 312.5f}, {2, 13, 101, 10, 11, true}}},
};

constexpr uint32_t kTxet = 0x54455854, kElem = 0x54;

struct Saved {
    float x, y, u, v, w, h, sx;
    uint32_t flags;  // +0x30: 6 on the right trigger's mirrored piece
};
struct LivePart {
    uint32_t obj;
    const PartWant* want;
    std::vector<Saved> orig, keys;  // per ElemWant
    bool keyed = false;
};
std::mutex g_parts_lock;
std::vector<LivePart> g_parts;

float F32(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::g_base + va, 4);
    return f;
}
void SetF32(uint32_t va, float f) { std::memcpy(kernel::g_base + va, &f, 4); }

uint32_t ElemAt(uint32_t obj, int i) { return kernel::R32(obj + 8) + uint32_t(i) * kElem; }

Saved Read(uint32_t e) {
    return {F32(e + 4), F32(e + 8), F32(e + 0x14), F32(e + 0x18), F32(e + 0x1C), F32(e + 0x20), F32(e + 0x24),
            kernel::R32(e + 0x30)};
}
void Write(uint32_t e, const Saved& s) {
    SetF32(e + 4, s.x);
    SetF32(e + 8, s.y);
    std::memcpy(kernel::g_base + e + 0x30, &s.flags, 4);
    SetF32(e + 0x14, s.u);
    SetF32(e + 0x18, s.v);
    SetF32(e + 0x1C, s.w);
    SetF32(e + 0x20, s.h);
    SetF32(e + 0x24, s.sx);
}
// the same picture, by its texels alone: where it sits, its scale and flags left out, as the game lays the guides
// out again when more than one shows, which once let a part go keyed or not and left it so when the device changed
bool SameTexels(const Saved& a, const Saved& b) { return a.u == b.u && a.v == b.v && a.w == b.w && a.h == b.h; }

// the part still there, each element showing one set or the other
bool Holds(const LivePart& p) {
    uint32_t start = kernel::R32(p.obj + 8), end = kernel::R32(p.obj + 0xC);
    if (end - start != uint32_t(p.want->elements) * kElem) return false;
    for (size_t k = 0; k < p.want->e.size(); k++) {
        uint32_t e = ElemAt(p.obj, p.want->e[k].index);
        if (kernel::R32(e) != kTxet) return false;
        Saved now = Read(e);
        if (!SameTexels(now, p.keys[k]) && !SameTexels(now, p.orig[k])) return false;
    }
    return true;
}

// the set wanted written, each element carried where the game has moved it since: the move from the set it shows
// now added to both sets, so a later change back lands in the same place
void Apply(LivePart& p, bool keys) {
    for (size_t k = 0; k < p.want->e.size(); k++) {
        uint32_t e = ElemAt(p.obj, p.want->e[k].index);
        Saved now = Read(e);
        bool as_keys = SameTexels(now, p.keys[k]), as_orig = SameTexels(now, p.orig[k]);
        // a part only moved by the keys (the down arrow) shows the same texels either way: the set last written
        const Saved& was = as_keys && as_orig ? (p.keyed ? p.keys[k] : p.orig[k]) : as_keys ? p.keys[k] : p.orig[k];
        float dx = now.x - was.x, dy = now.y - was.y;
        p.orig[k].x += dx, p.orig[k].y += dy;
        p.keys[k].x += dx, p.keys[k].y += dy;
        const Saved& want = keys ? p.keys[k] : p.orig[k];
        if (std::memcmp(&now, &want, sizeof(Saved)) != 0) Write(e, want);
    }
    p.keyed = keys;
}

}  // namespace

namespace game {
bool GlyphsKbm();
}

// 0x12939E, a HUD part just made (ebx, its id at [esp+0x20]): a guide's stick or trigger is kept, keyed at once
// when the keys are what was used last
void RsGuidePart(X86Context& ctx, uint8_t*) {
    uint32_t obj = ctx.ebx, id = kernel::R32(ctx.esp + 0x20);
    const PartWant* want = nullptr;
    for (const PartWant& w : kParts)
        if (uint32_t(w.id) == id) want = &w;
    if (!want || !obj) return;
    uint32_t start = kernel::R32(obj + 8), end = kernel::R32(obj + 0xC);
    if (end - start != uint32_t(want->elements) * kElem) return;
    LivePart p{obj, want, {}, {}, false};
    for (const ElemWant& w : want->e) {
        uint32_t e = ElemAt(obj, w.index);
        Saved s = Read(e);
        if (kernel::R32(e) != kTxet || s.u != w.u || s.v != w.v || s.w != w.w || s.h != w.h) return;  // another layout
        Saved k = s;
        if (w.hide) k.w = k.h = 0;
        else if (w.keep) k.y = s.y + w.dy;
        else {
            k.u = w.nu, k.v = w.nv, k.w = w.nw, k.h = w.nh;
            k.x = w.x >= 0 ? w.x : s.x + w.dx;
            k.sx = 1;
            k.flags = 0;
        }
        p.orig.push_back(s);
        p.keys.push_back(k);
    }
    if (game::GlyphsKbm()) Apply(p, true);
    std::lock_guard lock(g_parts_lock);
    for (auto it = g_parts.begin(); it != g_parts.end();)  // memory given again: an old one there let go
        it = it->obj == obj ? g_parts.erase(it) : it + 1;
    g_parts.push_back(std::move(p));
}

namespace {
// each frame: the parts kept made to match what was used last; those no longer there let go
void GuideParts(bool keys) {
    std::lock_guard lock(g_parts_lock);
    for (auto it = g_parts.begin(); it != g_parts.end();) {
        if (!Holds(*it)) {
            it = g_parts.erase(it);
            continue;
        }
        Apply(*it, keys);  // each frame: whatever the game laid over it put right again
        ++it;
    }
}

}  // namespace

namespace game {

// the last thing used: keys and mouse (KbmPad, KbmMessage) or the controller (MenuPad)
void GlyphsNoteDevice(bool kbm) { g_device = kbm ? 1 : 0; }
bool GlyphsKbm() { return g_kbm && g_device.load() == 1; }
bool GlyphsController() { return g_device.load() == 0; }  // recomp_menu.cpp: the pointer hidden

// MenuUi, each frame: the files read once, the scan started now and then, each texture given the set it should
// show
void GlyphsFrame() {
    static bool read = false;
    static Clock::time_point next_scan = Clock::now() + std::chrono::seconds(2);
    if (!read) {
        read = true;
        int n = 0;
        for (Texture& t : g_textures)
            if (ReadTexture(t)) {
                MakePad(t);
                n++;
            }
        LOGI("glyphs: %d of %d button pictures read", n, kTextureCount);
    }
    bool keys = GlyphsKbm();
    GuideParts(keys);
    uint32_t stamp = KeysStamp();
    for (Texture& t : g_textures) {
        if (!t.ready) continue;
        if (t.keys_for != stamp) {
            MakeKeys(t);
            t.keys_for = stamp;
        }
        std::lock_guard lock(t.lock);
        const std::vector<uint8_t>& want = keys ? t.keys : t.pad;
        size_t n = t.original.size();
        for (auto it = t.places.begin(); it != t.places.end();) {
            uint8_t* p = kernel::g_base + *it;
            // still the texture: the game's set, the keys', or the keys' from before they changed
            bool known = std::memcmp(p, t.original.data(), n) == 0 || std::memcmp(p, t.pad.data(), n) == 0 ||
                         (t.keys.size() == n && std::memcmp(p, t.keys.data(), n) == 0) ||
                         (t.old_keys.size() == n && std::memcmp(p, t.old_keys.data(), n) == 0);
            if (!known) {
                it = t.places.erase(it);
                continue;
            }
            if (want.size() == n && std::memcmp(p, want.data(), n) != 0) std::memcpy(p, want.data(), n);
            ++it;
        }
    }
    if (Clock::now() >= next_scan && !g_scanning.exchange(true)) {
        next_scan = Clock::now() + std::chrono::seconds(3);
        std::thread([] {
            Scan();
            g_scanning = false;
        }).detach();
    }
}

}  // namespace game
