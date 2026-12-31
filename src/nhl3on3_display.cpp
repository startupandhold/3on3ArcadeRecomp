// Display options: ultrawide / portrait aspect ratio and convenience
// render-quality presets.
//
// The game always thinks it renders 1280x720. For another aspect the camera
// projection is changed here, and the native renderer draws the frame wider
// (ultrawide) or taller (portrait), which restores correct proportions.

#include "nhl3on3_display.h"

#include <format>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif


#if !defined(_WIN32)
#include <dlfcn.h>
#endif

#include <rex/logging/log_category.h>
#include <rex/platform/thread.h>
#include <rex/ppc/hook.h>
#include <rex/settings_registry.h>

#include "nhl3on3_guest.h"
#include "nhl3on3_vr.h"
#include "runtime_export.h"
#include "nhl3on3_config.h"
#include "nhl3on3_settings.h"
#include "nhl3on3_ui.h"

namespace {

constexpr double kNativeAspect = 16.0 / 9.0;

// Taller than wide. 16:10 and 4:3 are not: they keep the game's camera and show more above and below.
constexpr bool IsPortrait(float aspect) { return aspect > 0.0f && aspect < 1.0f; }
constexpr int kGuestHeight = 720;

std::atomic<float> g_camera_aspect{0.0f};
// Frames a second to hold in HoldFrameRate; 0: the SDK's vblank does it.
std::atomic<double> g_hold_rate{0.0};
std::atomic<nhl3on3::PresentMode> g_present_mode{nhl3on3::PresentMode::kVsync};

// VR: the match camera follows the head.
std::atomic<bool> g_vr_camera{false};

bool ParsePair(std::string_view text, double& a, double& b) {
  size_t sep = text.find_first_of(":xX");
  if (sep == std::string_view::npos) {
    return false;
  }
  auto parse = [](std::string_view s, double& out) {
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && ptr == s.data() + s.size() && out > 0.0;
  };
  return parse(text.substr(0, sep), a) && parse(text.substr(sep + 1), b);
}

#if !defined(_WIN32)
struct DesktopMode {
  int width = 0, height = 0;
  double refresh = 0.0;
};

// The primary display's mode, from the SDL library the SDK's windows use. Zeros when unknown.
DesktopMode QueryDesktopMode() {
  struct SdlDisplayMode {  // SDL_DisplayMode
    uint32_t display, format;
    int w, h;
    float pixel_density, refresh_rate;
    int refresh_numerator, refresh_denominator;
    void* internal;
  };
  static const DesktopMode mode = [] {
    DesktopMode out;
    const auto init = reinterpret_cast<bool (*)(uint32_t)>(nhl3on3::SdlFunction("SDL_InitSubSystem"));
    const auto quit = reinterpret_cast<void (*)(uint32_t)>(nhl3on3::SdlFunction("SDL_QuitSubSystem"));
    const auto primary = reinterpret_cast<uint32_t (*)()>(nhl3on3::SdlFunction("SDL_GetPrimaryDisplay"));
    const auto desktop = reinterpret_cast<const SdlDisplayMode* (*)(uint32_t)>(nhl3on3::SdlFunction("SDL_GetDesktopDisplayMode"));
    constexpr uint32_t kVideo = 0x20;  // SDL_INIT_VIDEO; counted, so the SDK's own start is unaffected
    if (init && quit && primary && desktop && init(kVideo)) {
      if (const SdlDisplayMode* m = desktop(primary())) {
        out = {m->w, m->h, m->refresh_denominator > 0 ? double(m->refresh_numerator) / m->refresh_denominator
                                                      : double(m->refresh_rate)};
      }
      quit(kVideo);
    }
    REXLOG_INFO("Display: {}x{}, {:.2f} Hz", out.width, out.height, out.refresh);
    return out;
  }();
  return mode;
}
#endif

double DesktopAspect() {
#if defined(_WIN32)
  int w = GetSystemMetrics(SM_CXSCREEN);
  int h = GetSystemMetrics(SM_CYSCREEN);
  return (w > 0 && h > 0) ? double(w) / double(h) : 0.0;
#else
  const DesktopMode mode = QueryDesktopMode();
  return (mode.width > 0 && mode.height > 0) ? double(mode.width) / double(mode.height) : 0.0;
#endif
}

double ResolveAspect(std::string_view setting) {
  if (setting.empty() || setting == "16:9") {
    return kNativeAspect;
  }
  if (setting == "auto") {
    double desktop = DesktopAspect();
    return desktop > 0.0 ? desktop : kNativeAspect;
  }
  double w = 0.0, h = 0.0;
  if (!ParsePair(setting, w, h)) {
    REXLOG_WARN("aspect_ratio '{}' not understood; using 16:9", setting);
    return kNativeAspect;
  }
  return w / h;
}

// The primary display's refresh rate in Hz (exact, e.g. 143.98), or 0.
double DisplayRefreshRate() {
#if defined(_WIN32)
  UINT32 path_count = 0, mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
      ERROR_SUCCESS) {
    return 0.0;
  }
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                         modes.data(), nullptr) != ERROR_SUCCESS) {
    return 0.0;
  }
  for (UINT32 i = 0; i < path_count; ++i) {
    const auto& path = paths[i];
    const UINT32 source = path.sourceInfo.modeInfoIdx;
    if (source >= mode_count || modes[source].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
      continue;
    }
    const POINTL at = modes[source].sourceMode.position;
    const auto& r = path.targetInfo.refreshRate;
    if (at.x == 0 && at.y == 0 && r.Denominator) {  // the primary display
      return double(r.Numerator) / double(r.Denominator);
    }
  }
  return 0.0;
#else
  return QueryDesktopMode().refresh;
#endif
}

// Defaults an SDK setting at the title layer, which any value the player gave
// (config file, environment, command line) overrides.
void SetDefault(std::string_view name, std::string_view value) {
  if (auto set = rex::GetSettingsRegistry().SetText(rex::SettingLayer::kTitle, name, value);
      !set) {
    REXLOG_WARN("[display] could not default {} to {}", name, value);
  }
}

// True when the player gave no value for an SDK setting.
bool IsDefault(std::string_view name) {
  auto found = rex::GetSettingsRegistry().Find(name);
  return !found || (*found)->GetLayer() <= rex::SettingLayer::kTitle;
}

std::string Value(std::string_view name) {
  auto found = rex::GetSettingsRegistry().Find(name);
  return found ? (*found)->GetText() : std::string("?");
}

}  // namespace

