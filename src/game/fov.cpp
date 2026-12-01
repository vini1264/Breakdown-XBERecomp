#include <cmath>
#include <cstring>

#include "xdk/hle.h"

using namespace kernel;

namespace game {
// settings file: fov, the gameplay camera's horizontal field of view in degrees at the game's own 65, 0 leaves it; 80
// when the file does not say
uint32_t g_fov = 80;
float WideStretch();  // widescreen.cpp
}  // namespace game

// Field of view. 0x191E00 (cdecl: fov, aspect, near, far) makes the view camera's projection: fov in the game's angle
// units (65536 a turn) across the width, the height from the aspect (640/448 behind the letterbox). The camera
// system calls it with the camera's own fov, 0x29C5D8 copied by 0x21F90 from the camera table 0x29BD50 + 0x184, at
// 0x22104 and 0x22310; the other calls (fixed 65 degrees) are left alone. The setting scales the tangent of the half
// angle, so a camera that narrows its view from 65 narrows as much from the wider one.
namespace {
constexpr uint32_t kCameraProjection[] = {0x22109, 0x22315};  // return addresses of the camera system's calls
constexpr double kGameFov = 65.0;
constexpr double kTurn = 65536.0;
constexpr double kPi = 3.14159265358979323846;

// the setting's tangent over the game's, 1 when it is unset or out of range
double FovScale() {
    uint32_t fov = game::g_fov;
    if (fov < 30 || fov > 150 || fov == uint32_t(kGameFov)) return 1.0;
    return std::tan(fov * kPi / 360.0) / std::tan(kGameFov * kPi / 360.0);
}
}  // namespace

// Widescreen: every projection of a screen's shape (aspect above 1.2; the camera's 640/448, the fixed calls' too)
// gets the window's wider view, the width's tangent and the aspect both times the stretch, so the height's view stays.
X86_EXTERN_FUNC(__imp__sub_00191E00);
X86_FUNC(sub_00191E00) {
    uint32_t from = R32(ctx.esp);
    uint32_t arg = ctx.esp + 4;
    double half = double(int32_t(R32(arg))) * kPi / kTurn;  // half the angle in radians
    double scale = 1.0;
    bool camera = from == kCameraProjection[0] || from == kCameraProjection[1];
    if (camera) scale = FovScale();
    float aspect;
    std::memcpy(&aspect, base + arg + 4, 4);
    if (aspect > 1.2f) {
        float k = game::WideStretch();
        scale *= k;
        aspect *= k;
        std::memcpy(base + arg + 4, &aspect, 4);
    }
    if (scale != 1.0) {
        double wide = std::atan(std::tan(half) * scale) * 2.0;
        W32(arg, uint32_t(int32_t(std::lround(wide * kTurn / (2.0 * kPi)))));
    }
    __imp__sub_00191E00(ctx, base);
}

// Culling. 0x24880 (cdecl: camera matrix, fov across in degrees, aspect, far) builds the four side planes objects are
// tested against (0x24900, 0x24950) from two half angles: the width's, fov / 2, and the height's, that over the aspect.
// The camera selection 0x21F90 calls it each frame with a fixed 65 degrees and 4:3, so a wider view (the fov setting,
// widescreen) lost objects at its edges. It gets the view as drawn: the width's half angle from the widened tangent,
// the height's from the tangent the fov setting gives it, both with a margin.
namespace {
constexpr double kCullMargin = 1.05;  // on the tangents
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00024880);
X86_FUNC(sub_00024880) {
    uint32_t arg = ctx.esp + 8;
    float fov, aspect;
    std::memcpy(&fov, base + arg, 4);
    std::memcpy(&aspect, base + arg + 4, 4);
    double s = FovScale(), k = game::WideStretch();
    if (fov > 1.0f && fov < 170.0f && aspect > 0.1f && (s != 1.0 || k != 1.0)) {
        double half = fov * kPi / 360.0;
        double tan_v = std::tan(half / aspect);  // the height's half angle as the game takes it
        double across = std::atan(std::tan(half) * s * k * kCullMargin);
        double down = std::atan(tan_v * s * kCullMargin);
        float wide = float(across * 360.0 / kPi);
        float shape = float(across / down);
        std::memcpy(base + arg, &wide, 4);
        std::memcpy(base + arg + 4, &shape, 4);
    }
    __imp__sub_00024880(ctx, base);
}
