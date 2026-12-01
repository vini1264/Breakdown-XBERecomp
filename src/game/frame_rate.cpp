#include "xdk/hle.h"

using namespace kernel;

namespace game {
// settings file: fps60 = true runs gameplay at 60 frames a second, the console's 30 with false
bool g_fps60 = true;
}  // namespace game

// Frame rate. The game waits out a number of vertical blanks a frame, 0x434F60 (clamped 1 to 4 by 0x21C50): one in
// the menus and loading, two from the gameplay start 0x1BF77, the console's 30 frames a second. Its step is measured,
// not counted: the main loop 0x11490 takes the frame's time from the performance counter, at least one blank (1/60 s)
// and at most a few, into 0x29BD3C and the frame step 0x434F68, so at one blank a frame the game runs at its speed.
// With one blank the end of frame 0x18EA30 waits no blank of its own and Swap's fps cap paces it.
namespace {
constexpr uint32_t kFrameBlanks = 0x434F60;
uint32_t g_asked = 0;  // the blanks the game last set, before fps60
}  // namespace

namespace game {
// the setting changed while playing (the settings menu): the game sets its blanks only at a mode change
void ApplyFrameRate() {
    if (!g_asked) return;
    uint32_t* blanks = static_cast<uint32_t*>(kernel::HostPtr(kFrameBlanks));
    *blanks = g_fps60 ? 1 : g_asked;
}
}  // namespace game

// cdecl (blanks)
X86_EXTERN_FUNC(__imp__sub_00021C50);
X86_FUNC(sub_00021C50) {
    __imp__sub_00021C50(ctx, base);
    g_asked = R32(kFrameBlanks);
    if (game::g_fps60 && g_asked > 1) W32(kFrameBlanks, 1);
}