namespace nhl3on3 {

namespace {

void ApplyDisplay(const std::string& fps_cap, const std::string& quality,
                  const std::string& aspect_ratio, bool legacy_renderer, bool vr) {
  std::string fps = vr ? "unlocked" : fps_cap;  // the headset sets the pace (vr::HoldFrame)
  // The game fetches textures through constants it never sets up; without this
  // the GPU module rejects those draws. Reading resolves back in full keeps the
  // score box glyph cache intact.
  SetDefault("gpu.xenos.allow_invalid_fetch_constants", "true");
  SetDefault("gpu.xenos.readback_resolve", "full");
  // The launcher's VSync means "no tearing": it picks the presenter's sync,
  // and fps_cap alone sets the pacing of the guest vblank.
  const bool present_sync = IsDefault("gpu.vsync") || Value("gpu.vsync") == "true";
  double rate = 0.0;
  if (fps == "display") {
    rate = DisplayRefreshRate();
    if (rate <= 0.0) {
      REXLOG_WARN("fps_cap = display: refresh rate unknown; running unlocked");
      fps = "unlocked";
    }
  } else if (fps != "unlocked" && fps != "0" && !fps.empty()) {
    std::from_chars(fps.data(), fps.data() + fps.size(), rate);
  }
  const bool unlocked = fps == "unlocked" || fps == "0";
  SetDefault("gpu.vsync", unlocked ? "false" : "true");
  if (!unlocked && rate > 0.0 && rate != 60.0) {
    rate = std::clamp(rate, 24.0, 500.0);
    SetDefault("gpu.vblank_rate", std::format("{}", rate));
    SetDefault("ui.video_mode_refresh_rate", std::format("{}", rate));
  }
  SetDefault("gpu.d3d12.allow_variable_refresh_rate_and_tearing", present_sync ? "false" : "true");
  SetDefault("gpu.vulkan.allow_present_mode_immediate", present_sync ? "false" : "true");
  REXLOG_INFO("Frame rate: {}, vsync (presentation) {}",
              unlocked ? std::string("unlocked")
                       : std::format("capped at {:g}", rate > 0.0 ? rate : 60.0),
              present_sync ? "on" : "off (tearing allowed)");

  // gpu.vsync = false also stops the SDK from pacing the vblank, so the cap is held here instead.
  g_hold_rate = present_sync || unlocked ? 0.0 : (rate > 0.0 ? rate : 60.0);

  // Waiting for the display would hold a higher frame rate down to its refresh rate.
  const double refresh = DisplayRefreshRate();
  const bool faster = unlocked || (rate > 0.0 ? rate : 60.0) > (refresh > 0.0 ? refresh : 60.0) + 0.5;
  g_present_mode = !present_sync || vr ? PresentMode::kTearing : faster ? PresentMode::kNoWait : PresentMode::kVsync;

  if (!quality.empty()) {
    int scale = std::clamp(quality[0] - '0', 1, 3);
    SetDefault("gpu.resolution_scale_x", std::to_string(scale));
    SetDefault("gpu.resolution_scale_y", std::to_string(scale));
    if (scale > 1) {
      // Scaled matches drop to ~25 FPS on an RTX 3080 with the host render
      // target path, 2x MSAA and memexport readback; this set holds 60.
#if defined(_WIN32)
      SetDefault("gpu.xenos.render_target_path", "rov");
#endif
      SetDefault("gpu.xenos.native_2x_msaa", "false");
      SetDefault("gpu.xenos.readback_memexport", "false");
      // The CPU reads the glyph cache back from the scaled resolve. Sampling
      // the corner of each 2x2 block misses the stroke of a score digit, so
      // the score box draws with the jerseys and no numbers. Sample the center.
      SetDefault("gpu.xenos.readback_resolve_half_pixel_offset", "true");
    }
  }

  double aspect = std::clamp(ResolveAspect(aspect_ratio), 0.25, 4.0);
  if (std::fabs(aspect - kNativeAspect) < 0.01) {
    g_camera_aspect.store(0.0f);
    return;
  }
  // Ultrawide and portrait draw the 3D scene and the 2D UI at different
  // widths. The native renderer does that; the 0.14 SDK's own renderer has no
  // place for it.
  if (legacy_renderer) {
    g_camera_aspect.store(0.0f);
    REXLOG_WARN("aspect_ratio {} does not work with legacy_renderer; staying at 16:9", aspect_ratio);
    return;
  }
  g_camera_aspect.store(float(aspect));
  REXLOG_INFO("Aspect ratio: {} ({:.3f})", aspect_ratio, aspect);
}

}  // namespace

// Applies fps_cap / render_quality / aspect_ratio to the SDK's video, frame
// pacing and draw-scale settings, now and whenever one of them changes (the
// config file, environment and command line apply after the app configures).
// Draw scale and video mode only take effect before the modules initialize.
rex::ScopeGuard ConfigureDisplay() {
  auto& config = GetConfig();
  return rex::Bind<std::string, std::string, std::string, bool, bool>(
      [](const std::string& fps_cap, const std::string& quality, const std::string& aspect_ratio, bool legacy, bool vr) {
        ApplyDisplay(fps_cap, quality, vr ? "16:9" : aspect_ratio, legacy, vr);
      },
      config.fps_cap, config.render_quality, config.aspect_ratio, config.legacy_renderer, config.vr);
}

#if !defined(_WIN32)
void* SdlFunction(const char* name) {
  static void* const library = [] {
    // The SDK names it after the build type. One that is loaded already comes first.
    for (int flags : {RTLD_NOW | RTLD_NOLOAD, RTLD_NOW}) {
      for (const char* file : {"libSDL3rd.so.0", "libSDL3.so.0", "libSDL3d.so.0"}) {
        if (void* found = dlopen(file, flags)) return found;
      }
    }
    return static_cast<void*>(nullptr);
  }();
  return library ? dlsym(library, name) : nullptr;
}
#endif

PresentMode CurrentPresentMode() { return g_present_mode.load(std::memory_order_relaxed); }

float UltrawideAspect() {
  return g_camera_aspect.load(std::memory_order_relaxed);
}

}  // namespace nhl3on3

