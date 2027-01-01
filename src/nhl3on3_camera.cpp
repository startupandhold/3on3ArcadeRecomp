// Three faults of the stock match cameras that show more on a PC.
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
//
// 3. Seats and crowd vanished from the stands. CrowdCullingJob (sub_82717658)
//    tests them against planes that sub_82717380 makes from the camera's
//    position and angles, again a copy from before the turn of the view. The
//    planes are made here from the camera the frame is drawn with.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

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

namespace {

constexpr uint32_t kRenderer = 0x831850F4;     // pointer to the renderer
constexpr uint32_t kRendererCamera = 20;       // pointer to the camera being drawn with
constexpr uint32_t kCameraWindow = 92;         // f32 half width and height of the view at distance 1
constexpr uint32_t kCameraNear = 112;          // f32
// Where the culling job finds its planes (xyz normal, w distance; inside is positive).
constexpr uint32_t kCrowdSides[4] = {0x83197500, 0x83197520, 0x83197450, 0x83197510};
constexpr uint32_t kCrowdNear = 0x83197440;
constexpr uint32_t kCrowdJobPosition = 80;     // in the job's parameters, for the level of detail

std::mutex g_crowd_mutex;
float g_crowd_position[3];
bool g_crowd_known = false;

void StorePlane(uint8_t* base, uint32_t at, const float normal[3], const float position[3], float offset) {
  const float length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
  float distance = -offset;
  for (uint32_t i = 0; i < 3; ++i) {
    const float n = normal[i] / length;
    StoreFloat(base, at + i * 4, n);
    distance -= n * position[i];
  }
  StoreFloat(base, at + 12, distance);
}

}  // namespace

// Makes the planes the seats and the crowd are culled with.
REX_EXTERN(__imp__sub_82717380);
REX_HOOK_RAW(sub_82717380) {
  __imp__sub_82717380(ctx, base);
  const uint32_t renderer = Load32(base, kRenderer);
  const uint32_t camera = renderer ? Load32(base, renderer + kRendererCamera) : 0;
  std::lock_guard lock(g_crowd_mutex);
  g_crowd_known = false;
  if (!camera) {
    return;
  }
  float rows[4][3];  // right, up, ahead, position
  for (uint32_t r = 0; r < 4; ++r) {
    for (uint32_t i = 0; i < 3; ++i) {
      rows[r][i] = LoadFloat(base, camera + r * 16 + i * 4);
    }
  }
  const float window[2] = {LoadFloat(base, camera + kCameraWindow), LoadFloat(base, camera + kCameraWindow + 4)};
  const float near_clip = LoadFloat(base, camera + kCameraNear);
  for (uint32_t r = 0; r < 3; ++r) {
    const float square = rows[r][0] * rows[r][0] + rows[r][1] * rows[r][1] + rows[r][2] * rows[r][2];
    if (!(square > 0.9f && square < 1.1f)) {
      return;
    }
  }
  if (!(window[0] > 0.0f && window[1] > 0.0f && near_clip >= 0.0f)) {
    return;
  }
  for (uint32_t side = 0; side < 4; ++side) {
    const float* across = rows[side / 2];
    const float sign = side % 2 ? 1.0f : -1.0f;
    float normal[3];
    for (uint32_t i = 0; i < 3; ++i) {
      normal[i] = rows[2][i] * window[side / 2] + across[i] * sign;
    }
    StorePlane(base, kCrowdSides[side], normal, rows[3], 0.0f);
  }
  StorePlane(base, kCrowdNear, rows[2], rows[3], near_clip);
  std::memcpy(g_crowd_position, rows[3], sizeof(g_crowd_position));
  g_crowd_known = true;
}

// r3 = the job's own parameters.
REX_EXTERN(__imp__sub_82717658);
REX_HOOK_RAW(sub_82717658) {
  {
    std::lock_guard lock(g_crowd_mutex);
    for (uint32_t i = 0; i < 3 && g_crowd_known; ++i) {
      StoreFloat(base, ctx.r3.u32 + kCrowdJobPosition + i * 4, g_crowd_position[i]);
    }
  }
  __imp__sub_82717658(ctx, base);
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
