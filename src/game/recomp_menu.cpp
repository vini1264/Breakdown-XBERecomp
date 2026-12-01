// RECOMP SETTINGS: the port's own settings reached from the game's menus.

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
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

// the renderers' ImGui backends (imgui_impl_dx12.h, _dx11.h, _vulkan.h), without the graphics headers they pull in
IMGUI_IMPL_API void ImGui_ImplDX12_InvalidateDeviceObjects();
IMGUI_IMPL_API bool ImGui_ImplDX12_CreateDeviceObjects();
IMGUI_IMPL_API void ImGui_ImplDX11_InvalidateDeviceObjects();
IMGUI_IMPL_API bool ImGui_ImplDX11_CreateDeviceObjects();
IMGUI_IMPL_API bool ImGui_ImplVulkan_CreateFontsTexture();

#include "app/app.h"
#include "audio/audio.h"
#include "core/input.h"
#include "xdk/hle.h"

namespace game {
extern bool g_fps60;            // frame_rate.cpp
extern uint32_t g_fov;          // fov.cpp
extern bool g_crop_letterbox;   // letterbox.cpp
extern bool g_widescreen;       // widescreen.cpp
extern bool g_free_melee_look;  // keyboard_mouse.cpp
extern bool g_kbm;
extern uint32_t g_mouse_sensitivity;
extern bool g_mouse_invert_y;
extern bool g_mouse_menus;
extern bool g_menu_dirty;  // menu.cpp
void ApplyFrameRate();     // frame_rate.cpp
// the pointer over the game's lists, for keyboard_mouse.cpp (which declares it the same)
struct MenuMouse {
    bool known = false;  // one of the lists it knows is up
    int dpad = 0;        // a d-pad bit to press this poll, +1
    bool a = false;      // A this poll
};
// glyphs.cpp
void GlyphsFrame();
bool GlyphsKbm();
bool GlyphsController();
// keyboard_mouse.cpp, the keys
int KbmMenuKey(bool confirm);
int KbmControlCount();
const char* KbmControlName(int i);
bool KbmControlForMenus(int i);
std::string KbmControlKeys(int i);
int KbmRebindingControl();
void KbmStartRebind(int i);
void KbmCancelRebind();
void KbmResetControls();
bool KbmPollRebind();
void ApplyLetterbox();     // letterbox.cpp
}  // namespace game

namespace {

using Clock = std::chrono::steady_clock;

// guest addresses
constexpr uint32_t kTitleCursor = 0x3EA597;  // byte, the title OPTIONS list's entry
constexpr uint32_t kTitleEntry = 4;          // SAVE SETTINGS in the tables, RECOMP SETTINGS here
constexpr uint32_t kPauseEntry = 4;          // the row drawn under SOUND SETTINGS
constexpr uint32_t kPauseCursorAt = 0x75;    // byte in the pause OPTIONS task
constexpr uint32_t kPlaySound = 0x23FF0;     // (bank, sound), cdecl
constexpr uint32_t kPauseSetHelp = 0x11D700;  // (message id) with the task in esi; a negative id clears it
constexpr uint32_t kTitleState = 0x11C140, kPauseState = 0x1262C0;

// the game's menu sounds, bank 0xB3
constexpr uint32_t kSoundBank = 0xB3;
constexpr uint32_t kSoundMove = 0x0E, kSoundSelect = 0x10, kSoundBack = 0x11;

enum From : int { kClosed = 0, kFromTitle = 1, kFromPause = 2, kFromExit = 3 };  // kFromExit: EXIT GAME's question
std::atomic<int> g_from{kClosed};
std::atomic<bool> g_wait_release{false};  // closed: the game gets no input until everything is let go
std::atomic<uint32_t> g_sound{0};         // to play from the guest thread, the next time a menu state runs
// just opened: the press that opened it is still down, and counts only once let go
std::atomic<bool> g_fresh_pad{false}, g_fresh_mouse{false};
std::atomic<int64_t> g_opened_at{0};

// what the menu states were last seen doing, for the overlay
std::atomic<int64_t> g_title_seen{0}, g_pause_seen{0};  // steady clock, ms
std::atomic<int> g_title_cursor{-1}, g_pause_cursor{-1};
// the title's main menu (0x11C4C0, its cursor at 0x3EA594) and the pause menu's list (0x127090, its task's +0x70)
std::atomic<int64_t> g_title_main_seen{0}, g_pause_main_seen{0};
// the title main menu's EXIT GAME, a fifth entry of ours: chosen with the game's cursor left on EXTRAS (3)
std::atomic<bool> g_exit_chosen{false};
std::atomic<int64_t> g_exit_seen{0};
// after a move of ours the state's next run reads no input, as the game's own moves give a frame to 0x11C6C0: the
// press is still in the pad then and would move again
std::atomic<int> g_main_hold{0};
std::atomic<uint32_t> g_pause_task{0}, g_pause_main_task{0};

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
bool Recent(const std::atomic<int64_t>& t) { return NowMs() - t.load() < 120; }

uint8_t R8(uint32_t va) { return kernel::g_base[va]; }
void W8(uint32_t va, uint8_t v) { kernel::g_base[va] = v; }

void PlayPending(X86Context& ctx) {
    if (uint32_t s = g_sound.exchange(0)) kernel::CallGuest(ctx, kPlaySound, {kSoundBank, s - 1});
}
void QueueSound(uint32_t s) { g_sound = s + 1; }

void ResetScreen();  // the screen's state, below

void Open(From from, X86Context& ctx) {
    kernel::CallGuest(ctx, kPlaySound, {kSoundBank, kSoundSelect});
    g_fresh_pad = true;
    g_fresh_mouse = true;
    ResetScreen();
    g_opened_at = NowMs();
    g_from = from;
    if (from == kFromExit) LOGI("title: EXIT GAME asked");
    else LOGI("recomp settings: opened from the %s", from == kFromTitle ? "title" : "pause menu");
}

// ---- the game's pictures: letters and the footer, cut from r_PauseMain_USA.ast ----

struct Image {
    int w = 0, h = 0;
    std::vector<uint32_t> px;  // RGBA, as ImGui's atlas holds it
    explicit operator bool() const { return w > 0; }
};

// DXT5 (BC3), the format of every picture in the menus' .ast files
Image DecodeDxt5(const uint8_t* b, size_t size, int w, int h) {
    Image img;
    if (size_t(w / 4) * size_t(h / 4) * 16 > size) return img;
    img.w = w;
    img.h = h;
    img.px.assign(size_t(w) * h, 0);
    auto c565 = [](uint16_t v, uint32_t& r, uint32_t& g, uint32_t& bl) {
        r = (v >> 11 & 31) * 255 / 31;
        g = (v >> 5 & 63) * 255 / 63;
        bl = (v & 31) * 255 / 31;
    };
    for (int by = 0; by < h; by += 4)
        for (int bx = 0; bx < w; bx += 4, b += 16) {
            uint32_t a[8] = {b[0], b[1]};
            if (a[0] > a[1])
                for (int i = 0; i < 6; i++) a[2 + i] = ((6 - i) * a[0] + (i + 1) * a[1]) / 7;
            else {
                for (int i = 0; i < 4; i++) a[2 + i] = ((4 - i) * a[0] + (i + 1) * a[1]) / 5;
                a[6] = 0;
                a[7] = 255;
            }
            uint64_t abits = 0;
            for (int i = 0; i < 6; i++) abits |= uint64_t(b[2 + i]) << (8 * i);
            uint16_t c0 = uint16_t(b[8] | b[9] << 8), c1 = uint16_t(b[10] | b[11] << 8);
            uint32_t cbits = uint32_t(b[12] | b[13] << 8 | b[14] << 16 | uint32_t(b[15]) << 24);
            uint32_t r[4], g[4], bl[4];
            c565(c0, r[0], g[0], bl[0]);
            c565(c1, r[1], g[1], bl[1]);
            r[2] = (2 * r[0] + r[1]) / 3, g[2] = (2 * g[0] + g[1]) / 3, bl[2] = (2 * bl[0] + bl[1]) / 3;
            r[3] = (r[0] + 2 * r[1]) / 3, g[3] = (g[0] + 2 * g[1]) / 3, bl[3] = (bl[0] + 2 * bl[1]) / 3;
            for (int i = 0; i < 16; i++) {
                int x = bx + i % 4, y = by + i / 4;
                uint32_t c = cbits >> (2 * i) & 3, al = a[abits >> (3 * i) & 7];
                img.px[size_t(y) * w + x] = r[c] | g[c] << 8 | bl[c] << 16 | al << 24;
            }
        }
    return img;
}

// an .ast: "ASPT", a count, the names' offsets, the pictures' offsets; each picture a TIM2 header made for the Xbox,
// the size at +0x94, the format at +0x93 (0x0C DXT5), the image size at +0x88, the pixels at +0x100
struct Picture {
    size_t pixels = 0, bytes = 0;  // offsets in the file
    int w = 0, h = 0;
};

bool LocatePicture(const uint8_t* f, size_t size, const char* name, Picture& out) {
    auto u32 = [&](size_t o) { return o + 4 <= size ? uint32_t(f[o] | f[o + 1] << 8 | f[o + 2] << 16 | uint32_t(f[o + 3]) << 24) : 0u; };
    if (size < 8 || std::memcmp(f, "ASPT", 4) != 0) return false;
    uint32_t n = u32(4);
    if (n > 4096 || 8 + 8 * size_t(n) > size) return false;
    for (uint32_t i = 0; i < n; i++) {
        size_t no = u32(8 + 4 * i), po = u32(8 + 4 * (n + i));
        if (no >= size || po + 0x100 > size) continue;
        size_t len = strnlen(reinterpret_cast<const char*>(f + no), size - no);
        if (std::string(reinterpret_cast<const char*>(f + no), len) != name) continue;
        if (f[po + 0x93] != 0x0C) return false;
        out.w = f[po + 0x94] | f[po + 0x95] << 8;
        out.h = f[po + 0x96] | f[po + 0x97] << 8;
        out.pixels = po + 0x100;
        out.bytes = std::min<size_t>(u32(po + 0x88), size - out.pixels);
        return true;
    }
    return false;
}

Image FindPicture(const std::vector<uint8_t>& f, const char* name) {
    Picture p;
    if (!LocatePicture(f.data(), f.size(), name, p)) return {};
    return DecodeDxt5(f.data() + p.pixels, p.bytes, p.w, p.h);
}

void Blit(Image& dst, int dx, int dy, const Image& src, int sx, int sy, int w, int h) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (dx + x < dst.w && dy + y < dst.h && sx + x < src.w && sy + y < src.h)
                dst.px[size_t(dy + y) * dst.w + dx + x] = src.px[size_t(sy + y) * src.w + sx + x];
}

// "RECOMP SETTINGS" in the pause menu's letters: Paused_Moji01 holds its words in lines 13 texels apart, 11 high;
// the letters are taken from RESTART (R, E), CONTINUE (C, O), SAVE GAME (M), OPTIONS (P) and SOUND SETTINGS
Image ComposeLabel(const Image& moji) {
    struct Piece {
        int line, x0, x1;
    };
    const Piece word[] = {{3, 0, 11}, {3, 13, 23}, {0, 0, 11}, {0, 13, 24}, {2, 88, 102}, {4, 14, 25}};
    const Piece settings = {13, 76, 172};
    constexpr int kGap = 1, kSpace = 8, kHigh = 11;
    int w = 0;
    for (const Piece& p : word) w += p.x1 - p.x0 + 1 + kGap;
    w += kSpace - kGap + settings.x1 - settings.x0 + 1;
    Image out;
    out.w = w;
    out.h = kHigh;
    out.px.assign(size_t(w) * kHigh, 0);
    int x = 0;
    for (const Piece& p : word) {
        Blit(out, x, 0, moji, p.x0, p.line * 13, p.x1 - p.x0 + 1, kHigh);
        x += p.x1 - p.x0 + 1 + kGap;
    }
    x += kSpace - kGap;
    Blit(out, x, 0, moji, settings.x0, settings.line * 13, settings.x1 - settings.x0 + 1, kHigh);
    return out;
}

