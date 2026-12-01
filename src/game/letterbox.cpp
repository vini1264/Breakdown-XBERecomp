#include "gpu/backend.h"

namespace game {
// settings file: crop_letterbox = true leaves the game's black bars off the window, false shows the whole picture
bool g_crop_letterbox = true;

// Breakdown draws its picture in rows 16 to 464 of the 640x480 frame (the scissor (0, 16, 640, 464), the projection's
// 640/448 aspect) and leaves the rest black, which a television's overscan mostly hid. Cropped, those 448 rows fill
// the window at 10:7, the shape the game draws for, so nothing is stretched.
void ApplyLetterbox() {
    constexpr float kBar = 16.0f / 480.0f;
    gpu::SetDisplayCrop(g_crop_letterbox ? kBar : 0.0f, g_crop_letterbox ? kBar : 0.0f);
}
}  // namespace game
