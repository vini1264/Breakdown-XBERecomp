#include "gpu/shader_recipes.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <mutex>
#include <unordered_map>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <thread>

#include "app/app.h"
#include "core/log.h"
#include "gpu/pipeline_cache.h"

namespace gpu::recipes {

namespace {

// bump when what a recipe holds changes; a key struct's size is kept too, so one grown since is left alone
constexpr uint8_t kVersion = 1;
enum VertexFlags : uint8_t { kProg = 1, kSprite = 2, kPretransformed = 4, kQuad = 8 };

struct Header {
    uint8_t kind, version;
    uint16_t key_size;  // sizeof FixedKey or PixelKey when it was written
};

template <class T>
void Put(std::vector<uint8_t>& out, const T& v) {
    const auto* b = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), b, b + sizeof(T));
}

template <class T>
bool Get(const std::vector<uint8_t>& in, size_t& at, T& v) {
    if (at > in.size() || in.size() - at < sizeof(T)) return false;
    std::memcpy(&v, in.data() + at, sizeof(T));
    at += sizeof(T);
    return true;
}

struct Names {
    std::mutex lock;
    std::unordered_map<uint64_t, uint64_t> of_source;  // a source hash to the recipe that made it
    std::unordered_map<uint64_t, std::vector<uint8_t>> by_id;
};
Names& N() {
    static Names* n = new Names;  // build threads may still use it at exit
    return *n;
}

}  // namespace

std::vector<uint8_t> Vertex(const VertexInputs& v, bool quad) {
    std::vector<uint8_t> out;
    Put(out, Header{kVertex, kVersion, uint16_t(sizeof(FixedKey))});
    uint8_t flags = (v.prog ? kProg : 0) | (v.sprite ? kSprite : 0) | (v.pretransformed ? kPretransformed : 0) |
                    (quad ? kQuad : 0);
    Put(out, flags);
    Put(out, v.regs);
    Put(out, v.decode);
    Put(out, v.prog ? FixedKey{} : v.fk);
    uint32_t n = v.prog && v.program ? uint32_t(v.program->size()) : 0;
    Put(out, n);
    if (n) {
        const auto* b = reinterpret_cast<const uint8_t*>(v.program->data());
        out.insert(out.end(), b, b + size_t(n) * 4);
    }
    return out;
}

std::vector<uint8_t> Pixel(const PixelKey& k) {
    std::vector<uint8_t> out;
    Put(out, Header{kPixel, kVersion, uint16_t(sizeof(PixelKey))});
    Put(out, k);
    return out;
}

uint64_t Id(const std::vector<uint8_t>& recipe) { return Hash(recipe.data(), recipe.size()) | 1; }

void Note(const std::vector<uint8_t>& recipe, uint64_t source_hash) {
    uint64_t id = Id(recipe);
    {
        Names& n = N();
        std::lock_guard lock(n.lock);
        n.of_source[source_hash] = id;
        if (!n.by_id.try_emplace(id, recipe).second) return;
    }
    cache::AddRecipe(recipe.data(), recipe.size());
}

uint64_t RecipeOf(uint64_t source_hash) {
    Names& n = N();
    std::lock_guard lock(n.lock);
    auto it = n.of_source.find(source_hash);
    return it == n.of_source.end() ? 0 : it->second;
}

const std::vector<uint8_t>* Find(uint64_t id) {
    Names& n = N();
    std::lock_guard lock(n.lock);
    auto it = n.by_id.find(id);
    return it == n.by_id.end() ? nullptr : &it->second;  // entries are never removed
}

bool Source(const std::vector<uint8_t>& recipe, Kind& kind, std::string& hlsl) {
    size_t at = 0;
    Header h{};
    if (!Get(recipe, at, h) || h.version != kVersion) return false;
    if (h.kind == kPixel) {
        PixelKey k{};
        if (h.key_size != sizeof(PixelKey) || !Get(recipe, at, k)) return false;
        kind = kPixel;
        hlsl = PixelHlsl(k);
        return true;
    }
    if (h.kind != kVertex || h.key_size != sizeof(FixedKey)) return false;
    uint8_t flags = 0;
    VertexInputs v;
    uint32_t n = 0;
    if (!Get(recipe, at, flags) || !Get(recipe, at, v.regs) || !Get(recipe, at, v.decode) || !Get(recipe, at, v.fk) ||
        !Get(recipe, at, n) || recipe.size() - at != size_t(n) * 4)
        return false;
    std::vector<uint32_t> program(n);
    if (n) std::memcpy(program.data(), recipe.data() + at, size_t(n) * 4);
    v.prog = flags & kProg;
    v.sprite = flags & kSprite;
    v.pretransformed = flags & kPretransformed;
    v.program = &program;
    kind = kVertex;
    hlsl = VertexSource(v, flags & kQuad);
    return true;
}

