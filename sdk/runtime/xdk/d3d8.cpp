// Direct3D 8 (XDK 4831, 5659 and 5849) entry points the title calls, implemented on the host renderer.
// Resource creation, locking and the XG helpers stay recompiled: they only manage memory.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/diag.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/simple_dirty.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

using namespace kernel;

namespace dispatch {
bool InCode(uint32_t va);  // cpu/dispatch.cpp
}

// configs written before the SDK knew the name
#ifndef SYM_D3DDevice_BeginPush
#define SYM_D3DDevice_BeginPush FFFFFE00
#define HAS_D3DDevice_BeginPush 0
#endif
#ifndef SYM_D3DDevice_EndPush
#define SYM_D3DDevice_EndPush FFFFFE01
#define HAS_D3DDevice_EndPush 0
#endif
#ifndef HAS_D3D_FvfShader
#define SYM_D3D_FvfShader 0
#define HAS_D3D_FvfShader 0
#endif
#ifndef HAS_D3D_InternalAddRef
#define SYM_D3D_InternalAddRef 0
#define HAS_D3D_InternalAddRef 0
#endif
#ifndef HAS_D3D_InternalRelease
#define SYM_D3D_InternalRelease 0
#define HAS_D3D_InternalRelease 0
#endif
#ifndef HAS_D3D_InitDefaultState
#define SYM_D3D_InitDefaultState 0
#define HAS_D3D_InitDefaultState 0
#endif
#ifndef SYM_D3DDevice_SetPalette
#define SYM_D3DDevice_SetPalette FFFFFE02
#define HAS_D3DDevice_SetPalette 0
#endif
#ifndef SYM_D3DDevice_GetVertexShaderFunction
#define SYM_D3DDevice_GetVertexShaderFunction FFFFFE03
#define HAS_D3DDevice_GetVertexShaderFunction 0
#endif
#ifndef SYM_D3DDevice_GetTile
#define SYM_D3DDevice_GetTile FFFFFE04
#define HAS_D3DDevice_GetTile 0
#endif
#ifndef SYM_D3DDevice_SetRenderTargetFast
#define SYM_D3DDevice_SetRenderTargetFast FFFFFE05
#define HAS_D3DDevice_SetRenderTargetFast 0
#endif
#ifndef SYM_D3DDevice_LoadVertexShaderProgram
#define SYM_D3DDevice_LoadVertexShaderProgram FFFFFE06
#define HAS_D3DDevice_LoadVertexShaderProgram 0
#endif
#ifndef SYM_D3DDevice_GetRasterStatus
#define SYM_D3DDevice_GetRasterStatus FFFFFE07
#define HAS_D3DDevice_GetRasterStatus 0
#endif
#ifndef SYM_D3DDevice_Reset
#define SYM_D3DDevice_Reset FFFFFE08
#define HAS_D3DDevice_Reset 0
#endif
#ifndef SYM_D3DDevice_RunPushBuffer
#define SYM_D3DDevice_RunPushBuffer FFFFFE09
#define HAS_D3DDevice_RunPushBuffer 0
#endif
#ifndef SYM_D3D_BlockOnNonSurfaceResource
#define SYM_D3D_BlockOnNonSurfaceResource FFFFFE0A
#define HAS_D3D_BlockOnNonSurfaceResource 0
#endif
#ifndef SYM_D3DDevice_SetBackBufferScale
#define SYM_D3DDevice_SetBackBufferScale FFFFFE0B
#define HAS_D3DDevice_SetBackBufferScale 0
#endif
#ifndef SYM_D3DDevice_DrawIndexedVerticesUP
#define SYM_D3DDevice_DrawIndexedVerticesUP FFFFFE0C
#define HAS_D3DDevice_DrawIndexedVerticesUP 0
#endif
#ifndef SYM_D3DDevice_InsertCallback
#define SYM_D3DDevice_InsertCallback FFFFFE0D
#define HAS_D3DDevice_InsertCallback 0
#endif
#ifndef SYM_D3DDevice_BeginPushBuffer
#define SYM_D3DDevice_BeginPushBuffer FFFFFE0E
#define HAS_D3DDevice_BeginPushBuffer 0
#endif
#ifndef SYM_D3DDevice_EndPushBuffer
#define SYM_D3DDevice_EndPushBuffer FFFFFE0F
#define HAS_D3DDevice_EndPushBuffer 0
#endif

// runs hardware commands; chain follows the jumps and calls of a run push buffer and stops at end (pushbuffer.cpp)
static void RunCommands(X86Context* ctx, uint32_t begin, uint32_t end, bool chain);

namespace d3d {

namespace {

// D3D globals of this build
constexpr hle::Va kDevice = SYM(D3D_Device);        // the static CDevice, g_pDevice points at it
constexpr hle::Va kDevicePtr = SYM(D3D_pDevice);
constexpr hle::Va kIndexData = SYM(D3D_IndexData);  // index data base the inline draws read
constexpr hle::Va kDirtyFlags = SYM(D3D_DirtyFlags);
constexpr hle::Va kTextureState = SYM(D3D_DeferredTextureState);  // [4][32]
constexpr hle::Va kRenderState = SYM(D3D_RenderState);            // [166]
constexpr hle::Va kStreams = SYM(D3D_Streams);                    // [16] stride, offset, buffer
constexpr hle::Va kSimpleEncode = SYM(D3D_SimpleRenderStateEncode);

// CDevice fields mirrored so the recompiled getters and resource code see what the XDK would
constexpr uint32_t kDevPush = XDK_CDevice_Push, kDevThreshold = XDK_CDevice_PushThreshold,
                   kDevBaseVertex = XDK_CDevice_BaseVertex, kDevIndexBuffer = XDK_CDevice_IndexBuffer,
                   kDevTextures = XDK_CDevice_Textures, kDevRenderTarget = XDK_CDevice_RenderTarget,
                   kDevDepth = XDK_CDevice_Depth, kDevSwapCount = XDK_CDevice_SwapCount,
                   kDevBackBuffer = XDK_CDevice_BackBuffer, kDevFrontBuffer = XDK_CDevice_FrontBuffer,
                   kDevZScale = XDK_CDevice_ZScale, kDevSuperX = XDK_CDevice_SuperSampleX,
                   kDevSuperY = XDK_CDevice_SuperSampleY, kDevTransforms = XDK_CDevice_Transforms,
                   kDevPalettes = XDK_CDevice_Palettes;
constexpr uint32_t kStageStates = XDK_TextureState_Stage, kStreamSize = XDK_Stream_Size;

gpu::State g_state;
std::unique_ptr<gpu::Backend> g_backend;
std::recursive_mutex g_lock;

// set between BeginPushBuffer and EndPushBuffer: calls run for the device fields the title reads, nothing is drawn
bool g_recording = false;
int g_replaying = 0;  // a recorded list runs: its calls are not recorded again
bool Recording() { return g_recording && !g_replaying; }
// set while one push buffer run is written to the log command by command (see kTraceRuns)
bool g_trace = false;
// push buffer runs written to the log command by command: the first ones of the frame F3 captures
constexpr uint32_t kTraceRuns = 6;
uint32_t g_trace_runs_left = 0;
// where draws go: nowhere while a push buffer is recorded
gpu::Backend* Out() { return g_recording ? nullptr : g_backend.get(); }

// Culling a title pushes itself: Breakdown's materials turn it off with method 0x308 before every mesh. Enable,
// face and front face make the CullMode the renderer reads, the winding culled or none; the API's CullMode sets the
// three as the library would (back faces culled, the front the other winding).
constexpr uint32_t kMCullEnable = 0x308, kMCullFace = 0x39C, kMFrontFace = 0x3A0;
constexpr uint32_t kCullFaceFront = 0x404, kCullFaceBack = 0x405, kFrontCw = 0x900;
struct PushedCull {
    uint32_t enable = 1, face = kCullFaceBack, front = kFrontCw ^ 1;
} g_cull;

void ApplyCull() {
    g_state.rs[gpu::kRsCullMode] = !g_cull.enable          ? 0
                                   : g_cull.face == kCullFaceFront ? g_cull.front
                                                                   : g_cull.front ^ 1;
}

// A stage's address modes pushed as commands: U in bits 0-3, V 8-11, W 16-19, the console's values the same as
// D3DTADDRESS's. Breakdown's recorded push buffers set them so; the deferred table keeps whatever was set last through
// the API (a shadow map's border, another texture's clamp), and its tiled glass was drawn clamped into streaks.
constexpr uint32_t kMTextureAddress = 0x1B08, kMTextureStride = 0x40;
void ApplyTextureAddress(uint32_t method, uint32_t v) {
    if (method < kMTextureAddress || method >= kMTextureAddress + 4 * kMTextureStride) return;
    if ((method - kMTextureAddress) % kMTextureStride) return;
    auto& t = g_state.tss[(method - kMTextureAddress) / kMTextureStride];
    t[gpu::kTssAddressU] = v & 0xF;
    t[gpu::kTssAddressV] = v >> 8 & 0xF;
    t[gpu::kTssAddressW] = v >> 16 & 0xF;
}

// every write to g_state.simple goes through here or marks it
void SetSimple(uint32_t method, uint32_t v) {
    g_state.simple[method >> 2] = v;
    gpu::MarkSimple(method >> 2);
    ApplyTextureAddress(method, v);
    if (method == kMCullEnable || method == kMCullFace || method == kMFrontFace) {
        (method == kMCullEnable ? g_cull.enable : method == kMCullFace ? g_cull.face : g_cull.front) = v;
        ApplyCull();
    }
}

std::unordered_map<uint32_t, std::shared_ptr<gpu::VertexShader>> g_vs;
std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> g_ps;
std::array<uint32_t, 3> g_buffers{};  // front, back surfaces
uint32_t g_buffer_count = 2;
uint32_t g_depth = 0;
// the console's frame buffers are the multisample factor times the asked size, and after SetBackBufferScale it draws
// to only their top-left part; CopyRects blits those pixels as they lie
uint32_t g_ms_x = 1, g_ms_y = 1;
float g_bb_x = 1, g_bb_y = 1;
uint32_t g_scratch_push = 0, g_scratch_size = 0;
uint32_t g_walk = 0;  // first scratch command not read yet

// What a frame drew and by which path, written to the log now and then: a screen that shows nothing tells here
// whether the title asked for nothing or what it asked for was lost
struct FrameStats {
    uint32_t draws = 0, indexed = 0, up = 0, inline_prims = 0, arrays = 0, immediate = 0;
    uint32_t unrecorded = 0;     // draws while a push buffer records, run later from its list
    uint32_t runs = 0, replays = 0, records = 0;
    uint32_t walk_draws = 0;     // draw methods the title pushed itself, which a walk of the scratch skips
    uint32_t walk_states = 0;    // state methods the title pushed itself, skipped the same way
    uint32_t walk_stops = 0;     // walks cut short by a word that is no method
    uint32_t walk_outside = 0;   // walks skipped: the device's push pointer outside the scratch
    std::bitset<192> constants;  // vertex constants written, by any path
};

// the vertex constants written this frame as D3D register ranges (c-96..c95), e.g. "-38..-37 0..11"
std::string ConstantRanges(const std::bitset<192>& b) {
    std::string out;
    for (int r = 0; r < 192;) {
        if (!b[r]) {
            r++;
            continue;
        }
        int e = r;
        while (e + 1 < 192 && b[e + 1]) e++;
        out += " " + std::to_string(r - 96) + (e > r ? ".." + std::to_string(e - 96) : "");
        r = e + 1;
    }
    return out.empty() ? " none" : out;
}
FrameStats g_stats;

// Vertex arrays as the commands last set them: per input register an offset (physical, bit 31 picks the DMA
// context) and a format (D3DVSDT type in the low byte, stride above). A format without components is unused. The
// library sets them when a vertex shader's inputs are given directly (SetVertexShaderInput and its Direct forms)
// and a title can in its own commands; a push buffer the title runs then draws from them.
constexpr uint32_t kArrayUnused = 0x02;  // D3DVSDT_NONE
constexpr uint32_t kArrayOffsets = 0x1720, kArrayFormats = 0x1760, kArrayFormatsEnd = 0x17A0;
std::array<uint32_t, 16> g_array_offset{};
std::array<uint32_t, 16> g_array_format = [] {
    std::array<uint32_t, 16> f;
    f.fill(kArrayUnused);
    return f;
}();

// Whether the arrays above describe the vertices now: true once commands set them, false again when the title sets
// a vertex shader or a stream through the API. The library then sets the arrays itself from the shader's declaration
// and the streams right before its next draw, a push buffer the title runs included; here that draw reads them from
// the device's state instead.
bool g_arrays_pushed = false;

// an array offset or format method stores it; false for any other method
bool ApplyArray(uint32_t m, uint32_t v) {
    if (m >= kArrayOffsets && m < kArrayFormats) g_array_offset[(m - kArrayOffsets) / 4] = v;
    else if (m >= kArrayFormats && m < kArrayFormatsEnd) g_array_format[(m - kArrayFormats) / 4] = v;
    else return false;
    g_arrays_pushed = true;
    return true;
}


uint32_t Dev(uint32_t off) { return R32(kDevice + off); }
void SetDev(uint32_t off, uint32_t v) { W32(kDevice + off, v); }

// The device's own references: a count in bits 19 to 22 of the resource's first dword. A surface's first one
// also holds its parent. The library's functions do it when the image has them, inlined ones are done here.
void AddRef(X86Context& ctx, uint32_t res) {
    if (!res) return;
    if (HAS(D3D_InternalAddRef)) {
        GUEST_CALL(D3D_InternalAddRef, ctx, {res});
        return;
    }
    uint32_t common = R32(res);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) W32(parent, R32(parent) + 0x80000);
    W32(res, R32(res) + 0x80000);
}
// a reference the title holds (the low 16 bits), as D3DResource_AddRef: a surface's first one takes one on the texture
// it belongs to, which the title's D3DResource_Release gives back with its last. Breakdown's render to texture keeps
// GetRenderTarget's surface of a texture and releases it: counted on the surface alone, each release took one from
// the texture, which was freed while still a target and freed again (XMemFree faulting) loading the bettou area.
void AddRefTitle(uint32_t res) {
    if (!res) return;
    uint32_t common = R32(res);
    if (!(common & 0xFFFF) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) AddRefTitle(parent);
    W32(res, R32(res) + 1);
}
void Release(X86Context& ctx, uint32_t res) {
    if (!res) return;
    if (HAS(D3D_InternalRelease)) {
        GUEST_CALL(D3D_InternalRelease, ctx, {res});
        return;
    }
    // the library frees a resource nothing holds any more; without its function the memory stays
    auto drop = [](uint32_t r) {
        W32(r, R32(r) - 0x80000);
        if (!(R32(r) & 0x78FFFF)) LOG_FIRST(8, "d3d: resource %08X is not freed, the image has no D3D_InternalRelease", r);
    };
    uint32_t common = R32(res);
    if ((common & 0x780000) == 0x80000 && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) drop(parent);
    drop(res);
}

void Walk(uint32_t end);
void WalkRange(uint32_t begin, uint32_t end);
// the title sets the vertex shader or a stream: commands pushed before it are read first, the arrays they set
// stop describing the vertices
void ArraysFromApi() {
    Walk(Dev(kDevPush));
    g_arrays_pushed = false;
}

// Hardware commands a caller still pushes go to a scratch buffer, rewound at every request once Walk has read it
uint32_t ScratchPush(uint32_t bytes = 0) {
    Walk(Dev(kDevPush));
    uint32_t need = std::max<uint32_t>(0x10000, (bytes + 0x1FFF) & ~0xFFFu);
    if (need > g_scratch_size) {
        if (g_scratch_push) mem::FreeContiguous(g_scratch_push);
        g_scratch_push = mem::AllocContiguous(need, 0, 0xFFFFFFFF, 0x1000);
        g_scratch_size = need;
    }
    SetDev(kDevPush, g_scratch_push);
    SetDev(kDevThreshold, g_scratch_push + g_scratch_size - 0x1000);
    g_walk = g_scratch_push;
    return g_scratch_push;
}

gpu::Surface SurfaceOf(uint32_t header) {
    gpu::Surface s;
    s.header = header;
    if (header) {
        s.data = R32(header + 4);
        s.format = R32(header + 12);
        s.size = R32(header + 16);
    }
    return s;
}

uint32_t NewSurface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp) {
    uint32_t pitch = (w * bpp + 63) & ~63u;
    uint32_t data = mem::AllocContiguous(pitch * h, 0, 0xFFFFFFFF, 0x1000);
    uint32_t hdr = mem::AllocSystem(24);
    W32(hdr + 0, 0x000D0001);  // surface, one reference, one internal reference held by the device
    W32(hdr + 4, mem::PhysicalFromVirtual(data));
    W32(hdr + 8, 0);
    W32(hdr + 12, 0x00010021 | (fmt << 8));  // dma A, 2D, one level
    W32(hdr + 16, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24);
    W32(hdr + 20, 0);
    return hdr;
}