namespace {

// latency_probe. The GPU thread consumes the guest's command ring buffer and
// writes its read position (in dwords) back to guest memory; a swap has been
// processed, and with no UI overlay presented, once that position passes the
// swap packet VdSwap writes.
namespace probe {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kPhysicalView = 0xA0000000;  // guest view of physical memory
constexpr size_t kMaxPending = 64;

struct Stats {
  uint32_t swaps = 0, reads = 0, aged = 0, gpu = 0;
  double interval_sum = 0, interval_max = 0;
  double age_sum = 0, age_max = 0;  // newest pad read -> swap submitted
  double gpu_sum = 0, gpu_max = 0;  // swap submitted -> GPU thread past it
  uint64_t in_flight_sum = 0;
};

struct Pending {
  Clock::time_point submitted;
  uint64_t done_at;  // `traveled` once the read position is past the packet
};

std::mutex mutex;
std::atomic<uint8_t*> guest_base{nullptr};
uint32_t ring_phys = 0, ring_dwords = 0, rptr_phys = 0;
uint32_t last_rptr = 0;
uint64_t traveled = 0;
bool bad_rptr = false;
std::deque<Pending> pending;
Clock::time_point last_read{}, last_swap{}, window_start{};
Stats stats;

double Ms(Clock::duration d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

uint32_t ToPhysical(uint32_t addr) {
  if (addr < kPhysicalView) {
    return ~0u;
  }
  return (addr & 0x1FFFFFFF) - (addr >= 0xE0000000 ? 0x1000 : 0);
}

// Caller holds mutex.
void Advance(Clock::time_point now) {
  uint8_t* base = guest_base.load();
  if (!base || !rptr_phys || !ring_dwords || bad_rptr) {
    return;
  }
  const uint8_t* p = base + kPhysicalView + rptr_phys;
  const uint32_t rptr = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                        (uint32_t(p[2]) << 8) | p[3];
  if (rptr >= ring_dwords) {
    bad_rptr = true;
    pending.clear();
    REXLOG_WARN("[latency] GPU read position {} outside the {}-dword ring; GPU timing off",
                rptr, ring_dwords);
    return;
  }
  traveled += (rptr - last_rptr + ring_dwords) % ring_dwords;
  last_rptr = rptr;
  while (!pending.empty() && pending.front().done_at <= traveled) {
    const double ms = Ms(now - pending.front().submitted);
    stats.gpu_sum += ms;
    stats.gpu_max = std::max(stats.gpu_max, ms);
    ++stats.gpu;
    pending.pop_front();
  }
}

void Poll() {
#if defined(_WIN32)
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
  for (;;) {
#if defined(_WIN32)
    if (timer) {
      LARGE_INTEGER due{};
      due.QuadPart = -2500;  // 0.25 ms
      SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
      WaitForSingleObject(timer, INFINITE);
    } else {
      Sleep(1);
    }
#else
    std::this_thread::sleep_for(std::chrono::microseconds(250));
#endif
    if (!NHL3_CFG(latency_probe)) {
      continue;
    }
    std::lock_guard lock(mutex);
    Advance(Clock::now());
  }
}

void Report(Clock::time_point now) {
  const double elapsed = Ms(now - window_start) / 1000.0;
  const Stats& s = stats;
  if (!s.swaps) {
    return;
  }
  const std::string gpu =
      s.gpu ? std::format("submit to presented avg {:.1f} max {:.1f} ms, {:.2f} frames in "
                          "flight at submit",
                          s.gpu_sum / s.gpu, s.gpu_max, double(s.in_flight_sum) / s.swaps)
            : std::string("submit to presented unknown");
  REXLOG_INFO("[latency] {:.1f} frames/s (interval avg {:.1f} max {:.1f} ms); {:.2f} pad reads "
              "per frame, newest read avg {:.1f} max {:.1f} ms old at submit; {}",
              s.swaps / elapsed, s.interval_sum / s.swaps, s.interval_max,
              double(s.reads) / s.swaps, s.aged ? s.age_sum / s.aged : 0.0, s.age_max, gpu);
}

void OnSwap(uint8_t* base, uint32_t buffer_ptr) {
  static std::once_flag started;
  guest_base.store(base);
  std::call_once(started, [] { std::thread(Poll).detach(); });
  const auto now = Clock::now();
  std::lock_guard lock(mutex);
  Advance(now);
  if (window_start == Clock::time_point{}) {
    window_start = now;
  }
  Stats& s = stats;
  if (last_swap != Clock::time_point{}) {
    const double interval = Ms(now - last_swap);
    s.interval_sum += interval;
    s.interval_max = std::max(s.interval_max, interval);
  }
  last_swap = now;
  ++s.swaps;
  if (last_read != Clock::time_point{}) {
    const double age = Ms(now - last_read);
    s.age_sum += age;
    s.age_max = std::max(s.age_max, age);
    ++s.aged;
  }
  const uint32_t phys = ToPhysical(buffer_ptr);
  const uint32_t index = (phys - ring_phys) / 4;
  if (ring_dwords && !bad_rptr && phys != ~0u && phys >= ring_phys && index < ring_dwords &&
      pending.size() < kMaxPending) {
    const uint32_t ahead = (index - last_rptr + ring_dwords) % ring_dwords;
    pending.push_back({now, traveled + ahead + 1});
  }
  s.in_flight_sum += pending.size();
  if (Ms(now - window_start) >= 5000.0) {
    Report(now);
    stats = Stats{};
    window_start = now;
  }
}

}  // namespace probe

}  // namespace

namespace nhl3on3 {

void NotePadRead() {
  if (!NHL3_CFG(latency_probe)) {
    return;
  }
  std::lock_guard lock(probe::mutex);
  probe::last_read = probe::Clock::now();
  ++probe::stats.reads;
}

}  // namespace nhl3on3

// (physical address, size log2): the GPU command ring, 2^(size_log2 + 3) bytes.
REX_HOOK_RAW(__imp__VdInitializeRingBuffer) {
  static const nhl3on3::GuestFunc original =
      nhl3on3::ResolveRuntimeExport("__imp__VdInitializeRingBuffer");
  {
    std::lock_guard lock(probe::mutex);
    probe::ring_phys = ctx.r3.u32 & 0x1FFFFFFF;
    probe::ring_dwords = (1u << (ctx.r4.u32 + 3)) / 4;
    probe::last_rptr = 0;
    probe::pending.clear();
  }
  REXLOG_INFO("GPU ring buffer at {:08X}, {} dwords", ctx.r3.u32, probe::ring_dwords);
  original(ctx, base);
}

// (physical address, block size log2): where the GPU writes its read position.
REX_HOOK_RAW(__imp__VdEnableRingBufferRPtrWriteBack) {
  static const nhl3on3::GuestFunc original =
      nhl3on3::ResolveRuntimeExport("__imp__VdEnableRingBufferRPtrWriteBack");
  {
    std::lock_guard lock(probe::mutex);
    probe::rptr_phys = ctx.r3.u32 & 0x1FFFFFFF;
  }
  REXLOG_INFO("GPU read position write-back at {:08X}", ctx.r3.u32);
  original(ctx, base);
}

namespace {

// With another aspect the game must still see exactly 1280x720: it copies the
// video mode into its display parameters, and any other size there loses
// glyphs from its UI text.
void ReportGuestVideoMode(uint8_t* base, uint32_t mode) {
  if (nhl3on3::UltrawideAspect() <= 0.0f || !mode) {
    return;
  }
  uint8_t* p = base + mode;
  for (auto [offset, value] : {std::pair{0u, 1280u}, std::pair{4u, 720u}}) {
    p[offset] = uint8_t(value >> 24);
    p[offset + 1] = uint8_t(value >> 16);
    p[offset + 2] = uint8_t(value >> 8);
    p[offset + 3] = uint8_t(value);
  }
}

}  // namespace

// (X_VIDEO_MODE* out): display width at +0, height at +4.
REX_HOOK_RAW(__imp__XGetVideoMode) {
  static const nhl3on3::GuestFunc original =
      nhl3on3::ResolveRuntimeExport("__imp__XGetVideoMode");
  const uint32_t mode = ctx.r3.u32;
  original(ctx, base);
  ReportGuestVideoMode(base, mode);
}

REX_HOOK_RAW(__imp__VdQueryVideoMode) {
  static const nhl3on3::GuestFunc original =
      nhl3on3::ResolveRuntimeExport("__imp__VdQueryVideoMode");
  const uint32_t mode = ctx.r3.u32;
  original(ctx, base);
  ReportGuestVideoMode(base, mode);
}

namespace {

// Waits until the next frame is due. A late frame moves the following ones, without catching up.
void HoldFrameRate() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point next{};
  const double rate = g_hold_rate.load(std::memory_order_relaxed);
  if (rate <= 0.0) {
    return;
  }
  const auto interval = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate));
  const Clock::time_point now = Clock::now();
  if (next > now + interval || next + interval < now) {
    next = now;
  }
  if (next > now) {
    rex::platform::SleepFor(std::chrono::duration_cast<std::chrono::nanoseconds>(next - now));
  }
  next += interval;
}

}  // namespace