Image Cut(const Image& src, int x0, int y0, int x1, int y1) {
    Image out;
    out.w = x1 - x0 + 1;
    out.h = y1 - y0 + 1;
    out.px.assign(size_t(out.w) * out.h, 0);
    Blit(out, 0, 0, src, x0, y0, out.w, out.h);
    return out;
}

// ---- the title's label: SAVE SETTINGS made RECOMP SETTINGS in the title's own letters ----

// one DXT5 block of a picture's white text: the colour one, the alpha the nearest of the eight steps between the
// block's least and most
void EncodeTextBlock(uint8_t* b, const uint8_t alpha[16], uint16_t colour) {
    uint8_t lo = 255, hi = 0;
    for (int i = 0; i < 16; i++) lo = std::min(lo, alpha[i]), hi = std::max(hi, alpha[i]);
    uint32_t a[8] = {hi, lo};
    if (hi > lo)
        for (int i = 0; i < 6; i++) a[2 + i] = ((6 - i) * a[0] + (i + 1) * a[1]) / 7;
    else
        for (int i = 2; i < 8; i++) a[i] = hi;
    uint64_t bits = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0;
        for (int k = 1; k < 8; k++)
            if (std::abs(int(a[k]) - alpha[i]) < std::abs(int(a[best]) - alpha[i])) best = k;
        bits |= uint64_t(best) << (3 * i);
    }
    b[0] = hi;
    b[1] = lo;
    for (int i = 0; i < 6; i++) b[2 + i] = uint8_t(bits >> (8 * i));
    b[8] = b[10] = uint8_t(colour);
    b[9] = b[11] = uint8_t(colour >> 8);
    b[12] = b[13] = b[14] = b[15] = 0;
}

// E_Opt_Sw_Tex (r_BD00_USA.ast) holds the title OPTIONS list's labels in rows 12 texels apart; SAVE SETTINGS is the
// sixth, from texel row 60, 210 across, which the entry's picture shows of it. RECOMP is put together from GAME
// OPTIONS (E, O, M, P), CONTROLLER (C) and BRIGHTNESS (R), SETTINGS kept, and the whole drawn into the 210 texels.
bool PatchTitleLabel(uint8_t* f, size_t size) {
    Picture pic;
    if (!LocatePicture(f, size, "E_Opt_Sw_Tex", pic) || pic.w != 256 || pic.h != 256 || pic.bytes < 256 * 256)
        return false;
    uint8_t* blocks = f + pic.pixels;
    Image tex = DecodeDxt5(blocks, pic.bytes, pic.w, pic.h);
    constexpr int kRow = 60, kHigh = 12, kWidth = 210;
    // SAVE's S where it should be, or this is not the picture it was made for
    int seen = 0;
    for (int y = kRow; y < kRow + 10; y++)
        for (int x = 0; x < 14; x++) seen += (tex.px[size_t(y) * 256 + x] >> 24) > 128;
    if (seen < 20) return false;
    struct Piece {
        int y, x0, x1;
    };
    const Piece word[] = {{72, 15, 30}, {0, 56, 69}, {12, 0, 12}, {0, 89, 102}, {0, 40, 53}, {0, 105, 118}};
    const Piece settings = {kRow, 82, 209};
    constexpr int kGap = 2, kSpace = 14;
    int w = 0;
    for (const Piece& p : word) w += p.x1 - p.x0 + 1 + kGap;
    w += kSpace - kGap + settings.x1 - settings.x0 + 1;
    Image line;
    line.w = w;
    line.h = kHigh;
    line.px.assign(size_t(w) * kHigh, 0);
    int x = 0;
    for (const Piece& p : word) {
        Blit(line, x, 0, tex, p.x0, p.y, p.x1 - p.x0 + 1, kHigh);
        x += p.x1 - p.x0 + 1 + kGap;
    }
    x += kSpace - kGap;
    Blit(line, x, 0, tex, settings.x0, settings.y, settings.x1 - settings.x0 + 1, kHigh);
    // the letters' colour, from SAVE SETTINGS' solid texels
    uint32_t r = 0, g = 0, b = 0, n = 0;
    for (int y = kRow; y < kRow + kHigh; y++)
        for (int xx = 0; xx < kWidth; xx++) {
            uint32_t p = tex.px[size_t(y) * 256 + xx];
            if ((p >> 24) > 200) r += p & 255, g += p >> 8 & 255, b += p >> 16 & 255, n++;
        }
    uint16_t colour = n ? uint16_t((r / n * 31 / 255) << 11 | (g / n * 63 / 255) << 5 | (b / n * 31 / 255)) : 0xFFFF;
    // squeezed into the 210 texels, each output texel averaging the alpha it covers
    std::vector<uint8_t> alpha(size_t(256) * kHigh, 0);
    float k = float(w) / float(kWidth);
    for (int y = 0; y < kHigh; y++)
        for (int ox = 0; ox < kWidth; ox++) {
            float x0 = ox * k, x1 = (ox + 1) * k, sum = 0;
            for (int sx = int(x0); sx < int(std::ceil(x1)) && sx < w; sx++) {
                float cover = std::min(x1, float(sx + 1)) - std::max(x0, float(sx));
                sum += cover * float(line.px[size_t(y) * w + sx] >> 24);
            }
            alpha[size_t(y) * 256 + ox] = uint8_t(std::clamp(sum / k + 0.5f, 0.0f, 255.0f));
        }
    for (int by = 0; by < kHigh / 4; by++)
        for (int bx = 0; bx < 64; bx++) {
            uint8_t a[16];
            for (int i = 0; i < 16; i++) a[i] = alpha[size_t(by * 4 + i / 4) * 256 + bx * 4 + i % 4];
            EncodeTextBlock(blocks + (size_t(kRow / 4 + by) * 64 + bx) * 16, a, colour);
        }
    return true;
}

// "EXIT GAME" in the title main menu's own letters: 2D_Menu_Textile01 holds NEW GAME, LOAD, GAME, OPTIONS and EXTRAS
// in rows 12 texels apart; E X and T from EXTRAS, I from OPTIONS, GAME whole, each lined up on its letters' foot
Image ComposeExitLabel(const Image& t) {
    struct Piece {
        int x0, x1, y, h;
    };
    const Piece word[] = {{31, 61, 47, 12}, {69, 77, 35, 11}, {63, 77, 47, 12}};
    const Piece game = {64, 127, 23, 12};
    constexpr int kGap = 2, kSpace = 18, kHigh = 12;
    int w = 0;
    for (const Piece& p : word) w += p.x1 - p.x0 + 1 + kGap;
    w += kSpace - kGap + game.x1 - game.x0 + 1;
    Image line;
    line.w = w;
    line.h = kHigh;
    line.px.assign(size_t(w) * kHigh, 0);
    int x = 0;
    for (const Piece& p : word) {
        Blit(line, x, 0, t, p.x0, p.y, p.x1 - p.x0 + 1, p.h);
        x += p.x1 - p.x0 + 1 + kGap;
    }
    x += kSpace - kGap;
    Blit(line, x, 0, t, game.x0, game.y, game.x1 - game.x0 + 1, game.h);
    return line;
}

struct Sprite {
    int rect = -1;
    int w = 0, h = 0;
    ImVec2 uv0, uv1;
    bool ok() const { return w > 0; }
};
Sprite g_label, g_select, g_back, g_icon_a, g_icon_b, g_title_label, g_title_hex;
Sprite g_exit_label, g_title_hex_on;  // the title's EXIT GAME, and the hex beside the entry chosen
ImFont* g_font_label = nullptr;
ImFont* g_font_help = nullptr;
bool g_assets_tried = false;

// the atlas changed: the renderer drawing the interface uploads it again. Whichever renderer runs (the setting can
// swap it while the game runs) says so in BackendRendererName; one swapped in later uploads the atlas as it is now
void ReloadFontTexture() {
    const char* r = ImGui::GetIO().BackendRendererName;
    if (!r) return;
    if (!std::strcmp(r, "imgui_impl_dx12")) {
        ImGui_ImplDX12_InvalidateDeviceObjects();
        ImGui_ImplDX12_CreateDeviceObjects();
    } else if (!std::strcmp(r, "imgui_impl_dx11")) {
        ImGui_ImplDX11_InvalidateDeviceObjects();
        ImGui_ImplDX11_CreateDeviceObjects();
    } else if (!std::strcmp(r, "imgui_impl_vulkan")) {
        ImGui_ImplVulkan_CreateFontsTexture();  // waits for the queue and lets the old texture go first
    }
}

// The fonts and pictures go into ImGui's atlas, rebuilt once on the first frame: before anything was drawn with the
// atlas the renderer uploaded, so its texture can be made again at once.
void LoadAssets() {
    g_assets_tried = true;
    ImGuiIO& io = ImGui::GetIO();
    std::vector<uint8_t> ast;
    Image moji, parts, icons;
    if (kernel::ReadGameFile("D:\\romdata\\common\\r_PauseMain_USA.ast", ast)) {
        moji = FindPicture(ast, "Paused_Moji01");
        parts = FindPicture(ast, "Pause_Parts01");
        icons = FindPicture(ast, "Paused_BTTN_ICN");
    }
    LOGI("recomp settings: the pause menu's pictures %s", moji && parts && icons ? "found" : "missing, plain text instead");
    std::vector<std::pair<Sprite*, Image>> pics;
    if (moji.w >= 256 && moji.h >= 256) pics.push_back({&g_label, ComposeLabel(moji)});
    if (parts.w >= 256 && parts.h >= 64) {
        pics.push_back({&g_select, Cut(parts, 138, 16, 217, 27)});
        pics.push_back({&g_back, Cut(parts, 138, 29, 194, 40)});
    }
    // the title's: RECOMP SETTINGS as the list shows it, and the hex beside an entry not chosen
    std::vector<uint8_t> title;
    if (kernel::ReadGameFile("D:\\romdata\\common\\r_BD00_USA.ast", title) && PatchTitleLabel(title.data(), title.size())) {
        Image opt = FindPicture(title, "E_Opt_Sw_Tex"), hex = FindPicture(title, "Hex02");
        if (opt.w == 256 && opt.h == 256) pics.push_back({&g_title_label, Cut(opt, 0, 60, 209, 71)});
        if (hex.w >= 39 && hex.h >= 46) pics.push_back({&g_title_hex, Cut(hex, 0, 0, 38, 45)});
        Image words = FindPicture(title, "2D_Menu_Textile01"), on = FindPicture(title, "Hex01");
        if (words.w == 128 && words.h == 64) pics.push_back({&g_exit_label, ComposeExitLabel(words)});
        if (on.w >= 40 && on.h >= 46) pics.push_back({&g_title_hex_on, Cut(on, 0, 0, 39, 45)});
    }
    if (icons.w >= 64 && icons.h >= 32) {
        pics.push_back({&g_icon_a, Cut(icons, 0, 0, 25, 25)});
        pics.push_back({&g_icon_b, Cut(icons, 27, 0, 52, 25)});
    }

    wchar_t win[MAX_PATH] = {};
    GetWindowsDirectoryW(win, MAX_PATH);
    auto font = [&](const wchar_t* file, float size) -> ImFont* {
        std::wstring path = std::wstring(win) + L"\\Fonts\\" + file;
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
        char utf8[MAX_PATH * 3] = {};
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        return io.Fonts->AddFontFromFileTTF(utf8, size, &cfg);
    };
    bool locked = io.Fonts->Locked;
    io.Fonts->Locked = false;
    g_font_label = font(L"bahnschrift.ttf", 48.0f);
    if (!g_font_label) g_font_label = font(L"segoeuib.ttf", 48.0f);
    g_font_help = font(L"arial.ttf", 40.0f);
    for (auto& [sprite, img] : pics) {
        sprite->rect = io.Fonts->AddCustomRectRegular(img.w, img.h);
        sprite->w = img.w;
        sprite->h = img.h;
    }
    io.Fonts->Build();
    unsigned char* pixels = nullptr;
    int tw = 0, th = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &tw, &th);
    auto* tex = reinterpret_cast<uint32_t*>(pixels);
    for (auto& [sprite, img] : pics) {
        const ImFontAtlasCustomRect* r = io.Fonts->GetCustomRectByIndex(sprite->rect);
        if (!r || !r->IsPacked()) {
            sprite->w = 0;
            continue;
        }
        for (int y = 0; y < img.h; y++)
            std::memcpy(tex + size_t(r->Y + y) * tw + r->X, img.px.data() + size_t(y) * img.w, size_t(img.w) * 4);
        io.Fonts->CalcCustomRectUV(r, &sprite->uv0, &sprite->uv1);
    }
    io.Fonts->Locked = locked;
    ReloadFontTexture();
}