// A stage's deferred texture states reach the console's GPU only when the library's state flush (Breakdown 0x1C9530,
// texture stages at 0x1C8460) finds the stage's dirty bit, D3D_DirtyFlags bit 0 to 3, which it then clears; the
// table can hold values the GPU never got. Breakdown's tiled window glass sets no address mode of its own: the table
// held a shadow map's border or another texture's clamp, the GPU still the wrap pushed before, and read whole the
// glass was drawn clamped into streaks. g_tss_all: every stage read (the first sync).
constexpr uint32_t kDirtyStages = 0xF;
bool g_tss_all = true;

// Fog the same way: the library's flush pushes fog enable, table mode, start, end and density (and the final
// combiner of the fixed pixel pipeline) only while D3D_DirtyFlags holds the fog bit, which it then clears. A list
// recorded with the bit clear holds no fog at all and draws with whatever fog the GPU has when it runs, and a live
// draw keeps the fog a list left. Taken from the table every draw, Breakdown's helicopter sunset had its sky half grey
// (the table's 1500 to 46486), the sun under the bright pass's threshold and without its glow, the water silver,
// where the console's sky and water are clear and its city hazy.
constexpr uint32_t kDirtyFog = XDK_DirtyFlags_Fog == xdk::kUnknown ? 0 : XDK_DirtyFlags_Fog;
constexpr uint32_t kDirtyLatched = kDirtyStages | kDirtyFog;  // the bits a flush pushes and clears
constexpr uint32_t kFogStates = gpu::kRsRangeFogEnable - gpu::kRsFogEnable + 1;
std::array<uint32_t, kFogStates> g_gpu_fog{};  // the fog states the GPU was last given
bool g_gpu_fog_set = false;

// the frame F3 captures: where stage 0's address modes change, to the log
bool g_tss_trace = false, g_tss_trace_next = false;
uint32_t g_tss_trace_lines = 0;
std::array<uint32_t, 3> g_tss_traced{};
void TraceTss(const char* why) {
    if (!g_tss_trace || g_tss_trace_lines >= 300) return;
    const auto& t = g_state.tss[0];
    std::array<uint32_t, 3> now{t[gpu::kTssAddressU], t[gpu::kTssAddressV], t[gpu::kTssAddressW]};
    if (now == g_tss_traced) return;
    g_tss_traced = now;
    g_tss_trace_lines++;
    LOGI("trace: stage 0 address %u %u %u from %s%s, table %u %u, dirty %08X, after %u draws %u arrays", now[0],
         now[1], now[2], why, g_replaying ? " (replaying a recorded list)" : "", R32(kTextureState),
         R32(kTextureState + 4), R32(kDirtyFlags), g_stats.draws, g_stats.arrays);
}

void SyncDeferred() {
    // deferred states live in the title's memory, the inline SetRenderState and SetTextureStageState write them
    for (uint32_t i = gpu::kRsDeferredFirst; i < gpu::kRsComplexFirst; i++) g_state.rs[i] = R32(kRenderState + i * 4);
    uint32_t dcc = R32(kRenderState + gpu::kRsDepthClipControl * 4);
    if (dcc != g_state.rs[gpu::kRsDepthClipControl])
        LOG_FIRST(8, "d3d: depth clip control %X (clamp %u, cull %u)", dcc, (dcc & gpu::kDccClamp) != 0,
                  (dcc & gpu::kDccCullPrimitive) != 0);
    g_state.rs[gpu::kRsDepthClipControl] = dcc;
    uint32_t dirty = R32(kDirtyFlags);
    if (kDirtyFog) {
        if (!g_gpu_fog_set || (dirty & kDirtyFog)) {
            for (uint32_t i = 0; i < kFogStates; i++) g_gpu_fog[i] = R32(kRenderState + (gpu::kRsFogEnable + i) * 4);
            g_gpu_fog_set = true;
        }
        for (uint32_t i = 0; i < kFogStates; i++) g_state.rs[gpu::kRsFogEnable + i] = g_gpu_fog[i];
    }
    bool all = g_tss_all;
    for (int s = 0; s < 4; s++) {
        if (!g_tss_all && !(dirty >> s & 1)) continue;
        for (uint32_t i = 0; i < gpu::kTssBumpEnvMat00; i++) g_state.tss[s][i] = R32(kTextureState + (s * kStageStates + i) * 4);
    }
    if (dirty & kDirtyLatched) W32(kDirtyFlags, dirty & ~kDirtyLatched);
    g_tss_all = false;
    TraceTss(all ? "a draw reading every stage" : dirty & 1 ? "a draw, stage dirty" : "a draw, stage clean");
}

float ZScale(const gpu::Surface& zs) {
    uint32_t f = zs.header ? (zs.format >> 8) & 0xFF : 0x2E;
    return f == 0x2C || f == 0x30 ? 65535.0f : 16777215.0f;
}

bool g_own_constants = false;  // D3DSCM_NORESERVEDCONSTANTS: c-38 and c-37 are the title's

// c-38 and c-37 hold the viewport scale and offset, as D3D_GetViewportOffsetAndScale computes them
void UpdateViewportConstants() {
    auto& v = g_state.viewport;
    g_state.zscale = ZScale(g_state.zs);
    float hw = v.w * 0.5f, hh = v.h * 0.5f;
    if (!g_own_constants) {
        g_state.vsc[58] = {hw, -hh, (v.max_z - v.min_z) * g_state.zscale, 0};
        g_state.vsc[59] = {v.x + g_state.ss_offset_x + hw, v.y + g_state.ss_offset_y + hh, v.min_z * g_state.zscale, 0};
    }
    // the viewport as the library's SetViewport stores it, for inlined readers
    if (XDK_CDevice_Viewport != xdk::kUnknown) {
        uint32_t p = kDevice + XDK_CDevice_Viewport;
        W32(p, v.x);
        W32(p + 4, v.y);
        W32(p + 8, v.w);
        W32(p + 12, v.h);
        std::memcpy(HostPtr(p + 16), &v.min_z, 4);
        std::memcpy(HostPtr(p + 20), &v.max_z, 4);
    }
}

void SetComplex(uint32_t rs, uint32_t v) {
    g_state.rs[rs] = v;
    W32(kRenderState + rs * 4, v);
    if (rs == gpu::kRsCullMode) {
        g_cull.enable = v != 0;
        if (v) {
            g_cull.face = kCullFaceBack;
            g_cull.front = v ^ 1;
        }
    }
}

// The library's default render and texture stage states; its pushes land in the scratch buffer
void ApplyDefaultStates(X86Context& ctx) {
    if (HAS(D3D_InitDefaultState)) GUEST_CALL(D3D_InitDefaultState, ctx, {});
    else LOG_FIRST(1, "d3d: the image has no D3D_InitDefaultState, default states were not applied");
}

// The frame buffers a D3DPRESENT_PARAMETERS asks for become the device's targets, the viewport covers them. The
// renderer is made at the first ones' size.
void SetFrameBuffers(const char* caller, uint32_t pp) {
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8), count = std::max<uint32_t>(R32(pp + 12), 1);
    uint32_t auto_depth = R32(pp + 0x20), depth_fmt = R32(pp + 0x24), interval = R32(pp + 0x30);
    if (!w) w = 640;
    if (!h) h = 480;
    uint32_t ms = R32(pp + 0x10);  // D3DMULTISAMPLE_TYPE: samples across in bits 4-7, down in bits 0-3
    g_ms_x = std::max<uint32_t>(ms >> 4 & 0xF, 1);
    g_ms_y = std::max<uint32_t>(ms & 0xF, 1);
    LOGI("d3d: %s %ux%u format %X buffers %u depth %u format %X interval %X flags %X", caller, w, h, fmt, count,
         auto_depth, depth_fmt, interval, R32(pp + 0x28));
    uint32_t color_fmt = gpu::LinearColorFormat(fmt);
    uint32_t zf = auto_depth ? gpu::LinearDepthFormat(depth_fmt) : 0;
    // surfaces of the same shape are kept: a title wraps their memory in textures of its own across a Reset
    static std::array<uint32_t, 5> made{};
    std::array<uint32_t, 5> asked{w, h, color_fmt, std::min<uint32_t>(count + 1, 3), zf};
    if (asked != made) {
        made = asked;
        g_buffer_count = asked[3];
        for (uint32_t i = 0; i < g_buffer_count; i++) g_buffers[i] = NewSurface(w, h, color_fmt, 4);
        g_depth = zf ? NewSurface(w, h, zf, zf == 0x30 || zf == 0x31 ? 2 : 4) : 0;  // 0x30 LIN_D16, 0x31 LIN_F16
    }
    if (!g_backend) {
        app::Renderer renderer = gpu::Renderer(app::Get().renderer);
        // the threaded backend keeps the size for a renderer swapped in later
        g_backend = gpu::CreateThreadedBackend(gpu::CreateRenderer(renderer), renderer);
        if (!g_backend->Init(w, h)) {
            LOGE("d3d: renderer init failed");
            wchar_t text[160];
            swprintf(text, std::size(text),
                     L"%hs could not be started. Make sure your graphics card supports it and its driver is up to "
                     L"date.",
                     app::RendererName(renderer));
            // no owner window: this runs on the title's thread and the window may already be fullscreen over the box
            MessageBoxW(nullptr, text, app::kGame.short_title, MB_ICONERROR | MB_TOPMOST);
            kernel::Shutdown(1);
        }
    }
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    SetDev(kDevRenderTarget, g_buffers[1]);
    SetDev(kDevDepth, g_depth);
    SetDev(kDevBackBuffer, g_buffers[1]);
    SetDev(kDevFrontBuffer, g_buffers[1]);
    float one = 1.0f, zs = g_depth && (R32(g_depth + 12) >> 8 & 0xFF) == 0x30 ? 65535.0f : 16777215.0f;
    std::memcpy(HostPtr(kDevice + kDevSuperX), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevSuperY), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevZScale), &zs, 4);
    // fields the library's init sets that inlined library code and the default states read
    if (XDK_CDevice_AutoDepth != xdk::kUnknown) SetDev(XDK_CDevice_AutoDepth, g_depth);
    if (XDK_CDevice_BackBufferScale != xdk::kUnknown) {
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale), &one, 4);
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale + 4), &one, 4);
    }
    g_state.rt = SurfaceOf(g_buffers[1]);
    g_state.zs = SurfaceOf(g_depth);
    UpdateViewportConstants();
}

constexpr bool kVBlank = XDK_CDevice_VBlankCount != xdk::kUnknown && XDK_CDevice_VBlankEvent != xdk::kUnknown &&
                         XDK_CDevice_VBlankCallback != xdk::kUnknown;

// the blanks the vertical blank thread has made, for BlockUntilVerticalBlank
std::mutex g_blank_lock;
std::condition_variable g_blank_cv;
uint64_t g_blanks = 0;
std::atomic<bool> g_blank_thread{false};

// what the library's vertical blank interrupt leaves for the title: count, event, callback
void VerticalBlank(X86Context& ctx) {
    g_blank_thread = true;
    using clock = std::chrono::steady_clock;
    uint32_t info = mem::AllocSystem(12), shown = 0;
    auto next = clock::now();
    for (;;) {
        next = std::max(next + std::chrono::microseconds(16667), clock::now());
        std::this_thread::sleep_until(next);
        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);
        SetDev(XDK_CDevice_VBlankCount, count);
        {
            std::lock_guard<std::mutex> lock(g_blank_lock);
            g_blanks++;
        }
        g_blank_cv.notify_all();
        ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);
        SetEvent(*event);
        if (uint32_t callback = Dev(XDK_CDevice_VBlankCallback)) {
            // blank count, swaps shown, 1 when this blank showed one
            W32(info, count);
            W32(info + 4, swaps);
            W32(info + 8, swaps != shown);
            CallGuest(ctx, callback, {info});
        }
        shown = swaps;
        // the title clears the event in its own memory before a wait, which the host object does not see
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ResetEvent(*event);
    }
}

// Push buffer recording. Between BeginPushBuffer and EndPushBuffer the console's library writes the hardware commands
// of each call into the title's buffer, and RunPushBuffer has the GPU read them later; Breakdown builds every frame so
// and links the buffers with jumps of its own. Here the calls are kept: each still runs when it is made, for the
// device fields and references the title sees, with nothing drawn and the renderer's state put back at the end, and a
// run makes them again. The buffer holds a marker naming the list, so a run finds it wherever the title copies or
// links the buffer, and a buffer recorded again in the same memory reuses its list.
constexpr uint32_t kRecordMagic = 0x52434448;  // 'HDCR'
constexpr uint32_t kMethodNop = 0x100;
constexpr uint32_t kMarkerNop = 2u << 18 | kMethodNop;  // a no-operation with the magic and the list as its data
// two dwords a link of the title may skip over, the no-operation, its two values, the last dword a link writes
constexpr uint32_t kMarkerDwords = 6;
constexpr uint32_t kStackSlots = 12;    // stack dwords kept per call
constexpr uint32_t kMaxBlob = 16u << 20;
constexpr uint32_t kReplayStackRoom = 0x400;  // a run's call frames go this far below the title's stack pointer

using ReplayFn = uint32_t (*)(X86Context&);
// an argument pointing at data the call reads, copied when recorded: the title may reuse its memory
struct Blob {
    int arg;
    uint32_t bytes;
};
struct KeptBlob {
    hle::Loc loc;
    uint8_t slot;
    std::vector<uint8_t> data;
};
enum class OpKind : uint8_t { Call, Walk, Commands };
struct Op {
    OpKind kind = OpKind::Call;
    ReplayFn fn = nullptr;
    const char* name = "";
    uint32_t regs[7] = {};  // eax ecx edx ebx ebp esi edi
    uint32_t stack[kStackSlots] = {};
    std::vector<KeptBlob> blobs;
    std::vector<uint32_t> words;     // Walk: commands a caller pushed, Commands: what EndPush ran
    std::vector<uint32_t> deferred;  // the deferred render and texture stage states a draw read, empty for others
    uint32_t dirty = 0;              // with them: the texture stages dirty then, the ones the console's list pushes
};
struct List {
    std::vector<Op> ops;
};
std::vector<List> g_lists;
uint32_t g_rec_list = 0, g_rec_buffer = 0;
gpu::State g_rec_state;  // the renderer's state when recording began

