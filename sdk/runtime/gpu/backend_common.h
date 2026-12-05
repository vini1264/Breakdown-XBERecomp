#pragma once
// What the Direct3D backends share: formats and sizes, guest state read into draw constants and pipeline keys,
// target bookkeeping, the perf diagnostic
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>

#include <wrl/client.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <cstdio>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/diag.h"
#include "gpu/backend.h"
#include "gpu/pass_hlsl.h"
#include "gpu/shaders.h"
#include "gpu/target.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"

namespace gpu {

constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;

// perf diagnostic: where a frame's time goes, logged once a second with diag::Perf
using PerfClock = std::chrono::steady_clock;
double PerfMs(PerfClock::time_point t);

struct Perf {
    // milliseconds
    double draw = 0;
    double assemble = 0;
    double bind = 0;
    double sig = 0;
    double texup = 0;
    double compile = 0;
    double clear = 0;
    double copy = 0;
    double present = 0;
    double wait = 0;
    double swap = 0;
    double sync = 0;
    // counts and bytes
    uint64_t draws = 0;
    uint64_t verts = 0;
    uint64_t upload = 0;
    uint64_t overflow = 0;
    uint64_t sigs = 0;
    uint64_t sig_bytes = 0;
    uint64_t texups = 0;
    uint64_t texup_bytes = 0;
    uint64_t newtex = 0;
    uint64_t targets = 0;
    uint64_t rtups = 0;
    uint64_t shrinks = 0;
    uint64_t syncs = 0;
    uint64_t psos = 0;
    uint64_t shaders = 0;
    uint64_t raw = 0;
    uint64_t lates = 0;
};

extern Perf g_perf;
struct PerfScope {
    double& acc;
    bool on = diag::Perf();
    PerfClock::time_point t = on ? PerfClock::now() : PerfClock::time_point{};
    ~PerfScope() {
        if (on) acc += PerfMs(t);
    }
};

// Depth is reversed in a 32 bit float buffer: 1 at the near clip, 0 at the far one, where a float keeps its finest
// steps; a 24 bit buffer storing z / w lost the steps that told distant surfaces apart
constexpr DXGI_FORMAT kDepthTypeless = DXGI_FORMAT_R32G8X24_TYPELESS;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
// the frame depth buffer's reversed depth scale: 1 to 64 times the near plane's depth stays ordered above it
constexpr float kFrameDepthScale = 1.0f / 64;
constexpr DXGI_FORMAT kDepthRead = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
constexpr float kDepthFar = 0;

// Windows HDR: an HDR10 swap chain shows SDR as Windows does; SDR white in nits when Windows can't tell
constexpr DXGI_FORMAT kHdr10Format = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr float kDefaultPaperNits = 200.0f;

// D3DBLEND, the console uses GL values
constexpr uint32_t kBlendDestColor = 0x306;  // D3DBLEND_DESTCOLOR

struct PsoKey {
    uint64_t vs;
    uint64_t ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t has_rt;
    uint32_t has_ds;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend;
    uint32_t src;
    uint32_t dst;
    uint32_t op;
    uint32_t wmask;
    uint32_t zen;
    uint32_t zwrite;
    uint32_t zfunc;
    uint32_t sten;
    uint32_t sfunc;
    uint32_t smask;
    uint32_t swmask;
    uint32_t sfail;
    uint32_t szfail;
    uint32_t spass;
    uint32_t cull;
    uint32_t ccw;
    uint32_t fill;
    int32_t zbias;
    float zslope;
    uint32_t rtfmt;
    uint32_t sprite;  // DrawShaders::sprite
};
static_assert(sizeof(PsoKey) == 184, "the pipeline key file keeps PsoKey's bytes: bump kKeysVersion with it");

// a pipeline as the key file keeps it: the key and its shaders' source checks, which find their bytecode on disk
struct WarmKey {
    PsoKey key;
    uint64_t vs_check;
    uint64_t ps_check;
};
static_assert(sizeof(WarmKey) == 200);
// with its shaders' recipes (shader_recipes.h): a pipeline whose shaders shaders.cpp now makes otherwise is made
// again from them, at the new sources, instead of left out
struct WarmKeyRecipes {
    WarmKey w;
    uint64_t vs_recipe;
    uint64_t ps_recipe;
};
static_assert(sizeof(WarmKeyRecipes) == 216);

// Blit's settings past the source and its rectangle
struct BlitOptions {
    bool gamma = false;       // through the gamma lookup
    bool alpha = false;       // the source's alpha, else 1
    uint32_t taps = 1;        // n x n box filter per pixel
    bool resample = false;    // the frame into the window: Catmull-Rom, widened where it shrinks (kBlitHlsl)
    float mul = 1;            // colour scale
    DXGI_FORMAT rtv = kBgra;  // the target's format
    bool over = false;        // premultiplied over the target, which keeps its alpha
};

// the last targets EnsureTarget and FindTarget marked used, so target_used_ is written once a frame each
struct UsedTarget {
    uint32_t data = 0;
    uint64_t frame = UINT64_MAX;
};

// a draw's shaders: what they are made from, their cache keys, the hashes Compile returned and the compiled blobs
struct DrawShaders {
    bool prog = false;  // a vertex program, else the fixed function pipeline
    bool quad = false;
    bool fixed_transform = false;  // fixed function on untransformed vertices: the shader reads matrices and lights
    bool sprite = false;           // a program's points drawn as point sprites (SpriteHlsl)
    FixedKey fk;
    uint64_t vkey = 0;
    uint64_t vh = 0;
    uint64_t pkey = 0;
    uint64_t ph = 0;
    ID3DBlob* vs_code = nullptr;
    ID3DBlob* ps_code = nullptr;
    bool pending = false;  // a shader still on the build threads (async_shaders)
    uint32_t repeat = 0;   // DepthLayer's lift for geometry drawn again (kRepeatLift), not a shader's
};

// the render target's console size in pixels, or the depth buffer's without one
struct GuestExtent {
    uint32_t w;
    uint32_t h;
};

// what the constants and the pixel shader read of a draw's four texture stages
struct StageInfo {
    TexInfo info[4];
    bool rt[4] = {};            // stage samples a render target
    float k[4] = {1, 1, 1, 1};  // Extension::Sample's k
    float wide[4] = {};         // host texels per console texel of a target read into a smaller one, 0 otherwise
    // a linear texture laid inside a target's memory: the target's console size, then where the texture starts in
    // it as a fraction of that size; the stage's texsize, so texel coordinates land on the texture's rows
    bool sub[4] = {};
    float sub_size[4][4] = {};
};

// a smaller depth surface's console size, above the address bits
constexpr int kKeyWidthShift = 34;
constexpr int kKeyHeightShift = 48;

constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME

constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled

// a P8 texture's palette: its colours, their address (part of the texture's key) and their hash, all 0 without one
struct StagePalette {
    uint32_t colours[256] = {};
    uint32_t va = 0;
    uint64_t hash = 0;
};

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

constexpr uint32_t kQuadVertices = 6;  // a quad drawn as two triangles

constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;

struct GuestRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct GuestPoint {
    int32_t x;
    int32_t y;
};

// a drawn copy's rect in guest pixels: the source corners and where it lands
struct DrawnRect {
    float x0 = 0;
    float y0 = 0;
    float x1 = 0;
    float y1 = 0;
    float dx = 0;
    float dy = 0;
};

// a drawn copy's taps round down a ratio a hair over a whole number
constexpr float kTapsSlack = 1e-3f;

// ramp_ holds the red, green and blue ramps, 256 entries each
constexpr int kRampRed = 0;
constexpr int kRampGreen = 256;
constexpr int kRampBlue = 512;

// SetDisplayCrop and SetDisplayStretch as the backends' BlitFrame reads them
struct DisplayCrop {
    float top, bottom, stretch;
};
DisplayCrop CurrentDisplayCrop();
// the back buffer's rows the window shows, the display crop left out: what the render scale fits to the screen
float ShownRows(uint32_t guest_h);
float RenderBoost();  // SetRenderBoost's
// the frame's picture in the back buffer, w x h: the viewport (x, y, width, height) and the source rect in uv
// (x, y, width, height), 16:9 when the console reports a widescreen display, else 4:3, cropped and stretched
void FrameViewport(float w, float h, float vp[4], float uv[4]);

// a small target bound to be drawn into: what its memory holds, so a cube map face can tell it from a texture loaded
// at the same address later (CubeFacesFromTargets)
constexpr uint32_t kDrawnSigMax = 16384;
// Breakdown's cube map faces are drawn once as an area loads: their shaders are built at once even with async
constexpr uint32_t kOnceTargetMax = 64;
constexpr uint32_t kZFuncAlways = 0x207;  // NV097_SET_DEPTH_FUNC: always
constexpr uint32_t kZFuncLessEqual = 0x203;  // NV097_SET_DEPTH_FUNC: less or equal
// a z buffer draw setting every depth it covers (compare always, written), as a clear: w buffer draws after it
// compare with its depths (FillDepthConstants's depth_quad)
bool SetsDepthAsClear(const State& s);
// Blended layers in one plane drawn one over another (Breakdown's vomit in the toilet: its decals, each placed by a
// matrix of its own, each with a lighting pass of depth test equal after it, on the water's surface). The console's 24
// bit depth buffer rounds away the few bits their matrices' rounding sets apart, so a later layer is drawn over an
// earlier one and over the water; the float depth here keeps those bits and the layers and the water cut through each
// other (rounding them here instead left lines where two layers rounded either side of a step). So each layer of a run
// is lifted nearer by a few console steps more than the one lit before it (PixelHlsl, PixelKey::qdepth the layer's
// number), and its light after it by the same. The steps are the console's own: a w buffer's are in w, the far
// plane over 2^24, so they are worked out there; a z buffer's are 1 / 2^24 of the depth. A layer is a quad on the
// frame depth in the w buffer that writes depth, tests less or less equal and blends (with every blended surface that
// writes depth lifted, the glass shards came and went); an equal test right after one is its light; anything else
// ends the run.
//
// Geometry drawn again in the same place (Breakdown's clipboard: the page being read and the page under it, the same
// mesh bent by bones a hair apart, each with its shadow pass of depth test equal after it). The console's w buffer
// steps are whole units of the clip w there, so the two pages round to one depth and the later, tested less or equal,
// is drawn over the earlier; the float depth here keeps the hundredths of a step between them and the page under it
// came through the page read in patches. So a draw whose positions and indices repeat a draw of the frame's, writing
// depth and tested less or equal in the w buffer, is lifted one step more than that draw was. The same mesh is also
// drawn in several places (Breakdown's gas tanks, three of one model), each a step over the last, and their shadow
// passes, tested equal, come after all of them: no one lift fits every copy, so an equal test on geometry lifted this
// frame is lifted by the most and tested less or equal, which passes on whichever copy's own depth (all it can be
// behind is a hair of the copy itself). A step is kRepeatStep of the clip w, taken off in the vertex shader through
// the polygon offset (FillDepthConstants): no shader of its own, so no recipe the runs so far have not kept.
// DepthLayer's result: kRepeatLift plus the steps, kRepeatEqual for those equal tests (DrawShaders::repeat)
constexpr uint32_t kRepeatLift = 0x80;
constexpr uint32_t kRepeatEqual = 0x40;
constexpr uint32_t kRepeatSteps = 0x3F;
constexpr float kRepeatStep = 1.0f / 8192.0f;  // the clipboard's pages are a fiftieth of this apart and less
// a pipeline key of an equal test without depth writes: made the less or equal twin those draws get on geometry drawn
// again, so the warm up builds it beside the key the runs kept (the runs before the lift kept none of the twins)
inline bool EqualTwin(PsoKey& k) {
    constexpr uint32_t kZFuncEqual = 0x202;
    if (!k.zen || k.zwrite || k.zfunc != kZFuncEqual) return false;
    k.zfunc = kZFuncLessEqual;
    return true;
}
struct DepthLayers {
    uint32_t level = 0;       // the run's last layer
    bool light_next = false;  // the draw before was a layer
    bool lit = false;         // the draw before was a layer's light
    uint64_t frame = ~0ull;   // the frame the repeats are of
    struct Repeat {
        uint32_t last = 0, most = 0;  // the steps its last draw was lifted, the most any was
    };
    std::unordered_map<uint64_t, Repeat> repeats;  // by geometry signature
};
uint32_t DepthLayer(const State& s, const Assembled& a, uint32_t count, bool frame_depth, uint64_t frame,
                    DepthLayers& run);
// PixelKey's hash: without qdepth unless set, so every other shader keeps the key it had
uint64_t PixelKeyHash(const PixelKey& k);

// shaders by source hash, any thread, kept in shadercache\shaders.bin as Direct3D 12 keeps its own (the same bytecode
// for the same source); a profile of shader model 6 (vs_6_0) is SPIR-V for Vulkan, made by DXC: Register keeps the source, EnsureCode finds the bytecode in memory or on disk or compiles it;
// without compile a shader not made yet is left pending
class ShaderStore {
public:
    uint64_t Register(std::string src, const char* entry, const char* profile);
    ID3DBlob* EnsureCode(uint64_t hash, bool compile, bool& pending);
    ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash);

private:
    struct Source {
        std::string text;  // kept until compiled
        std::string entry, profile;
        uint64_t check = 0;  // the second source hash the disk cache keeps
        int state = 0;       // 0 not looked for yet, 1 compiling, 2 done (code null when it failed)
        Microsoft::WRL::ComPtr<ID3DBlob> code;
    };
    std::mutex lock_;
    std::condition_variable done_;
    std::unordered_map<uint64_t, Source> shaders_;
};