// ---- where the game's 640x448 interface layer is in the window ----

struct Layer {
    float s = 1, x0 = 0, y0 = 0;
    ImVec2 P(float x, float y) const { return ImVec2(x0 + x * s, y0 + y * s); }
};

// the interface keeps its shape: as high as the picture (448 rows with the letterbox cropped, else the 480 row frame
// with the layer from row 16), in the middle
Layer CurrentLayer() {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    float rows = game::g_crop_letterbox ? 448.0f : 480.0f;
    Layer l;
    l.s = std::min(d.x / 640.0f, d.y / rows);
    l.x0 = (d.x - 640.0f * l.s) * 0.5f;
    l.y0 = (d.y - rows * l.s) * 0.5f + (game::g_crop_letterbox ? 0.0f : 16.0f * l.s);
    return l;
}

ImU32 Rgb(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }

void DrawSprite(ImDrawList* dl, const Layer& l, const Sprite& sp, float x, float y, float scale, ImU32 tint) {
    if (!sp.ok()) return;
    dl->AddImage(ImGui::GetIO().Fonts->TexID, l.P(x, y), l.P(x + sp.w * scale, y + sp.h * scale), sp.uv0, sp.uv1,
                 tint);
}

// text in layer units: size is the font's height, x the left edge or the middle, y the top
void DrawText(ImDrawList* dl, const Layer& l, ImFont* font, float size, float x, float y, ImU32 col, const char* text,
              bool centred = false, bool bold = false) {
    if (!font) font = ImGui::GetIO().Fonts->Fonts[0];
    float px = size * l.s;
    ImVec2 ext = font->CalcTextSizeA(px, FLT_MAX, 0.0f, text);
    ImVec2 at = l.P(x, y);
    if (centred) at.x -= ext.x * 0.5f;
    at.x = std::floor(at.x);
    at.y = std::floor(at.y);
    dl->AddText(font, px, at, col, text);
    if (bold) dl->AddText(font, px, ImVec2(at.x + std::max(1.0f, 0.4f * l.s), at.y), col, text);
}

float TextWidth(ImFont* font, float size, const char* text) {
    if (!font) font = ImGui::GetIO().Fonts->Fonts[0];
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text).x;
}

// the game's help line under a list, in two lines at most; its letters stand apart more than Arial's
constexpr float kHelpSize = 16.3f, kHelpSpacing = 1.1f;

float HelpWidth(const std::string& t) {
    ImFont* f = g_font_help ? g_font_help : ImGui::GetIO().Fonts->Fonts[0];
    return TextWidth(f, kHelpSize, t.c_str()) + kHelpSpacing * float(t.size());
}

void DrawHelpLine(ImDrawList* dl, const Layer& l, float x, float y, const std::string& t, bool centred) {
    ImFont* f = g_font_help ? g_font_help : ImGui::GetIO().Fonts->Fonts[0];
    float px = kHelpSize * l.s;
    float at = centred ? x - HelpWidth(t) * 0.5f : x;
    ImVec2 p = l.P(at, y);
    p.y = std::floor(p.y);
    for (char c : t) {
        char one[2] = {c, 0};
        dl->AddText(f, px, ImVec2(std::floor(p.x), p.y), Rgb(225, 225, 225), one);
        p.x += f->CalcTextSizeA(px, FLT_MAX, 0.0f, one).x + kHelpSpacing * l.s;
    }
}

void DrawHelp(ImDrawList* dl, const Layer& l, float x, float baseline, bool centred, const char* text) {
    constexpr float kWrap = 470.0f;
    std::string s(text), line;
    std::vector<std::string> lines;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(' ', i);
        std::string word = s.substr(i, j == std::string::npos ? std::string::npos : j - i);
        std::string tryline = line.empty() ? word : line + " " + word;
        if (!line.empty() && HelpWidth(tryline) > kWrap) {
            lines.push_back(line);
            line = word;
        } else
            line = tryline;
        if (j == std::string::npos) break;
        i = j + 1;
    }
    if (!line.empty()) lines.push_back(line);
    for (size_t k = 0; k < lines.size() && k < 3; k++)
        DrawHelpLine(dl, l, x, baseline - 12.5f + float(k) * 19.8f, lines[k], centred);
}

// ---- the settings ----

struct Item {
    const char* label;
    const char* help;
    std::string (*value)();
    void (*step)(int dir);
    bool opens = false;  // a page of its own: the keys
};

const char* OnOff(bool b) { return b ? "ON" : "OFF"; }
void Dirty() { game::g_menu_dirty = true; }

template <typename T>
T Cycle(T v, const std::vector<T>& list, int dir) {
    auto it = std::find(list.begin(), list.end(), v);
    int i = it == list.end() ? 0 : int(it - list.begin());
    i = std::clamp(i + dir, 0, int(list.size()) - 1);
    return list[size_t(i)];
}

constexpr uint32_t kGameFov = 65;

// the monitor the window is on, as its Windows number, desktop size and whether it is the primary
std::string MonitorText() {
    std::vector<app::Monitor> list = app::Monitors();
    void* on = app::GameMonitor();
    for (const app::Monitor& m : list)
        if (m.handle == on) {
            char b[64];
            std::snprintf(b, sizeof(b), "%u: %uX%u%s", m.number, m.width, m.height, m.primary ? " (PRIMARY)" : "");
            return b;
        }
    return "PRIMARY";
}

// the next or the previous connected monitor
void StepMonitor(int dir) {
    std::vector<uint32_t> numbers;
    uint32_t now = 0;
    void* on = app::GameMonitor();
    for (const app::Monitor& m : app::Monitors()) {
        numbers.push_back(m.number);
        if (m.handle == on) now = m.number;
    }
    if (numbers.empty()) return;
    app::Get().monitor = Cycle(now, numbers, dir);
    app::ApplyDisplay();
    Dirty();
}

const Item kItems[] = {
    {"60 FPS", "Gameplay at 60 frames a second instead of the console's 30.",
     [] { return std::string(OnOff(game::g_fps60)); },
     [](int) {
         game::g_fps60 = !game::g_fps60;
         game::ApplyFrameRate();
         Dirty();
     }},
    {"FIELD OF VIEW", "Horizontal, at 4:3. The game's own is 65.",
     [] {
         uint32_t f = game::g_fov ? game::g_fov : kGameFov;
         char b[16];
         std::snprintf(b, sizeof(b), "%u", f);
         return std::string(b);
     },
     [](int dir) {
         int f = int(game::g_fov ? game::g_fov : kGameFov);
         f = std::clamp(f + 5 * dir, 50, 120);
         game::g_fov = uint32_t(f) == kGameFov ? 0 : uint32_t(f);
         Dirty();
     }},
    {"WIDESCREEN", "Fills a wider window with more of the scene; the interface keeps its shape.",
     [] { return std::string(OnOff(game::g_widescreen)); },
     [](int) {
         game::g_widescreen = !game::g_widescreen;
         Dirty();
     }},
    {"CROP LETTERBOX", "Leaves out the black bars above and below the picture, which a TV's overscan hid.",
     [] { return std::string(OnOff(game::g_crop_letterbox)); },
     [](int) {
         game::g_crop_letterbox = !game::g_crop_letterbox;
         game::ApplyLetterbox();
         Dirty();
     }},
    {"FREE LOOK WHILE PUNCHING", "The stick and the mouse keep turning the view during punches.",
     [] { return std::string(OnOff(game::g_free_melee_look)); },
     [](int) {
         game::g_free_melee_look = !game::g_free_melee_look;
         Dirty();
     }},
    {"MONITOR", "The monitor the game shows on in Fullscreen and Borderless, and where Windowed opens.",
     [] { return MonitorText(); }, StepMonitor},
    {"DISPLAY MODE", "Fullscreen, a borderless window over the desktop, or a window.",
     [] {
         switch (app::Get().display_mode) {
         case app::DisplayMode::Fullscreen: return std::string("FULLSCREEN");
         case app::DisplayMode::Borderless: return std::string("BORDERLESS");
         default: return std::string("WINDOWED");
         }
     },
     [](int dir) {
         auto& m = app::Get().display_mode;
         m = Cycle(m, {app::DisplayMode::Fullscreen, app::DisplayMode::Borderless, app::DisplayMode::Windowed}, dir);
         app::ApplyDisplay();
         Dirty();
     }},
    {"RENDERER", "The graphics API that draws the game, swapped at once; one that fails to start goes back.",
     [] {
         switch (app::Get().renderer) {
         case app::Renderer::D3D11: return std::string("DIRECT3D 11");
         case app::Renderer::Vulkan: return std::string("VULKAN");
         default: return std::string("DIRECT3D 12");
         }
     },
     [](int dir) {
         auto& r = app::Get().renderer;
         r = Cycle(r, {app::Renderer::D3D12, app::Renderer::D3D11, app::Renderer::Vulkan}, dir);
         Dirty();
     }},
    {"VSYNC", "Waits for the screen's refresh, without tearing.",
     [] { return std::string(OnOff(app::Get().vsync)); },
     [](int) {
         app::Get().vsync = !app::Get().vsync;
         Dirty();
     }},
    {"FPS CAP", "The most frames a second the game draws.",
     [] {
         uint32_t c = app::Get().fps_cap;
         if (c == 0) return std::string("UNLIMITED");
         if (c == app::kFpsCapRefresh) return std::string("REFRESH RATE");
         char b[16];
         std::snprintf(b, sizeof(b), "%u", c);
         return std::string(b);
     },
     [](int dir) {
         auto& c = app::Get().fps_cap;
         c = Cycle<uint32_t>(c, {30, 60, 120, 144, 240, app::kFpsCapRefresh, 0}, dir);
         Dirty();
     }},
    {"RENDER SCALE", "Of the output's height; 100% renders at the screen's own resolution.",
     [] {
         char b[16];
         std::snprintf(b, sizeof(b), "%u%%", app::Get().render_percent);
         return std::string(b);
     },
     [](int dir) {
         auto& p = app::Get().render_percent;
         p = uint32_t(std::clamp(int(p) + 25 * dir, 50, 200));
         Dirty();
     }},
    {"ANISOTROPIC FILTERING", "Keeps floors and walls sharp at shallow angles.",
     [] {
         uint32_t a = app::Get().aniso;
         if (a == 0) return std::string("AS THE GAME ASKS");
         char b[16];
         std::snprintf(b, sizeof(b), "%uX", a);
         return std::string(b);
     },
     [](int dir) {
         auto& a = app::Get().aniso;
         a = Cycle<uint32_t>(a, {0, 2, 4, 8, 16}, dir);
         Dirty();
     }},
    {"ASYNC SHADERS", "Builds shaders and pipelines on background threads, so new effects don't stutter.",
     [] { return std::string(OnOff(app::Get().async_shaders)); },
     [](int) {
         app::Get().async_shaders = !app::Get().async_shaders;
         Dirty();
     }},
    {"CUSTOM TEXTURES", "Images in the textures replacement folder beside the exe replace the game's own.",
     [] { return std::string(OnOff(app::Get().custom_textures)); },
     [](int) {
         app::Get().custom_textures = !app::Get().custom_textures;
         Dirty();
     }},
    {"AUDIO OUTPUT", "Automatic follows your speakers.",
     [] {
         static const char* kNames[] = {"AUTOMATIC", "STEREO", "SURROUND", "MONO"};
         uint32_t o = app::Get().audio_output;
         return std::string(o < 4 ? kNames[o] : "AUTOMATIC");
     },
     [](int dir) {
         auto& o = app::Get().audio_output;
         o = Cycle<uint32_t>(o, {audio::kOutputAuto, audio::kOutputStereo, audio::kOutputSurround, audio::kOutputMono},
                             dir);
         audio::SetOutputMode(o);
         Dirty();
     }},
    {"KEYBOARD AND MOUSE", "Plays with the keyboard and the mouse beside the controller.",
     [] { return std::string(OnOff(game::g_kbm)); },
     [](int) {
         game::g_kbm = !game::g_kbm;
         Dirty();
     }},
    {"MOUSE SENSITIVITY", "How far the view turns for the mouse's moves.",
     [] {
         char b[16];
         std::snprintf(b, sizeof(b), "%u%%", game::g_mouse_sensitivity);
         return std::string(b);
     },
     [](int dir) {
         game::g_mouse_sensitivity = uint32_t(std::clamp(int(game::g_mouse_sensitivity) + 10 * dir, 10, 400));
         Dirty();
     }},
    {"INVERT MOUSE", "Moving the mouse forward looks down.",
     [] { return std::string(OnOff(game::g_mouse_invert_y)); },
     [](int) {
         game::g_mouse_invert_y = !game::g_mouse_invert_y;
         Dirty();
     }},
    {"MOUSE IN MENUS", "In the game's menus the left button confirms, the right goes back and the wheel moves.",
     [] { return std::string(OnOff(game::g_mouse_menus)); },
     [](int) {
         game::g_mouse_menus = !game::g_mouse_menus;
         Dirty();
     }},
    {"KEYBOARD AND MOUSE CONTROLS", "The keys and mouse buttons of the game's actions, and of the menus.",
     [] { return std::string(); }, [](int) {}, true},
};
constexpr int kCount = int(sizeof(kItems) / sizeof(kItems[0]));
constexpr int kVisible = 7;