// the deferred states a draw reads from the title's memory: render states, then the four stages
constexpr uint32_t kDeferredStates = gpu::kRsComplexFirst - gpu::kRsDeferredFirst;
constexpr uint32_t kDeferredStageDwords = kStageStates == xdk::kUnknown ? 0 : 4 * kStageStates;
std::vector<uint32_t> Deferred() {
    std::vector<uint32_t> d(kDeferredStates + kDeferredStageDwords);
    for (uint32_t i = 0; i < kDeferredStates; i++) d[i] = R32(kRenderState + (gpu::kRsDeferredFirst + i) * 4);
    for (uint32_t i = 0; i < kDeferredStageDwords; i++) d[kDeferredStates + i] = R32(kTextureState + i * 4);
    return d;
}
void SetDeferred(const std::vector<uint32_t>& d) {
    for (uint32_t i = 0; i < kDeferredStates; i++) W32(kRenderState + (gpu::kRsDeferredFirst + i) * 4, d[i]);
    for (uint32_t i = 0; i < kDeferredStageDwords; i++) W32(kTextureState + i * 4, d[kDeferredStates + i]);
}

std::vector<uint32_t> Words(uint32_t begin, uint32_t end) {
    std::vector<uint32_t> w(end > begin ? (end - begin) / 4 : 0);
    for (uint32_t i = 0; i < w.size(); i++) w[i] = R32(begin + i * 4);
    return w;
}

// commands a caller pushed while recording, read when the list runs
void CaptureWalk(uint32_t begin, uint32_t end) {
    if (end <= begin) return;
    Op op;
    op.kind = OpKind::Walk;
    op.words = Words(begin, end);
    g_lists[g_rec_list].ops.push_back(std::move(op));
}

// commands an EndPush runs, with the deferred states its primitives read
void RecordCommands(uint32_t begin, uint32_t end) {
    if (end <= begin) return;
    Op op;
    op.kind = OpKind::Commands;
    op.words = Words(begin, end);
    op.deferred = Deferred();
    op.dirty = R32(kDirtyFlags) & kDirtyLatched;
    W32(kDirtyFlags, R32(kDirtyFlags) & ~kDirtyLatched);
    g_lists[g_rec_list].ops.push_back(std::move(op));
}

// The library's state flush, run where the console's library runs it (BeginPush, RunPushBuffer, Begin and
// EndPushBuffer, the draws): the dirty texture stages reach the GPU and their bits clear. Live that is SyncDeferred;
// while recording the stages go in the list, to reach the GPU when it runs. Breakdown sets a stage before
// BeginPushBuffer: the console's flush there pushes it live, ours put it in the list and every run of the list
// clamped the stage, its tiled glass drawn after it in streaks.
void RecordFlush() {
    uint32_t dirty = R32(kDirtyFlags) & kDirtyLatched;
    if (!dirty) return;
    Op op;
    op.kind = OpKind::Commands;
    op.deferred = Deferred();
    op.dirty = dirty;
    W32(kDirtyFlags, R32(kDirtyFlags) & ~kDirtyLatched);
    g_lists[g_rec_list].ops.push_back(std::move(op));
}
void Flush() {
    if (g_replaying) return;  // a list carries its own flushes
    if (Recording()) RecordFlush();
    else SyncDeferred();
}

// where API argument i is: plain stack arguments, or the image's map
inline std::pair<hle::Loc, uint8_t> SlotOf(const ::kernel::Args&, int i) { return {hle::stack, uint8_t(i)}; }
template <class S>
std::pair<hle::Loc, uint8_t> SlotOf(const ::hle::Args<S>&, int i) {
    return {hle::Loc(S::map.loc[i]), S::map.slot[i]};
}

template <class A>
void RecordCall(X86Context& ctx, const A& a, const char* name, ReplayFn fn, bool deferred,
                std::initializer_list<Blob> blobs) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));  // commands pushed before the call keep their place
    Op op;
    op.fn = fn;
    op.name = name;
    const uint32_t regs[7] = {ctx.eax, ctx.ecx, ctx.edx, ctx.ebx, ctx.ebp, ctx.esi, ctx.edi};
    std::copy(regs, regs + 7, op.regs);
    for (uint32_t i = 0; i < kStackSlots; i++) op.stack[i] = R32(ctx.esp + 4 + i * 4);
    for (const Blob& b : blobs) {
        uint32_t ptr = a[b.arg];
        if (!ptr || !b.bytes || b.bytes > kMaxBlob) continue;
        auto [loc, slot] = SlotOf(a, b.arg);
        KeptBlob kept{loc, slot, std::vector<uint8_t>(b.bytes)};
        std::memcpy(kept.data.data(), HostPtr(ptr), b.bytes);
        op.blobs.push_back(std::move(kept));
    }
    if (deferred) {
        op.deferred = Deferred();
        // the library's flush while recording puts the dirty stages in the list and clears their bits
        op.dirty = R32(kDirtyFlags) & kDirtyLatched;
        W32(kDirtyFlags, R32(kDirtyFlags) & ~kDirtyLatched);
    }
    g_lists[g_rec_list].ops.push_back(std::move(op));
}

// guest memory a run copies kept data to, taken back after each call
uint32_t g_arena = 0, g_arena_pos = 0;
constexpr uint32_t kArenaSize = 8u << 20;
uint32_t ArenaAlloc(uint32_t bytes) {
    if (!g_arena) g_arena = mem::AllocContiguous(kArenaSize, 0, 0xFFFFFFFF, 0x1000);
    bytes = (bytes + 15) & ~15u;
    if (!g_arena || g_arena_pos + bytes > kArenaSize) return 0;
    uint32_t at = g_arena + g_arena_pos;
    g_arena_pos += bytes;
    return at;
}
uint32_t ArenaCopy(const void* data, uint32_t bytes) {
    uint32_t at = ArenaAlloc(bytes);
    if (at) std::memcpy(HostPtr(at), data, bytes);
    return at;
}

// makes a list's calls again on the title's thread, their arguments in a frame below its stack pointer
void ReplayList(X86Context& ctx, uint32_t id) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_stats.replays++;
    if (id >= g_lists.size()) {
        LOG_FIRST(8, "d3d: push buffer names list %u of %zu", id, g_lists.size());
        return;
    }
    if (g_replaying > 16) {
        LOG_FIRST(4, "d3d: push buffer lists run each other too deep");
        return;
    }
    g_replaying++;
    if (g_trace) LOGI("trace: list %u, %zu calls", id, g_lists[id].ops.size());
    // by index: nothing a run makes records, yet a title's callback could start a list and move the vector
    for (size_t k = 0; k < g_lists[id].ops.size(); k++) {
        const Op& op = g_lists[id].ops[k];
        if (g_trace) {
            if (op.kind == OpKind::Call)
                LOGI("trace:   %s(%08X, %08X, %08X, %08X) ecx %08X edx %08X", op.name, op.stack[0], op.stack[1],
                     op.stack[2], op.stack[3], op.regs[1], op.regs[2]);
            else
                LOGI("trace:   %s, %zu dwords", op.kind == OpKind::Walk ? "pushed commands" : "EndPush commands",
                     op.words.size());
        }
        uint32_t mark = g_arena_pos;
        std::vector<uint32_t> kept;
        uint32_t kept_dirty = 0;
        if (!op.deferred.empty()) {
            // the states as recorded, the stages the list pushes marked dirty; the title's table and dirty bits are
            // put back after, the GPU's states stay as the list left them
            kept = Deferred();
            kept_dirty = R32(kDirtyFlags);
            SetDeferred(op.deferred);
            W32(kDirtyFlags, (kept_dirty & ~kDirtyLatched) | op.dirty);
        }
        if (op.kind == OpKind::Commands && op.words.empty()) {
            // a flush recorded alone: its stages are set below
        } else if (op.kind == OpKind::Walk || op.kind == OpKind::Commands) {
            uint32_t bytes = uint32_t(op.words.size() * 4);
            if (uint32_t at = ArenaCopy(op.words.data(), bytes)) {
                if (op.kind == OpKind::Walk) WalkRange(at, at + bytes);
                else RunCommands(&ctx, at, at + bytes, false);
            } else {
                LOG_FIRST(4, "d3d: push buffer commands of %u bytes do not fit the run's memory", bytes);
            }
        } else {
            const uint32_t saved[8] = {ctx.eax, ctx.ecx, ctx.edx, ctx.ebx, ctx.esp, ctx.ebp, ctx.esi, ctx.edi};
            ctx.eax = op.regs[0];
            ctx.ecx = op.regs[1];
            ctx.edx = op.regs[2];
            ctx.ebx = op.regs[3];
            ctx.ebp = op.regs[4];
            ctx.esi = op.regs[5];
            ctx.edi = op.regs[6];
            ctx.esp = (saved[4] - kReplayStackRoom) & ~15u;
            for (uint32_t i = 0; i < kStackSlots; i++) W32(ctx.esp + 4 + i * 4, op.stack[i]);
            bool ok = true;
            for (const KeptBlob& b : op.blobs) {
                uint32_t at = ArenaCopy(b.data.data(), uint32_t(b.data.size()));
                if (!at) {
                    ok = false;
                    break;
                }
                if (b.loc == hle::stack) W32(ctx.esp + 4 + b.slot * 4u, at);
                else ctx.*hle::kReg[b.loc] = at;
            }
            if (ok) op.fn(ctx);
            else LOG_FIRST(4, "d3d: a recorded call's data does not fit the run's memory");
            ctx.eax = saved[0];
            ctx.ecx = saved[1];
            ctx.edx = saved[2];
            ctx.ebx = saved[3];
            ctx.esp = saved[4];
            ctx.ebp = saved[5];
            ctx.esi = saved[6];
            ctx.edi = saved[7];
        }
        if (!kept.empty()) {
            if (R32(kDirtyFlags) & kDirtyLatched) SyncDeferred();  // stages or fog the op left unread, a flush alone
            SetDeferred(kept);
            W32(kDirtyFlags, kept_dirty);
        }
        g_arena_pos = mark;
    }
    g_replaying--;
}

}  // namespace

gpu::State& State() { return g_state; }
std::recursive_mutex& Lock() { return g_lock; }

}  // namespace d3d

using namespace d3d;

// First thing in the body of a host function a push buffer can record: the call is kept for the buffer's runs.
// deferred: it draws, so the deferred states it reads are kept with it. RECORD_BLOBS also copies what pointer
// arguments point at, as {argument, bytes}.
#define RECORD_FN_(name) +[](X86Context& c) -> uint32_t { return hle_##name(c, hle_args_##name{c}); }
#define RECORD(name, deferred) \
    if (::d3d::Recording()) ::d3d::RecordCall(ctx, a, #name, RECORD_FN_(name), deferred, {})
#define RECORD_BLOBS(name, deferred, ...) \
    if (::d3d::Recording()) ::d3d::RecordCall(ctx, a, #name, RECORD_FN_(name), deferred, {__VA_ARGS__})
// HLE_WRAP bodies return nothing; a run makes the host part, the library's own lists were made when recorded
#define RECORD_WRAP_BLOBS(name, ...)                                                                    \
    if (::d3d::Recording())                                                                            \
    ::d3d::RecordCall(                                                                                 \
        ctx, a, #name, +[](X86Context& c) -> uint32_t { hle_##name(c, hle_args_##name{c}); return 0; }, false, \
        {__VA_ARGS__})

// device

HLE_STDCALL(Direct3D_CreateDevice, 6) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_Device), XDK_DATA(D3D_pDevice), XDK_DATA(D3D_DirtyFlags),
                XDK_DATA(D3D_DeferredTextureState), XDK_DATA(D3D_RenderState), XDK_DATA(D3D_Streams),
                XDK_DATA(D3D_SimpleRenderStateEncode));
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Push), XDK_KEY(CDevice_PushThreshold), XDK_KEY(CDevice_BaseVertex),
                XDK_KEY(CDevice_IndexBuffer), XDK_KEY(CDevice_ZScale), XDK_KEY(CDevice_SuperSampleX),
                XDK_KEY(CDevice_SuperSampleY), XDK_KEY(CDevice_Transforms), XDK_KEY(CDevice_Textures),
                XDK_KEY(CDevice_RenderTarget), XDK_KEY(CDevice_Depth), XDK_KEY(CDevice_BackBuffer),
                XDK_KEY(CDevice_FrontBuffer), XDK_KEY(CDevice_SwapCount), XDK_KEY(CDevice_Size),
                XDK_KEY(DirtyFlags_Texture), XDK_KEY(TextureState_Stage), XDK_KEY(Stream_Size),
                XDK_KEY(Stream_Stride), XDK_KEY(Stream_Buffer));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::memset(HostPtr(kDevice), 0, XDK_CDevice_Size);
    W32(kDevicePtr, kDevice);
    ScratchPush();
    g_state = gpu::State{};
    g_gpu_fog_set = false;
    gpu::MarkAllSimple();
    gpu::g_simple_tracked = true;
    SetFrameBuffers("CreateDevice", a[4]);
    // 60 Hz, widescreen
    if (XDK_CDevice_DisplayFlags != xdk::kUnknown) SetDev(XDK_CDevice_DisplayFlags, 0x400000 | (app::Widescreen() ? 0x10000 : 0));
    // the miniport's hardware init leaves an identity ramp in slot 0, which GetGammaRamp reads until one is set
    if (XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint8_t* ramp = static_cast<uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps));  // red, green, blue
        for (uint32_t i = 0; i < 256; i++) ramp[i] = ramp[256 + i] = ramp[512 + i] = uint8_t(i);
    }
    if (HAS(D3D_FvfShader) && XDK_CDevice_VertexShader != xdk::kUnknown) SetDev(XDK_CDevice_VertexShader, SYM(D3D_FvfShader));
    if (kVBlank) {
        // notification event, signalled
        SetDev(XDK_CDevice_VBlankEvent, 0x00040000);
        SetDev(XDK_CDevice_VBlankEvent + 4, 1);
        static bool started = false;
        if (!started) StartHostThread("vertical blank", VerticalBlank);
        started = true;
    }
    ApplyDefaultStates(ctx);
    if (a[5]) W32(a[5], kDevice);
    return 0;
}

HLE_STDCALL(D3DDevice_Release, 0) { return 1; }

// synchronisation, the renderer never runs behind