size_t Warm(const std::function<uint64_t(Kind, std::string)>& reg, const std::function<void(uint64_t)>& compile,
            const std::function<void(std::function<void()>)>& post) {
    std::vector<std::vector<uint8_t>> all = cache::Recipes();
    for (auto& r : all) {
        // made into source on the build thread too: thousands of them would hold up the start
        post([reg, compile, r = std::move(r)] {
            Kind kind;
            std::string hlsl;
            if (!Source(r, kind, hlsl)) return;
            uint64_t hash = reg(kind, std::move(hlsl));
            Note(r, hash);
            compile(hash);
        });
    }
    if (!all.empty()) LOGI("shader recipes: %zu shaders from earlier runs being made", all.size());
    return all.size();
}

namespace {

struct Progress {
    std::atomic<size_t> done{0}, failed{0};
    size_t total = 0;
};
Progress* g_progress = nullptr;

LRESULT CALLBACK ProgressProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER) {
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    if (msg == WM_PAINT && g_progress) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        size_t done = g_progress->done, total = std::max<size_t>(g_progress->total, 1);
        wchar_t text[128];
        swprintf(text, 128, L"Building shaders for Direct3D 12, Direct3D 11 and Vulkan: %zu of %zu", done,
                 g_progress->total);
        SetBkMode(dc, TRANSPARENT);
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        RECT tr{12, 12, rc.right - 12, 40};
        DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_SINGLELINE);
        RECT bar{12, 48, rc.right - 12, 68};
        FrameRect(dc, &bar, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));
        bar.right = bar.left + LONG((bar.right - bar.left) * double(done) / double(total));
        HBRUSH fill = CreateSolidBrush(RGB(60, 120, 200));
        FillRect(dc, &bar, fill);
        DeleteObject(fill);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_CLOSE) return 0;  // runs to the end: what is compiled is kept as it goes anyway
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND OpenProgress() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = ProgressProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32514));  // IDC_WAIT
    std::wstring cls = std::wstring(app::kGame.name) + L"BuildShaders";
    wc.lpszClassName = cls.c_str();
    RegisterClassExW(&wc);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_MINIMIZEBOX;
    RECT r{0, 0, 560, 80};
    AdjustWindowRect(&r, style, FALSE);
    int w = r.right - r.left, h = r.bottom - r.top;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, app::kGame.title, style, (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                                (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    SetTimer(hwnd, 1, 100, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    return hwnd;
}

}  // namespace

int BuildAll() {
    g_reversed_depth = true;  // as every renderer sets it
    cache::OpenShaderFiles();
    std::vector<std::vector<uint8_t>> all = cache::Recipes();
    struct Job {
        std::string hlsl;
        Kind kind;
    };
    std::vector<Job> jobs;
    size_t old = 0;
    for (auto& r : all) {
        Job j;
        if (Source(r, j.kind, j.hlsl)) jobs.push_back(std::move(j));
        else old++;
    }
    if (jobs.empty()) {
        MessageBoxW(nullptr,
                    old ? L"The shader recipes were all written by an older build. Play once to gather them again."
                        : L"No shader recipes yet: they are gathered as the game is played, from this build on.",
                    app::kGame.short_title, MB_ICONINFORMATION);
        return 0;
    }
    // Direct3D 11 and 12 share one bytecode (shader model 5), Vulkan gets SPIR-V (shader model 6)
    static ShaderStore store;
    Progress progress;
    progress.total = jobs.size() * 2;
    g_progress = &progress;
    auto started = std::chrono::steady_clock::now();
    for (Job& j : jobs) {
        for (const char* model : {"5_0", "6_0"}) {
            std::string profile = std::string(j.kind == kVertex ? "vs_" : "ps_") + model;
            uint64_t hash = store.Register(j.hlsl, "main", profile.c_str());
            cache::Post([hash, &progress] {
                bool pending = false;
                if (!store.EnsureCode(hash, true, pending)) progress.failed++;
                progress.done++;
            });
        }
    }
    HWND hwnd = OpenProgress();
    while (progress.done < progress.total) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    DestroyWindow(hwnd);
    g_progress = nullptr;
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    LOGI("shader recipes: %zu shaders built for every renderer in %.1f s, %zu failed, %zu from an older build", jobs.size(),
         secs, size_t(progress.failed), old);
    wchar_t text[256];
    swprintf(text, 256, L"%zu shaders built for Direct3D 12, Direct3D 11 and Vulkan in %.0f seconds.%s", jobs.size(),
             secs, progress.failed ? L"\nSome failed to compile: see the log in the logs folder." : L"");
    MessageBoxW(nullptr, text, app::kGame.short_title, MB_ICONINFORMATION);
    return 0;
}

}  // namespace gpu::recipes