// the screen's state; the render thread owns it, the input threads queue moves
std::mutex g_lock;
int g_cursor = 0, g_top = 0;
int g_page = 0;                       // 0 the settings, 1 the keys
int g_main_cursor = 0, g_main_top = 0;  // where the settings were left for the keys
std::atomic<int64_t> g_rebound_at{0};   // a key just bound: its own key down and repeats are not moves
int g_moves = 0, g_steps = 0, g_activate = 0;
bool g_close = false;

void ResetScreen() {
    std::lock_guard lock(g_lock);
    g_page = 0;
    g_cursor = g_top = 0;
    g_moves = g_steps = g_activate = 0;
    g_close = false;
}

void Queue(int move, int step, int activate, bool close) {
    std::lock_guard lock(g_lock);
    g_moves += move;
    g_steps += step;
    g_activate += activate;
    g_close |= close;
}

void Close() {
    g_from = kClosed;
    g_wait_release = true;
    QueueSound(kSoundBack);
    LOGI("recomp settings: closed");
}

// the rows of the page shown
std::string Upper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

struct RowView {
    std::string label, value;
    std::string help;
    bool arrows = true;  // a value stepped either way
    bool opens = false;  // goes to a page
};

int RowCount() { return g_page == 0 ? kCount : game::KbmControlCount() + 1; }

RowView RowAt(int i) {
    RowView r;
    if (g_page == 0) {
        const Item& it = kItems[i];
        r.label = it.label;
        r.value = it.value();
        r.help = it.help;
        r.arrows = !it.opens;
        r.opens = it.opens;
        return r;
    }
    r.arrows = false;
    if (i < game::KbmControlCount()) {
        r.label = Upper(game::KbmControlName(i));
        r.value = game::KbmRebindingControl() == i ? "PRESS A KEY" : Upper(game::KbmControlKeys(i));
        r.help = game::KbmRebindingControl() == i
                     ? "Press a key or a mouse button for it. Delete leaves it without one, B on the controller keeps it."
                     : game::KbmControlForMenus(i) ? "In the menus, the pause menu and the screens it opens."
                                                   : "In play; a key the menus use is theirs while they are up.";
    } else {
        r.label = "RESET CONTROLS";
        r.help = "Puts every key and mouse button back as they first were.";
    }
    return r;
}

// a row chosen with A, Enter or a click (dir 0), or stepped left or right
void Activate(int i, int dir) {
    if (g_page == 0) {
        const Item& it = kItems[i];
        if (it.opens) {
            if (dir < 0) return;
            g_main_cursor = g_cursor;
            g_main_top = g_top;
            g_page = 1;
            g_cursor = g_top = 0;
            return;
        }
        it.step(dir ? dir : 1);
        return;
    }
    if (dir != 0) return;
    if (i < game::KbmControlCount()) game::KbmStartRebind(i);
    else game::KbmResetControls();
}

// B, Escape or the right button: back from the keys, or closed
void Back() {
    if (g_page == 1) {
        if (game::KbmRebindingControl() >= 0) {
            game::KbmCancelRebind();
            return;
        }
        g_page = 0;
        g_cursor = g_main_cursor;
        g_top = g_main_top;
        QueueSound(kSoundBack);
        return;
    }
    Close();
}

// ---- drawing ----

// the pause OPTIONS list's rows: 27.8 apart, the fourth's inside from 217.6 to 237.4, 70.5 to 569.5 across
constexpr float kRowPitch = 27.8f, kRowX0 = 70.5f, kRowX1 = 569.5f, kRowInset = 1.8f, kRowHigh = 19.9f;

void DrawRow(ImDrawList* dl, const Layer& l, float top, bool chosen) {
    dl->AddRectFilled(l.P(kRowX0 - kRowInset, top - kRowInset), l.P(kRowX1 + kRowInset, top + kRowHigh + kRowInset),
                      chosen ? Rgb(10, 2, 1) : Rgb(2, 2, 2));
    dl->AddRectFilled(l.P(kRowX0, top), l.P(kRowX1, top + kRowHigh), chosen ? Rgb(75, 14, 0) : Rgb(12, 12, 12));
}

void DrawLabel(ImDrawList* dl, const Layer& l, float cx, float cy, float scale, ImU32 col) {
    if (g_label.ok())
        DrawSprite(dl, l, g_label, cx - g_label.w * scale * 0.5f, cy - g_label.h * scale * 0.5f + 0.5f, scale, col);
    else
        DrawText(dl, l, g_font_label, 15.5f * scale, cx, cy - 7.5f * scale, col, "RECOMP SETTINGS", true, true);
}

// the fifth row of the pause OPTIONS list
void DrawPauseRow(ImDrawList* dl, const Layer& l, bool chosen) {
    float top = 217.6f + kRowPitch;
    DrawRow(dl, l, top, chosen);
    DrawLabel(dl, l, 320.0f, top + kRowHigh * 0.5f, 1.0f, chosen ? Rgb(232, 232, 232) : Rgb(82, 82, 82));
    if (chosen) DrawHelp(dl, l, 320.0f, 302.8f, true, "Settings of the PC version: display, frame rate, mouse and more.");
}

// the title list's fifth entry when not chosen: the game shows that entry's pieces only while it has the focus (its
// focus animations bring them in, and stopping them leaves nothing), so it is drawn here as the others look then,
// the label nearly black and the dark hex, two rows (37.3 apart) below SOUND SETTINGS: the label's right end at 478.6,
// its middle at 311.3, the hex's middle at 511.9, 312.3
void DrawTitleEntry(ImDrawList* dl, const Layer& l) {
    if (g_title_label.ok())
        DrawSprite(dl, l, g_title_label, 478.6f - g_title_label.w, 311.3f - 5.0f, 1.0f, Rgb(10, 10, 10));
    if (g_title_hex.ok())
        DrawSprite(dl, l, g_title_hex, 511.9f - g_title_hex.w * 0.5f, 312.3f - g_title_hex.h * 0.5f, 1.0f,
                   Rgb(255, 255, 255));
}

// the title main menu's fifth entry, EXIT GAME, under EXTRAS: its row as the game draws a chosen one (the blue bar,
// the white letters and hex) or one not chosen (dark letters, the dark hex)
constexpr float kExitY = 312.2f;
void DrawExitEntry(ImDrawList* dl, const Layer& l, bool chosen) {
    if (chosen) {
        ImU32 blue = Rgb(38, 58, 168, 235), clear = Rgb(38, 58, 168, 0);
        dl->AddRectFilled(l.P(0, kExitY - 10.8f), l.P(300, kExitY + 10.8f), blue);
        dl->AddRectFilledMultiColor(l.P(300, kExitY - 10.8f), l.P(470, kExitY + 10.8f), blue, clear, clear, blue);
    }
    if (g_exit_label.ok())
        DrawSprite(dl, l, g_exit_label, 486.3f - g_exit_label.w, kExitY - 5.5f, 1.0f,
                   chosen ? Rgb(255, 255, 255) : Rgb(10, 10, 10));
    const Sprite& hex = chosen && g_title_hex_on.ok() ? g_title_hex_on : g_title_hex;
    if (hex.ok()) DrawSprite(dl, l, hex, 514.3f - hex.w * 0.5f, kExitY + 0.5f - hex.h * 0.5f, 1.0f, Rgb(255, 255, 255));
    if (chosen) DrawHelp(dl, l, 48.0f, 379.0f, false, "Close the game and return to the desktop.");
}

// a key as the glyphs draw it: a light cap, its name
// cx its middle, kept left of right_edge
void DrawKeyCap(ImDrawList* dl, const Layer& l, float cx, float cy, float h, const std::string& label, float right_edge) {
    float w = label.size() > 2 ? std::max(h, TextWidth(g_font_label, h * 0.5f, label.c_str()) + h * 0.5f) : h;
    cx = std::min(cx, right_edge - w / 2);
    ImVec2 a = l.P(cx - w / 2, cy - h / 2), b = l.P(cx + w / 2, cy + h / 2);
    dl->AddRectFilled(a, b, Rgb(25, 25, 25), h * 0.22f * l.s);
    float e = std::max(1.0f, h * 0.08f * l.s);
    dl->AddRectFilledMultiColor(ImVec2(a.x + e, a.y + e), ImVec2(b.x - e, b.y - e * 1.8f), Rgb(235, 235, 235), Rgb(235, 235, 235),
                                Rgb(180, 180, 180), Rgb(180, 180, 180));
    float th = h * (label.size() > 1 ? 0.42f : 0.55f);
    DrawText(dl, l, g_font_label, th, cx, cy - th * 0.62f, Rgb(20, 20, 20), label.c_str(), true, true);
}

std::string KeyCapLabel(int vk) {
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, char(vk));
    switch (vk) {
    case VK_RETURN: return "ENTER";
    case VK_ESCAPE: return "ESC";
    case VK_SPACE: return "SPACE";
    case VK_BACK: return "BKSP";
    case VK_TAB: return "TAB";
    case VK_LBUTTON: return "LMB";
    case VK_RBUTTON: return "RMB";
    default: return vk ? "?" : "-";
    }
}