HLE_STDCALL(D3D_BlockOnResource, 1) {
    uint32_t res = a[0];
    if (res && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint32_t type = R32(res) & 0x70000;  // 0x40000 texture, 0x50000 surface
        if (type == 0x40000 || type == 0x50000) {
            uint32_t data = mem::VirtualFromPhysical(R32(res + 4));
            // perf diagnostic: who blocks on which surface, once each
            static std::unordered_set<uint32_t> seen;
            if (diag::Perf() && seen.insert(data).second) {
                uint32_t code[4] = {}, n = 0;
                for (uint32_t i = 0; i < 32 && n < 4; i++) {
                    uint32_t v = R32(ctx.esp + i * 4);
                    if (dispatch::InCode(v)) code[n++] = v;
                }
                LOGI("d3d: BlockOnResource on surface %08X, stack %08X %08X %08X %08X", data, code[0], code[1], code[2], code[3]);
            }
            g_backend->Sync(data, 0);
        } else {
            g_backend->WaitResource(res);
        }
    }
    gpu::MarkDirty(res);
    return 0;
}
// lock(resource, face, level, locked, rect, flags): D3DLOCK_NOOVERWRITE skips the block above, yet a
// title may read what the GPU drew
HLE_WRAP(Lock2DSurface, 6) {
    uint32_t res = a[0];
    if ((a[5] & 0x20) && res && g_backend) {  // D3DLOCK_NOOVERWRITE
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->SyncLate(mem::VirtualFromPhysical(R32(res + 4)));
    }
}
HLE_STDCALL(D3DResource_BlockUntilNotBusy, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
// (resource): Lock2 of a vertex buffer or palette. The library waits on GPU time stamps, which the host does not keep
// (BlockOnTime returns at once), so a title refilling a buffer would overwrite draws not yet taken.
HLE_STDCALL(D3D_BlockOnNonSurfaceResource, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
HLE_STDCALL(D3DResource_IsBusy, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t res = a[0];
    if (!res) return 0;
    // set on the device, a surface also through its texture
    uint32_t common = R32(res), parent = (common & 0x70000) == 0x50000 ? R32(res + 0x14) : 0;
    if ((common & 0x780000) || (parent && (R32(parent) & 0x780000))) return 1;  // internal reference count
    return g_backend && g_backend->Busy(res) ? 1 : 0;
}
HLE_STDCALL(D3D_BlockOnTime, 2) { return 0; }
HLE_STDCALL(D3DDevice_BlockOnFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->WaitFence(a[0]);
    return 0;
}
HLE_STDCALL(D3DDevice_InsertFence, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3DDevice_IsFencePending, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend && g_backend->FencePending(a[0]) ? 1 : 0;
}
HLE_STDCALL(D3D_SetFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3D_KickOffAndWaitForIdle, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->Flush();
    return 0;
}
HLE_FASTCALL(CDevice_KickOff, 0) { return 0; }

HLE_STDCALL(D3DDevice_MakeSpace, 0) {
    LOG_FIRST(16, "d3d: MakeSpace from %08X, some caller still pushes hardware commands", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}
HLE_STDCALL(D3D_MakeRequestedSpace, 2) {
    LOG_FIRST(16, "d3d: MakeRequestedSpace from %08X", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}

// waits for the next blank of the vertical blank thread, as the console for its display's. A flat 16 ms on top of
// the frame's work held Breakdown at 45 to 50 frames a second where it blocks once a frame (one blank a frame, the
// end of frame 0x18EBEA).
HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {
    if (!g_blank_thread) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        return 0;
    }
    std::unique_lock<std::mutex> lock(g_blank_lock);
    uint64_t seen = g_blanks;
    g_blank_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return g_blanks != seen; });
    return 0;
}
// (status): D3DRASTER_STATUS {InVBlank, ScanLine} on a 60 Hz frame clock. The library reads the GPU's scanline,
// which counts the front buffer's lines, then the blank: 45 lines per 480 shown, as on NTSC.
HLE_STDCALL(D3DDevice_GetRasterStatus, 1) {
    constexpr int64_t kFrameMicroseconds = 16667;
    constexpr uint32_t kBlankLines = 45;
    constexpr uint32_t kShownLines = 480;
    uint32_t shown = g_buffers[0] ? (R32(g_buffers[0] + 0x10) >> 12 & 0xFFF) + 1 : kShownLines;
    uint32_t lines = shown + shown * kBlankLines / kShownLines;
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    int64_t into_frame = std::chrono::duration_cast<std::chrono::microseconds>(now).count() % kFrameMicroseconds;
    uint32_t line = uint32_t(into_frame * lines / kFrameMicroseconds);
    W32(a[0], line >= shown);
    W32(a[0] + 4, line < shown ? line : 0);
    return 0;
}
HLE_STDCALL(D3DDevice_SetFlickerFilter, 1) { return 0; }
HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) { return 0; }
// (x, y): the console draws to a scaled-down part of the back buffer and enlarges it on display; the host draws
// every frame at its own render scale, and only a copy out of the back buffer places it as the console would
HLE_STDCALL(D3DDevice_SetBackBufferScale, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_bb_x = ArgF(a, 0);
    g_bb_y = ArgF(a, 1);
    return 0;
}
HLE_STDCALL(D3DDevice_EnableOverlay, 1) { return 0; }
// the front buffer, read back at the guest size, is kept for the next instance after a quick reboot, which may
// fade from it at its first frames
HLE_STDCALL(D3DDevice_PersistDisplay, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t front = g_buffers[0], size = R32(front + 0x10);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64, height = (size >> 12 & 0xFFF) + 1, bytes = pitch * height;
    uint32_t data = mem::VirtualFromPhysical(R32(front + 4));
    if (g_backend) g_backend->Sync(data, bytes);
    kernel::SavePersistedDisplay(R32(front), R32(front + 0xC), size, HostPtr(data), bytes);
    LOGI("d3d: PersistDisplay, %u bytes", bytes);
    return 0;
}
HLE_STDCALL(D3DDevice_FlushVertexCache, 0) { return 0; }

