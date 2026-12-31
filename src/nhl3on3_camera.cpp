// Two faults of the stock match cameras that show more on a PC.
//
// 1. Players lost parts at the edge of the picture, mostly heads at the top.
//    BipedMeshCuller (sub_826F00F8) hides each mesh of a player whose sphere
//    around a bone is out of view, but the spheres are made for players of
//    normal build: 0.25 m for the head, which is far bigger here.
//    It also has its own copy of the camera, which the turn of the online view
//    (TurnView in nhl3on3_display.cpp) left as it was: players far up a turned
//    screen are below or behind that one, and whole players went missing.
//
// 2. The camera fell behind the play. Its spring (sub_824F2A60) moves in steps
//    of a tenth of a unit and drops what is left of a frame: nothing at 60 fps,
//    but 4% of the time at 144 fps, 10% at 360 and all of it at very high rates.
//    The spring also trails by a distance that grows with the speed of the play,
//    up to 7 m with super speed, which leaves the skater at the edge.

#include <cmath>
#include <cstdint>
#include <cstring>

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>

namespace nhl3on3 {
// Whether the camera at `position` is shown turned round (online, so that this player attacks up
// the screen), and how far it moved along the rink (z) for that. In nhl3on3_display.cpp.
bool TurnedView(const float position[3], float& shift);
}  // namespace nhl3on3

namespace {

constexpr float kExtraRadius = 0.6f;  // meters
constexpr float kPi = 3.14159265f;

// The camera follows as the game has it up to this far behind the play, and pulls harder beyond.
constexpr float kTrail = 3.0f;    // meters
constexpr float kMostPull = 3.0f;

constexpr uint32_t kFrameTime = 0x82FEEC54;      // f32, sub_8273A540 returns it
constexpr uint32_t kPlainReach = 0x820105E0;     // f32, times what a plain move covers in a frame
constexpr uint32_t kSpringRate = 0x82FB3D18;     // s32, spring time per frame time
constexpr uint32_t kSpringMaxTime = 0x8225DA28;  // f32
constexpr uint32_t kSpringSteps = 0x8225DA40;    // f32, steps per unit of spring time
constexpr uint32_t kSpringStep = 0x820105E8;     // f32

uint32_t Load32(const uint8_t* base, uint32_t at) {
  const uint8_t* p = base + at;
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

float LoadFloat(const uint8_t* base, uint32_t at) {
  const uint32_t bits = Load32(base, at);
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

void Store32(uint8_t* base, uint32_t at, uint32_t bits) {
  uint8_t* p = base + at;
  p[0] = uint8_t(bits >> 24), p[1] = uint8_t(bits >> 16), p[2] = uint8_t(bits >> 8), p[3] = uint8_t(bits);
}

void StoreFloat(uint8_t* base, uint32_t at, float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  Store32(base, at, bits);
}

}  // namespace

// r3 = culler: +16 the camera's position, +32 its angles (down, heading), +4 u16 count of meshes,
// +124 their entries {f32 radius, bone, result}.
// Works on a copy of the entries on the stack: other jobs may be reading them.
REX_EXTERN(__imp__sub_826F00F8);
REX_HOOK_RAW(sub_826F00F8) {
  constexpr uint32_t kMost = 128, kEntrySize = 12;
  const uint32_t culler = ctx.r3.u32, count = Load32(base, culler + 4) >> 16, entries = Load32(base, culler + 124);
  if (!entries || !count || count > kMost) {
    __imp__sub_826F00F8(ctx, base);
    return;
  }
  const uint64_t stack = ctx.r1.u64;
  const uint32_t frame = (ctx.r1.u32 - count * kEntrySize - 64) & ~127u, copy = frame + 32;
  std::memcpy(base + copy, base + entries, count * kEntrySize);
  for (uint32_t i = 0; i < count; ++i) {
    StoreFloat(base, copy + i * kEntrySize, LoadFloat(base, entries + i * kEntrySize) + kExtraRadius);
  }
  Store32(base, frame, uint32_t(stack));  // back chain
  ctx.r1.u64 = frame;
  Store32(base, culler + 124, copy);
  constexpr uint32_t kPosition = 16, kHeading = 36;
  const float position[3] = {LoadFloat(base, culler + kPosition), LoadFloat(base, culler + kPosition + 4),
                             LoadFloat(base, culler + kPosition + 8)};
  const float heading = LoadFloat(base, culler + kHeading);
  float shift = 0.0f;
  const bool turned = nhl3on3::TurnedView(position, shift);
  if (turned) {
    StoreFloat(base, culler + kPosition + 8, position[2] + shift);
    StoreFloat(base, culler + kHeading, heading + (heading > 0.0f ? -kPi : kPi));
  }
  __imp__sub_826F00F8(ctx, base);
  if (turned) {
    StoreFloat(base, culler + kPosition + 8, position[2]);
    StoreFloat(base, culler + kHeading, heading);
  }
  Store32(base, culler + 124, entries);
  ctx.r1.u64 = stack;
}

// r3 = value, r4 = its speed, f1 = target, f2 = damping, f3 = stiffness,
// f4 = below this speed and close to the target, a plain move there takes over, f5 = top speed.
REX_EXTERN(__imp__sub_824F2A60);
REX_HOOK_RAW(sub_824F2A60) {
  const uint32_t value_at = ctx.r3.u32, speed_at = ctx.r4.u32;
  const float target = float(ctx.f1.f64), damping = float(ctx.f2.f64), stiffness = float(ctx.f3.f64);
  const float plain = float(ctx.f4.f64), top = float(ctx.f5.f64);
  const float speed_before = LoadFloat(base, speed_at);
  const float frame_time = LoadFloat(base, kFrameTime);
  const bool plain_move = speed_before != 0.0f && std::fabs(speed_before) < plain &&
                          std::fabs(target - LoadFloat(base, value_at)) < frame_time * plain * LoadFloat(base, kPlainReach);
  __imp__sub_824F2A60(ctx, base);
  if (plain_move) {
    return;
  }
  const float time = std::fmin(frame_time * float(int32_t(Load32(base, kSpringRate))),
                               LoadFloat(base, kSpringMaxTime)) *
                     LoadFloat(base, kSpringSteps);
  const float step = (time - std::floor(time)) * LoadFloat(base, kSpringStep);
  if (!(step > 0.0f)) {
    return;
  }
  float away = LoadFloat(base, value_at) - target, speed = LoadFloat(base, speed_at);
  const float pull = speed * damping + away * stiffness;
  away += speed * step;
  speed = std::fmin(std::fmax(speed - pull * step, -top), top);
  StoreFloat(base, value_at, away + target);
  StoreFloat(base, speed_at, speed);
}

// r4 = follower: +0 u8 started, +16 position; r5 = where to go, f1 = damping, f2 = stiffness.
REX_EXTERN(__imp__sub_824F5260);
REX_HOOK_RAW(sub_824F5260) {
  if (base[ctx.r4.u32]) {
    float square = 0.0f;
    for (uint32_t i = 0; i < 12; i += 4) {
      const float away = LoadFloat(base, ctx.r5.u32 + i) - LoadFloat(base, ctx.r4.u32 + 16 + i);
      square += away * away;
    }
    const float behind = std::sqrt(square);
    if (behind > kTrail) {
      ctx.f2.f64 *= std::fmin(behind / kTrail, kMostPull);
    }
  }
  __imp__sub_824F5260(ctx, base);
}