void DrawFooter(ImDrawList* dl, const Layer& l) {
    constexpr float kY = 416.0f, kIcon = 22.0f;
    if (game::GlyphsKbm()) {
        DrawKeyCap(dl, l, 202.2f, kY, 18.0f, KeyCapLabel(game::KbmMenuKey(true)), 219.0f);
        DrawKeyCap(dl, l, 372.4f, kY, 18.0f, KeyCapLabel(game::KbmMenuKey(false)), 397.0f);
        if (g_select.ok()) DrawSprite(dl, l, g_select, 222.9f, kY - 6.0f, 1.0f, Rgb(220, 220, 220));
        if (g_back.ok()) DrawSprite(dl, l, g_back, 401.0f, kY - 6.0f, 1.0f, Rgb(220, 220, 220));
        return;
    }
    if (g_icon_a.ok()) DrawSprite(dl, l, g_icon_a, 202.2f - kIcon / 2, kY - kIcon / 2, kIcon / g_icon_a.w, Rgb(255, 255, 255));
    if (g_icon_b.ok()) DrawSprite(dl, l, g_icon_b, 372.4f - kIcon / 2, kY - kIcon / 2, kIcon / g_icon_b.w, Rgb(255, 255, 255));
    if (g_select.ok()) DrawSprite(dl, l, g_select, 222.9f, kY - 6.0f, 1.0f, Rgb(220, 220, 220));
    else DrawText(dl, l, g_font_label, 15.5f, 222.9f, kY - 7.5f, Rgb(220, 220, 220), "A SELECT", false, true);
    if (g_back.ok()) DrawSprite(dl, l, g_back, 401.0f, kY - 6.0f, 1.0f, Rgb(220, 220, 220));
    else DrawText(dl, l, g_font_label, 15.5f, 401.0f, kY - 7.5f, Rgb(220, 220, 220), "B BACK", false, true);
}

void DrawArrow(ImDrawList* dl, const Layer& l, float x, float cy, int dir, ImU32 col) {
    float w = 5.0f, h = 4.5f;
    if (dir < 0) dl->AddTriangleFilled(l.P(x, cy), l.P(x + w, cy - h), l.P(x + w, cy + h), col);
    else dl->AddTriangleFilled(l.P(x, cy - h), l.P(x + w, cy), l.P(x, cy + h), col);
}

// layer units of the list's first row and of each value's arrows, kept for the mouse
constexpr float kListTop = 112.0f, kValueRight = 556.0f, kLabelX = 82.0f, kLabelSize = 15.5f;

void DrawScreen(ImDrawList* dl, const Layer& l, bool title) {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    // over the title the game's own footer is left showing, undimmed: its A SELECT / B BACK are in other places
    if (title) {
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(d.x, l.P(0, 402).y), Rgb(0, 0, 0, 150));
        dl->AddRectFilled(ImVec2(0, l.P(0, 432).y), d, Rgb(0, 0, 0, 150));
    } else {
        dl->AddRectFilled(ImVec2(0, 0), d, Rgb(0, 0, 0, 150));
    }
    // the pause menu's panel and its title bar
    dl->AddRectFilled(l.P(43, 62), l.P(597, 398), Rgb(16, 16, 15, 240));
    dl->AddRectFilled(l.P(53, 71), l.P(587, 93), Rgb(6, 6, 6));
    // the title in the bar: the letters glowing orange as PAUSED does
    for (int i = 0; i < 8; i++) {
        float a = float(i) * 0.785f, r = 1.3f;
        Layer g = l;
        g.x0 += std::cos(a) * r * l.s;
        g.y0 += std::sin(a) * r * l.s;
        DrawLabel(dl, g, 320.0f, 82.0f, 1.3f, Rgb(255, 80, 20, 70));
    }
    DrawLabel(dl, l, 320.0f, 82.0f, 1.3f, Rgb(255, 238, 228));

    int cursor, top;
    {
        std::lock_guard lock(g_lock);
        cursor = g_cursor;
        top = g_top;
    }
    int count = RowCount();
    for (int i = 0; i < kVisible && top + i < count; i++) {
        RowView it = RowAt(top + i);
        bool chosen = top + i == cursor;
        float row = kListTop + i * kRowPitch;
        DrawRow(dl, l, row, chosen);
        float ty = row + (kRowHigh - kLabelSize) * 0.5f + 0.5f;
        DrawText(dl, l, g_font_label, kLabelSize, kLabelX, ty, chosen ? Rgb(232, 232, 232) : Rgb(120, 120, 120),
                 it.label.c_str(), false, true);
        std::string v = it.value;
        float vw = TextWidth(g_font_label, kLabelSize, v.c_str());
        float vx = kValueRight - vw;
        DrawText(dl, l, g_font_label, kLabelSize, vx, ty, chosen ? Rgb(255, 255, 255) : Rgb(150, 150, 150), v.c_str(),
                 false, true);
        float cy = row + kRowHigh * 0.5f;
        if (chosen && it.arrows) {
            DrawArrow(dl, l, vx - 11.0f, cy, -1, Rgb(232, 232, 232));
            DrawArrow(dl, l, kValueRight + 5.0f, cy, 1, Rgb(232, 232, 232));
        }
        if (it.opens) DrawArrow(dl, l, kValueRight + 5.0f, cy, 1, chosen ? Rgb(232, 232, 232) : Rgb(120, 120, 120));
    }
    // more above or below
    if (top > 0)
        dl->AddTriangleFilled(l.P(316, kListTop - 6), l.P(324, kListTop - 6), l.P(320, kListTop - 10), Rgb(160, 160, 160));
    if (top + kVisible < count) {
        float y = kListTop + kVisible * kRowPitch + 2;
        dl->AddTriangleFilled(l.P(316, y), l.P(324, y), l.P(320, y + 4), Rgb(160, 160, 160));
    }
    DrawHelp(dl, l, 320.0f, 343.0f, true, RowAt(std::min(cursor, count - 1)).help.c_str());
    if (!title) DrawFooter(dl, l);
}

// the mouse: a row under it is chosen, a click changes it (the arrows' sides go back), the right button closes
void Mouse(const Layer& l) {
    ImGuiIO& io = ImGui::GetIO();
    float mx = (io.MousePos.x - l.x0) / l.s, my = (io.MousePos.y - l.y0) / l.s;
    static ImVec2 last{-1, -1};
    bool moved = io.MousePos.x != last.x || io.MousePos.y != last.y;
    last = io.MousePos;
    if (game::KbmRebindingControl() >= 0) return;  // the click is the key being bound
    int count = RowCount();
    std::lock_guard lock(g_lock);
    if (io.MouseWheel != 0) {
        g_top = std::clamp(g_top - int(io.MouseWheel), 0, std::max(0, count - kVisible));
        g_cursor = std::clamp(g_cursor, g_top, std::min(g_top + kVisible, count) - 1);
    }
    int row = int(std::floor((my - kListTop + (kRowPitch - kRowHigh) * 0.5f) / kRowPitch));
    bool on_row = mx >= kRowX0 && mx <= kRowX1 && row >= 0 && row < kVisible && g_top + row < count;
    if (on_row && moved && g_cursor != g_top + row) {
        g_cursor = g_top + row;
        QueueSound(kSoundMove);
    }
    if (on_row && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        g_cursor = g_top + row;
        RowView r = RowAt(g_cursor);
        float vx = kValueRight - TextWidth(g_font_label, kLabelSize, r.value.c_str());
        if (r.arrows) g_steps += mx < vx - 2.0f && mx > vx - 30.0f ? -1 : 1;
        else g_activate++;
    }
    // the footer's BACK, or the right button
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && my > 404 && my < 430 &&
         (g_from == kFromTitle ? mx > 470 && mx < 570 : mx > 360 && mx < 460)))
        g_close = true;
}

void Apply() {
    if (game::KbmRebindingControl() >= 0) {
        bool close;
        {
            std::lock_guard lock(g_lock);
            g_moves = g_steps = g_activate = 0;
            close = std::exchange(g_close, false);
        }
        if (close) game::KbmCancelRebind();
        else if (game::KbmPollRebind()) {
            g_rebound_at = NowMs();
            QueueSound(kSoundSelect);
        }
        return;
    }
    int moves, steps, activate;
    bool close;
    int count = RowCount();
    {
        std::lock_guard lock(g_lock);
        moves = std::exchange(g_moves, 0);
        steps = std::exchange(g_steps, 0);
        activate = std::exchange(g_activate, 0);
        close = std::exchange(g_close, false);
        if (moves) {
            int c = g_cursor + moves;
            c = ((c % count) + count) % count;
            g_cursor = c;
            if (g_cursor < g_top) g_top = g_cursor;
            if (g_cursor >= g_top + kVisible) g_top = g_cursor - kVisible + 1;
        }
    }
    if (moves) QueueSound(kSoundMove);
    if (steps || activate) {
        int cursor;
        {
            std::lock_guard lock(g_lock);
            cursor = std::min(g_cursor, count - 1);
        }
        int page = g_page;
        Activate(cursor, steps ? (steps > 0 ? 1 : -1) : 0);
        QueueSound(page != g_page || game::KbmRebindingControl() >= 0 ? kSoundSelect : kSoundMove);
    }
    if (close) Back();
}

// ---- EXIT GAME's question: YES quits, NO (chosen at first) goes back to the main menu ----

bool g_exit_yes = false;  // under g_lock
constexpr float kAskX0 = 150, kAskX1 = 490, kAskY0 = 130, kAskY1 = 300, kAskRowX0 = 200, kAskRowX1 = 440;
constexpr float kAskYesY = 222, kAskNoY = 252;  // the rows' tops

void ResetExit() {
    std::lock_guard lock(g_lock);
    g_exit_yes = false;
    g_moves = g_steps = g_activate = 0;
    g_close = false;
}

void ExitBack() {
    g_from = kClosed;
    g_wait_release = true;
    QueueSound(kSoundBack);
    LOGI("title: EXIT GAME, no");
}

void DrawExitAsk(ImDrawList* dl, const Layer& l) {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    // the title's footer left showing, as over RECOMP SETTINGS
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(d.x, l.P(0, 402).y), Rgb(0, 0, 0, 150));
    dl->AddRectFilled(ImVec2(0, l.P(0, 432).y), d, Rgb(0, 0, 0, 150));
    dl->AddRectFilled(l.P(kAskX0, kAskY0), l.P(kAskX1, kAskY1), Rgb(16, 16, 15, 240));
    dl->AddRectFilled(l.P(kAskX0 + 10, kAskY0 + 9), l.P(kAskX1 - 10, kAskY0 + 31), Rgb(6, 6, 6));
    const char* title = "EXIT GAME";
    float ty = kAskY0 + 20 - 7.5f * 1.3f;
    for (int i = 0; i < 8; i++) {  // glowing orange, as PAUSED and RECOMP SETTINGS do
        float a = float(i) * 0.785f, r = 1.3f;
        Layer g = l;
        g.x0 += std::cos(a) * r * l.s;
        g.y0 += std::sin(a) * r * l.s;
        DrawText(dl, g, g_font_label, 15.5f * 1.3f, 320.0f, ty, Rgb(255, 80, 20, 70), title, true, true);
    }
    DrawText(dl, l, g_font_label, 15.5f * 1.3f, 320.0f, ty, Rgb(255, 238, 228), title, true, true);
    DrawHelp(dl, l, 320.0f, 192.0f, true, "Exit the game and return to the desktop?");
    bool yes;
    {
        std::lock_guard lock(g_lock);
        yes = g_exit_yes;
    }
    const char* names[2] = {"YES", "NO"};
    float tops[2] = {kAskYesY, kAskNoY};
    for (int i = 0; i < 2; i++) {
        bool chosen = (i == 0) == yes;
        float top = tops[i];
        dl->AddRectFilled(l.P(kAskRowX0 - kRowInset, top - kRowInset), l.P(kAskRowX1 + kRowInset, top + kRowHigh + kRowInset),
                          chosen ? Rgb(10, 2, 1) : Rgb(2, 2, 2));
        dl->AddRectFilled(l.P(kAskRowX0, top), l.P(kAskRowX1, top + kRowHigh), chosen ? Rgb(75, 14, 0) : Rgb(12, 12, 12));
        DrawText(dl, l, g_font_label, kLabelSize, 320.0f, top + (kRowHigh - kLabelSize) * 0.5f + 0.5f,
                 chosen ? Rgb(255, 255, 255) : Rgb(120, 120, 120), names[i], true, true);
    }
}