// The library keeps the ramp in one of two device slots for GetGammaRamp: both get it, whichever one its index names
HLE_STDCALL(D3DDevice_SetGammaRamp, 2) {
    uint8_t ramp[768];
    std::memcpy(ramp, HostPtr(a[1]), 768);
    if (XDK_CDevice_GammaRamps != xdk::kUnknown)
        for (uint32_t slot = 0; slot < 2; slot++)
            std::memcpy(HostPtr(kDevice + XDK_CDevice_GammaRamps + slot * sizeof(ramp)), ramp, sizeof(ramp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->SetGamma(ramp);
    return 0;
}

// targets and presentation

namespace {
// the device's targets become rt and zs, the references move from the old ones
void ApplyRenderTarget(X86Context& ctx, uint32_t rt, uint32_t zs) {
    AddRef(ctx, rt);
    uint32_t old_rt = Dev(kDevRenderTarget);
    uint32_t old_zs = Dev(kDevDepth);
    SetDev(kDevRenderTarget, rt);
    SetDev(kDevDepth, zs);
    AddRef(ctx, zs);
    Release(ctx, old_rt);
    Release(ctx, old_zs);
    g_state.rt = SurfaceOf(rt);
    g_state.zs = SurfaceOf(zs);
}
}  // namespace

HLE_STDCALL(D3DDevice_SetRenderTarget, 2) {
    RECORD(D3DDevice_SetRenderTarget, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t rt = a[0] ? a[0] : Dev(kDevRenderTarget);
    ApplyRenderTarget(ctx, rt, a[1]);
    // the surface's clip is pushed again, which a single scissor (SetScissors' surface clip) does not outlive:
    // Breakdown's letterbox scissor (0, 16, 640, 464) set for the back buffer left the top 16 rows of its 256x256
    // glow target undrawn, the composite showed them as a band at the top of the screen
    g_state.scissor_count = 0;
    // SetRenderTarget resets the viewport to the whole target
    uint32_t w, h;
    gpu::SurfaceSize(g_state.rt, w, h);
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    UpdateViewportConstants();
    return 0;
}

// (rt, zs, flags): the surfaces alone, the viewport stays as it was
HLE_STDCALL(D3DDevice_SetRenderTargetFast, 3) {
    RECORD(D3DDevice_SetRenderTargetFast, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ApplyRenderTarget(ctx, a[0], a[1]);
    g_state.scissor_count = 0;  // the surface clip is pushed again, as by SetRenderTarget
    return 0;
}

HLE_STDCALL(D3DDevice_GetBackBuffer2, 1) {
    int32_t i = int32_t(a[0]);
    uint32_t s = i < 0 ? g_buffers[0] : g_buffers[std::min<uint32_t>(uint32_t(i) + 1, g_buffer_count - 1)];
    AddRefTitle(s);
    return s;
}

HLE_STDCALL(D3DDevice_GetRenderTarget2, 0) {
    uint32_t s = Dev(kDevRenderTarget);
    AddRefTitle(s);
    return s;
}

HLE_STDCALL(D3DDevice_GetDepthStencilSurface2, 0) {
    uint32_t s = Dev(kDevDepth);
    AddRefTitle(s);
    return s;
}

namespace {
std::atomic<uint32_t> g_presents{0};
}  // namespace

HLE_STDCALL(D3DDevice_Swap, 1) {
    app::SplashFirstFrame();
    // handed over from the previous instance: the window opens on the second frame, the first picture with
    // anything drawn over it right after
    if (app::HandingOver() && g_presents >= 2) {
        {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            if (g_backend) g_backend->Flush();
        }
        app::FinishHandover();
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_presents++;
    // the kept display is shown until the title presents its own
    kernel::SetSavedDataAddress(0);
    // the ramp an inlined SetGammaRamp left for the vertical blank that shows this swap
    if (g_backend && XDK_CDevice_GammaPending != xdk::kUnknown && XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint32_t i = Dev(kDevSwapCount) & 1;
        if (Dev(XDK_CDevice_GammaPending + i * 4) == 1) {
            SetDev(XDK_CDevice_GammaPending + i * 4, 0);
            g_backend->SetGamma(static_cast<const uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps + i * 0x300)));
        }
    }
    Walk(Dev(kDevPush));  // reports asked for at the end of the frame
    // F3 asked for the next frame: its first push buffer runs go to the log too
    if (gpu::g_capture.load()) g_trace_runs_left = kTraceRuns;
    g_tss_trace = g_tss_trace_next;
    g_tss_trace_next = gpu::g_capture.load();
    if (g_tss_trace) g_tss_trace_lines = 0, g_tss_traced = {~0u, ~0u, ~0u}, LOGI("trace: texture stage 0 this frame");
    // every 300th frame, the first 64 times
    constexpr uint32_t kStatsEvery = 300, kStatsLines = 64;
    if (g_presents % kStatsEvery == 0 && g_presents / kStatsEvery <= kStatsLines) {
        const FrameStats& f = g_stats;
        LOGI("d3d: frame %u: draws %u indexed %u up %u immediate %u, pushed inline %u arrays %u, recorded %u; "
             "push buffers run %u replayed %u recorded %u; walk skipped %u draw methods, applied %u state methods, stopped %u times, "
             "outside the scratch %u times; vertex constants written:%s",
             g_presents.load(), f.draws, f.indexed, f.up, f.immediate, f.inline_prims, f.arrays, f.unrecorded, f.runs,
             f.replays, f.records, f.walk_draws, f.walk_states, f.walk_stops, f.walk_outside,
             ConstantRanges(f.constants).c_str());
    }
    g_stats = {};
    if (g_backend) g_backend->Present(SurfaceOf(g_buffers[1]));
    app::Pace();
    // like the XDK, the surfaces stay put and their memory rotates: titles keep back buffer pointers and copy its data
    uint32_t last = g_buffers[g_buffer_count - 1], data = R32(last + 4), lk = R32(last + 8);
    for (uint32_t i = g_buffer_count - 1; i > 0; i--) {
        W32(g_buffers[i] + 4, R32(g_buffers[i - 1] + 4));
        W32(g_buffers[i] + 8, R32(g_buffers[i - 1] + 8));
    }
    W32(g_buffers[0] + 4, data);
    W32(g_buffers[0] + 8, lk);
    g_state.rt = SurfaceOf(Dev(kDevRenderTarget));
    uint32_t n = Dev(kDevSwapCount) + 1;
    SetDev(kDevSwapCount, n);
    return n;
}

HLE_STDCALL(D3DDevice_Clear, 6) {
    RECORD_BLOBS(D3DDevice_Clear, false, {1, a[0] * 16});  // D3DRECT: four longs
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const uint8_t* rects = a[0] && a[1] ? static_cast<const uint8_t*>(HostPtr(a[1])) : nullptr;
    if (auto* out = Out()) out->Clear(g_state, a[0], rects, a[2], a[3], ArgF(a, 4), a[5]);
    return 0;
}

// (pp): the frame buffers pp asks for, the targets on them and cleared, as the library's Reset leaves the device.
// The device's references move back to the frame buffers first, so kept ones hold theirs as CreateDevice made them.
HLE_STDCALL(D3DDevice_Reset, 1) {
    constexpr uint32_t kClearTargetAndZ = 3;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ApplyRenderTarget(ctx, g_buffers[1], g_depth);
    SetFrameBuffers("Reset", a[0]);
    if (g_backend) g_backend->Clear(g_state, 0, nullptr, kClearTargetAndZ, 0, 1.0f, 0);
    return 0;
}

HLE_STDCALL(D3DDevice_CopyRects, 5) {
    RECORD_BLOBS(D3DDevice_CopyRects, false, {2, a[1] * 16}, {4, a[1] * 8});  // rects, points
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    bool frame = std::find(g_buffers.begin(), g_buffers.end(), a[0]) != g_buffers.end();
    float kx = frame ? g_ms_x * g_bb_x : 1, ky = frame ? g_ms_y * g_bb_y : 1;
    if (auto* out = Out()) out->Copy(SurfaceOf(a[0]), SurfaceOf(a[3]), a[2], a[1], a[4], kx, ky);
    return 0;
}

HLE_STDCALL(D3DDevice_SetViewport, 1) {
    RECORD_BLOBS(D3DDevice_SetViewport, false, {0, 24});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t v = a[0];
    // null keeps the stored viewport, as the library does
    if (v) g_state.viewport = {R32(v), R32(v + 4), R32(v + 8), R32(v + 12), GF(v + 16), GF(v + 20)};
    g_state.scissor_count = 0;
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_SetScissors, 3) {
    RECORD_BLOBS(D3DDevice_SetScissors, false, {2, std::min<uint32_t>(a[0], 8) * 16});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.scissor_count = std::min<uint32_t>(a[0], 8);
    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) g_state.scissors[i] = R32(a[2] + i * 4);
    return 0;
}

HLE_STDCALL(D3DDevice_SetScreenSpaceOffset, 2) {
    RECORD(D3DDevice_SetScreenSpaceOffset, false);
    g_state.ss_offset_x = ArgF(a, 0);
    g_state.ss_offset_y = ArgF(a, 1);
    UpdateViewportConstants();
    return 0;
}

// render states

// A render state set through the API lands after the commands pushed before it: they are read first, so a state the
// title pushed itself earlier can't overwrite it later
void StateFromApi() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
}

HLE_FASTCALL(D3DDevice_SetRenderState_Simple, 0) {
    StateFromApi();
    RECORD(D3DDevice_SetRenderState_Simple, false);
    uint32_t method = a[0] & 0x1FFC, value = a[1];
    SetSimple(method, value);
    return 0;
}

HLE_STDCALL(D3DDevice_SetRenderStateNotInline, 2) {
    StateFromApi();
    RECORD(D3DDevice_SetRenderStateNotInline, false);
    uint32_t rs = a[0], v = a[1];
    if (rs < gpu::kRsDeferredFirst) {
        uint32_t method = R32(kSimpleEncode + rs * 4) & 0x1FFC;
        SetSimple(method, v);
        W32(kRenderState + rs * 4, v);  // titles read their states back from the library's table
    } else if (rs < gpu::kRsMax) {
        SetComplex(rs, v);
        // the library marks what its flush pushes
        if (rs >= gpu::kRsFogEnable && rs <= gpu::kRsRangeFogEnable) W32(kDirtyFlags, R32(kDirtyFlags) | kDirtyFog);
    }
    return 0;
}

#define COMPLEX_STATE(name, rs)                       \
    HLE_STDCALL(D3DDevice_SetRenderState_##name, 1) { \
        StateFromApi();                               \
        RECORD(D3DDevice_SetRenderState_##name, false);  \
        SetComplex(rs, a[0]);                         \
        return 0;                                     \
    }
COMPLEX_STATE(PSTextureModes, gpu::kRsPsTextureModes)
COMPLEX_STATE(VertexBlend, gpu::kRsVertexBlend)
COMPLEX_STATE(FogColor, gpu::kRsFogColor)
COMPLEX_STATE(FillMode, gpu::kRsFillMode)
COMPLEX_STATE(BackFillMode, gpu::kRsBackFillMode)
COMPLEX_STATE(TwoSidedLighting, gpu::kRsTwoSidedLighting)
COMPLEX_STATE(NormalizeNormals, gpu::kRsNormalizeNormals)
COMPLEX_STATE(ZEnable, gpu::kRsZEnable)
COMPLEX_STATE(StencilEnable, gpu::kRsStencilEnable)
COMPLEX_STATE(StencilFail, gpu::kRsStencilFail)
COMPLEX_STATE(FrontFace, gpu::kRsFrontFace)
COMPLEX_STATE(CullMode, gpu::kRsCullMode)
COMPLEX_STATE(TextureFactor, gpu::kRsTextureFactor)
COMPLEX_STATE(LogicOp, gpu::kRsLogicOp)
COMPLEX_STATE(EdgeAntiAlias, gpu::kRsEdgeAntiAlias)
COMPLEX_STATE(MultiSampleAntiAlias, gpu::kRsMultiSampleAntiAlias)
COMPLEX_STATE(MultiSampleMask, gpu::kRsMultiSampleMask)
COMPLEX_STATE(MultiSampleMode, gpu::kRsMultiSampleMode)
COMPLEX_STATE(MultiSampleRenderTargetMode, gpu::kRsMultiSampleRenderTargetMode)
COMPLEX_STATE(ShadowFunc, gpu::kRsShadowFunc)
COMPLEX_STATE(LineWidth, gpu::kRsLineWidth)
COMPLEX_STATE(SampleAlpha, gpu::kRsSampleAlpha)
COMPLEX_STATE(Dxt1NoiseEnable, gpu::kRsDxt1NoiseEnable)
COMPLEX_STATE(YuvEnable, gpu::kRsYuvEnable)
COMPLEX_STATE(OcclusionCullEnable, gpu::kRsOcclusionCullEnable)
COMPLEX_STATE(StencilCullEnable, gpu::kRsStencilCullEnable)
COMPLEX_STATE(RopZCmpAlwaysRead, gpu::kRsRopZCmpAlwaysRead)
COMPLEX_STATE(RopZRead, gpu::kRsRopZRead)
COMPLEX_STATE(DoNotCullUncompressed, gpu::kRsDoNotCullUncompressed)

HLE_STDCALL(D3DDevice_SetTextureState_TexCoordIndex, 2) {
    RECORD(D3DDevice_SetTextureState_TexCoordIndex, false);
    g_state.tss[a[0] & 3][gpu::kTssTexCoordIndex] = a[1];
    if (!g_replaying) W32(kTextureState + ((a[0] & 3) * kStageStates + gpu::kTssTexCoordIndex) * 4, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BumpEnv, 3) {
    RECORD(D3DDevice_SetTextureState_BumpEnv, false);
    if (a[1] >= gpu::kTssBumpEnvMat00 && a[1] <= gpu::kTssBumpEnvLOffset) g_state.tss[a[0] & 3][a[1]] = a[2];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BorderColor, 2) {
    RECORD(D3DDevice_SetTextureState_BorderColor, false);
    g_state.tss[a[0] & 3][gpu::kTssBorderColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_ColorKeyColor, 2) {
    RECORD(D3DDevice_SetTextureState_ColorKeyColor, false);
    g_state.tss[a[0] & 3][gpu::kTssColorKeyColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureStageStateNotInline, 3) {
    RECORD(D3DDevice_SetTextureStageStateNotInline, false);
    uint32_t stage = a[0] & 3, type = a[1], v = a[2];
    if (type < gpu::kTssCount) {
        g_state.tss[stage][type] = v;
        // a recorded list running sets the GPU's state, as its pushed commands do on the console; the table and the
        // dirty bits are the title's and stay as the title left them
        if (!g_replaying) {
            W32(kTextureState + (stage * kStageStates + type) * 4, v);
            W32(kDirtyFlags, R32(kDirtyFlags) | 1u << stage);  // as the library marks it
        }
        TraceTss("SetTextureStageState");
    }
    return 0;
}

// the XDK's transform types: view 0, projection 1, texture 2-5, world 6-9; the renderer keeps Direct3D 8's numbers
// (view 2, projection 3, texture 16, world 256). The device copy is what GetTransform reads.
HLE_STDCALL(D3DDevice_SetTransform, 2) {
    RECORD_BLOBS(D3DDevice_SetTransform, false, {1, 64});
    uint32_t t = a[0];
    if (t >= 10) return 0;
    std::memcpy(HostPtr(kDevice + kDevTransforms + t * 64), HostPtr(a[1]), 64);
    uint32_t pc = t < 2 ? t + 2 : t < 6 ? t + 14 : t + 250;
    std::memcpy(g_state.transforms[pc].data(), HostPtr(a[1]), 64);
    return 0;
}

HLE_STDCALL(D3DDevice_SetMaterial, 1) {
    RECORD_BLOBS(D3DDevice_SetMaterial, false, {0, 17 * 4});
    std::memcpy(g_state.material.data(), HostPtr(a[0]), 17 * 4);
    return 0;
}

// the XDK keeps its own light lists, the renderer gets a copy
HLE_WRAP(D3DDevice_SetLight, 2) {
    RECORD_WRAP_BLOBS(D3DDevice_SetLight, {1, 26 * 4});
    uint32_t i = a[0], l = a[1];
    if (i < 8 && l) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        std::memcpy(g_state.lights[i].data(), HostPtr(l), 26 * 4);
    }
}
HLE_WRAP(D3DDevice_LightEnable, 2) {
    RECORD_WRAP_BLOBS(D3DDevice_LightEnable, {0, 0});
    uint32_t i = a[0], on = a[1];
    if (i < 8) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_state.light_enable = on ? g_state.light_enable | 1u << i : g_state.light_enable & ~(1u << i);
    }
}

// resources in use

HLE_STDCALL(D3DDevice_SetTexture, 2) {
    RECORD(D3DDevice_SetTexture, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t stage = a[0] & 3, tex = a[1];
    uint32_t old = Dev(kDevTextures + stage * 4);
    // bound again: the AddRef and Release would cancel out
    bool same = tex == old;
    if (!same) AddRef(ctx, tex);
    SetDev(kDevTextures + stage * 4, tex);
    if (!same) Release(ctx, old);
    g_state.textures[stage] = tex;
    W32(kDirtyFlags, R32(kDirtyFlags) | XDK_DirtyFlags_Texture);
    return 0;
}

// SetPalette(stage, palette): the colours a P8 texture of the stage looks up
HLE_STDCALL(D3DDevice_SetPalette, 2) {
    RECORD(D3DDevice_SetPalette, false);
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Palettes));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t stage = a[0] & 3, pal = a[1];
    uint32_t old = Dev(kDevPalettes + stage * 4);
    AddRef(ctx, pal);
    SetDev(kDevPalettes + stage * 4, pal);
    Release(ctx, old);
    g_state.palettes[stage] = pal;
    return 0;
}

// SwitchTexture(method, data, format), fastcall: a swizzled texture of the bound one's shape replaces it. It is
// bound through a header of the stage's own holding the bound texture's fields with the new data and format.
HLE_FASTCALL(D3DDevice_SwitchTexture, 1) {
    RECORD(D3DDevice_SwitchTexture, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    static uint32_t headers[4];
    // texture methods from 0x1B00, 0x40 per stage
    uint32_t stage = (((a[0] & 0x1FFC) - 0x1B00) >> 6) & 3, cur = g_state.textures[stage];
    uint32_t& h = headers[stage];
    if (!h) h = mem::AllocSystem(20);
    if (cur && cur != h) std::memcpy(HostPtr(h), HostPtr(cur), 20);
    W32(h + 4, a[1]);
    W32(h + 12, a[2]);
    g_state.textures[stage] = h;
    return 0;
}

HLE_STDCALL(D3DDevice_SetStreamSource, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ArraysFromApi();
    RECORD(D3DDevice_SetStreamSource, false);
    uint32_t n = a[0] & 15, vb = a[1], stride = a[2];
    uint32_t old = R32(kStreams + n * kStreamSize + XDK_Stream_Buffer);
    bool same = vb == old;
    if (!same) AddRef(ctx, vb);
    W32(kStreams + n * kStreamSize + XDK_Stream_Stride, stride);
    W32(kStreams + n * kStreamSize + XDK_Stream_Buffer, vb);
    if (!same) Release(ctx, old);
    g_state.streams[n] = {vb, stride};
    return 0;
}

HLE_STDCALL(D3DDevice_SetIndices, 2) {
    RECORD(D3DDevice_SetIndices, false);
    XDK_REQUIRE("d3d", XDK_DATA(D3D_IndexData));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t ib = a[0];
    uint32_t old = Dev(kDevIndexBuffer);
    bool same = ib == old;
    if (!same) AddRef(ctx, ib);
    W32(kIndexData, ib ? R32(ib + 4) : 0);
    SetDev(kDevIndexBuffer, ib);
    SetDev(kDevBaseVertex, a[1]);
    if (!same) Release(ctx, old);
    g_state.index_buffer = ib;
    g_state.index_data = ib ? R32(ib + 4) : 0;
    g_state.base_vertex = a[1];
    return 0;
}

// shaders

HLE_STDCALL(D3DDevice_CreateVertexShader, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t decl = a[0], func = a[1], out = a[2];
    auto vs = std::make_shared<gpu::VertexShader>();
    if (decl) {
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t t = R32(decl + i * 4);
            vs->decl.push_back(t);
            if (t == 0xFFFFFFFF) break;
        }
    }
    if (func) {
        uint32_t hdr = R32(func);
        vs->program_type = hdr & 0xFFFF;
        uint32_t n = hdr >> 16;
        for (uint32_t i = 0; i < n * 4; i++) vs->program.push_back(R32(func + 4 + i * 4));
    }
    gpu::ParseDeclaration(*vs);
    uint32_t rec = mem::AllocSystem(16, 16);
    vs->handle = rec | 1;
    g_vs[vs->handle] = vs;
    W32(out, vs->handle);
    LOG_FIRST(64, "d3d: vertex shader %08X, %zu decl tokens, %zu instructions, type %X", vs->handle, vs->decl.size(),
              vs->program.size() / 4, vs->program_type);
    return 0;
}

HLE_STDCALL(D3DDevice_DeleteVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it != g_vs.end()) {
        mem::FreeSystem(a[0] & ~1u);
        g_vs.erase(it);
    }
    return 0;
}

// (handle, data, size in and out): the program as it was given, the size alone without data or room
HLE_STDCALL(D3DDevice_GetVertexShaderFunction, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    uint32_t words = it == g_vs.end() ? 0 : uint32_t(it->second->program.size());
    uint32_t need = words ? 4 + words * 4 : 0, room = R32(a[2]);
    W32(a[2], need);
    if (need > room) return a[1] ? 0x88760867 : 0;  // D3DERR_MOREDATA
    if (!a[1] || !need) return 0;
    W32(a[1], it->second->program_type | words / 4 << 16);
    for (uint32_t i = 0; i < words; i++) W32(a[1] + 4 + i * 4, it->second->program[i]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ArraysFromApi();
    RECORD(D3DDevice_SetVertexShader, false);
    uint32_t h = a[0];
    g_state.vs_handle = h;
    g_state.vs = nullptr;
    if (h & 1) {
        auto it = g_vs.find(h);
        if (it != g_vs.end()) {
            g_state.vs = it->second;
            // constants declared with the shader load when it is selected
            for (auto& [reg, v] : it->second->constants)
                if (reg < 192) g_state.vsc[reg] = v;
        } else {
            LOG_FIRST(8, "d3d: SetVertexShader with unknown handle %08X", h);
        }
    }
    // the library pushes register 3 white and register 4 clear (SET_DIFFUSE_COLOR4UB, SET_SPECULAR_COLOR4UB) when
    // the shader selected is an FVF without D3DFVF_DIFFUSE / D3DFVF_SPECULAR or a declaration without a program that
    // names no such register. A shader with a program (VERTEXSHADER_PROGRAM, 0x10) leaves both alone, as Breakdown's
    // menu sprites need, which tint with the colour they set before selecting their shader
    constexpr int kDiffuseRegister = 3, kSpecularRegister = 4;
    constexpr uint32_t kFvfDiffuse = 0x40, kFvfSpecular = 0x80;
    constexpr uint32_t kShaderFlags = 4, kHasProgram = 0x10, kHasDiffuse = 0x400, kHasSpecular = 0x800;
    bool has_diffuse = (h & kFvfDiffuse) != 0, has_specular = (h & kFvfSpecular) != 0;
    if (h & 1) {
        auto it = g_vs.find(h);
        if (it != g_vs.end()) {
            bool program = !it->second->program.empty();
            has_diffuse = program || (it->second->declared >> kDiffuseRegister & 1);
            has_specular = program || (it->second->declared >> kSpecularRegister & 1);
        } else {
            uint32_t flags = R32((h & ~1u) + kShaderFlags);
            has_diffuse = (flags & (kHasProgram | kHasDiffuse)) != 0;
            has_specular = (flags & (kHasProgram | kHasSpecular)) != 0;
        }
    }
    if (!has_diffuse) g_state.vinline[kDiffuseRegister] = {1, 1, 1, 1};
    if (!has_specular) g_state.vinline[kSpecularRegister] = {0, 0, 0, 0};
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1Fast, 0) {
    RECORD_BLOBS(D3DDevice_SetVertexShaderConstant1Fast, false, {1, 16});
    uint32_t reg = a[0];
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16), g_stats.constants.set(reg);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1, 0) {
    RECORD_BLOBS(D3DDevice_SetVertexShaderConstant1, false, {1, 16});
    uint32_t reg = a[0];
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16), g_stats.constants.set(reg);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant4, 0) {
    RECORD_BLOBS(D3DDevice_SetVertexShaderConstant4, false, {1, 64});
    uint32_t reg = a[0], src = a[1];
    for (uint32_t i = 0; i < 4 && reg + i < 192; i++) {
        std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
        g_stats.constants.set(reg + i);
    }
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstantNotInlineFast, 1) {
    RECORD_BLOBS(D3DDevice_SetVertexShaderConstantNotInlineFast, false, {1, (a[2] & ~3u) * 4});
    uint32_t reg = a[0], src = a[1], dwords = a[2];
    for (uint32_t i = 0; i < dwords / 4 && reg + i < 192; i++) {
        std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
        g_stats.constants.set(reg + i);
    }
    return 0;
}