// diagnostics
bool CaptureOn();  // F3 captures only with diag::CaptureDir set
void LogPerf();    // once a second with diag::Perf

// guest values
float Bits(uint32_t v);
void Color(uint32_t argb, float* o);
// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207 as Direct3D 11 and 12 number them, from 1
uint32_t CmpFunc(uint32_t v);
DXGI_FORMAT HostFormat(Host h);
uint8_t ShadowDepthKind(uint32_t format);
uint32_t GuestPitch(uint32_t width);
uint32_t HoldingAddress(uint32_t data);  // a texture's data as targets keep theirs: physical, then virtual again
uint32_t SimpleState(const State& s, uint32_t method);
TexKind TextureKind(const TextureDesc& d);
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette);

// targets
uint64_t MemSig(uint32_t data, uint32_t total);
bool Changed(const TargetBase& t);
bool LatchCpuWrite(TargetBase& t);
std::vector<uint8_t> LatchCpuChanges(TargetBase& t);
uint64_t TargetMapKey(uint32_t data, bool depth);
RECT ScaledRect(const TargetBase& t, int x0, int y0, int x1, int y1);
RECT ViewportScissorRect(const State& s, uint32_t gw, float w, float h);

// shaders and pipeline keys
DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count);
void EnsureProgramHash(const State& s);
uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh);
std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh);
// what a vertex shader's HLSL is made from, the draw's state aside (shader_recipes.h keeps it)
struct VertexInputs {
    const std::vector<uint32_t>* program = nullptr;  // the vertex program's microcode, with prog
    uint16_t regs = 0;
    uint64_t decode = 0;
    bool prog = false, sprite = false, pretransformed = false;
    FixedKey fk;  // without prog
};
std::string VertexHlslFrom(const VertexInputs& v);
// the source a backend registers: depth reversed, then QuadHlsl for a screen quad
std::string VertexSource(const VertexInputs& v, bool quad);
std::string SpriteHlsl();
void KeyBlend(const State& s, PsoKey& k);
void KeyDepthStencil(const State& s, const Assembled& a, const TargetBase* ds, PsoKey& k);
void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k);
bool UnitTexcoords(const Assembled& a);
// wrap read as clamp (UnitTexcoords): only where the coordinates reach the pixels as the vertices hold them, the fixed
// function or a program that copies them; a program that moves them (Breakdown's portal scrolls its textures by a
// constant) needs the wrap
bool ClampUnitTexcoords(const State& s, const Assembled& a);
bool AnyStageWraps(const State& s);
D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a);
bool SpriteOnStage3(const State& s, uint32_t prim);
State SpriteStageZero(const State& s);