// the mouse: YES or NO under it chosen, a click answers; the right button or the footer's BACK is NO
void ExitMouse(const Layer& l) {
    ImGuiIO& io = ImGui::GetIO();
    float mx = (io.MousePos.x - l.x0) / l.s, my = (io.MousePos.y - l.y0) / l.s;
    static ImVec2 last{-1, -1};
    bool moved = io.MousePos.x != last.x || io.MousePos.y != last.y;
    last = io.MousePos;
    int row = -1;
    if (mx >= kAskRowX0 && mx <= kAskRowX1) {
        if (my >= kAskYesY - 2 && my <= kAskYesY + kRowHigh + 2) row = 0;
        if (my >= kAskNoY - 2 && my <= kAskNoY + kRowHigh + 2) row = 1;
    }
    std::lock_guard lock(g_lock);
    if (row >= 0 && moved && g_exit_yes != (row == 0)) {
        g_exit_yes = row == 0;
        QueueSound(kSoundMove);
    }
    if (row >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        g_exit_yes = row == 0;
        g_activate++;
    }
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && my > 404 && my < 430 && mx > 470 && mx < 570))
        g_close = true;
}

void ExitApply() {
    int moves, activate;
    bool close, yes;
    {
        std::lock_guard lock(g_lock);
        moves = std::exchange(g_moves, 0);
        g_steps = 0;
        activate = std::exchange(g_activate, 0);
        close = std::exchange(g_close, false);
        if (moves & 1) g_exit_yes = !g_exit_yes;
        yes = g_exit_yes;
    }
    if (moves) QueueSound(kSoundMove);
    if (close || (activate && !yes)) return ExitBack();
    if (activate) {
        QueueSound(kSoundSelect);
        LOGI("title: EXIT GAME, yes");
        if (HWND hwnd = static_cast<HWND>(app::Window())) PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
}

}  // namespace

namespace game {

bool RecompMenuOpen() { return g_from != kClosed; }

// MenuUi, each frame inside the ImGui frame
void RecompMenuUi(bool settings_open) {
    if (!g_assets_tried) {
        LoadAssets();
        return;  // the atlas changed under this frame
    }
    GlyphsFrame();
    if (settings_open) return;  // the F10 window is up
    Layer l = CurrentLayer();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (g_from == kFromExit) {
        if (g_fresh_mouse && !ImGui::IsAnyMouseDown()) g_fresh_mouse = false;
        if (!g_fresh_mouse) ExitMouse(l);
        ExitApply();
        DrawExitEntry(dl, l, true);
        if (g_from == kFromExit) DrawExitAsk(dl, l);
        return;
    }
    if (g_from != kClosed) {
        // a button down when the screen opened is let go before the mouse counts
        if (g_fresh_mouse && !ImGui::IsAnyMouseDown()) g_fresh_mouse = false;
        if (!g_fresh_mouse) Mouse(l);
        Apply();
        if (g_from != kClosed) DrawScreen(dl, l, g_from == kFromTitle);
        return;
    }
    if (Recent(g_pause_seen) && g_pause_cursor >= 0) DrawPauseRow(dl, l, g_pause_cursor == int(kPauseEntry));
    if (Recent(g_title_main_seen)) DrawExitEntry(dl, l, g_exit_chosen);
    if (Recent(g_title_seen) && g_title_cursor == int(kTitleEntry))
        DrawHelp(dl, l, 48.0f, 379.0f, false, "Settings of the PC version: display, frame rate, mouse and more.");
    if (Recent(g_title_seen) && g_title_cursor >= 0 && g_title_cursor != int(kTitleEntry)) DrawTitleEntry(dl, l);
}

// MenuMessage, window thread: the keyboard's own keys while the screen is up
bool RecompMenuMessage(uint32_t msg, uintptr_t wp, intptr_t lp) {
    if (g_from == kClosed || msg != WM_KEYDOWN) return false;
    // a key held from before the screen opened (Enter is the controller's Start), or repeating: not a press here
    bool repeat = (lp & (1 << 30)) != 0;
    if (repeat && (wp == VK_RETURN || wp == VK_SPACE || wp == VK_ESCAPE || wp == VK_BACK)) return true;
    if (NowMs() - g_opened_at.load() < 150) return true;
    // a key being bound is read from the keyboard itself; it and its repeats do nothing more here
    if (game::KbmRebindingControl() >= 0 || NowMs() - g_rebound_at.load() < 250) return true;
    switch (wp) {
    case VK_UP: Queue(-1, 0, 0, false); return true;
    case VK_DOWN: Queue(1, 0, 0, false); return true;
    case VK_LEFT: Queue(0, -1, 0, false); return true;
    case VK_RIGHT: Queue(0, 1, 0, false); return true;
    case VK_RETURN:
    case VK_SPACE: Queue(0, 0, 1, false); return true;
    case VK_ESCAPE:
    case VK_BACK: Queue(0, 0, 0, true); return true;
    default: return false;
    }
}

// MenuPad, before the game gets the pad: the controller moves through the screen, the game gets nothing until the
// screen is closed and everything let go. True when the pad was taken.
bool RecompMenuPad(int port, input::Pad& pad) {
    auto held = [](const input::Pad& p) {
        bool any = p.buttons != 0 || std::abs(p.lx) > 12000 || std::abs(p.ly) > 12000;
        for (uint8_t a : p.analog) any |= a > 30;
        return any;
    };
    if (g_from == kClosed) {
        if (!g_wait_release) return false;
        if (port == 0 && !held(pad)) g_wait_release = false;
        bool connected = pad.connected || (port == 0 && game::g_kbm);
        pad = input::Pad{};
        pad.connected = connected;
        return true;
    }
    if (port == 0) {
        // presses, and a held direction repeating after a while as the game's lists do
        static input::Pad last;
        static Clock::time_point repeat_at;
        auto dir = [](const input::Pad& p) {
            int y = (p.buttons & 1) || p.ly > 16000 ? -1 : (p.buttons & 2) || p.ly < -16000 ? 1 : 0;
            int x = (p.buttons & 4) || p.lx < -16000 ? -1 : (p.buttons & 8) || p.lx > 16000 ? 1 : 0;
            return std::make_pair(y, x);
        };
        auto now = Clock::now();
        if (g_fresh_pad.exchange(false)) {
            last = pad;  // what is held now opened the screen
            repeat_at = now + std::chrono::milliseconds(400);
        }
        auto [y, x] = dir(pad);
        auto [ly, lx] = dir(last);
        if ((y && y != ly) || (x && x != lx)) {
            Queue(y, x, 0, false);
            repeat_at = now + std::chrono::milliseconds(400);
        } else if ((y || x) && now >= repeat_at) {
            Queue(y, x, 0, false);
            repeat_at = now + std::chrono::milliseconds(90);
        }
        bool a = pad.analog[0] > 30 || (pad.buttons & 16), la = last.analog[0] > 30 || (last.buttons & 16);
        bool b = pad.analog[1] > 30 || (pad.buttons & 32), lb = last.analog[1] > 30 || (last.buttons & 32);
        if (a && !la) Queue(0, 0, 1, false);
        if (b && !lb) Queue(0, 0, 0, true);
        last = pad;
    }
    bool connected = pad.connected || (port == 0 && game::g_kbm);
    pad = input::Pad{};
    pad.connected = connected;
    return true;
}

}  // namespace game

// ---- the guest side ([[hook]] entries in config/hooks.toml) ----

// the title OPTIONS list's state, entered each frame: held while the screen is up
bool RsTitleState(X86Context& ctx, uint8_t*) {
    g_title_seen = NowMs();
    g_title_cursor = R8(kTitleCursor);
    PlayPending(ctx);
    if (g_from == kClosed) return false;
    ctx.eax = kTitleState;
    return true;
}

// moving up past the first entry lands on the fifth instead of the fourth
void RsTitleWrapUp(X86Context&, uint8_t*) { W8(kTitleCursor, kTitleEntry); }

// down from the fourth reaches the fifth (al holds 4), from the fifth goes round to the first (al 5)
void RsTitleWrapDown(X86Context& ctx, uint8_t*) {
    if ((ctx.eax & 0xFF) == kTitleEntry) W8(kTitleCursor, kTitleEntry);
}

// A on the fifth: these settings instead of the buzz
bool RsTitleSelect(X86Context& ctx, uint8_t*) {
    Open(kFromTitle, ctx);
    return true;
}

bool RsPauseState(X86Context& ctx, uint8_t*) {
    uint32_t task = kernel::R32(ctx.esp + 4);
    g_pause_seen = NowMs();
    g_pause_task = task;
    g_pause_cursor = R8(task + kPauseCursorAt);
    PlayPending(ctx);
    if (g_from == kClosed) return false;
    ctx.eax = kPauseState;
    return true;
}

void RsPauseWrapUp(X86Context& ctx, uint8_t*) { W8(ctx.esi + kPauseCursorAt, kPauseEntry); }

void RsPauseWrapDown(X86Context& ctx, uint8_t*) {
    if ((ctx.ecx & 0xFF) == kPauseEntry) W8(ctx.esi + kPauseCursorAt, kPauseEntry);
}

// A with the fifth row chosen (bl the cursor): before the list puts its row back, which it has no pieces for
bool RsPauseSelect(X86Context& ctx, uint8_t*) {
    if ((ctx.ebx & 0xFF) != kPauseEntry) return false;
    Open(kFromPause, ctx);
    return true;
}

// the row coming into focus: the fifth has no animations; its help is drawn here, the game's is cleared
bool RsPauseFocus(X86Context& ctx, uint8_t*) {
    uint32_t task = kernel::R32(ctx.esp + 4);
    if (R8(task + kPauseCursorAt) != kPauseEntry) return false;
    uint32_t esi = ctx.esi;
    ctx.esi = task;
    kernel::CallGuest(ctx, kPauseSetHelp, {0xFFFFFFFFu});
    ctx.esi = esi;
    ctx.eax = kPauseState;
    return true;
}

// 0x11FFB0 puts a pause OPTIONS row out of focus (eax the row): the fifth has nothing to put back
X86_EXTERN_FUNC(__imp__sub_0011FFB0);
X86_FUNC(sub_0011FFB0) {
    uint32_t ret = kernel::R32(ctx.esp);
    if (ctx.eax == kPauseEntry && (ret == 0x1262F4 || ret == 0x1263A9 || ret == 0x126402)) {
        ctx.esp += 4;
        return;
    }
    __imp__sub_0011FFB0(ctx, base);
}

// 0x115800 shows the title list's help line (eax the message): the fifth entry's, SAVE SETTINGS', is left out and
// ours drawn in its place
X86_EXTERN_FUNC(__imp__sub_00115800);
X86_FUNC(sub_00115800) {
    if (ctx.eax == 0xB4 + kTitleEntry && kernel::R32(ctx.esp) == 0x11C3D7) {
        kernel::W32(ctx.edi + 0x80, 0xFFFFFFFFu);
        ctx.eax = 0;
        ctx.esp += 4;
        return;
    }
    __imp__sub_00115800(ctx, base);
}

// the title's pictures loaded (0x1179E0, at the file's taking, 0x117A20): the buffer in the task's +0x40, the file at
// its +0; the label is changed before the pictures are made from it
void RsTitleLoaded(X86Context& ctx, uint8_t*) {
    uint32_t buffer = kernel::R32(ctx.esi + 0x40);
    uint32_t file = buffer ? kernel::R32(buffer) : 0;
    if (!file) return;
    bool done = PatchTitleLabel(static_cast<uint8_t*>(kernel::HostPtr(file)), 0x200000);
    LOGI("recomp settings: the title's SAVE SETTINGS label %s", done ? "made RECOMP SETTINGS" : "not found, left");
}

// the title's main menu and the pause menu's list, entered each frame they wait for input: for the pointer
void RsTitleMainState(X86Context&, uint8_t*) { g_title_main_seen = NowMs(); }

