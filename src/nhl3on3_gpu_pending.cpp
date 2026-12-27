// Stand-ins for the features that hook the GPU command processor and the
// presenter: ultrawide / portrait output (nhl3on3_widescreen.cpp) and VR
// (nhl3on3_vr.cpp). The 0.14 SDK keeps those classes inside its Xenos driver
// plugins and publishes no headers for them, so both are not ported yet.
// Output stays 16:9 and the headset path stays off.

#include <algorithm>
#include <atomic>
#include <string>

#include <rex/logging/log_category.h>

#include "nhl3on3_config.h"
#include "nhl3on3_display.h"
#include "nhl3on3_vr.h"

namespace nhl3on3 {

void InstallDrawHooks() {
  REXLOG_DEBUG("[display] GPU draw hooks are not available with this SDK");
}

// With another shape than 16:9 (direct renderer only) 2D draws keep theirs: narrower in a wide
// picture, flatter in a tall one. In portrait portrait_ui_position says which part they sit in;
// 16:10 and 4:3 have them in the middle.
void UiSqueeze(float& x, float& y, float& centre_y) {
  const float shape = UltrawideAspect() * 9.0f / 16.0f;
  const bool on = shape > 0.0f && NHL3_CFG(ultrawide_ui_16x9);
  x = on ? std::min(1.0f / shape, 1.0f) : 1.0f;
  y = on ? std::min(shape, 1.0f) : 1.0f;
  const std::string position = NHL3_CFG(portrait_ui_position);
  centre_y = UltrawideAspect() >= 1.0f || position == "center" ? 360.0f : position == "bottom" ? 720.0f : 0.0f;
}

namespace vr {

bool Enabled() {
  static std::atomic<bool> warned{false};
  if (NHL3_CFG(vr) && !warned.exchange(true)) {
    REXLOG_WARN("[vr] VR is not available with this SDK yet");
  }
  return false;
}

void TableTransform(float& scale, float centre[3]) {
  scale = 1.0f;
  centre[0] = centre[1] = centre[2] = 0.0f;
}

bool FrameEye(EyeView&) {
  return false;
}

void NoteStereoFrame() {}

void OnGuestSwap() {}

void InstallPresenterHook() {}

void OnHostSwap() {}

void HudSqueeze(float& x, float& y) {
  x = 1.0f;
  y = 1.0f;
}

}  // namespace vr
}  // namespace nhl3on3