// (swap packet address in the ring, ...)
REX_HOOK_RAW(__imp__VdSwap) {
  static const nhl3on3::GuestFunc original = nhl3on3::ResolveRuntimeExport("__imp__VdSwap");
  static std::once_flag draw_hooks;
  std::call_once(draw_hooks, nhl3on3::InstallDrawHooks);
  if (NHL3_CFG(latency_probe)) {
    probe::OnSwap(base, ctx.r3.u32);
  }
  if (NHL3_CFG(log_fps)) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point window_start = Clock::now();
    static uint32_t frames = 0;
    ++frames;
    const double elapsed = std::chrono::duration<double>(Clock::now() - window_start).count();
    if (elapsed >= 5.0) {
      REXLOG_INFO("FPS: {:.1f}", frames / elapsed);
      frames = 0;
      window_start = Clock::now();
    }
  }
  if (!nhl3on3::vr::Enabled() || !nhl3on3::vr::HoldFrame()) {
    HoldFrameRate();
  }
  original(ctx, base);
}

int Nhl3on3LocalSide();

namespace topdown {

struct Vec3 {
  float v[3];
  float& operator[](int i) { return v[i]; }
  float operator[](int i) const { return v[i]; }
};

Vec3 operator+(const Vec3& a, const Vec3& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
Vec3 operator*(const Vec3& a, float s) { return {a[0] * s, a[1] * s, a[2] * s}; }
float Dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec3 Cross(const Vec3& a, const Vec3& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
Vec3 Axis(int i, float sign) {
  Vec3 out{};
  out[i] = sign;
  return out;
}

float LoadFloat(const uint8_t* p) {
  const uint32_t bits = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  float out;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

void StoreFloat(uint8_t* p, float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  p[0] = uint8_t(bits >> 24);
  p[1] = uint8_t(bits >> 16);
  p[2] = uint8_t(bits >> 8);
  p[3] = uint8_t(bits);
}

// The camera matrix rows are right, up, at (view direction), position.
Vec3 LoadRow(const uint8_t* matrix, int row) {
  const uint8_t* p = matrix + row * 16;
  return {LoadFloat(p), LoadFloat(p + 4), LoadFloat(p + 8)};
}

void StoreRow(uint8_t* matrix, int row, const Vec3& value) {
  uint8_t* p = matrix + row * 16;
  for (int i = 0; i < 3; ++i) {
    StoreFloat(p + i * 4, value[i]);
  }
}

std::string Format(const Vec3& v) { return std::format("({:.2f}, {:.2f}, {:.2f})", v[0], v[1], v[2]); }

// World axes and distance come from the stock camera when a match starts: its
// up row picks the world up axis, its view direction picks the rink's long axis
// and its distance to the ice sets the framing. The ice is assumed to be the
// plane through the origin with center ice at the origin.
//
// For the first seconds of a match the camera is an identity placeholder. The
// real one watches from the side of the rink, and the top of the screen is
// the end opposite its screen right; if the side camera moves to the other
// side of the rink, the top of the screen follows.
struct State {
  bool latched = false;
  std::chrono::steady_clock::time_point last_call;
  Vec3 world_up{};
  Vec3 rink_long{};
  Vec3 written_at{};
  float distance = 0.0f;
  float handedness = 1.0f;
  float follow = 0.0f;  // classic: camera target along screen up, smoothed
  int logged = 0;
};
State g_state;

bool Near(const Vec3& a, const Vec3& b) {
  return std::fabs(a[0] - b[0]) < 1e-3f && std::fabs(a[1] - b[1]) < 1e-3f &&
         std::fabs(a[2] - b[2]) < 1e-3f;
}

bool IsPlaceholder(const Vec3& right, const Vec3& up, const Vec3& at) {
  return Near(right, Axis(0, 1.0f)) && Near(up, Axis(1, 1.0f)) && Near(at, Axis(2, 1.0f));
}

// Points rink_long at the end opposite the side camera's screen right. Shots
// looking down the rink (replays, celebrations) don't show which side the
// camera is on, so only side views count.
void FollowStockDirection(State& state, const Vec3& right, const Vec3& up, const Vec3& at) {
  if (IsPlaceholder(right, up, at) || Near(at, state.written_at)) {
    return;
  }
  const float along = Dot(right, state.rink_long);
  if (along < 0.5f) {
    return;
  }
  state.rink_long = state.rink_long * -1.0f;
  state.follow = -state.follow;
  REXLOG_INFO("Topdown: side camera right {}; screen up is {}", Format(right),
              Format(state.rink_long));
}

// The game turns the sticks into directions on the ice with its own camera,
// not the top-down one: stick right is that camera's right, stick up its
// forward. The map takes a stick as meant on the top-down screen to the stick
// that gives the same direction through the game's camera.
struct StickMap {
  float m[4] = {1.0f, 0.0f, 0.0f, 1.0f};  // x' = m0 x + m1 y, y' = m2 x + m3 y
  std::chrono::steady_clock::time_point updated;
  bool turned = false;  // the online half turn (TurnView)
};
std::mutex g_stick_mutex;
StickMap g_stick;

Vec3 OnIce(const Vec3& v, const Vec3& world_up) {
  const Vec3 flat = v + world_up * -Dot(v, world_up);
  const float length = std::sqrt(Dot(flat, flat));
  return length > 1e-4f ? flat * (1.0f / length) : Vec3{};
}

void UpdateStickMap(const Vec3& world_up, const Vec3& right, const Vec3& up, const Vec3& at,
                    const Vec3& view_right, const Vec3& view_up) {
  const Vec3 stock_right = OnIce(right, world_up);
  // Forward on the ice: across stock_right, on the side the camera faces.
  Vec3 stock_forward = OnIce(Cross(world_up, stock_right), world_up);
  if (Dot(stock_forward, OnIce(at, world_up) + OnIce(up, world_up)) < 0.0f) {
    stock_forward = stock_forward * -1.0f;
  }
  const Vec3 target_right = OnIce(view_right, world_up);
  const Vec3 target_up = OnIce(view_up, world_up);
  const float m[4] = {Dot(target_right, stock_right), Dot(target_up, stock_right),
                      Dot(target_right, stock_forward), Dot(target_up, stock_forward)};
  static float logged[4] = {};
  bool changed = false;
  for (int i = 0; i < 4; ++i) {
    changed |= std::fabs(m[i] - logged[i]) > 0.25f;
  }
  if (changed) {
    std::memcpy(logged, m, sizeof(m));
    REXLOG_INFO("Topdown: sticks x' = {:.2f} x + {:.2f} y, y' = {:.2f} x + {:.2f} y "
                "(game camera right {} forward {})",
                m[0], m[1], m[2], m[3], Format(stock_right), Format(stock_forward));
  }
  std::lock_guard lock(g_stick_mutex);
  std::memcpy(g_stick.m, m, sizeof(m));
  g_stick.turned = false;
  g_stick.updated = std::chrono::steady_clock::now();
}

// Online, both consoles' cameras look up the rink the same way, so one of the
// two sides always attacks down the screen. Lockstep turns every player's
// stick into a direction with that shared camera, so it must stay as it is;
// instead the view a down-attacking player sees is turned half way round, and
// their sticks with it, before they are sent.

// Ends changed (sub_8231C620), which swaps the net each side attacks.
constexpr uint32_t kEndsSwapped = 0x8314D418;
// The gameplay camera scrolls evenly about this far from centre ice along the
// rink (z), with either camera option (18.5 to 42.9 and 15.0 to 44.8).
constexpr float kCameraReach = 30.3f;

// The way the local player attacks along the rink's long axis (z), or 0 when
// not in an online match.
float OnlineAttack() {
  const int side = Nhl3on3LocalSide();
  const uint8_t* const membase = nhl3on3::GuestBase();
  if (side < 0 || !membase || !NHL3_CFG(online_camera_up)) {
    return 0.0f;
  }
  return (side == 0) == (membase[kEndsSwapped] == 0) ? -1.0f : 1.0f;
}

// Returns the world up axis.
Vec3 Apply(uint8_t* matrix, bool map_sticks = true) {
  using Clock = std::chrono::steady_clock;
  State& state = g_state;
  const Clock::time_point now = Clock::now();
  if (now - state.last_call > std::chrono::seconds(1)) {
    state.latched = false;
    state.logged = 0;
  }
  state.last_call = now;

  const Vec3 right = LoadRow(matrix, 0);
  const Vec3 up = LoadRow(matrix, 1);
  const Vec3 at = LoadRow(matrix, 2);
  const Vec3 pos = LoadRow(matrix, 3);
  if (state.logged < 3) {
    static Clock::time_point next_log;
    if (now >= next_log) {
      next_log = now + std::chrono::seconds(2);
      ++state.logged;
      REXLOG_INFO("Topdown: stock camera right {} up {} at {} pos {}", Format(right), Format(up),
                  Format(at), Format(pos));
    }
  }

  if (!state.latched) {
    int up_axis = 0;
    for (int i = 1; i < 3; ++i) {
      if (std::fabs(up[i]) > std::fabs(up[up_axis])) {
        up_axis = i;
      }
    }
    state.world_up = Axis(up_axis, up[up_axis] < 0.0f ? -1.0f : 1.0f);
    int long_axis = up_axis == 0 ? 1 : 0;
    for (int i = 0; i < 3; ++i) {
      if (i != up_axis && std::fabs(at[i]) > std::fabs(at[long_axis])) {
        long_axis = i;
      }
    }
    // Opposite the placeholder's look direction: that placeholder faces the end
    // the centre-ice logo reads as upside down.
    state.rink_long = Axis(long_axis, at[long_axis] < 0.0f ? 1.0f : -1.0f);
    const float height = Dot(pos, state.world_up);
    const float descent = -Dot(at, state.world_up);
    const float to_ice = descent > 0.05f ? height / descent : 0.0f;
    const float from_origin = std::sqrt(Dot(pos, pos));
    state.distance = to_ice > 0.0f ? to_ice : from_origin;
    state.handedness = Dot(right, Cross(up, at)) < 0.0f ? -1.0f : 1.0f;
    state.latched = true;
    REXLOG_INFO(
        "Topdown: world up {} rink long axis {} camera height {:.2f}, distance to ice {:.2f}, "
        "to origin {:.2f}, looking at {}, handedness {}",
        Format(state.world_up), Format(state.rink_long), height, to_ice, from_origin,
        Format(pos + at * to_ice), state.handedness);
  }
  FollowStockDirection(state, right, up, at);
  const float attack = OnlineAttack();
  if (attack != 0.0f && std::fabs(state.rink_long[2]) > 0.5f) {
    state.rink_long = Axis(2, attack);
  }

  const Vec3 screen_up =
      attack == 0.0f && NHL3_CFG(topdown_direction) == "reverse" ? state.rink_long * -1.0f : state.rink_long;
  const bool classic = NHL3_CFG(portrait_camera) == "classic";
  const double tilt_degrees = classic ? NHL3_CFG(classic_tilt) : NHL3_CFG(topdown_tilt);
  const float tilt = float(std::clamp(tilt_degrees, 0.0, 80.0) * 3.14159265358979 / 180.0);
  const float zoom = float(std::clamp(
      classic ? NHL3_CFG(classic_zoom) * NHL3_CFG(topdown_zoom) : NHL3_CFG(topdown_zoom),
      0.1, 10.0));

  // Classic: the camera scrolls along the rink to where the stock camera looks
  // (it follows the puck), stopping where the end boards reach the screen
  // edge. The stock view's height spans 2 * distance * 0.375 / ratio of the ice
  // at zoom 1 (view window 0.375 high, widened by 16:9 / aspect).
  if (!classic) {
    state.follow = 0.0f;
  } else if (!IsPlaceholder(right, up, at) && !Near(at, state.written_at)) {
    const float descent = -Dot(at, state.world_up);
    if (descent > 0.05f) {
      const Vec3 look = pos + at * (Dot(pos, state.world_up) / descent);
      const float aspect = g_camera_aspect.load(std::memory_order_relaxed);
      const float half_view =
          state.distance * 0.375f * (aspect > 0.0f ? float(kNativeAspect) / aspect : 1.0f);
      const float limit = std::max(0.0f, half_view * (1.0f - zoom));
      const float target = std::clamp(Dot(look, screen_up), -limit, limit);
      static Clock::time_point last_follow;
      const float dt = std::min(
          0.1f, std::chrono::duration<float>(now - last_follow).count());
      last_follow = now;
      state.follow += (target - state.follow) * (1.0f - std::exp(-dt / 0.25f));
    }
  }

  const Vec3 new_at = state.world_up * -std::cos(tilt) + screen_up * std::sin(tilt);
  const Vec3 new_up = state.world_up * std::sin(tilt) + screen_up * std::cos(tilt);
  const Vec3 new_right = Cross(new_up, new_at) * state.handedness;
  const Vec3 new_pos = screen_up * state.follow + new_at * -(state.distance * zoom);
  if (!map_sticks) {
    // VR: they follow where the player stands.
  } else if (!IsPlaceholder(right, up, at) && !Near(at, state.written_at)) {
    UpdateStickMap(state.world_up, right, up, at, new_right, screen_up);
  } else if (Near(at, state.written_at)) {
    // The game's camera didn't move since the last frame: same map, still live.
    std::lock_guard lock(g_stick_mutex);
    g_stick.updated = now;
  }
  StoreRow(matrix, 0, new_right);
  StoreRow(matrix, 1, new_up);
  StoreRow(matrix, 2, new_at);
  StoreRow(matrix, 3, new_pos);
  state.written_at = new_at;
  return state.world_up;
}

// Clip-space plane that keeps what's at most topdown_roof_height above the
// ice, for the GPU's user clip plane (kept where dot(plane, clip) >= 0).
// Assumes the game's D3D-style projection: clip x = x / window width, y = y /
// window height, z = far / (far - near) * (z - near), w = z, in view space.
struct RoofPlane {
  float plane[4] = {};
  std::chrono::steady_clock::time_point updated;
};
std::mutex g_roof_mutex;
RoofPlane g_roof;

void PublishRoof(const uint8_t* camera, const Vec3& world_up, float window_w, float window_h) {
  const float height = float(NHL3_CFG(topdown_roof_height));
  if (height <= 0.0f) {
    return;
  }
  const float near_clip = LoadFloat(camera + 112);
  const float far_clip = LoadFloat(camera + 116);
  if (!(near_clip > 0.0f && far_clip > near_clip && window_w > 0.0f && window_h > 0.0f)) {
    return;
  }
  const Vec3 right = LoadRow(camera, 0);
  const Vec3 up = LoadRow(camera, 1);
  const Vec3 at = LoadRow(camera, 2);
  const Vec3 pos = LoadRow(camera, 3);
  // height - (world_up . p) with p = pos + x right + y up + z at, and the
  // constant rewritten as (Z - A W) / B since clip space has no constant term.
  const float a = far_clip / (far_clip - near_clip);
  const float b = -near_clip * a;
  const float k = height - Dot(world_up, pos);
  const float plane[4] = {-window_w * Dot(world_up, right), -window_h * Dot(world_up, up), k / b,
                          -k * a / b - Dot(world_up, at)};
  static float logged[4] = {};
  if (std::fabs(plane[1] - logged[1]) + std::fabs(plane[2] - logged[2]) +
          std::fabs(plane[3] - logged[3]) >
      1e-3f) {
    std::memcpy(logged, plane, sizeof(plane));
    REXLOG_INFO("Topdown: roof cut {:.1f} above the ice (camera {:.1f} up, near {:g} far {:g}), "
                "clip plane ({:.4f}, {:.4f}, {:.4f}, {:.4f})",
                height, Dot(world_up, pos), near_clip, far_clip, plane[0], plane[1], plane[2],
                plane[3]);
  }
  std::lock_guard lock(g_roof_mutex);
  std::memcpy(g_roof.plane, plane, sizeof(plane));
  g_roof.updated = std::chrono::steady_clock::now();
}

// VR: the camera where the head is. The renderer draws the eyes itself, so this only decides what
// the game leaves out as not seen, how much detail things have and which way flat ones face.
// `ahead_axis` is the end of the rink that is ahead of the player when the match starts.
void ApplyHead(uint8_t* matrix, const nhl3on3::vr::HeadInRink& head, const Vec3& ahead_axis) {
  const Vec3 up_axis = g_state.world_up;
  // The camera's right row points to the left of the screen (RenderWare), so the player's right is
  // the top-down camera's right row reversed.
  const Vec3 left_axis = Cross(ahead_axis, up_axis * -1.0f) * g_state.handedness;
  auto to_game = [&](const float v[3]) { return left_axis * -v[0] + up_axis * v[1] + ahead_axis * v[2]; };
  const Vec3 at = to_game(head.ahead), up = to_game(head.up);
  StoreRow(matrix, 0, Cross(up, at) * g_state.handedness);
  StoreRow(matrix, 1, up);
  StoreRow(matrix, 2, at);
  StoreRow(matrix, 3, to_game(head.position));
  g_state.written_at = at;
}

// Where TurnView last moved the camera from, and how far along the rink.
struct Turn {
  Vec3 from{};
  float shift = 0.0f;
  std::chrono::steady_clock::time_point updated;
};
std::mutex g_turn_mutex;
Turn g_turn;

void TurnView(uint8_t* matrix) {
  const float attack = OnlineAttack();
  if (attack == 0.0f) {
    return;
  }
  Vec3 rows[4];
  for (int i = 0; i < 4; ++i) {
    rows[i] = LoadRow(matrix, i);
  }
  const Vec3 &right = rows[0], &at = rows[2];
  // Only the camera behind the play: intros, replays and celebrations look
  // across the rink or up at a player.
  if (std::fabs(right[0]) < 0.95f || std::fabs(at[2]) < 0.4f || at[1] > -0.2f ||
      at[2] * attack > 0.0f) {
    return;
  }
  for (int i = 0; i < 3; ++i) {
    rows[i][0] = -rows[i][0];
    rows[i][2] = -rows[i][2];
  }
  const float shift = attack * -2.0f * kCameraReach;
  {
    std::lock_guard lock(g_turn_mutex);
    g_turn = {rows[3], shift, std::chrono::steady_clock::now()};
  }
  rows[3][2] += shift;
  for (int i = 0; i < 4; ++i) {
    StoreRow(matrix, i, rows[i]);
  }
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true)) {
    REXLOG_INFO("[camera] online view turned round so this player attacks up the screen");
  }
  std::lock_guard lock(g_stick_mutex);
  g_stick = {{-1.0f, 0.0f, 0.0f, -1.0f}, std::chrono::steady_clock::now(), true};
}

}  // namespace topdown

namespace nhl3on3 {

void RemapPadSticks(uint8_t* base, uint32_t state) {
  if (!state) {
    return;
  }
  if (vr::Enabled()) {
    // X_INPUT_STATE: buttons at +4, then the triggers and the sticks.
    uint8_t* pad = base + state + 4;
    auto axis = [&](int offset) { return float(int16_t(uint16_t(pad[offset] << 8 | pad[offset + 1]))) / 32767.0f; };
    constexpr uint8_t kBothSticks = 0xC0;
    if (vr::PadGesture((pad[1] & kBothSticks) == kBothSticks, axis(6), axis(10))) {
      std::memset(pad, 0, 12);
      return;
    }
  }
  float m[4];
  bool turned;
  {
    std::lock_guard lock(topdown::g_stick_mutex);
    // Only while the top-down camera is running (menus keep the stock sticks).
    if (std::chrono::steady_clock::now() - topdown::g_stick.updated >
        std::chrono::milliseconds(500)) {
      return;
    }
    std::memcpy(m, topdown::g_stick.m, sizeof(m));
    turned = topdown::g_stick.turned;
  }
  // The camera keeps running behind the pause menu.
  if (MenuOpen()) {
    return;
  }
  // SHOOTING CONTROLS: ALWAYS UP already reads the right stick as up being
  // forward whichever way the player skates.
  constexpr uint32_t kShootingControls = 174;
  const bool right_always_up = turned && SavedGameSetting(kShootingControls, 0) != 0;
  // X_INPUT_STATE: left stick x, y at +8, +10; right stick at +12, +14.
  for (uint32_t offset : {8u, 12u}) {
    if (offset == 12u && right_always_up) {
      break;
    }
    uint8_t* p = base + state + offset;
    const float x = float(int16_t(uint16_t(p[0] << 8 | p[1])));
    const float y = float(int16_t(uint16_t(p[2] << 8 | p[3])));
    auto pack = [](float v) {
      return uint16_t(int16_t(std::clamp(std::lround(v), -32768l, 32767l)));
    };
    const uint16_t nx = pack(m[0] * x + m[1] * y);
    const uint16_t ny = pack(m[2] * x + m[3] * y);
    p[0] = uint8_t(nx >> 8);
    p[1] = uint8_t(nx);
    p[2] = uint8_t(ny >> 8);
    p[3] = uint8_t(ny);
  }
}

bool TurnedView(const float position[3], float& shift) {
  // The culling jobs may be a frame or two behind the camera.
  constexpr float kNear = 3.0f;
  std::lock_guard lock(topdown::g_turn_mutex);
  const topdown::Turn& turn = topdown::g_turn;
  if (std::chrono::steady_clock::now() - turn.updated > std::chrono::milliseconds(200)) {
    return false;
  }
  for (int i = 0; i < 3; ++i) {
    if (!(std::fabs(position[i] - turn.from[i]) < kNear)) {
      return false;
    }
  }
  shift = turn.shift;
  return true;
}

bool RoofClipPlane(float plane[4]) {
  std::lock_guard lock(topdown::g_roof_mutex);
  if (std::chrono::steady_clock::now() - topdown::g_roof.updated >
      std::chrono::milliseconds(500)) {
    return false;
  }
  std::memcpy(plane, topdown::g_roof.plane, sizeof(topdown::g_roof.plane));
  return true;
}

}  // namespace nhl3on3

// The stock match camera's view window width (16:9, 0.6667 x 0.375).
constexpr double kTopdownWindowWidth = 2.0 / 3.0;

// r25 = camera (matrix at +0), f1 = render target aspect, f13 / f0 = view
// window width / height about to be stored.
void Nhl3on3GameCameraWindowHook(PPCRegister& r25, PPCRegister& f0, PPCRegister& f1,
                                 PPCRegister& f13) {
  if (nhl3on3::vr::Enabled()) {
    nhl3on3::vr::HeadInRink head;
    uint8_t* const membase = nhl3on3::GuestBase();
    if (!membase || std::fabs(float(f1.f64) - float(kNativeAspect)) >= 0.001f ||
        !nhl3on3::vr::Head(head)) {
      return;
    }
    using namespace topdown;
    uint8_t* camera = membase + r25.u32;
    // The rink stays as it was when the match began: no turn when the teams change ends.
    static Vec3 ahead{};
    static std::chrono::steady_clock::time_point last_call;
    const auto now = std::chrono::steady_clock::now();
    const bool begins = now - last_call > std::chrono::seconds(1);
    last_call = now;
    const Vec3 right = LoadRow(camera, 0), up = LoadRow(camera, 1), at = LoadRow(camera, 2);
    const Vec3 written = g_state.written_at;
    Apply(camera, false);
    if (begins) {
      const float attack = OnlineAttack();
      ahead = attack != 0.0f && std::fabs(g_state.rink_long[2]) > 0.5f ? Axis(2, attack) : g_state.rink_long;
      const float up_axis[3] = {g_state.world_up[0], g_state.world_up[1], g_state.world_up[2]};
      const float ahead_axis[3] = {ahead[0], ahead[1], ahead[2]};
      nhl3on3::vr::SetRink(up_axis, ahead_axis);
    }
    // Stick up is away from where the player stands.
    const Vec3 left = Cross(ahead, g_state.world_up * -1.0f) * g_state.handedness;
    const Vec3 stick_up = left * -head.stick_up[0] + ahead * head.stick_up[1];
    const Vec3 stick_right = Cross(stick_up, g_state.world_up) * g_state.handedness;
    static Vec3 stock[3];
    if (!IsPlaceholder(right, up, at) && !Near(at, written)) {
      stock[0] = right, stock[1] = up, stock[2] = at;
    }
    if (Dot(stock[0], stock[0]) > 0.5f) {
      // The game's right row points left; a map that turns by other than halves needs the real right.
      UpdateStickMap(g_state.world_up, stock[0] * -1.0f, stock[1], stock[2], stick_right, stick_up);
    }
    ApplyHead(camera, head, ahead);
    // Wide enough for both eyes and a turn of the head.
    f13.f64 = f0.f64 = 1.6;
    g_vr_camera.store(true, std::memory_order_relaxed);
    return;
  }
  if (std::fabs(float(f1.f64) - float(kNativeAspect)) >= 0.001f) {
    return;
  }
  const float aspect = g_camera_aspect.load(std::memory_order_relaxed);
  const bool topdown =
      aspect > 0.0f && IsPortrait(aspect) && (NHL3_CFG(portrait_camera) == "topdown" ||
                             NHL3_CFG(portrait_camera) == "classic");
  if (!topdown) {
    if (uint8_t* const membase = nhl3on3::GuestBase()) {
      topdown::TurnView(membase + r25.u32);
    }
  }
  if (aspect <= 0.0f) {
    return;
  }
  const uint8_t* camera = nullptr;
  topdown::Vec3 world_up{};
  if (topdown) {
    if (uint8_t* const membase = nhl3on3::GuestBase()) {
      world_up = topdown::Apply(membase + r25.u32);
      camera = membase + r25.u32;
      if (NHL3_CFG(camera_probe)) {
        static std::atomic<int> calls{0};
        const int call = calls.fetch_add(1);
        if (call == 0 || call == 600 || call == 3000) {
          std::string line;
          for (int offset = 64; offset < 384; offset += 4) {
            line += std::format(" +{}={:g}", offset, topdown::LoadFloat(camera + offset));
          }
          REXLOG_INFO("Topdown: camera {:08X} fields{}", r25.u32, line);
        }
      }
    }
  }
  const float ratio = float(aspect / kNativeAspect);
  const bool hor_plus = ratio > 1.0f && NHL3_CFG(ultrawide_fov) != "vert-";
  static thread_local float last_ratio = 0.0f;
  static thread_local bool last_topdown = false;
  if (ratio != last_ratio || topdown != last_topdown) {
    last_ratio = ratio;
    last_topdown = topdown;
    const double width = hor_plus ? f13.f64 * ratio : f13.f64;
    const double height = hor_plus ? f0.f64 : f0.f64 / ratio;
    REXLOG_INFO("Ultrawide: game camera view window {:.4f} x {:.4f} -> {:.4f} x {:.4f} ({})",
                f13.f64, f0.f64, width, height,
                topdown ? "topdown" : (hor_plus ? "hor+" : (ratio > 1.0f ? "vert-" : "vert+")));
  }
  if (camera) {
    // Every camera through here gets the same fixed view: the stock 16:9 width
    // and the portrait height. The game also passes a narrower camera (and
    // zooms); left narrow, it culls players beyond its edges out of the view.
    static std::atomic<int> odd_windows{0};
    if (std::fabs(f13.f64 - kTopdownWindowWidth) > 0.01 && odd_windows.fetch_add(1) < 5) {
      REXLOG_INFO("Topdown: camera {:08X} view window {:.4f} x {:.4f} set to the full view",
                  r25.u32, f13.f64, f0.f64);
    }
    f13.f64 = kTopdownWindowWidth;
    f0.f64 = kTopdownWindowWidth / double(aspect);
    topdown::PublishRoof(camera, world_up, float(f13.f64), float(f0.f64));
    return;
  }
  if (hor_plus) {
    f13.f64 = double(float(f13.f64) * ratio);
  } else {
    f0.f64 = double(float(f0.f64) / ratio);
  }
}

namespace {

// frustum: horizontal and vertical half-angles (radians, big-endian floats)
// at +0 / +4.
void WidenCullFrustum(uint8_t* frustum) {
  if (nhl3on3::vr::Enabled()) {
    // Open almost fully: the head may turn before the frame is shown, and whoever stands at the
    // table sees most of the rink anyway.
    for (int i = 0; i < 2 && g_vr_camera.load(std::memory_order_relaxed); ++i) {
      uint8_t* angle = frustum + 4 * i;
      const float half = topdown::LoadFloat(angle);
      if (half > 0.0f && half < 1.45f) {
        topdown::StoreFloat(angle, 1.45f);
      }
    }
    return;
  }
  const float aspect = g_camera_aspect.load(std::memory_order_relaxed);
  if (aspect <= 0.0f) {
    return;
  }
  const std::string portrait_camera = NHL3_CFG(portrait_camera);
  if (IsPortrait(aspect) &&
      (portrait_camera == "topdown" || portrait_camera == "classic")) {
    // The frustum may come from the game's own camera, which keeps swinging
    // around the rink while ours stays put: open it almost fully so nothing
    // in our view is culled.
    for (int i = 0; i < 2; ++i) {
      uint8_t* angle = frustum + 4 * i;
      const float half = topdown::LoadFloat(angle);
      if (half > 0.0f && half < 1.45f) {
        topdown::StoreFloat(angle, 1.45f);
      }
    }
    return;
  }
  const float ratio = float(aspect / kNativeAspect);
  const bool hor_plus = ratio > 1.0f && NHL3_CFG(ultrawide_fov) != "vert-";
  uint8_t* angle = frustum + (hor_plus ? 0 : 4);
  const float widen = hor_plus ? ratio : 1.0f / ratio;
  if (widen <= 1.0f) {
    return;
  }
  const float half = topdown::LoadFloat(angle);
  if (!(half > 0.0f && half < 1.5f)) {
    return;
  }
  topdown::StoreFloat(angle, std::min(std::atan(std::tan(half) * widen), 1.5f));
}

}  // namespace

// r31 = frustum (see WidenCullFrustum); f1 = its horizontal half-angle, which
// the function goes on to make the bounding cone from.
void Nhl3on3CullFrustumHook(PPCRegister& r31, PPCRegister& f1) {
  uint8_t* const membase = nhl3on3::GuestBase();
  if (!membase) {
    return;
  }
  WidenCullFrustum(membase + r31.u32);
  const uint8_t* angles = membase + r31.u32;
  const float widest = std::max(topdown::LoadFloat(angles), topdown::LoadFloat(angles + 4));
  if (widest > float(f1.f64) && widest < 1.5f) {
    f1.f64 = double(widest);
  }
}

// r31 = projected point: x, y in 1280x720 frame pixels (big-endian floats).
void Nhl3on3ScreenProjectHook(PPCRegister& r31) {
  if (g_vr_camera.load(std::memory_order_relaxed)) {
    // Names under the players: a flat label has no place on the table, so they go off the picture.
    if (uint8_t* const membase = nhl3on3::GuestBase()) {
      topdown::StoreFloat(membase + r31.u32, -10000.0f);
      topdown::StoreFloat(membase + r31.u32 + 4, -10000.0f);
    }
    return;
  }
  float kx, ky, cy;
  nhl3on3::UiSqueeze(kx, ky, cy);
  if (kx >= 1.0f && ky >= 1.0f) {
    return;
  }
  uint8_t* const membase = nhl3on3::GuestBase();
  if (!membase) {
    return;
  }
  uint8_t* point = membase + r31.u32;
  const float x = topdown::LoadFloat(point);
  const float y = topdown::LoadFloat(point + 4);
  topdown::StoreFloat(point, 640.0f + (x - 640.0f) / kx);
  topdown::StoreFloat(point + 4, cy + (y - cy) / ky);
}