// GAME OPTIONS' defaults (0x113530 for each player when the settings are made, before a save is read; 0x110FD0 for
// DEFAULT and a reset): AUTO TARGETING set OFF where the game sets it ON, at its call 0x20B00(player, 1)
void RsDefaultAutoTarget(X86Context& ctx, uint8_t*) { kernel::W32(ctx.esp + 4, 0); }

// ---- EXIT GAME, the title main menu's fifth entry ----
constexpr uint32_t kMainCursor = 0x3EA594;
constexpr uint32_t kMainDeselect = 0x115CD0;  // eax the entry, edi the task: its pictures let go, the help gone
constexpr uint32_t kMainSelected = 0x11C6C0;  // the state lighting the cursor's entry, its help shown (task)

void MainDeselect(X86Context& ctx, uint32_t task, uint32_t entry) {
    uint32_t eax = ctx.eax, edi = ctx.edi;
    ctx.eax = entry;
    ctx.edi = task;
    kernel::CallGuest(ctx, kMainDeselect, {});
    ctx.eax = eax;
    ctx.edi = edi;
}

// moving onto it, down past EXTRAS (0x11C611) or up past NEW GAME (0x11C5E4): the entry left let go, the cursor
// kept on EXTRAS; the state then waits again (0x11C61F)
bool MainOntoExit(X86Context& ctx) {
    uint32_t task = ctx.edi, from = ctx.ebx & 0xFF;
    MainDeselect(ctx, task, from);
    W8(kMainCursor, 3);
    kernel::CallGuest(ctx, kPlaySound, {kSoundBank, 0});
    g_exit_chosen = true;
    g_main_hold = 1;
    return true;
}
bool RsTitleMainDownToExit(X86Context& ctx, uint8_t*) { return MainOntoExit(ctx); }
bool RsTitleMainUpToExit(X86Context& ctx, uint8_t*) { return MainOntoExit(ctx); }

// the state waiting (0x11C4D1, edi the task): with EXIT GAME chosen the game's own A and moves are not run
bool RsTitleMainExit(X86Context& ctx, uint8_t*) {
    int64_t now = NowMs();
    if (now - g_exit_seen.exchange(now) > 300) g_exit_chosen = false, g_main_hold = 0;  // come back to: EXTRAS again
    PlayPending(ctx);
    if (g_from == kFromExit) return true;  // the question up: the game waits, its input taken
    if (g_main_hold > 0) {
        g_main_hold--;
        return true;
    }
    if (!g_exit_chosen) return false;
    uint32_t pad = kernel::R32(0x3EA574), task = ctx.edi;
    uint8_t moves = R8(0x3EA57C);
    if (pad & 0x110) {  // A, Start: the question
        ResetExit();
        Open(kFromExit, ctx);
        return true;
    }
    if (pad & 0x220) {  // B: the game goes back to PRESS START
        g_exit_chosen = false;
        return false;
    }
    if (moves & 3) {  // up: EXTRAS; down: round to NEW GAME
        g_exit_chosen = false;
        if (moves & 2) W8(kMainCursor, 0);
        kernel::CallGuest(ctx, kPlaySound, {kSoundBank, 0});
        kernel::CallGuest(ctx, kMainSelected, {task});
        g_main_hold = 1;
    }
    return true;
}

void RsPauseMainState(X86Context& ctx, uint8_t*) {
    g_pause_main_task = kernel::R32(ctx.esp + 4);
    g_pause_main_seen = NowMs();
}

// ---- the pointer over the game's lists ----
//
// Each list the port knows: where its cursor is, how many entries, where they are in the layer. The pointer moving
// onto an entry presses the d-pad up or down until the cursor is there, one press a poll and a poll let go, so the
// game moves it its own way (sounds, animations, entries it skips); a click on an entry then presses A, or on the
// value beside it (the submenus' ON / OFF, 1-5, sliders) left or right of its middle, the d-pad that way.
namespace {
// the options' submenus, entered each frame they wait for input: the title's (cursors at 0x3EA598..B) and the pause
// menu's (cursors in their task)
std::atomic<int64_t> g_sub_seen[21];
std::atomic<uint32_t> g_sub_task[21];

// a spot clicked for one press of the d-pad (1 up, 2 down, 3 left, 4 right): a tab, a list's arrow
struct Button {
    float x0, y0, x1, y1;
    int dpad;
};

struct List {
    std::atomic<int64_t>* seen;
    std::atomic<uint32_t>* task;  // the cursor at task + cursor, else at cursor
    uint32_t cursor;
    float x0, x1, half;           // across: x0 and x1 the entries' top and bottom, half their half width
    int count;
    float y[8];                   // the entries' middles (across: their x)
    float vx0 = 0, vmid = 0;      // the values: from vx0 across, stepped left of vmid or right of it; 0 none
    int valued = 0;               // the first entries that have one
    bool across = false;          // the entries side by side, stepped with the d-pad left and right
    bool flip = false;            // the cursor's value grows upward (the confirmations' YES is 1, above NO's 0)
    int (*first)(uint32_t task) = nullptr;  // a list that scrolls: the entry shown first, the cursor's value
    uint32_t mask = 0;            // the task's bits of the entries that can be chosen (the inventory's empty rows not)
    int bit = -1;                 // the cursor one bit of the byte: 0 or 1
    int buttons = 0;
    Button button[4] = {};
};

// the title's LOAD GAME: four of the ten slots shown, the strip moved only as far as keeps the cursor in it (as the
// game's own, 0x1191D0, does); followed here from the cursor, the strip's task not read
int TitleLoadFirst(uint32_t) {
    static int first = 0;
    static int64_t last = 0;
    int64_t now = NowMs();
    if (now - last > 300) first = 0;  // the screen come into anew
    last = now;
    int cursor = R8(0x3EA596);
    if (cursor > 9) cursor = 9;
    if (cursor < first) first = cursor;
    if (cursor >= first + 4) first = cursor - 3;
    return first;
}
// the pause menu's SAVE GAME / LOAD GAME list: from its +0x84
int PauseSlotsFirst(uint32_t task) { return task ? int(kernel::R32(task + 0x84)) : 0; }

const List kLists[] = {
    // the title's main menu and OPTIONS
    {&g_title_main_seen, nullptr, 0x3EA594, 0, 545, 18, 5, {162.8f, 200.1f, 237.4f, 274.8f, 312.2f}},
    {&g_title_seen, nullptr, kTitleCursor, 0, 545, 18, 5, {125.4f, 162.8f, 200.1f, 237.4f, 311.3f}},
    // the pause menu's list and OPTIONS
    {&g_pause_main_seen, &g_pause_main_task, 0x70, 63, 577, 12.5f, 6, {109.6f, 137.6f, 165.6f, 193.6f, 221.6f, 249.6f}},
    {&g_pause_seen, &g_pause_task, kPauseCursorAt, 68, 572, 12.5f, 5, {143.5f, 171.3f, 199.1f, 226.9f, 254.7f}},
    // the title's GAME OPTIONS, CONTROLLER SETTINGS, ADJUST SCREEN, SOUND SETTINGS
    {&g_sub_seen[0], nullptr, 0x3EA598, 0, 612, 18, 5, {162.8f, 200.7f, 237.5f, 273.6f, 311.6f}, 408.7f, 510.8f, 4},
    {&g_sub_seen[1], nullptr, 0x3EA59B, 365, 604, 18, 5, {123.1f, 159.9f, 197.2f, 234.5f, 307.5f}, 528.3f, 557.5f, 4},
    {&g_sub_seen[2], nullptr, 0x3EA59A, 0, 612, 18, 3, {163.4f, 200.1f, 274.8f}, 408.7f, 510.2f, 2},
    {&g_sub_seen[3], nullptr, 0x3EA599, 0, 612, 18, 4, {162.2f, 198.9f, 237.5f, 312.1f}, 408.7f, 510.2f, 3},
    // the pause menu's
    {&g_sub_seen[4], &g_sub_task[4], 0x76, 65, 571, 13, 5, {176.2f, 210.0f, 242.7f, 275.4f, 309.2f}, 370.8f, 465.9f, 4},
    {&g_sub_seen[5], &g_sub_task[5], 0x77, 386, 571, 15, 5, {150.5f, 191.4f, 229.9f, 270.7f, 330.2f}, 505.0f, 537.0f, 4},
    {&g_sub_seen[6], &g_sub_task[6], 0x78, 65, 572, 13, 3, {176.2f, 210.0f, 309.2f}, 368.0f, 458.5f, 2},
    {&g_sub_seen[7], &g_sub_task[7], 0x79, 65, 572, 13, 4, {176.2f, 210.0f, 242.7f, 309.2f}, 368.0f, 458.5f, 3},
    // the title's NEW GAME: DIFFICULTY's EASY, NORMAL, HARD and EXPERT
    {&g_sub_seen[19], nullptr, 0x3EA595, 0, 545, 18, 4, {162.8f, 200.1f, 237.5f, 274.8f}},
    // the title's EXTRAS (GALLERY, MUSIC PLAYER and a third once it is open; past the last the cursor goes round)
    {.seen = &g_sub_seen[8], .task = nullptr, .cursor = 0x3EA59C, .x0 = 0, .x1 = 545, .half = 18, .count = 3,
     .y = {163.4f, 200.1f, 237.4f}},
    // the title's LOAD GAME: ten slots, four shown, side by side; the arrows step the cursor
    {.seen = &g_sub_seen[9], .task = nullptr, .cursor = 0x3EA596, .x0 = 124, .x1 = 203, .half = 54,
     .count = 4, .y = {138.6f, 258.2f, 378.4f, 498.6f}, .across = true, .first = TitleLoadFirst, .buttons = 2,
     .button = {{40, 145, 84, 185, 3}, {556, 145, 600, 185, 4}}},
    // the pause menu's SAVE GAME / LOAD GAME: ten slots, five shown (in LOAD GAME the empty ones skipped)
    {.seen = &g_sub_seen[10], .task = &g_sub_task[10], .cursor = 0x74, .x0 = 89, .x1 = 571, .half = 22,
     .count = 5, .y = {159.9f, 208.3f, 256.7f, 304.6f, 352.4f}, .first = PauseSlotsFirst, .buttons = 2,
     .button = {{60, 140, 89, 168, 1}, {60, 350, 89, 378, 2}}},
    // the pause menu's RESTART and QUIT GAME, YES (1) over NO (0)
    {.seen = &g_sub_seen[11], .task = &g_sub_task[11], .cursor = 0x7A, .x0 = 68, .x1 = 572, .half = 13.5f,
     .count = 2, .y = {280.6f, 253.2f}, .flip = true},
    {.seen = &g_sub_seen[12], .task = &g_sub_task[12], .cursor = 0x7C, .x0 = 68, .x1 = 572, .half = 13.5f,
     .count = 2, .y = {280.6f, 253.2f}, .flip = true},
    {.seen = &g_sub_seen[13], .task = &g_sub_task[13], .cursor = 0x7B, .x0 = 68, .x1 = 572, .half = 13.5f,
     .count = 2, .y = {280.6f, 253.2f}, .flip = true},
    // the pause menu's INVENTORY: seven rows, those with nothing skipped; the SKILLS tab and its arrow
    {.seen = &g_sub_seen[14], .task = &g_sub_task[14], .cursor = 0x72, .x0 = 88, .x1 = 401, .half = 13.5f,
     .count = 7, .y = {179.7f, 207.7f, 235.1f, 263.1f, 291.1f, 319.1f, 347.1f}, .mask = 0x128, .buttons = 1,
     .button = {{320, 118, 595, 148, 4}}},
    // SKILLS: no rows to choose, the list scrolls (the arrows, the wheel); the INVENTORY tab and its arrow
    {.seen = &g_sub_seen[15], .task = &g_sub_task[15], .cursor = 0x73, .x0 = 0, .x1 = 0, .half = 0, .count = 0,
     .y = {}, .buttons = 3, .button = {{45, 118, 320, 148, 3}, {60, 160, 90, 190, 1}, {60, 350, 90, 378, 2}}},
    // the title's LOAD GAME, a slot chosen: "Load BREAKDOWN data?" YES (0) over NO (1), the task's +0x94 bit 1
    {.seen = &g_sub_seen[17], .task = &g_sub_task[17], .cursor = 0x94, .x0 = 355, .x1 = 495, .half = 18,
     .count = 2, .y = {235.1f, 272.5f}, .bit = 1},
    // the title OPTIONS' DEFAULT: "Revert to default settings?" YES (0) over NO (1), the task's +0x94 bit 1
    {.seen = &g_sub_seen[20], .task = &g_sub_task[20], .cursor = 0x94, .x0 = 440, .x1 = 565, .half = 18,
     .count = 2, .y = {232.8f, 270.1f}, .bit = 1},
    // the pause menu's SAVE GAME onto a slot that holds one: "Overwrite BREAKDOWN data?" YES (1) over NO (0)
    {.seen = &g_sub_seen[18], .task = &g_sub_task[18], .cursor = 0x7D, .x0 = 96, .x1 = 566, .half = 13.5f,
     .count = 2, .y = {351.8f, 323.8f}, .flip = true},
    // GAME OVER's RETRY (0) and QUIT GAME (1)
    {.seen = &g_sub_seen[16], .task = &g_sub_task[16], .cursor = 0x4C, .x0 = 69, .x1 = 570, .half = 13.5f,
     .count = 2, .y = {311.0f, 339.0f}},
};
constexpr int kListCount = int(sizeof(kLists) / sizeof(kLists[0]));

uint32_t TaskOf(const List& l) { return l.task ? l.task->load() : 0; }

int CursorOf(const List& l) {
    if (&l == &kLists[0] && g_exit_chosen) return 4;  // EXIT GAME, the title main menu's fifth
    int v;
    if (!l.task) v = R8(l.cursor);
    else if (uint32_t t = l.task->load()) v = R8(t + l.cursor);
    else return -1;
    return l.bit >= 0 ? (v >> l.bit) & 1 : v;
}

// the entry under the pointer, as the cursor's value; -1 none (or one that cannot be chosen)
int EntryAt(const List& l, float x, float y) {
    float along = l.across ? x : y, side = l.across ? y : x;
    if (side < l.x0 || side > l.x1) return -1;
    for (int i = 0; i < l.count; i++) {
        if (std::abs(along - l.y[i]) > l.half) continue;
        uint32_t task = TaskOf(l);
        int at = i + (l.first ? l.first(task) : 0);
        if (l.mask && task && !((kernel::R32(task + l.mask) >> at) & 1)) return -1;
        return at;
    }
    return -1;
}

int ButtonAt(const List& l, float x, float y) {
    for (int i = 0; i < l.buttons; i++) {
        const Button& b = l.button[i];
        if (x >= b.x0 && x <= b.x1 && y >= b.y0 && y <= b.y1) return b.dpad;
    }
    return 0;
}

enum Act { kNone, kA, kLeft, kRight, kButton };
}  // namespace