// Vertex program memory: Load writes instructions at a slot, Select runs the program that starts at one
namespace {
constexpr uint32_t kProgramSlots = 136;
constexpr uint32_t kInstructionDwords = 4;
constexpr uint32_t kLastInstruction = 1;  // bit 0 of an instruction's fourth dword
constexpr uint32_t kVertexProgramType = 0x2078;
constexpr uint32_t kInputRegisters = 16;

// guest vertex shader object, the record a handle points at
constexpr uint32_t kShaderInputs = 0x14;  // 16 inputs of {stream, offset, D3DVSDT type, unused}
constexpr uint32_t kShaderInputBytes = 16;
constexpr uint32_t kTypeNone = 0x02;  // D3DVSDT_NONE

std::array<uint32_t, kProgramSlots * kInstructionDwords> g_program_memory{};
std::map<uint64_t, std::shared_ptr<gpu::VertexShader>> g_selected;  // kept alive, the render thread keys by pointer

// bytes of one D3DVSDT element: kind in the low nibble, count in the next
uint32_t ElementBytes(uint32_t type) {
    uint32_t kind = type & 15;
    uint32_t count = (type >> 4) & 15;
    if (kind == 0 || kind == 6) return 4;          // D3DCOLOR, packed 11:11:10
    if (kind == 1 || kind == 5) return 2 * count;  // shorts
    if (kind == 4) return count;                   // bytes
    return 4 * count;                              // floats
}

void StoreProgram(uint32_t slot, const std::vector<uint32_t>& words) {
    if (slot >= kProgramSlots) return;
    size_t room = g_program_memory.size() - slot * kInstructionDwords;
    std::copy_n(words.begin(), std::min(words.size(), room), g_program_memory.begin() + slot * kInstructionDwords);
}

// a {type | count << 16, instructions} function's instructions
std::vector<uint32_t> FunctionWords(uint32_t function) {
    uint32_t count = R32(function) >> 16;
    std::vector<uint32_t> words(count * kInstructionDwords);
    for (uint32_t i = 0; i < words.size(); i++) words[i] = R32(function + 4 + i * 4);
    return words;
}

// the instructions from slot to the last one
std::vector<uint32_t> ProgramAt(uint32_t slot) {
    std::vector<uint32_t> program;
    for (; slot < kProgramSlots; slot++) {
        const uint32_t* insn = &g_program_memory[slot * kInstructionDwords];
        program.insert(program.end(), insn, insn + kInstructionDwords);
        if (insn[3] & kLastInstruction) break;
    }
    return program;
}

// a guest made shader's inputs, as its object holds them
void ApplyGuestInputs(uint32_t handle, gpu::VertexShader& vs) {
    uint32_t inputs = (handle & ~1u) + kShaderInputs;
    for (uint32_t reg = 0; reg < kInputRegisters; reg++) {
        uint32_t entry = inputs + reg * kShaderInputBytes;
        uint32_t stream = R32(entry);
        uint32_t offset = R32(entry + 4);
        uint32_t type = R32(entry + 8);
        if (type == kTypeNone || stream >= vs.stream_stride.size()) continue;
        vs.inputs[reg] = {int(stream), offset, type};
        uint32_t end = offset + ElementBytes(type);
        vs.stream_stride[stream] = std::max(vs.stream_stride[stream], end);
    }
}

// the vertex inputs a selected program reads: a host made shader's, else the guest object's
void ApplyShaderInputs(uint32_t handle, gpu::VertexShader& vs) {
    auto it = g_vs.find(handle);
    if (it == g_vs.end()) {
        ApplyGuestInputs(handle, vs);
        return;
    }
    vs.inputs = it->second->inputs;
    vs.stream_stride = it->second->stream_stride;
}

// one shader object per program and input layout; handle 0 keeps the bound shader's inputs
std::shared_ptr<gpu::VertexShader> SelectedShader(uint32_t handle, uint32_t slot) {
    gpu::VertexShader vs;
    vs.program = ProgramAt(slot);
    vs.program_type = kVertexProgramType;
    if (handle) {
        ApplyShaderInputs(handle, vs);
    } else {
        vs.inputs = g_state.vs->inputs;
        vs.stream_stride = g_state.vs->stream_stride;
    }
    uint64_t key = gpu::Hash(vs.program.data(), vs.program.size() * 4);
    key = gpu::Hash(vs.inputs.data(), sizeof(vs.inputs), key);
    key = gpu::Hash(vs.stream_stride.data(), sizeof(vs.stream_stride), key);
    auto& kept = g_selected[key];
    if (!kept) kept = std::make_shared<gpu::VertexShader>(std::move(vs));
    return kept;
}
}  // namespace

// (handle, slot): the program a shader was made with, stored at the slot
HLE_STDCALL(D3DDevice_LoadVertexShader, 2) {
    RECORD(D3DDevice_LoadVertexShader, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it == g_vs.end()) {
        LOG_FIRST(8, "d3d: LoadVertexShader with unknown handle %08X", a[0]);
        return 0;
    }
    StoreProgram(a[1], it->second->program);
    return 0;
}

// (function, slot)
HLE_STDCALL(D3DDevice_LoadVertexShaderProgram, 2) {
    RECORD_BLOBS(D3DDevice_LoadVertexShaderProgram, false, {0, a[0] ? 4 + (R32(a[0]) >> 16) * 16 : 0});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    StoreProgram(a[1], FunctionWords(a[0]));
    return 0;
}

// (handle, slot): the program at the slot runs with the handle's inputs; handle 0 only moves the start
HLE_STDCALL(D3DDevice_SelectVertexShader, 2) {
    RECORD(D3DDevice_SelectVertexShader, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t handle = a[0];
    bool program_bound = (g_state.vs_handle & 1) && g_state.vs;
    if (!handle && !program_bound) {
        LOG_FIRST(8, "d3d: SelectVertexShader at slot %u without a bound vertex shader", a[1]);
        return 0;
    }
    g_state.vs = SelectedShader(handle, a[1]);
    if (handle) g_state.vs_handle = handle;
    return 0;
}
HLE_STDCALL(D3DDevice_SetShaderConstantMode, 1) {
    RECORD(D3DDevice_SetShaderConstantMode, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_own_constants = a[0] & 0x10;  // D3DSCM_NORESERVEDCONSTANTS
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_CreatePixelShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto ps = std::make_shared<gpu::PixelShader>();
    std::memcpy(ps->def, HostPtr(a[0]), sizeof(ps->def));
    uint32_t rec = mem::AllocSystem(16, 16);
    ps->handle = rec;
    g_ps[rec] = ps;
    W32(a[1], rec);
    return 0;
}

HLE_STDCALL(D3DDevice_DeletePixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_ps.erase(a[0])) mem::FreeSystem(a[0]);
    return 0;
}

// A recorded SetPixelShader of a library made shader keeps the definition the object points at now: the title's
// inlined SetPixelShaderProgram points the same object (Breakdown's 0x1CECA4) at the next program before the list
// runs, and the console's list holds the combiners pushed when it was recorded. The copy gets a handle of its own.
uint32_t KeptPixelShader(uint32_t handle) {
    if (!handle || g_ps.count(handle) || XDK_PixelShader_Definition == xdk::kUnknown) return handle;
    uint32_t def = R32(handle + XDK_PixelShader_Definition);
    if (!def) return handle;
    static std::unordered_map<std::string, uint32_t> kept;
    std::string key(static_cast<const char*>(HostPtr(def)), sizeof(gpu::PixelShader::def));
    uint32_t& rec = kept[key];
    if (!rec) {
        auto ps = std::make_shared<gpu::PixelShader>();
        std::memcpy(ps->def, key.data(), sizeof(ps->def));
        rec = mem::AllocSystem(16, 16);
        ps->handle = rec;
        g_ps[rec] = ps;
    }
    return rec;
}

HLE_STDCALL(D3DDevice_SetPixelShader, 1) {
    if (Recording()) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        RECORD(D3DDevice_SetPixelShader, false);
        g_lists[g_rec_list].ops.back().stack[0] = KeptPixelShader(a[0]);
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.ps = nullptr;
    if (!a[0]) return 0;
    auto it = g_ps.find(a[0]);
    if (it != g_ps.end()) {
        g_state.ps = it->second;
    } else if (XDK_PixelShader_Definition != xdk::kUnknown) {
        // made by library code the title inlined: the object points at its definition, handles are reused
        static std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> made;
        const void* def = HostPtr(R32(a[0] + XDK_PixelShader_Definition));
        auto& ps = made[a[0]];
        if (!ps || std::memcmp(ps->def, def, sizeof(ps->def))) {
            ps = std::make_shared<gpu::PixelShader>();
            ps->handle = a[0];
            std::memcpy(ps->def, def, sizeof(ps->def));
        }
        g_state.ps = ps;
    } else {
        LOG_FIRST(8, "d3d: SetPixelShader with unknown handle %08X", a[0]);
        return 0;
    }
    // the definition loads the combiner state like the XDK pushes it
    const uint32_t* d = g_state.ps->def;
    for (int i = 0; i < 8; i++) {
        SetSimple(gpu::kMPsAlphaInputs + i * 4, d[0 + i]);
        SetSimple(gpu::kMPsConstant0 + i * 4, d[10 + i]);
        SetSimple(gpu::kMPsConstant1 + i * 4, d[18 + i]);
        SetSimple(gpu::kMPsAlphaOutputs + i * 4, d[26 + i]);
        SetSimple(gpu::kMPsRgbInputs + i * 4, d[34 + i]);
        SetSimple(gpu::kMPsRgbOutputs + i * 4, d[45 + i]);
    }
    SetSimple(gpu::kMPsFinalAbcd, d[8]);
    SetSimple(gpu::kMPsFinalEfgh, d[9]);
    SetSimple(gpu::kMPsCompareMode, d[42]);
    SetSimple(gpu::kMPsFinalConstant0, d[43]);
    SetSimple(gpu::kMPsFinalConstant1, d[44]);
    SetSimple(gpu::kMPsCombinerCount, d[53]);
    SetSimple(gpu::kMPsDotMapping, d[55]);
    SetSimple(gpu::kMPsInputTexture, d[56]);
    SetComplex(gpu::kRsPsTextureModes, d[54]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShaderConstant, 3) {
    RECORD_BLOBS(D3DDevice_SetPixelShaderConstant, false, {1, std::min<uint32_t>(a[2], 16) * 16});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t reg = a[0], src = a[1], n = a[2];
    for (uint32_t i = 0; i < n && reg + i < 16; i++) std::memcpy(g_state.psc[reg + i].data(), HostPtr(src + i * 16), 16);
    gpu::ApplyPixelConstants(g_state, reg, n);
    gpu::MarkAllSimple();  // it writes the combiner constants into simple
    return 0;
}

// drawing

HLE_STDCALL(D3DDevice_DrawVertices, 3) {
    RECORD(D3DDevice_DrawVertices, true);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));  // a visibility test begun since the last draw counts this one
    SyncDeferred();
    (Out() ? g_stats.draws : g_stats.unrecorded)++;
    if (auto* out = Out()) out->Draw(g_state, a[0], a[1], a[2], nullptr);
    return 0;
}

HLE_STDCALL(D3DDevice_DrawIndexedVertices, 3) {
    RECORD_BLOBS(D3DDevice_DrawIndexedVertices, true, {2, a[1] * 2});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    SyncDeferred();
    const uint8_t* indices = a[2] ? static_cast<const uint8_t*>(HostPtr(a[2])) : nullptr;
    (Out() ? g_stats.indexed : g_stats.unrecorded)++;
    if (!indices) LOG_FIRST(4, "d3d: DrawIndexedVertices without indices, primitive %u, %u indices", a[0], a[1]);
    if (auto* out = Out()) out->Draw(g_state, a[0], 0, a[1], indices);
    return 0;
}

// DrawVerticesUP(prim, count, vertices, stride): the vertices are copied to a ring the render thread reads, stream 0
// points there through a vertex buffer header for the draw. A half of the ring is written again once the draws
// that read it are done.
namespace {
constexpr uint32_t kUpRing = 4u << 20, kUpHalf = kUpRing / 2;
uint32_t g_up_ring = 0, g_up_pos = 0, g_up_header = 0, g_up_fence[2] = {};

uint32_t UpVertices(const void* src, uint32_t bytes) {
    if (!g_up_ring) {
        g_up_ring = mem::AllocContiguous(kUpRing, 0, 0xFFFFFFFF, 0x1000);
        g_up_header = mem::AllocSystem(20);
        std::memset(HostPtr(g_up_header), 0, 20);
        W32(g_up_header, 1);  // a vertex buffer, one reference
    }
    bytes = std::min(bytes, kUpHalf);
    uint32_t room = (bytes + 63) & ~63u;
    uint32_t pos = g_up_pos + room > kUpRing ? 0 : g_up_pos;
    uint32_t from = g_up_pos ? (g_up_pos - 1) / kUpHalf : 1, to = (pos + room - 1) / kUpHalf;
    if (to != from) {
        g_up_fence[from] = g_backend->Fence();
        g_backend->WaitFence(g_up_fence[to]);
    }
    std::memcpy(HostPtr(g_up_ring + pos), src, bytes);
    g_up_pos = pos + room;
    W32(g_up_header + 4, mem::PhysicalFromVirtual(g_up_ring + pos));
    return g_up_header;
}

void DrawUp(uint32_t prim, uint32_t count, const void* vertices, uint32_t stride, const uint16_t* indices = nullptr) {
    (Out() ? g_stats.up : g_stats.unrecorded)++;
    if (!Out() || !count || !stride) return;
    SyncDeferred();
    // indexed: count is of indices, the ring takes the vertices up to the highest one
    uint32_t used = indices ? *std::max_element(indices, indices + count) + 1u : count;
    auto stream = g_state.streams[0];
    g_state.streams[0] = {UpVertices(vertices, used * stride), stride};
    g_backend->Draw(g_state, prim, 0, count, reinterpret_cast<const uint8_t*>(indices));
    g_state.streams[0] = stream;
}

// bytes per vertex of the bound format: stream 0 of the FVF or of the shader's declaration
uint32_t VertexBytes() {
    if (g_state.vs_handle & 1) return g_state.vs ? g_state.vs->stream_stride[0] : 0;
    gpu::VertexShader fvf;
    gpu::FvfInputs(g_state.vs_handle, fvf);
    return fvf.stream_stride[0];
}

uint32_t g_push_begin = 0;
}  // namespace

// Begin/End immediate mode. Titles inline Begin and the vertex data calls, so their commands are read from the scratch buffer.
namespace d3d {
namespace {
uint32_t g_im_prim = 0, g_im_mask = 0;  // open primitive, slots it wrote
float g_im_attr[64];                    // 16 slots of x y z w
std::vector<float> g_im_vertices;       // every slot per vertex

// visibility tests: depth passing pixels are counted while enabled, a report gets the count since the clear,
// at a physical address in the first 16 MB
void ApplyVisibilityMethod(uint32_t m, uint32_t v) {
    constexpr uint32_t kReportAddressMask = 0xFFFFFF;
    if (m == gpu::kMCountEnable) SetSimple(gpu::kMCountEnable, v);
    if (!Out()) return;
    if (m == gpu::kMClearReport) g_backend->ClearReport();
    if (m == gpu::kMGetReport) g_backend->GetReport(mem::VirtualFromPhysical(v & kReportAddressMask));
}

// draws the open primitive: the slots it wrote are FLOAT4 inputs of the bound program, or of the fixed pipeline
void EndPrimitive() {
    g_stats.immediate++;
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per program and slot set, the program kept alive
    static std::map<std::pair<gpu::VertexShader*, uint32_t>, Made> made;
    static std::vector<float> packed;
    uint32_t prim = g_im_prim, count = uint32_t(g_im_vertices.size() / 64), handle = g_state.vs_handle;
    g_im_prim = 0;
    if (!prim || !count) return;
    if (!(handle & 1) && (handle & 0xE) == 4) LOG_FIRST(1, "d3d: pretransformed immediate mode vertices are not supported");
    auto bound = g_state.vs, from = handle & 1 ? bound : nullptr;
    Made& m = made[{from.get(), g_im_mask}];
    if (!m.vs) {
        m.from = from;
        m.vs = std::make_shared<gpu::VertexShader>();
        if (from) {
            m.vs->program = from->program;
            m.vs->program_type = from->program_type;
        }
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) {
                m.vs->inputs[s] = {0, m.vs->stream_stride[0], 0x42};
                m.vs->stream_stride[0] += 16;
            }
    }
    packed.clear();
    for (uint32_t v = 0; v < count; v++)
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) packed.insert(packed.end(), &g_im_vertices[v * 64 + s * 4], &g_im_vertices[v * 64 + s * 4] + 4);
    g_state.vs = m.vs;
    g_state.vs_handle = handle | 1;
    DrawUp(prim, count, packed.data(), m.vs->stream_stride[0]);
    g_state.vs = bound;
    g_state.vs_handle = handle;
}

