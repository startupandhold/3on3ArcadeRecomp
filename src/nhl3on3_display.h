#pragma once

#include <cstdint>

#include <rex/utility.h>

namespace nhl3on3 {

// Applies fps_cap / render_quality / aspect_ratio to the SDK's video, frame
// pacing and draw-scale settings, now and whenever one of them changes. Keep
// the guard for as long as they should follow. Call while the app configures:
// the SDK's start-up settings close once the modules initialize.
rex::ScopeGuard ConfigureDisplay();

// Output aspect when it isn't 16:9 (ultrawide or portrait), else 0.
float UltrawideAspect();

// How the direct renderer shows frames, from VSync, fps_cap and the display's refresh rate.
enum class PresentMode {
  kVsync,    // waits for the display
  kNoWait,   // shows the newest whole frame: the frame rate is above the refresh rate
  kTearing,  // VSync is off
};
PresentMode CurrentPresentMode();

#if !defined(_WIN32)
// A function of the SDL library the SDK's windows use, or null.
void* SdlFunction(const char* name);
#endif

// latency_probe: a controller state read just happened.
void NotePadRead();

// Portrait top-down camera: turns the sticks in a guest X_INPUT_STATE so they
// move players the way they point on screen. No-op otherwise.
void RemapPadSticks(uint8_t* base, uint32_t state);

// Top-down camera roof cut: the clip-space plane (kept where dot(plane, clip)
// >= 0) for 3D scene draws. False when it's off or no top-down match is on.
bool RoofClipPlane(float plane[4]);

// Wraps the GPU command processor's draw and swap (nhl3on3_widescreen.cpp).
// Call once the guest GPU is set up.
void InstallDrawHooks();

// Factors by which 2D draws are scaled (1 = not): x about the frame centre, y
// about frame row centre_y.
void UiSqueeze(float& x, float& y, float& centre_y);

}  // namespace nhl3on3