// the submenus' states
#define RS_SUB_STATE(n, name, with_task)                              \
    void name(X86Context& ctx, uint8_t*) {                            \
        if (with_task) g_sub_task[n] = kernel::R32(ctx.esp + 4);      \
        g_sub_seen[n] = NowMs();                                      \
    }
RS_SUB_STATE(0, RsTitleGameOptions, false)
RS_SUB_STATE(1, RsTitleController, false)
RS_SUB_STATE(2, RsTitleAdjust, false)
RS_SUB_STATE(3, RsTitleSound, false)
RS_SUB_STATE(4, RsPauseGameOptions, true)
RS_SUB_STATE(5, RsPauseController, true)
RS_SUB_STATE(6, RsPauseAdjust, true)
RS_SUB_STATE(7, RsPauseSound, true)
RS_SUB_STATE(8, RsTitleExtras, false)       // 0x11A960
RS_SUB_STATE(9, RsTitleLoad, false)          // 0x11AC30
RS_SUB_STATE(10, RsPauseSlots, true)        // 0x126C80
RS_SUB_STATE(11, RsPauseRestart, true)      // 0x1229C0
RS_SUB_STATE(12, RsPauseQuit, true)         // 0x123BC0
RS_SUB_STATE(13, RsPauseQuitOther, true)    // 0x126100
RS_SUB_STATE(14, RsPauseInventory, true)    // 0x1242E0
RS_SUB_STATE(15, RsPauseSkills, true)       // 0x122780
RS_SUB_STATE(17, RsTitleLoadConfirm, true)  // 0x1196C0
RS_SUB_STATE(18, RsPauseOverwrite, true)    // 0x122860
RS_SUB_STATE(19, RsTitleDifficulty, false)  // 0x119BA0
RS_SUB_STATE(20, RsTitleRevert, true)       // 0x118C30

// GAME OVER's task (MT_GAMEOVER, 0x1139D0 each frame): its +0x34 at 4 while RETRY / QUIT GAME wait for A
void RsGameOver(X86Context& ctx, uint8_t*) {
    uint32_t task = kernel::R32(ctx.esp + 4);
    if (kernel::R32(task + 0x34) != 4 || kernel::R32(task + 0x5C) == 1) return;
    g_sub_task[16] = task;
    g_sub_seen[16] = NowMs();
}

namespace game {
bool KnownMenuUp();
std::atomic<bool> g_pointer_awake{false};
std::atomic<int64_t> g_mouse_pressed_ms{0};  // the d-pad pressed lately by the mouse (its moves, clicks, wheel)
std::atomic<bool> g_sleep_asked{false};
bool PointerAwake() { return g_pointer_awake && !GlyphsController(); }  // keyboard_mouse.cpp: the pointer shown
// menu.cpp: the controller used; the pointer hidden till the mouse moves again
void PointerSleep() {
    if (g_pointer_awake.exchange(false)) LOGI("mouse pointer: asleep (the controller)");
    g_sleep_asked = true;
}
// keyboard_mouse.cpp: a wheel notch pressed the d-pad; the cursor moving is the mouse's, and wakes the pointer
void MenuWheelPress() {
    g_mouse_pressed_ms = NowMs();
    if (KnownMenuUp()) g_pointer_awake = true;
}

// one of the lists the pointer knows is up: the pointer is shown over those only (not over a loading screen)
// keyboard_mouse.cpp: a list waiting for its choice right now (GAME OVER's while play's view still draws behind it)
bool MenuListWaiting() {
    int64_t now = NowMs();
    for (int i = 0; i < kListCount; i++)
        if (now - kLists[i].seen->load() < 150) return true;
    return false;
}

bool KnownMenuUp() {
    if (g_from != kClosed) return false;
    int64_t now = NowMs();
    for (int i = 0; i < kListCount; i++)
        if (now - kLists[i].seen->load() < 500) return true;  // kept through a list's change, a short animation
    return false;
}

MenuMouse MenuMouseStep(bool over, float gx, float gy, bool click) {
    MenuMouse out;
    static int target = -1, dir = 0, list_was = -1, pressed_at = -1, button = 0, stuck = 0, given_up = -1;
    static Act pending = kNone;
    static bool phase = false;
    static float last_x = -1e9f, last_y = -1e9f;
    // the list up now: the one entered last, lately
    int list = -1;
    int64_t newest = 0, now = NowMs();
    for (int i = 0; i < kListCount; i++) {
        int64_t t = kLists[i].seen->load();
        if (now - t < 150 && t > newest) newest = t, list = i;
    }
    if (g_from != kClosed) {  // RECOMP SETTINGS or EXIT GAME's question takes the mouse itself, the pointer kept
        target = -1, pending = kNone, phase = false, list_was = -2;
        return out;
    }
    // the pointer asleep, hidden and choosing nothing, from a list coming up after none (a loading screen, a cut
    // scene) or the cursor moved by the keyboard or a pad; the mouse moved or clicked wakes it
    static float sleep_x = 0, sleep_y = 0;
    static int cursor_was = -1;
    auto sleep = [&] {
        if (g_pointer_awake) LOGI("mouse pointer: asleep");
        g_pointer_awake = false;
        sleep_x = gx;
        sleep_y = gy;
        target = -1;
        pending = kNone;
        pressed_at = -1;
    };
    if (list != list_was) {
        if (list_was == -1) sleep();  // from none (not from a screen of ours)
        target = -1, pending = kNone, pressed_at = -1, list_was = list, cursor_was = -1;
    }
    if (list < 0) {
        phase = false;
        sleep();
        return out;
    }
    out.known = true;
    const List& l = kLists[list];
    int cursor = CursorOf(l);
    if (cursor_was >= 0 && cursor != cursor_was && now - g_mouse_pressed_ms.load() > 250) sleep();  // not our press
    if (g_sleep_asked.exchange(false)) sleep();
    bool controller = GlyphsController();  // the controller the last thing used (MenuPad), the mouse not since
    if (controller && g_pointer_awake) sleep();
    cursor_was = cursor;
    if (!g_pointer_awake) {
        float dx = gx - sleep_x, dy = gy - sleep_y;
        if (!click && (controller || dx * dx + dy * dy < 4.0f * 4.0f)) {
            phase = false;
            return out;
        }
        g_pointer_awake = true;
        LOGI("mouse pointer: awake (%s)", click ? "a click" : "moved");
        last_x = sleep_x;  // the waking move is a move: the entry under it is aimed at
        last_y = sleep_y;
    }
    int hover = over ? EntryAt(l, gx, gy) : -1;
    bool moved = std::abs(gx - last_x) > 0.5f || std::abs(gy - last_y) > 0.5f;
    last_x = gx;
    last_y = gy;
    auto aim = [&](int t) {
        if (t != target) stuck = 0, pressed_at = -1;
        target = t;
        dir = t > cursor ? 1 : t < cursor ? -1 : 0;
    };
    if (hover != given_up) given_up = -1;
    if (hover >= 0 && moved && hover != cursor && hover != given_up) aim(hover);
    if (click && hover >= 0) {
        aim(hover);
        bool value = l.vx0 > 0 && hover < l.valued && gx >= l.vx0;
        pending = !value ? kA : gx < l.vmid ? kLeft : kRight;
    } else if (click && over) {
        if (int b = ButtonAt(l, gx, gy)) {
            target = -1;
            pending = kButton;
            button = b;
        }
    }
    if (phase) {  // the poll letting go
        phase = false;
        return out;
    }
    if (target >= 0 && cursor >= 0) {
        int left = target - cursor;
        bool back = pressed_at >= 0 && (cursor - pressed_at) * dir < 0;  // round past the end
        if (pressed_at >= 0) stuck = cursor == pressed_at ? stuck + 1 : 0;  // pressed, and the cursor not moving
        if (left == 0 || dir == 0 || (left > 0) != (dir > 0) || back || stuck >= 4) {
            if (stuck >= 4) given_up = target;  // not aimed at again until the pointer leaves it
            stuck = 0;
            target = -1;  // there, or past it (an entry the game skips)
            pressed_at = -1;
        } else {
            bool up = (dir < 0) != l.flip;
            out.dpad = l.across ? (dir > 0 ? 4 : 3) : up ? 1 : 2;  // d-pad right, left; up, down
            pressed_at = cursor;
            g_mouse_pressed_ms = now;
            phase = true;
            return out;
        }
    }
    if (pending != kNone) {
        Act act = pending;
        pending = kNone;
        if (act == kButton) {
            out.dpad = button;
            phase = true;
            g_mouse_pressed_ms = now;
        } else if (hover >= 0 && hover == cursor) {
            if (act == kA) out.a = true;
            else out.dpad = act == kLeft ? 3 : 4;  // d-pad left, right
            phase = true;
            g_mouse_pressed_ms = now;
        }
    }
    return out;
}
}  // namespace game