// a begin/end or vertex data method opens, feeds or draws the immediate primitive; false for any other method
bool ApplyImmediate(uint32_t m, uint32_t v) {
    float f;
    float* a = g_im_attr;
    bool last = true;  // the slot's last component
    std::memcpy(&f, &v, 4);
    if (m == 0x17FC) {  // begin/end, 0 ends
        if (v) {
            g_im_prim = v;
            g_im_mask = 0;
            g_im_vertices.clear();
        } else {
            EndPrimitive();
        }
        return true;
    } else if (m >= 0x1880 && m < 0x1900) {  // 2 floats, z = 0 and w = 1
        a += (m - 0x1880) / 8 * 4;
        last = (m - 0x1880) / 4 & 1;
        a[last] = f;
        a[2] = 0;
        a[3] = 1;
    } else if (m >= 0x1940 && m < 0x1980) {  // 4 bytes
        a += (m - 0x1940) / 4 * 4;
        for (int c = 0; c < 4; c++) a[c] = (v >> c * 8 & 0xFF) / 255.0f;
    } else if (m >= 0x1A00 && m < 0x1B00) {  // 4 floats
        a += (m - 0x1A00) / 16 * 4;
        last = ((m - 0x1A00) / 4 & 3) == 3;
        a[(m - 0x1A00) / 4 & 3] = f;
    } else if (m >= 0x1500 && m < 0x150C) {  // position, 3 floats and w = 1
        last = m == 0x1508;
        a[(m - 0x1500) / 4] = f;
        a[3] = 1;
    } else if (m >= 0x1518 && m < 0x1528) {  // position, 4 floats
        last = m == 0x1524;
        a[(m - 0x1518) / 4] = f;
    } else {
        return false;
    }
    // a register outlives the primitive: vertices no array feeds it for take it (Breakdown's material setup sets the
    // diffuse and specular this way, a white specular lighting its screens)
    std::copy(a, a + 4, g_state.vinline[(a - g_im_attr) / 4].begin());
    if (!g_im_prim) return true;
    g_im_mask |= 1u << (a - g_im_attr) / 4;
    if (a == g_im_attr && last) g_im_vertices.insert(g_im_vertices.end(), g_im_attr, g_im_attr + 64);
    return true;
}

// A stage's palette a title pushes itself (Breakdown's texture binding does, after SetTexture): the colours' physical
// address, the size code in bits 2 and 3. The stage is bound to a palette header of its own holding them.
constexpr uint32_t kMethodPalette = 0x1B20;   // NV097_SET_TEXTURE_PALETTE, stage 0
constexpr uint32_t kStageMethods = 0x40;      // the next stage's texture methods
constexpr uint32_t kPaletteTypeRef = 0x30001; // D3DCOMMON_TYPE_PALETTE, one reference
uint32_t g_pushed_palettes[4];

// a texture palette method binds the stage's colours; false for any other method
bool ApplyPalette(uint32_t m, uint32_t v) {
    if (m < kMethodPalette || m >= kMethodPalette + 4 * kStageMethods || (m - kMethodPalette) % kStageMethods) return false;
    uint32_t stage = (m - kMethodPalette) / kStageMethods;
    uint32_t& h = g_pushed_palettes[stage];
    if (!h) h = mem::AllocSystem(12);
    W32(h, kPaletteTypeRef | (v >> 2 & 3) << 30);
    W32(h + 4, v & ~0x3Fu);
    W32(h + 8, 0);
    g_state.palettes[stage] = h;
    LOG_FIRST(4, "d3d: pushed palette %08X for stage %u", v, stage);
    return true;
}

// Vertex constants a title pushes itself (007 does a skinned mesh's ambient and material colour so): a load
// register, then four dwords per register from it on
constexpr uint32_t kConstantLoad = 0x1EA4;
constexpr uint32_t kConstantData = 0x0B80;
constexpr uint32_t kConstantDataEnd = 0x0C00;
constexpr uint32_t kConstantRegisters = 192;
uint32_t g_constant_register = 0;
uint32_t g_constant_component = 0;

// a constant load or data method updates the vertex constants; false for any other method
bool ApplyConstant(uint32_t m, uint32_t v) {
    if (m == kConstantLoad) {
        g_constant_register = v;
        g_constant_component = 0;
        return true;
    }
    if (m < kConstantData || m >= kConstantDataEnd) return false;
    if (g_constant_register < kConstantRegisters) {
        std::memcpy(&g_state.vsc[g_constant_register][g_constant_component], &v, 4);
        g_stats.constants.set(g_constant_register);
    }
    if (++g_constant_component == 4) {
        g_constant_component = 0;
        g_constant_register++;
    }
    return true;
}

// reads the commands pushed since the last call: vertex data between a begin and an end is drawn, visibility tests
// are run, constants are stored, the rest is skipped
void Walk(uint32_t end) {
    if (!g_walk || end < g_walk || end > g_scratch_push + g_scratch_size) {
        if (g_walk && end != g_walk) {
            g_stats.walk_outside++;
            LOG_FIRST(8, "d3d: push pointer %08X outside the scratch %08X..%08X, last read %08X", end, g_scratch_push,
                      g_scratch_push + g_scratch_size, g_walk);
        }
        return;
    }
    if (Recording()) CaptureWalk(g_walk, end);  // read when the push buffer runs
    else WalkRange(g_walk, end);
    g_walk = end;
}
void WalkRange(uint32_t begin, uint32_t end) {
    for (uint32_t p = begin; p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) {  // anything but a method header
            g_stats.walk_stops++;
            LOG_FIRST(8, "d3d: walk of pushed commands stops at %08X (%08X), %u bytes before the end", p - 4, head,
                      end - p);
            break;
        }
        if (g_trace && n) {
            char values[96] = "";
            for (uint32_t i = 0, at = 0; i < std::min<uint32_t>(n, 8); i++)
                at += std::snprintf(values + at, sizeof values - at, " %08X", R32(p + i * 4));
            LOGI("trace:     pushed method %04X%s x%u:%s%s", method, head & 0x40000000 ? " same" : "", n, values,
                 n > 8 ? " ..." : "");
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4;
            uint32_t v = R32(p);
            ApplyVisibilityMethod(m, v);
            if (!ApplyConstant(m, v) && !ApplyPalette(m, v) && !ApplyArray(m, v) && !ApplyImmediate(m, v)) {
                if (m >= 0x1720 && m < 0x1818) {
                    g_stats.walk_draws++;
                    LOG_FIRST(8, "d3d: walk skips pushed draw method %04X = %08X at %08X", m, v, p);
                } else if (m >> 2 < g_state.simple.size()) {
                    // render states a title or an unreplaced library function pushes (Breakdown sets blending,
                    // depth writes and alpha tests between its passes this way)
                    SetSimple(m, v);
                    g_stats.walk_states++;
                }
            }
        }
    }
}
}  // namespace
}  // namespace d3d

HLE_STDCALL(D3DDevice_DrawVerticesUP, 4) {
    RECORD_BLOBS(D3DDevice_DrawVerticesUP, true, {2, a[1] * a[3]});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[2]), a[3]);
    return 0;
}
// (prim, index count, 16 bit indices, vertices, stride)
HLE_STDCALL(D3DDevice_DrawIndexedVerticesUP, 5) {
    // the vertices up to the highest index are kept with the indices
    uint32_t used = 0;
    if (Recording() && a[1] && a[2]) {
        const uint16_t* ix = static_cast<const uint16_t*>(HostPtr(a[2]));
        used = *std::max_element(ix, ix + a[1]) + 1u;
    }
    RECORD_BLOBS(D3DDevice_DrawIndexedVerticesUP, true, {2, a[1] * 2}, {3, used * a[4]});
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[3]), a[4], static_cast<const uint16_t*>(HostPtr(a[2])));
    return 0;
}

// BeginPush(dwords) hands out room for raw hardware commands, EndPush(end) runs what the title wrote there:
// a primitive between two begin/end writes with its vertices inline or as vertex data, other methods as simple states.
HLE_STDCALL(D3DDevice_BeginPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Flush();
    g_push_begin = ScratchPush(a[0] * 4);
    return g_push_begin;
}

// a primitive whose vertices came as an inline array, in the bound vertex format
// the bound shader as the trace shows it: declaration, inputs, program and the constants around a draw
static void TraceShader(const char* what) {
    const gpu::State& s = g_state;
    LOGI("trace:     %s: vs %08X, viewport %u %u %u %u, rt %08X, simple 0x304 blend %u", what, s.vs_handle, s.viewport.x,
         s.viewport.y, s.viewport.w, s.viewport.h, s.rt.header, s.simple[0x304 >> 2]);
    if (!s.vs || !(s.vs_handle & 1)) return;
    const gpu::VertexShader& vs = *s.vs;
    std::string decl;
    char hex[16];
    for (size_t i = 0; i < vs.decl.size() && i < 16; i++) {
        std::snprintf(hex, sizeof hex, " %08X", vs.decl[i]);
        decl += hex;
    }
    LOGI("trace:     declaration%s, program %zu dwords type %X, stream 0 stride %u", decl.c_str(), vs.program.size(),
         vs.program_type, vs.stream_stride[0]);
    for (uint32_t r = 0; r < 16; r++)
        if (vs.inputs[r].stream >= 0)
            LOGI("trace:     input v%u: stream %d offset %u type %02X", r, vs.inputs[r].stream, vs.inputs[r].offset,
                 vs.inputs[r].type);
    // D3D c0 to c11 are hardware 96 to 107, the viewport pair the library reserves c-38 and c-37
    for (uint32_t c : {58u, 59u, 96u, 97u, 98u, 99u, 100u, 101u, 102u, 103u, 104u, 105u, 106u, 107u})
        LOGI("trace:     c%d: %g %g %g %g", int(c) - 96, s.vsc[c][0], s.vsc[c][1], s.vsc[c][2], s.vsc[c][3]);
    for (size_t i = 0; i < vs.program.size() && i < 48; i += 4)
        LOGI("trace:     program %zu: %08X %08X %08X %08X", i / 4, vs.program[i], vs.program[i + 1], vs.program[i + 2],
             vs.program[i + 3]);
}

static void DrawInline(uint32_t prim, const std::vector<uint32_t>& vertices) {
    if (vertices.empty()) return;
    g_stats.inline_prims++;
    uint32_t stride = VertexBytes();
    uint32_t bytes = uint32_t(vertices.size()) * 4;
    if (g_trace) {
        LOGI("trace:     inline primitive %u, %u bytes, stride %u", prim, bytes, stride);
        for (size_t i = 0; i < vertices.size() && i < 24; i += 12) {
            char values[160] = "";
            for (size_t k = i, at = 0; k < vertices.size() && k < i + 12; k++)
                at += std::snprintf(values + at, sizeof values - at, " %08X", vertices[k]);
            LOGI("trace:     dwords %zu:%s", i, values);
        }
        TraceShader("inline");
    }
    if (stride && bytes % stride == 0) DrawUp(prim, bytes / stride, vertices.data(), stride);
    else LOG_FIRST(8, "d3d: EndPush primitive %u dropped, %u bytes of vertices of %u", prim, bytes, stride);
}


// The arrays a draw reads while SetVertexShaderInput overrides SetStreamSource: the library flags it in its dirty
// flags and keeps the shader whose layout applies with the streams (buffer, stride, offset) in the device. Each input
// register reads its layout's stream at its offset in it. A shader the runtime made has its parsed layout, the
// library's own (the Direct forms') a D3DVERTEXATTRIBUTEFORMAT: per register stream, offset, D3DVSDT type.
bool OverrideArrays(std::array<uint32_t, 16>& offsets, std::array<uint32_t, 16>& formats) {
    constexpr uint32_t kStreamInput = 12, kAttribute = 16, kTypeNone = 0x02, kPhysicalMask = (64u << 20) - 1;
    if (XDK_CDevice_VertexShaderInput == xdk::kUnknown || XDK_DirtyFlags_VertexShaderInput == xdk::kUnknown) return false;
    if (!(R32(kDirtyFlags) & XDK_DirtyFlags_VertexShaderInput)) return false;
    uint32_t base = kDevice + XDK_CDevice_VertexShaderInput;
    uint32_t handle = R32(base), count = std::min<uint32_t>(R32(base + 4), 16);
    struct Attribute {
        int stream = -1;
        uint32_t offset = 0, type = 0;
    } attrs[16];
    auto it = g_vs.find(handle);
    if (it != g_vs.end()) {
        for (uint32_t r = 0; r < 16; r++) {
            const auto& in = it->second->inputs[r];
            attrs[r] = {in.stream, in.offset, in.type};
        }
    } else if ((handle & 1) && XDK_VertexShader_Formats != xdk::kUnknown) {
        uint32_t f = (handle & ~1u) + XDK_VertexShader_Formats;
        for (uint32_t r = 0; r < 16; r++) {
            uint32_t at = f + r * kAttribute;
            attrs[r] = {int(R32(at)), R32(at + 4), R32(at + 8) & 0xFF};
        }
    } else {
        LOG_FIRST(4, "d3d: vertex shader input of unknown shader %08X", handle);
        return false;
    }
    for (uint32_t r = 0; r < 16; r++) {
        const Attribute& a = attrs[r];
        offsets[r] = 0;
        formats[r] = kArrayUnused;
        if (a.stream < 0 || uint32_t(a.stream) >= count || !a.type || a.type == kTypeNone) continue;
        uint32_t in = base + 8 + uint32_t(a.stream) * kStreamInput;
        uint32_t vb = R32(in), stride = R32(in + 4), offset = R32(in + 8);
        if (!vb) continue;
        offsets[r] = (R32(vb + 4) + offset + a.offset) & kPhysicalMask;
        formats[r] = a.type | stride << 8;
    }
    LOG_FIRST(4, "d3d: vertex shader input %08X overrides the streams, %u streams", handle, count);
    return true;
}