// draw constants
void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c);
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c);
void FillCombinerConstants(const State& s, DrawConstants& c);
// frame_depth: the bound depth target is the frame's own, its depth kept scaled by kFrameDepthScale; depth_quad: a z
// buffer draw set it as a clear since its last clear, w buffer draws keep the z buffer's mapping (Breakdown's cube faces)
void FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c,
                        bool frame_depth = false, bool depth_quad = false);
// target_scale: host pixels per console pixel of the bound target
float RenderTargetShift(const State& s, const DrawShaders& sh, float target_scale);
// rt_shift: RenderTargetShift, for the stages that read a target
void FillTextureConstants(const State& s, const StageInfo& stages, float rt_shift, DrawConstants& c);
void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c);
void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c);

// CopyRects' guest lists
GuestRect ReadGuestRect(uint32_t rects, uint32_t i);
GuestPoint ReadGuestPoint(uint32_t points, uint32_t i);
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i);
UINT ScaleUnsigned(int32_t v, float sc);

// one F3 frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
struct CaptureLog {
    FILE* file = nullptr;
    std::filesystem::path dir;
    uint32_t i = 0;   // the next line's number
    uint32_t rt = 0;  // surface data of the target the frame is drawing to
    std::unordered_set<uint32_t> seen;     // textures saved
    std::unordered_set<uint64_t> shaders;  // shaders written
};
// a draw as its capture line has it: ds the depth surface bound, 0 without
struct DrawCall {
    uint32_t prim;
    uint32_t count;
    uint32_t ds;
};
void StartCapture(CaptureLog& cap);
// the draw's state, without its newline: the backend adds its textures, EndDrawLine ends it
void WriteDrawLine(CaptureLog& cap, const State& s, const DrawCall& d, const PsoKey& k, const DrawConstants& c);
void EndDrawLine(CaptureLog& cap, const State& s, const Assembled& a, uint32_t count, const DrawConstants& c);
void CaptureShaders(CaptureLog& cap, const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
// BGRA rows w x h as name.bmp
void WriteBmp(const CaptureLog& cap, const char* name, const std::vector<uint8_t>& px, uint32_t w, uint32_t h);

// the colour target whose memory holds a linear 32 bit texture that starts past the target's first texel, with the
// target's pitch, and the texel it starts at (Breakdown reads its frame buffers below the 16 rows above its viewport)
// made: whether a target has its host image
template <class Map, class Made>
typename Map::mapped_type* TargetHoldingIn(Map& targets, const TextureDesc& d, const FormatInfo& fi, uint32_t& col,
                                           uint32_t& row, Made made) {
    constexpr uint32_t kTargetTexelBytes = 4;
    if (!d.linear || fi.depth || fi.compressed || d.cube || d.depth != 1 || d.levels != 1 ||
        fi.bits != kTargetTexelBytes * 8)
        return nullptr;
    uint32_t at = HoldingAddress(d.data);
    for (auto& [key, t] : targets) {
        if (t.depth || !made(t) || at <= t.data || at >= t.data + t.bytes) continue;
        uint32_t pitch = GuestPitch(t.gw);
        if (d.pitch && d.pitch != pitch) continue;
        uint32_t off = at - t.data;
        if (off % kTargetTexelBytes) continue;
        row = off / pitch;
        col = off % pitch / kTargetTexelBytes;
        if (col + d.width > t.gw || row + d.height > t.gh) continue;
        return &t;
    }
    return nullptr;
}

// kDepthHlsl's constants
struct DepthCopyConstants {
    float uvrect[4] = {0, 0, 1, 1};
    float k[4] = {1, 0, 0, 0};
};

// the depth target whose memory holds a linear 32 bit texture past its first row, with the target's pitch, and the
// texel it starts at: Breakdown reads its depth buffer as colour from below the 16 rows above its viewport, then
// draws that into a small target it takes as the depth buffer of its light glows' visibility tests
template <class Map, class Made>
typename Map::mapped_type* DepthHoldingIn(Map& targets, const TextureDesc& d, const FormatInfo& fi, uint32_t& col,
                                          uint32_t& row, Made made) {
    constexpr uint32_t kTexelBytes = 4;
    if (!d.linear || fi.compressed || fi.bits != kTexelBytes * 8) return nullptr;
    uint32_t at = HoldingAddress(d.data);
    for (auto& [key, t] : targets) {
        if (!t.depth || !made(t) || at < t.data || at >= t.data + t.bytes) continue;
        uint32_t pitch = GuestPitch(t.gw);
        if (d.pitch && d.pitch != pitch) continue;
        uint32_t off = at - t.data;
        if (off % kTexelBytes) continue;
        row = off / pitch;
        col = off % pitch / kTexelBytes;
        if (col + d.width > t.gw || row + d.height > t.gh) continue;
        return &t;
    }
    return nullptr;
}

// the copy's constants: the source rect inside src. The depths go over as they are, as the console's copy takes the
// bits: Breakdown's rooms are drawn with a w buffer, whose depths the frame's depth buffer keeps unscaled
// (kFrameDepthScale is for z buffer draws only), and its light glows' test draws use the same w mapping
inline DepthCopyConstants DepthCopyArgs(const TextureDesc& d, uint32_t col, uint32_t row, uint32_t gw, uint32_t gh) {
    DepthCopyConstants c;
    c.uvrect[0] = float(col) / float(gw);
    c.uvrect[1] = float(row) / float(gh);
    c.uvrect[2] = float(d.width) / float(gw);
    c.uvrect[3] = float(d.height) / float(gh);
    return c;
}

// the output showing monitor mon, false when no adapter has it; Windows' SDR brightness there in nits
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc);
float SdrWhiteNits(HMONITOR mon);

}  // namespace gpu
