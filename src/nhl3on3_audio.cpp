// Spaces out the game's audio mixing on Linux.
//
// The game's XAudio engine mixes one 256-sample frame (5.33 ms) per driver
// callback, and the SDK runs one callback for every frame the audio device has
// taken. An Xbox 360 takes them one at a time. PipeWire and PulseAudio take
// 1024 samples or more at once, so four or more callbacks run back to back, the
// game's streams have no time to refill between them, and the later frames of
// each burst come out silent: robotic, crackling sound. WASAPI takes about 480
// samples, which the game keeps up with.

#if !defined(_WIN32)

#include <chrono>

#include <rex/platform/thread.h>
#include <rex/ppc/hook.h>

namespace {

using Clock = std::chrono::steady_clock;

// Slightly under the 5.33 ms a frame plays for, so the queue refills after a
// stall. Up to 8 frames (the SDK's queue) taken at once are replaced in time.
constexpr auto kFrameSpacing = std::chrono::microseconds(4800);

}  // namespace

// The driver callback's body: mixes one frame and submits it. Only the SDK's
// audio worker thread calls it. The wait comes after the call, when the engine's
// lock is released.
REX_EXTERN(__imp__sub_822E6EE0);
REX_HOOK_RAW(sub_822E6EE0) {
  static Clock::time_point next{};
  __imp__sub_822E6EE0(ctx, base);
  next += kFrameSpacing;
  const auto now = Clock::now();
  if (next <= now) {
    next = now;  // Idle or late: don't make up for it with a burst.
    return;
  }
  rex::platform::SleepFor(std::chrono::duration_cast<std::chrono::microseconds>(next - now));
}

#endif  // !defined(_WIN32)