// A primitive drawn from the arrays: ranges of DRAW_ARRAYS (start, count - 1 in the top byte), or indices of
// ARRAY_ELEMENT. Each used register reads its own stream through a vertex buffer header of the host's. A bound
// program gets the arrays as its inputs; an FVF reads its vertices from the position array, the others lying in them.
static void DrawArrays(uint32_t prim, const std::vector<uint32_t>& ranges, const std::vector<uint16_t>& elements) {
    if (!ranges.empty() || !elements.empty()) g_stats.arrays++;
    constexpr uint32_t kPhysicalMask = (64u << 20) - 1;
    constexpr uint32_t kComponents = 0xF0, kTypeBits = 0xFF;
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per program and array layout, the program kept alive
    static std::map<std::pair<gpu::VertexShader*, uint64_t>, Made> made;
    static std::array<uint32_t, 16> headers{};
    auto* out = Out();
    if ((ranges.empty() && elements.empty()) || !out) return;
    SyncDeferred();
    auto streams = g_state.streams;
    auto bound = g_state.vs;
    uint32_t handle = g_state.vs_handle;
    // a vertex shader input override gives the arrays, else ones commands set since the API last set the shader or
    // a stream
    std::array<uint32_t, 16> offsets = g_array_offset, formats = g_array_format;
    bool overridden = OverrideArrays(offsets, formats);
    uint32_t arrays = 0;
    for (uint32_t r = 0; r < 16 && (overridden || g_arrays_pushed); r++)
        arrays |= (formats[r] & kComponents ? 1u : 0u) << r;
    for (uint32_t r = 0; r < 16; r++) {
        uint32_t f = formats[r];
        if (!(arrays >> r & 1)) continue;
        if (!headers[r]) {
            headers[r] = mem::AllocSystem(20);
            std::memset(HostPtr(headers[r]), 0, 20);
            W32(headers[r], 1);  // a vertex buffer, one reference
        }
        W32(headers[r] + 4, offsets[r] & kPhysicalMask);
        g_state.streams[r] = {headers[r], f >> 8};
    }
    // no arrays set by commands since the API set the shader or a stream: the streams and vertex shader the device
    // holds, as the library would set the arrays from them
    bool program = (handle & 1) && bound;
    if (program && arrays) {
        uint64_t key = gpu::Hash(formats.data(), sizeof(formats));
        Made& m = made[{bound.get(), key}];
        if (!m.vs) {
            m.from = bound;
            m.vs = std::make_shared<gpu::VertexShader>();
            m.vs->program = bound->program;
            m.vs->program_type = bound->program_type;
            for (uint32_t r = 0; r < 16; r++) {
                uint32_t f = formats[r];
                if (!(f & kComponents)) continue;
                m.vs->inputs[r] = {int(r), 0, f & kTypeBits};
                m.vs->stream_stride[r] = f >> 8;
            }
        }
        g_state.vs = m.vs;
    }
    LOG_FIRST(4, "d3d: pushed vertex arrays draw primitive %u, %zu ranges, %zu indices, %s", prim, ranges.size(),
              elements.size(), program ? "program" : "FVF");
    static std::unordered_set<uint32_t> logged_handles;
    if (logged_handles.size() < 32 && logged_handles.insert(handle).second) {
        uint32_t inputs = 0;
        if (bound)
            for (uint32_t r = 0; r < 16; r++) inputs |= (bound->inputs[r].stream >= 0 ? 1u : 0u) << r;
        char layout[256] = "";
        for (uint32_t r = 0, at = 0; bound && r < 16 && at < sizeof(layout) - 24; r++) {
            const auto& in = bound->inputs[r];
            if (in.stream >= 0)
                at += std::snprintf(layout + at, sizeof(layout) - at, " v%u=s%d+%u:%02X", r, in.stream, in.offset, in.type);
        }
        LOGI("d3d: pushed arrays with vertex shader %08X: %s, %zu program dwords, declared inputs %04X,%s; arrays %04X%s",
             handle, bound ? "known" : "unknown", bound ? bound->program.size() : 0, inputs, layout, arrays,
             overridden ? " from the input override" : "");
    }
    if (g_trace) {
        uint32_t lo = 0xFFFF, hi = 0;
        for (uint16_t e : elements) lo = std::min<uint32_t>(lo, e), hi = std::max<uint32_t>(hi, e);
        LOGI("trace:     arrays: primitive %u, %zu ranges, %zu indices %u..%u, vs %08X with %zu program dwords, %s",
             prim, ranges.size(), elements.size(), lo, hi, handle, bound ? bound->program.size() : 0,
             overridden ? "input override" : arrays ? "pushed arrays" : "device streams");
        for (uint32_t r = 0; r < 16; r++) {
            uint32_t f = formats[r];
            if (!(arrays >> r & 1)) continue;
            uint32_t at = mem::VirtualFromPhysical(offsets[r] & kPhysicalMask);
            uint32_t first = elements.empty() ? (ranges.empty() ? 0 : ranges[0] & 0xFFFFFF) : lo;
            uint32_t v = at + first * (f >> 8);
            LOGI("trace:     register %u: offset %08X format %08X, vertex %u: %08X %08X %08X %08X", r,
                 offsets[r], f, first, R32(v), R32(v + 4), R32(v + 8), R32(v + 12));
        }
    }
    for (uint32_t r : ranges) out->Draw(g_state, prim, r & 0xFFFFFF, (r >> 24) + 1, nullptr);
    if (!elements.empty())
        out->Draw(g_state, prim, 0, uint32_t(elements.size()), reinterpret_cast<const uint8_t*>(elements.data()));
    g_state.streams = streams;
    g_state.vs = bound;
    g_state.vs_handle = handle;
}

// a command buffer address in the contiguous view, which jumps and calls give as physical
static uint32_t PushAddress(uint32_t va) { return mem::VirtualFromPhysical(mem::PhysicalFromVirtual(va)); }

static void RunCommands(X86Context* ctx, uint32_t begin, uint32_t end, bool chain) {
    constexpr uint32_t kBeginEnd = 0x17FC, kInlineArray = 0x1818;
    // vertex array offsets and formats, 16 each; then 16 bit index pairs, 32 bit indices and ranges to draw
    constexpr uint32_t kElement16 = 0x1800, kElement32 = 0x1808, kDrawArrays = 0x1810;
    // control words of a chain: old jump and call in bits 0 and 1, the new jump in bits 29 to 31, return
    constexpr uint32_t kJump = 1, kCall = 2, kNewJump = 0x20000000, kReturn = 0x00020000;
    constexpr uint32_t kTargetMask = (64u << 20) - 4;  // a jump's physical address, in the console's 64 MB
    constexpr uint32_t kMaxCommands = 1u << 24;        // a chain that never comes to its end
    std::vector<uint32_t> vertices;  // per run: a list a marker runs comes back here
    std::vector<uint32_t> ranges;
    std::vector<uint16_t> elements;
    uint32_t prim = 0, returns[4] = {}, depth = 0, budget = kMaxCommands;
    // Ranges and indices between one begin and end are one primitive on the console, its vertices in the order they
    // come (Breakdown's skinned meshes are strips that go on from a range into indices and back). Once both kinds
    // are in it, ranges become their indices so the order holds.
    auto ranges_to_elements = [&] {
        for (uint32_t r : ranges) {
            uint32_t first = r & 0xFFFFFF, count = (r >> 24) + 1;
            if (first + count > 0x10000) LOG_FIRST(4, "d3d: pushed range %u+%u does not fit 16 bit indices", first, count);
            for (uint32_t i = 0; i < count; i++) elements.push_back(uint16_t(first + i));
        }
        ranges.clear();
    };
    if (chain) {
        begin = PushAddress(begin);
        end = PushAddress(end);
    }
    for (uint32_t p = begin; begin && (chain ? p != end : p + 4 <= end);) {
        if (!budget--) {
            LOG_FIRST(4, "d3d: run push buffer never reaches %08X, stopped at %08X", end, p);
            break;
        }
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        if (chain) {
            if ((head & 3) == kJump || (head & 0xE0000003) == kNewJump) {
                if (g_trace) LOGI("trace: %08X: jump to %08X", p, mem::VirtualFromPhysical(head & kTargetMask));
                p = mem::VirtualFromPhysical(head & kTargetMask);
                continue;
            }
            if ((head & 3) == kCall) {
                if (depth == std::size(returns)) {
                    LOG_FIRST(4, "d3d: push buffer calls nest too deep at %08X", p);
                    break;
                }
                returns[depth++] = p + 4;
                p = mem::VirtualFromPhysical(head & kTargetMask);
                continue;
            }
            if (head == kReturn) {
                if (!depth) break;
                p = returns[--depth];
                continue;
            }
        }
        p += 4;
        if ((head & 0xA0030003) || (!chain && n * 4 > end - p)) {  // anything but a method header
            LOG_FIRST(8, "d3d: pushed commands stop at %08X, %u bytes before the end", head, end - p);
            if (g_trace) LOGI("trace: %08X: stops at %08X", p - 4, head);
            break;
        }
        if (g_trace && n) {
            char values[96] = "";
            for (uint32_t i = 0, at = 0; i < std::min<uint32_t>(n, 8); i++)
                at += std::snprintf(values + at, sizeof values - at, " %08X", R32(p + i * 4));
            LOGI("trace: %08X: method %04X%s x%u:%s%s", p - 4, method, head & 0x40000000 ? " same" : "", n, values,
                 n > 8 ? " ..." : "");
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4, v = R32(p);
            // a recorded push buffer's marker: its list runs here
            if (m == kMethodNop && n == 2 && i == 0 && v == kRecordMagic) {
                if (ctx) ReplayList(*ctx, R32(p + 4));
                p += 4;
                i++;
                continue;
            }
            ApplyVisibilityMethod(m, v);
            if (m == kInlineArray) {
                if (prim) vertices.push_back(v);
            } else if (m == kBeginEnd) {
                if (!v && prim) {
                    DrawInline(prim, vertices);
                    DrawArrays(prim, ranges, elements);
                }
                prim = v;
                vertices.clear();
                ranges.clear();
                elements.clear();
                ApplyImmediate(m, v);
            } else if (ApplyArray(m, v)) {
            } else if (m >= kElement16 && m < kElement32) {
                if (prim) {
                    ranges_to_elements();
                    elements.push_back(uint16_t(v));
                    elements.push_back(uint16_t(v >> 16));
                }
            } else if (m >= kElement32 && m < kDrawArrays) {
                if (v > 0xFFFF) LOG_FIRST(4, "d3d: pushed index %u does not fit 16 bits", v);
                if (prim) {
                    ranges_to_elements();
                    elements.push_back(uint16_t(v));
                }
            } else if (m >= kDrawArrays && m < kInlineArray) {
                if (prim) {
                    ranges.push_back(v);
                    if (!elements.empty()) ranges_to_elements();
                }
            } else if (!ApplyConstant(m, v) && !ApplyPalette(m, v) && !ApplyImmediate(m, v) &&
                       m >> 2 < g_state.simple.size()) {
                SetSimple(m, v);
            }
        }
    }
}

HLE_STDCALL(D3DDevice_EndPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (Recording()) RecordCommands(g_push_begin, a[0]);
    RunCommands(&ctx, g_push_begin, a[0], false);
    g_push_begin = 0;
    ScratchPush();
    return a[0];
}

// (type, callback, context): the console's GPU interrupt calls it once the commands before it are read (type 0) or
// done (type 1). The host has run every command the title made by the time this is reached, so the callback runs
// at once on the title's thread, without the lock: a title that spins until its callback clears a flag goes on
// (Breakdown 0x18EA80 waits on one after every frame).
HLE_STDCALL(D3DDevice_InsertCallback, 3) {
    RECORD(D3DDevice_InsertCallback, false);
    if (g_recording) return 0;  // recorded: it is called when the push buffer runs
    LOG_FIRST(4, "d3d: InsertCallback type %u, callback %08X, context %08X", a[0], a[1], a[2]);
    if (a[1]) CallGuest(ctx, a[1], {a[2]});
    return 0;
}

// D3DPushBuffer: Common, Data, Lock, Size, AllocationSize
constexpr uint32_t kPushBufferData = 4, kPushBufferSize = 12, kPushBufferAllocation = 16;

// (push buffer, fixup): its commands run after the ones pushed before it, the library runs Size less its last dword.
// Jumps a title wrote are followed to the end, and the lists of recorded buffers on the way are made.

HLE_STDCALL(D3DDevice_RunPushBuffer, 2) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        Walk(Dev(kDevPush));
        Flush();
    }
    RECORD(D3DDevice_RunPushBuffer, false);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    static uint32_t runs = 0;
    uint32_t data = R32(a[0] + kPushBufferData), size = R32(a[0] + kPushBufferSize);
    LOG_FIRST(8, "d3d: RunPushBuffer %08X, %u bytes, first command %08X", data, size, size ? R32(data) : 0);
    g_stats.runs++;
    if (a[1]) LOG_FIRST(1, "d3d: RunPushBuffer fixups are not applied");
    Walk(Dev(kDevPush));
    bool outer = !g_trace;
    uint32_t run = g_replaying || g_recording ? 0 : ++runs;
    if (run && g_trace_runs_left && outer) {
        g_trace_runs_left--;
        g_trace = true;
        LOGI("trace: run %u of push buffer %08X, data %08X, %u bytes, from %08X", run, a[0], data, size, R32(ctx.esp));
    }
    if (size >= 4) RunCommands(&ctx, data, data + size - 4, true);
    if (outer && g_trace) {
        g_trace = false;
        LOGI("trace: run %u ends", run);
    }
    return 0;
}

// (push buffer): the calls up to EndPushBuffer are recorded for it, see Recording above. The device holds a
// reference to the buffer while it records, as the library's does.
HLE_STDCALL(D3DDevice_BeginPushBuffer, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_recording) {
        LOG_FIRST(4, "d3d: BeginPushBuffer while %08X records", g_rec_buffer);
        return 0;
    }
    Walk(Dev(kDevPush));  // what was pushed before belongs to the frame
    Flush();               // live, before recording starts
    uint32_t pb = a[0], data = R32(pb + kPushBufferData);
    // the same memory recorded again keeps its list, so a title that remakes buffers each frame reuses them
    uint32_t id = uint32_t(g_lists.size());
    if (data && R32(data + 8) == kMarkerNop && R32(data + 12) == kRecordMagic && R32(data + 16) < g_lists.size())
        id = R32(data + 16);
    if (id == g_lists.size()) g_lists.emplace_back();
    g_lists[id].ops.clear();
    g_stats.records++;
    LOG_FIRST(4, "d3d: BeginPushBuffer %08X, data %08X, list %u", pb, data, id);
    AddRef(ctx, pb);
    g_rec_list = id;
    g_rec_buffer = pb;
    g_rec_state = g_state;
    g_recording = true;
    return 0;
}

// the buffer gets the marker of its list; the renderer's state is as it was before recording, as the GPU's is
HLE_STDCALL(D3DDevice_EndPushBuffer, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!g_recording) return 0;
    Walk(Dev(kDevPush));  // the last commands pushed while recording
    Flush();               // into the list
    g_recording = false;
    uint32_t pb = g_rec_buffer, data = R32(pb + kPushBufferData), room = R32(pb + kPushBufferAllocation);
    uint32_t bytes = kMarkerDwords * 4;
    if (data && room >= bytes) {
        const uint32_t marker[kMarkerDwords] = {0, 0, kMarkerNop, kRecordMagic, g_rec_list, 0};
        for (uint32_t i = 0; i < kMarkerDwords; i++) W32(data + i * 4, marker[i]);
        W32(pb + kPushBufferSize, bytes);
    } else {
        LOG_FIRST(4, "d3d: push buffer %08X has %u bytes, the marker of its list takes %u", pb, room, bytes);
        W32(pb + kPushBufferSize, 0);
    }
    LOG_FIRST(4, "d3d: EndPushBuffer %08X, list %u, %zu calls", pb, g_rec_list, g_lists[g_rec_list].ops.size());
    g_state = g_rec_state;
    gpu::MarkAllSimple();
    g_rec_buffer = 0;
    Release(ctx, pb);
    ScratchPush();
    return 0;
}

// frame buffer compression tiles are the console's memory controller's business
HLE_STDCALL(D3DDevice_SetTile, 2) { return 0; }

// D3DTILE: flags, memory, size, pitch, z start tag, z offset
constexpr uint32_t kTileMemory = 4;
constexpr uint32_t kTileSize = 8;
constexpr uint32_t kTilePitch = 12;
constexpr uint32_t kTileBytes = 24;
// tiles the library's CreateDevice sets
constexpr uint32_t kBackBufferTile = 0;
constexpr uint32_t kDepthTile = 1;
// surface header fields
constexpr uint32_t kSurfaceData = 4;
constexpr uint32_t kSurfaceSize = 16;

// (index, tile): the frame buffer memory a title wraps in its own textures, as 007 does for a depth texture
HLE_STDCALL(D3DDevice_GetTile, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t tile = a[1];
    std::memset(HostPtr(tile), 0, kTileBytes);
    uint32_t surface = 0;
    if (a[0] == kBackBufferTile) surface = g_buffers[1];
    if (a[0] == kDepthTile) surface = g_depth;
    if (!surface) return 0;
    uint32_t size = R32(surface + kSurfaceSize);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64;
    uint32_t height = (size >> 12 & 0xFFF) + 1;
    W32(tile + kTileMemory, mem::VirtualFromPhysical(R32(surface + kSurfaceData)));
    W32(tile + kTileSize, pitch * height);
    W32(tile + kTilePitch, pitch);
    return 0;
}

// the library's Begin pushes the start of the primitive, here it is opened
HLE_STDCALL(D3DDevice_Begin, 1) {
    RECORD(D3DDevice_Begin, false);
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    g_im_prim = a[0];
    g_im_mask = 0;
    g_im_vertices.clear();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) | 0x800);
    return 0;
}
// the library's End pushes the end of the primitive, here it is drawn
HLE_STDCALL(D3DDevice_End, 0) {
    RECORD(D3DDevice_End, true);
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    EndPrimitive();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) & ~0x1800u);
    return 0;
}
