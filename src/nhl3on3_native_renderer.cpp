// Native renderer: owns the window's picture and draws the game's passes from the XDK Direct3D
// device state (see the header), with the game's own shaders translated to HLSL and constants,
// vertices and textures copied from guest memory. The graphics API behind it is nhl3on3_gpu.h.

#include "nhl3on3_native_renderer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <bit>
#include <array>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <set>
#include <immintrin.h>
#include <thread>
#include <string>
#include <vector>

#include <chrono>
#include <functional>

#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/platform/native_window.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

#include "nhl3on3_config.h"
#include "nhl3on3_guest.h"

#if defined(NHL3ON3_HAS_SDK_INTERNALS)
#include <rex/xenos/fetch.h>
#include <rex/xenos/texture.h>

#include "nhl3on3_gpu.h"
#include "nhl3on3_xenos_hlsl.h"
#endif

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace nhl3on3::native {

namespace {

std::atomic<bool> g_enabled{false};

#if defined(NHL3ON3_HAS_SDK_INTERNALS)

using gpu::kSamplerSlots;
using gpu::kTextureSlots;
using gpu::kVertexBuffers;
using gpu::Upload;

constexpr uint32_t kMaxOffscreen = 64;
constexpr size_t kConstantsSize = 256 * 16 + 2 * 16 + 8 * 16 + 2 * 16;  // fc, bc, lc, vp
constexpr size_t kConstantsAligned = (kConstantsSize + 255) & ~size_t(255);

// Guest memory is big-endian.
inline uint32_t Be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
inline float BeFloat(const uint8_t* p) {
  const uint32_t v = Be32(p);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}

// Offsets into the XDK device struct (see docs/native-renderer-spike.md).
// An environment variable, read once per call site: getenv in the draw path cost most of a frame.
// The name must be a literal. The copy stays valid if the environment changes later.
#define Env(name)                                              \
  ([]() -> const char* {                                       \
    static const char* const value = [] {                      \
      const char* v = std::getenv(name);                       \
      return v ? (new std::string(v))->c_str() : nullptr;                         \
    }();                                                       \
    return value;                                              \
  }())

// A small number for the calling thread, from 1.
inline uint32_t ThreadId() {
  static std::atomic<uint32_t> next{1};
  thread_local const uint32_t id = next.fetch_add(1);
  return id;
}

// The renderer's lock. It is held for some microseconds at a time, hundreds of times a frame, so a
// thread spins before it sleeps. The thread that presents goes first: the frame waits for it.
class RenderLock {
 public:
  void lock() {
    const bool first = ThreadId() == presenter_.load(std::memory_order_relaxed);
    if (first) presenter_waits_.store(true, std::memory_order_relaxed);
    for (int spin = 0; spin < 4000; ++spin) {
      if (first || !presenter_waits_.load(std::memory_order_relaxed)) {
        uint32_t free = 0;
        if (state_.load(std::memory_order_relaxed) == 0 && state_.compare_exchange_strong(free, 1, std::memory_order_acquire)) {
          if (first) presenter_waits_.store(false, std::memory_order_relaxed);
          return;
        }
      }
      _mm_pause();
    }
    while (state_.exchange(2, std::memory_order_acquire) != 0) state_.wait(2, std::memory_order_relaxed);
    if (first) presenter_waits_.store(false, std::memory_order_relaxed);
  }
  void unlock() {
    if (state_.exchange(0, std::memory_order_release) == 2) state_.notify_one();
  }
  void SetPresenter() { presenter_.store(ThreadId(), std::memory_order_relaxed); }

 private:
  std::atomic<uint32_t> state_{0};  // 1: held, 2: held and a thread may sleep on it
  std::atomic<uint32_t> presenter_{0};
  std::atomic<bool> presenter_waits_{false};
};

// Runs a loop on the calling thread and three helpers. One caller at a time.
class ParallelLoop {
 public:
  ParallelLoop() {
    for (int i = 0; i < 3; ++i) {
      std::thread([this] {
        uint32_t seen = 0;
        for (;;) {
          round_.wait(seen, std::memory_order_acquire);
          seen = round_.load(std::memory_order_acquire);
          Work();
        }
      }).detach();
    }
  }
  template <class F>
  void Run(size_t count, const F& body) {
    // Close the previous loop and wait until no helper is inside it before changing the fields.
    next_.store(size_t(-1) / 2);
    while (inside_.load() != 0) _mm_pause();
    body_ = &body;
    call_ = [](const void* f, size_t i) { (*static_cast<const F*>(f))(i); };
    count_.store(count);
    done_.store(0);
    next_.store(0);
    round_.fetch_add(1, std::memory_order_release);
    round_.notify_all();
    Work();
    while (done_.load(std::memory_order_acquire) != count) _mm_pause();
  }

 private:
  void Work() {
    inside_.fetch_add(1);
    for (size_t i; (i = next_.fetch_add(1)) < count_.load();) {
      call_(body_, i);
      done_.fetch_add(1, std::memory_order_release);
    }
    inside_.fetch_sub(1);
  }
  std::atomic<uint32_t> round_{0};
  std::atomic<int> inside_{0};
  std::atomic<size_t> next_{size_t(-1) / 2}, count_{0}, done_{0};
  const void* body_ = nullptr;
  void (*call_)(const void*, size_t) = nullptr;
};
inline ParallelLoop& HashPool() {
  static ParallelLoop* const pool = new ParallelLoop;  // lives as long as its threads
  return *pool;
}

// Copies `vectors` big-endian 4-dword vectors in host order; bit v of `zero` is set where all four are 0.
__attribute__((target("sse4.1"))) inline void SwapVectors(uint32_t* out, const uint8_t* in, size_t vectors, uint64_t* zero) {
  const __m128i order = _mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
  for (size_t v = 0; v < vectors; ++v) {
    const __m128i x = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in + v * 16)), order);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + v * 4), x);
    if (zero) zero[v / 64] |= uint64_t(_mm_testz_si128(x, x)) << (v % 64);
  }
}

// Hash of every byte, in four independent lanes. Each step is reversible, so any single changed
// word changes the result.
inline uint64_t FastHash(const void* data, size_t size) {
  constexpr uint64_t kA = 0x9E3779B185EBCA87ull, kB = 0xC2B2AE3D27D4EB4Full;
  const uint8_t* p = static_cast<const uint8_t*>(data);
  uint64_t h[4] = {kA ^ size, kB, kA + kB, ~kA};
  size_t i = 0;
  for (; i + 32 <= size; i += 32) {
    uint64_t v[4];
    std::memcpy(v, p + i, 32);
    for (int k = 0; k < 4; ++k) h[k] = std::rotl((h[k] ^ v[k]) * kA, 31);
  }
  for (; i < size; i += 8) {
    uint64_t v = 0;
    std::memcpy(&v, p + i, std::min<size_t>(size - i, 8));
    h[0] = std::rotl((h[0] ^ v) * kA, 31);
  }
  uint64_t out = 0;
  for (uint64_t lane : h) out = std::rotl((out ^ lane) * kB, 29);
  return out ^ out >> 32;
}

// NHL3_PERF=1: where the time of a frame goes, logged every 120 frames. Scopes nest, so a stage
// includes the stages it calls. All run under the renderer's lock except kLock itself.
namespace perf {
enum Stage {
  kTotal, kLock, kRing, kDraw, kProgram, kTexture, kTextureHash, kConstants, kVertices, kIndices, kPipeline,
  kDescriptors, kSamplers, kResolve, kPresent, kSwap, kFence, kPrepare, kStages
};
constexpr const char* kNames[kStages] = {"total", "lock", "ring", "draw", "program", "texture", "texhash", "constants",
                                         "vertices", "indices", "pipeline", "descriptors", "samplers", "resolve",
                                         "present", "swap", "fence", "prepare(unlocked)"};
inline std::atomic<int64_t> ticks[kStages];
inline std::atomic<uint64_t> hashed_bytes, vertex_bytes;
inline uint64_t draws = 0;

inline bool Enabled() {
  static const bool on = std::getenv("NHL3_PERF") != nullptr;
  return on;
}
inline int64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// The same per game thread: time inside the renderer, time waiting for its lock, draws, and when in
// the frame the thread was first and last here.
struct ThreadTimes {
  std::atomic<int64_t> total{0}, lock{0}, prepare{0}, first{0}, last{0}, span{0};
  std::atomic<uint32_t> draws{0};
  uint32_t id = 0;
};
inline std::atomic<int64_t> frame_start{0};
inline ThreadTimes threads[16];
inline std::atomic<int> thread_count{0};
inline ThreadTimes& ThisThread() {
  thread_local ThreadTimes* const mine = [] {
    ThreadTimes* t = &threads[std::min(thread_count.fetch_add(1), 15)];
    t->id = ThreadId();
    return t;
  }();
  return *mine;
}

struct Scope {
  explicit Scope(Stage s) : stage(s), start(Enabled() ? Now() : 0) {}
  ~Scope() { Stop(); }
  void Stop() {
    if (start) {
      const int64_t now = Now(), spent = now - start;
      ticks[stage].fetch_add(spent, std::memory_order_relaxed);
      if (stage == kPrepare) ThisThread().prepare.fetch_add(spent, std::memory_order_relaxed);
      if (stage == kTotal || stage == kLock) {
        ThreadTimes& t = ThisThread();
        (stage == kTotal ? t.total : t.lock).fetch_add(spent, std::memory_order_relaxed);
        if (stage == kLock && !t.first) t.first = start;
        t.last = now;
      }
      if (stage == kDraw) ++ThisThread().draws;
    }
    start = 0;
  }
  Stage stage;
  int64_t start;
};

inline void EndFrame(uint64_t frame) {
  if (!Enabled()) return;
  static int64_t last = Now(), previous = last;
  static int frames = 0;
  static std::vector<int64_t> times;
  static int64_t begin_sum[16] = {}, end_sum[16] = {}, seen[16] = {};
  for (int i = 0; i < 16; ++i) {
    if (const int64_t first = threads[i].first.exchange(0)) {
      begin_sum[i] += first - previous;
      end_sum[i] += threads[i].last - previous;
      ++seen[i];
    }
  }
  const int64_t ended = Now();
  times.push_back(ended - previous);
  previous = ended;
  if (++frames < 120) return;
  const int64_t now = Now();
  const double ms = 1e-6 / frames;
  std::sort(times.begin(), times.end());
  auto at = [&](size_t i) { return double(times[i]) * 1e-6; };
  std::string line = std::format("[perf] {} {}: {:.2f} ms a frame (median {:.2f}, 95% {:.2f}, worst {:.2f}), {} draws |",
                                 draws / frames > 100 ? "match" : "frame", frame, double(now - last) * ms,
                                 at(times.size() / 2), at(times.size() * 95 / 100), at(times.size() - 1), draws / frames);
  times.clear();
  for (int s = 0; s < kStages; ++s) line += std::format(" {} {:.2f}", kNames[s], double(ticks[s].exchange(0)) * ms);
  line += std::format(" | hashed {:.1f} MB, vertices {:.1f} MB", double(hashed_bytes.exchange(0)) / frames / 1048576,
                      double(vertex_bytes.exchange(0)) / frames / 1048576);
  REXLOG_INFO("{}", line);
  std::string by_thread;
  for (int i = 0; i < 16; ++i) {
    ThreadTimes& t = threads[i];
    const uint32_t n = t.draws.exchange(0);
    const double total = double(t.total.exchange(0)) * ms, lock = double(t.lock.exchange(0)) * ms,
                 prepare = double(t.prepare.exchange(0)) * ms;
    if (seen[i] && total + lock > 0.05) {
      const double each = 1e-6 / double(seen[i]);
      by_thread += std::format(" | {}: {} draws, prepares {:.2f}, in {:.2f}, waits {:.2f}, from {:.1f} to {:.1f} ms", t.id, n / frames, prepare, total, lock,
                               double(begin_sum[i]) * each, double(end_sum[i]) * each);
    }
    begin_sum[i] = end_sum[i] = seen[i] = 0;
  }
  REXLOG_INFO("[perf] threads{}", by_thread);
  draws = 0;
  frames = 0;
  last = now;
}
}  // namespace perf

namespace dev {
constexpr uint32_t kVsConstants = 1920;     // 256 float4
constexpr uint32_t kPsConstants = 6016;     // 256 float4
constexpr uint32_t kFetchConstants = 1152;  // 32 x 6 dwords
constexpr uint32_t kBoolLoop = 10112;       // 8 bool dwords, 32 loop dwords
constexpr uint32_t kViewport = 10504;       // xscale, xoffset, yscale, yoffset, zscale, zoffset
constexpr uint32_t kColorMask = 10444 + 4 * 4;      // reg 0x2104
constexpr uint32_t kBlendControl0 = 10548 + 4 * 1;  // reg 0x2201
constexpr uint32_t kStencilRefMask = 10496;  // reg 0x210D: reference, read mask, write mask
constexpr uint32_t kColorControl = 10556;   // reg 0x2202: alpha function in bits 0-2, alpha test in bit 3
constexpr uint32_t kAlphaRef = 10500;       // reg 0x210E
constexpr uint32_t kDepthControl = 10548;   // reg 0x2200
constexpr uint32_t kSuModeControl = 10568;  // reg 0x2205
constexpr uint32_t kVteControl = 10572;     // PA_CL_VTE_CNTL, reg 0x2206
constexpr uint32_t kIndexBuffer = 12436;
constexpr uint32_t kColorInfo = 10372;      // RB_COLOR_INFO, reg 0x2001
constexpr uint32_t kDepthClear = 10796;     // RB_DEPTH_CLEAR, reg 0x231D
constexpr uint32_t kColorClear = 10800;     // RB_COLOR_CLEAR, reg 0x231E
constexpr uint32_t kCopyControl = 10776;    // RB_COPY_CONTROL, reg 0x2318
constexpr uint32_t kCopyDestBase = 10780;
constexpr uint32_t kCopyDestPitch = 10784;
constexpr uint32_t kPixelShader = 12692;
constexpr uint32_t kVertexShader = 12696;
}  // namespace dev

// Debug dump of decoded textures (NHL3_TEX_DUMP=<directory>): a plain PNG per
// texture so untiling and byte order can be checked by eye.

uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
  static uint32_t table[256];
  static bool ready = false;
  if (!ready) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      }
      table[i] = c;
    }
    ready = true;
  }
  crc = ~crc;
  for (size_t i = 0; i < n; ++i) {
    crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  }
  return ~crc;
}

void WritePng(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
  std::vector<uint8_t> raw;
  for (uint32_t y = 0; y < h; ++y) {
    raw.push_back(0);
    raw.insert(raw.end(), rgba.begin() + size_t(y) * w * 4, rgba.begin() + size_t(y + 1) * w * 4);
  }
  std::vector<uint8_t> z = {0x78, 0x01};
  uint32_t a = 1, b = 0;
  for (uint8_t v : raw) {
    a = (a + v) % 65521;
    b = (b + a) % 65521;
  }
  for (size_t at = 0; at < raw.size(); at += 65535) {
    const size_t n = std::min<size_t>(65535, raw.size() - at);
    z.push_back(at + n >= raw.size() ? 1 : 0);
    z.push_back(uint8_t(n)), z.push_back(uint8_t(n >> 8));
    z.push_back(uint8_t(~n)), z.push_back(uint8_t((~n) >> 8));
    z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
  }
  for (uint32_t v : {b << 16 | a}) {
    z.push_back(uint8_t(v >> 24)), z.push_back(uint8_t(v >> 16));
    z.push_back(uint8_t(v >> 8)), z.push_back(uint8_t(v));
  }
  std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> body(type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    const uint32_t n = uint32_t(data.size());
    for (int s = 24; s >= 0; s -= 8) png.push_back(uint8_t(n >> s));
    png.insert(png.end(), body.begin(), body.end());
    const uint32_t crc = Crc32(body.data(), body.size());
    for (int s = 24; s >= 0; s -= 8) png.push_back(uint8_t(crc >> s));
  };
  std::vector<uint8_t> header;
  for (uint32_t v : {w, h}) {
    for (int s = 24; s >= 0; s -= 8) header.push_back(uint8_t(v >> s));
  }
  header.insert(header.end(), {8, 6, 0, 0, 0});
  chunk("IHDR", header);
  chunk("IDAT", z);
  chunk("IEND", {});
  if (FILE* f = std::fopen(path.c_str(), "wb")) {
    std::fwrite(png.data(), 1, png.size(), f);
    std::fclose(f);
  }
}

// Decodes a few formats to RGBA8 for the dump; false when unsupported.
bool DecodeForDump(gpu::Format format, const std::vector<uint8_t>& in, uint32_t w, uint32_t h,
                   std::vector<uint8_t>& out) {
  out.assign(size_t(w) * h * 4, 255);
  auto put = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t al) {
    if (x < w && y < h) {
      uint8_t* p = &out[(size_t(y) * w + x) * 4];
      p[0] = r, p[1] = g, p[2] = b, p[3] = al;
    }
  };
  auto rgb565 = [](uint16_t c, uint8_t* rgb) {
    rgb[0] = uint8_t((c >> 11 & 31) * 255 / 31);
    rgb[1] = uint8_t((c >> 5 & 63) * 255 / 63);
    rgb[2] = uint8_t((c & 31) * 255 / 31);
  };
  switch (format) {
    case gpu::Format::kRGBA8:
      std::memcpy(out.data(), in.data(), std::min(out.size(), in.size()));
      return true;
    case gpu::Format::kR8:
      for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) put(x, y, in[y * w + x], in[y * w + x], in[y * w + x], 255);
      return true;
    case gpu::Format::kRG8:
      for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) put(x, y, in[(y * w + x) * 2], in[(y * w + x) * 2 + 1], 0, 255);
      return true;
    case gpu::Format::kBC1:
    case gpu::Format::kBC2:
    case gpu::Format::kBC3: {
      const size_t block = format == gpu::Format::kBC1 ? 8 : 16;
      const size_t skip = block - 8;
      for (uint32_t by = 0; by < h / 4; ++by) {
        for (uint32_t bx = 0; bx < w / 4; ++bx) {
          const uint8_t* p = &in[(size_t(by) * (w / 4) + bx) * block + skip];
          const uint16_t c0 = uint16_t(p[0] | p[1] << 8), c1 = uint16_t(p[2] | p[3] << 8);
          uint8_t col[4][3];
          rgb565(c0, col[0]);
          rgb565(c1, col[1]);
          for (int k = 0; k < 3; ++k) {
            if (c0 > c1 || block != 8) {
              col[2][k] = uint8_t((2 * col[0][k] + col[1][k]) / 3);
              col[3][k] = uint8_t((col[0][k] + 2 * col[1][k]) / 3);
            } else {
              col[2][k] = uint8_t((col[0][k] + col[1][k]) / 2);
              col[3][k] = 0;
            }
          }
          const uint32_t bits = p[4] | p[5] << 8 | p[6] << 16 | uint32_t(p[7]) << 24;
          uint8_t alpha[16];
          for (uint32_t i = 0; i < 16; ++i) alpha[i] = 255;
          if (format == gpu::Format::kBC3) {  // BC4-style alpha block in the first 8 bytes
            const uint8_t* q = p - 8;
            uint8_t a[8] = {q[0], q[1]};
            if (a[0] > a[1]) {
              for (int k = 1; k < 7; ++k) a[1 + k] = uint8_t(((7 - k) * a[0] + k * a[1]) / 7);
            } else {
              for (int k = 1; k < 5; ++k) a[1 + k] = uint8_t(((5 - k) * a[0] + k * a[1]) / 5);
              a[6] = 0, a[7] = 255;
            }
            uint64_t abits = 0;
            for (int k = 0; k < 6; ++k) abits |= uint64_t(q[2 + k]) << (8 * k);
            for (uint32_t i = 0; i < 16; ++i) alpha[i] = a[(abits >> (3 * i)) & 7];
          }
          for (uint32_t i = 0; i < 16; ++i) {
            const uint8_t* c = col[(bits >> (2 * i)) & 3];
            put(bx * 4 + i % 4, by * 4 + i / 4, c[0], c[1], c[2], alpha[i]);
          }
        }
      }
      return true;
    }
    default:
      return false;
  }
}

#if defined(NHL3ON3_HAS_SDK_INTERNALS)
struct Program {
  bool ok = false;
  TranslatedShader meta;
  std::unique_ptr<gpu::Shader> shader;
  bool needs_patch = false;  // vertex shader: the game may bind patched copies per vertex declaration
  std::string family;        // program key of the unpatched shader this is a variant of
  bool patched = false;
  int patch_tries = 0;
};
#endif

class Renderer {
 public:
  ~Renderer() { Shutdown(); }

  // Starts the graphics API on a window. False on failure.
  bool Init(const rex::NativeWindow& window) {
    window_ = window;
    gpu::DeviceDesc desc;
    desc.window = window;
    std::tie(desc.width, desc.height) = WindowSize();
    // NHL3_GPU_DEBUG=1 turns on the API's validation; its messages are logged.
    desc.debug = Env("NHL3_GPU_DEBUG") || Env("NHL3_D3D_DEBUG");
    // NHL3_GPU_API overrides the setting.
    const std::string api = Env("NHL3_GPU_API") ? Env("NHL3_GPU_API") : GetConfig().native_renderer_api.Get();
    if (api != "vulkan") gpu_ = gpu::CreateD3D12Device(desc);
    if (!gpu_) gpu_ = gpu::CreateVulkanDevice(desc);
    if (!gpu_ && api == "vulkan") gpu_ = gpu::CreateD3D12Device(desc);
    if (!gpu_) return false;
    REXLOG_INFO("[native] drawing with {}", gpu_->name());
    ready_ = true;
    return true;
  }

  // A quad-list draw from sub_822C87C8: `count` vertices of `stride` bytes at
  // guest address `data`. The call only reserves vertex memory (and returns
  // it): the caller fills it in afterwards. So the draw is queued with a copy of
  // the device state and run at the next draw call or the Swap, when the
  // vertices are written.
  void QueueUserDraw(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t count,
                  uint32_t stride, uint32_t data) {
    const bool rect = prim == 8;  // three corners of a rectangle
    if (Tracing()) {
      REXLOG_INFO("[native] trace: user draw prim {} count {} stride {} ready {}", prim, count, stride, ready_);
    }
    // Rect lists carry the full-screen copy/composite passes; without them the frame stays black.
    static const bool rects_enabled = Env("NHL3_NO_RECTS") == nullptr;
    if (rect && !rects_enabled) {
      return;
    }
    if (!ready_ || !count || !stride || (rect && count != 3)) {
      return;
    }
    Pending pending;
    pending.rect = rect;
    pending.prim = prim;
    pending.owner = device;
    pending.device.assign(base + device, base + device + kDeviceSnapshot);
    pending.count = count;
    pending.stride = stride;
    pending.data = data;
    pending_.push_back(std::move(pending));
    pending_count_ = pending_.size();
  }

  bool HasPending() const { return pending_count_.load() != 0; }

  // Runs the queued draws of `device` (0: of all). The others' vertices may not be written yet.
  void FlushPending(const uint8_t* base, uint32_t device) {
    if (pending_.empty()) {
      return;
    }
    std::vector<Pending> pending, keep;
    for (Pending& p : pending_) {
      (!device || p.owner == device ? pending : keep).push_back(std::move(p));
    }
    pending_ = std::move(keep);
    pending_count_ = pending_.size();
    for (const Pending& p : pending) {
      SelectDevice(p.owner);
      std::vector<uint32_t> indices;
      UserVertices user{p.data, p.count * p.stride, p.stride};
      std::vector<uint8_t> corners;
      if (p.rect) {
        // The fourth corner is v1 + v2 - v0, taking every dword as a float.
        corners.assign(base + p.data, base + p.data + 3 * p.stride);
        corners.resize(4 * p.stride);
        for (uint32_t i = 0; i < p.stride / 4; ++i) {
          const float v = BeFloat(&corners[p.stride + i * 4]) + BeFloat(&corners[p.stride * 2 + i * 4]) -
                          BeFloat(&corners[i * 4]);
          uint32_t bits;
          std::memcpy(&bits, &v, 4);
          for (int b = 0; b < 4; ++b) {
            corners[p.stride * 3 + i * 4 + b] = uint8_t(bits >> (24 - 8 * b));
          }
        }
        if (rects_logged_++ < 6) {
          const uint8_t* dv = p.device.data();
          REXLOG_INFO("[native] rect: viewport scale {:.1f},{:.1f} offset {:.1f},{:.1f} stride {} vs {:08X} ps {:08X} "
                      "color base {}",
                      BeFloat(dv + dev::kViewport), BeFloat(dv + dev::kViewport + 8),
                      BeFloat(dv + dev::kViewport + 4), BeFloat(dv + dev::kViewport + 12), p.stride,
                      Be32(dv + dev::kVertexShader), Be32(dv + dev::kPixelShader),
                      Be32(dv + dev::kColorInfo) & 0xFFF);
          for (uint32_t v = 0; v < 4; ++v) {
            std::string line;
            for (uint32_t i = 0; i < p.stride / 4; ++i) {
              line += std::to_string(BeFloat(&corners[v * p.stride + i * 4])) + " ";
            }
            REXLOG_INFO("[native]   rect vertex {}: {}", v, line);
          }
        }
        user.bytes = corners.data();
        user.size = 4 * p.stride;
        indices = {0, 1, 2, 1, 3, 2};
      } else {
        if (!BuildTriangles(p.prim, p.count, 0, [](uint32_t i) { return i; }, indices)) {
          NoteUnsupportedPrimitive(p.prim);
          continue;
        }
      }
      Draw(base, p.device.data(), indices, &user, p.rect);
    }
  }

  // sub_822C8C70: auto-indexed vertices `start` .. `start + count`.
  void DrawVertices(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t start,
                    uint32_t count) {
    if (!ready_ || !count) {
      return;
    }
    std::vector<uint32_t> indices;
    if (!BuildTriangles(prim, count, start, [](uint32_t i) { return i; }, indices)) {
      NoteUnsupportedPrimitive(prim);
      return;
    }
    Draw(base, base + device, indices, nullptr);
  }

  // sub_822C9060: indices from the device's index buffer (big-endian, 16-bit
  // unless the buffer's first word has bit 31 set), plus `base_vertex`.
  // Remembers the draw's own ring range (for the patched shader) and applies
  // the constant writes the game queued since the previous draw of the same
  // command buffer. Draws often use constants the game writes straight into
  // the ring (or loads from GPU-owned memory) without updating the device's
  // shadow.
  // Every entry point selects the state of the device it was called for first.
  void SelectDevice(uint32_t device) {
    if (rs_ && rs_->device == device) {
      return;
    }
    std::lock_guard lock(ring_states_mutex_);
    std::unique_ptr<RingState>& state = ring_states_[device];
    if (!state) {
      state = std::make_unique<RingState>();
      state->device = device;
      REXLOG_INFO("[native] guest device {:08X} ({} so far)", device, ring_states_.size());
    }
    rs_ = state.get();
  }
  void SetMainDevice(uint32_t device) { main_device_ = device; }

  void SetRingDelta(const uint8_t* base, uint32_t begin, uint32_t end) {
    if (!auto_frame_ && traced_frame_ != next_frame_ && ShouldDumpFrame(next_frame_)) {  // NHL3_FRAME_DUMP frames
      traced_frame_ = next_frame_;
      trace_frame_ = long(next_frame_);
    }
    // The device's pointer names the last dword written, so the packets of this call are the
    // dwords after `begin` up to and including `end`.
    if (begin) begin += 4;
    if (end) end += 4;
    rs_->begin = begin;
    rs_->end = end;
    if (Tracing() && trace_ring_ < 400) {
      ++trace_ring_;
      REXLOG_INFO("[native] trace: draw ring {:08X}..{:08X}", begin, end);
    }
    if (auto last = rs_->last_end.find(end >> 22);
        begin && last != rs_->last_end.end() && (end <= begin || end - begin > 0x40000) && last->second <= end &&
        end - last->second <= 0x40000) {
      ParseRing(base, last->second, end);  // the draw crossed into a new segment
      last->second = end;
      rs_->begin = rs_->end = 0;
      return;
    }
    if (!begin || end <= begin || end - begin > 0x40000) {
      return;
    }
    const uint32_t family = begin >> 22;
    uint32_t start = begin;
    if (auto last = rs_->last_end.find(family);
        last != rs_->last_end.end() && last->second <= end && end - last->second < 0x40000 &&
        PacketsReach(base, last->second, end)) {
      start = last->second;  // may be past `begin`: the pointer skips to a 32-byte boundary mid-draw
    }
    rs_->last_end[family] = end;
    ParseRing(base, start, end);
  }

  // Whether whole packets lead from `begin` exactly to `end`. They do not when the device has
  // started another command buffer in between.
  static bool PacketsReach(const uint8_t* base, uint32_t begin, uint32_t end) {
    uint32_t p = begin;
    while (p < end) {
      const uint32_t header = Be32(base + p), type = header >> 30;
      p += type == 2 || header == 0 ? 4 : type == 1 ? 12 : 4 + (((header >> 16) & 0x3FFF) + 1) * 4;
    }
    return p == end;
  }

  // The device moves its ring pointer to a new segment: takes the rest of the old one and
  // continues at the new one, so no packet between two draws is missed.
  void RingSegment(const uint8_t* base, uint32_t old_last, uint32_t new_last) {
    const uint32_t end = old_last + 4;
    if (auto last = rs_->last_end.find(end >> 22);
        last != rs_->last_end.end() && last->second <= end && end - last->second < 0x40000) {
      ParseRing(base, last->second, end);
      last->second = end;
    }
    rs_->last_end[(new_last + 4) >> 22] = new_last + 4;
  }

  std::map<uint64_t, uint64_t> const_diffs_;
  uint64_t bound_stats_[3] = {};  // used, no packet seen, not the device's shader

  // Marks the dwords of `words` that belong to vertex fetch instructions.
  static std::vector<uint8_t> VertexFetchWords(const uint32_t* words, size_t count) {
    std::vector<uint8_t> marks(count, 0);
    size_t code_start = count;  // control flow (2 per 3 dwords) ends where the first exec begins
    for (size_t k = 0; (k / 2) * 3 + 2 < code_start; ++k) {
      const size_t j = (k / 2) * 3;
      const uint64_t d0 = __builtin_bswap32(words[j]), d1 = __builtin_bswap32(words[j + 1]),
                     d2 = __builtin_bswap32(words[j + 2]);
      const uint64_t cf = (k % 2 == 0) ? (d0 | (d1 & 0xFFFF) << 32) : ((d1 >> 16) | d2 << 16);
      const uint32_t opcode = uint32_t(cf >> 44) & 0xF;
      if (!((opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14)) continue;
      const uint32_t address = uint32_t(cf & 0xFFF), n = uint32_t(cf >> 12) & 7;
      const uint32_t sequence = uint32_t(cf >> 16) & 0xFFF;
      if (n) code_start = std::min(code_start, size_t(address) * 3);
      for (uint32_t i = 0; i < n && i < 6; ++i) {
        const size_t at = (size_t(address) + i) * 3;
        if (at + 3 <= count && ((sequence >> (2 * i)) & 1) && (__builtin_bswap32(words[at]) & 0x1F) == 0) {
          marks[at] = marks[at + 1] = marks[at + 2] = 1;
        }
      }
    }
    return marks;
  }

  // The program for the vertex shader bound in the command ring: the game's own copy with the
  // vertex declaration patched in. Null (use the device shadow) when it is not `object`'s code.
  const Program* GetBoundVs(const uint8_t* base, uint32_t object) {
    perf::Scope scope(perf::kProgram);
    if (!object || !rs_->vs.size || rs_->vs.size > 4096) {
      ++bound_stats_[1];
      return nullptr;
    }
    const uint32_t size = rs_->vs.size;
    const uint32_t* words = rs_->vs.address
                                ? reinterpret_cast<const uint32_t*>(base + 0x100000000ull + rs_->vs.address)
                                : rs_->vs.words.data();
    const uint64_t hash = FastHash(words, size_t(size) * 4);
    const uint64_t quick_key[2] = {hash, uint64_t(object) << 32 | size};
    const uint64_t quick = FastHash(quick_key, sizeof(quick_key));
    if (auto it = quick_bound_.find(quick); it != quick_bound_.end()) {
      ++bound_stats_[0];
      return it->second;
    }
    const std::string key = std::format("b{:08X}:{:016X}:{}", object, hash, size);
    if (auto it = programs_.find(key); it != programs_.end()) {
      ++bound_stats_[0];
      return &it->second;
    }
    // Everything but the vertex fetches must equal the shader object's own code.
    const uint32_t ucode = Be32(base + object + 32);
    if (ucode < 0x10000) return nullptr;
    const std::vector<uint8_t> fetch = VertexFetchWords(words, size);
    uint32_t offset = 0, differs[2] = {};
    for (uint32_t k = 0; k < 2; ++k) {
      const uint32_t* own = reinterpret_cast<const uint32_t*>(base + ucode + k * 0x40);
      for (uint32_t i = 0; i < size; ++i) differs[k] += !fetch[i] && own[i] != words[i];
    }
    if (differs[1] < differs[0]) offset = 0x40;
    const uint32_t bad = std::min(differs[0], differs[1]);
    if (bad) {
      if (++bound_stats_[2] <= 20) {
        REXLOG_INFO("[native] bound vs is not {:08X}: {} of {} words differ (address {:08X})", object, bad, size,
                    rs_->vs.address);
      }
      return nullptr;
    }
    Program program;
    const std::vector<uint32_t> copy(words, words + size);
    Build(program, base, copy.data(), size, true, 0, object, ucode + offset);
    REXLOG_INFO("[native] bound vs {:08X}: {} words, {}, stride {}, ok {}", object, size,
                rs_->vs.address ? "in memory" : "inline", StrideOf(program), program.ok);
    ++bound_stats_[0];
    const Program* added = &programs_.emplace(key, std::move(program)).first->second;
    quick_bound_.emplace(quick, added);
    return added;
  }

  void WriteGpuReg(uint32_t reg, uint32_t value) {
    if (reg < 0x4000) {
      rs_->reg[reg] = value;
      rs_->reg_seen[reg] = true;
    }
  }

  void WriteGpuFetch(uint32_t index, uint32_t value) {
    if (index < 192) {
      if (++fetch_writes_ % 20000 == 1) REXLOG_INFO("[native] ring fetch writes so far: {}", fetch_writes_.load());
      rs_->fetch[index] = value;
      rs_->fetch_seen[index] = true;
    }
  }

  void WriteGpuAlu(uint32_t index, uint32_t value) {
    if (index < 2048) {
      rs_->alu[index] = value;
      rs_->alu_seen[index] = true;
    }
  }

  // NHL3_TRACE_FRAME, or the frame NHL3_AUTO_FRAME picked.
  static inline long trace_frame_ = Env("NHL3_TRACE_FRAME") ? std::atol(Env("NHL3_TRACE_FRAME")) : -1;
  // NHL3_LATE_CHECKS=1: one-off notes about draws and textures from frame 5000 on. They cost time at
  // every draw, so they are off in normal play.
  bool LateChecks() const { return Env("NHL3_LATE_CHECKS") && next_frame_ >= 5000; }
  bool Tracing() const {
    return long(next_frame_) == trace_frame_;
  }

  // PM4 packets in the guest ring: only the constant writes are interpreted.
  void ParseRing(const uint8_t* base, uint32_t begin, uint32_t end) {
    perf::Scope scope(perf::kRing);
    const uint8_t* ring = base;
    uint32_t p = begin;
    while (p + 4 <= end) {
      const uint32_t header = Be32(ring + p);
      p += 4;
      const uint32_t type = header >> 30;
      if (type == 2 || header == 0) {  // a zero dword is padding, not a register write
        continue;
      }
      if (type == 1) {
        p += 8;
        continue;
      }
      const uint32_t count = ((header >> 16) & 0x3FFF) + 1;
      if (p + count * 4 > end + 0x1000) {
        return;
      }
      if (type == 0) {
        const uint32_t reg = header & 0x7FFF;
        const bool one = (header >> 15) & 1;
        for (uint32_t i = 0; i < count; ++i) {
          const uint32_t r = one ? reg : reg + i;
          WriteGpuReg(r, Be32(ring + p + i * 4));
          if (r >= 0x4000 && r < 0x4800) WriteGpuAlu(r - 0x4000, Be32(ring + p + i * 4));
          else if (r >= 0x4800 && r < 0x4800 + 192) WriteGpuFetch(r - 0x4800, Be32(ring + p + i * 4));
        }
      } else {
        const uint32_t opcode = (header >> 8) & 0x7F;
        if (opcode == 0x2D && count >= 1) {  // SET_CONSTANT
          const uint32_t offset_type = Be32(ring + p);
          if (((offset_type >> 16) & 0xFF) == 0) {
            for (uint32_t i = 1; i < count; ++i) {
              WriteGpuAlu((offset_type & 0x7FF) + i - 1, Be32(ring + p + i * 4));
            }
          } else if (((offset_type >> 16) & 0xFF) == 1) {
            for (uint32_t i = 1; i < count; ++i) {
              WriteGpuFetch((offset_type & 0x7FF) + i - 1, Be32(ring + p + i * 4));
            }
          } else if (((offset_type >> 16) & 0xFF) == 4) {
            for (uint32_t i = 1; i < count; ++i) {
              WriteGpuReg(0x2000 + (offset_type & 0x7FF) + i - 1, Be32(ring + p + i * 4));
            }
          }
        } else if ((opcode == 0x55 || opcode == 0x56) && count >= 1) {  // SET_CONSTANT2 / SHADER_CONSTANTS
          const uint32_t reg = Be32(ring + p) & 0xFFFF;
          for (uint32_t i = 1; i < count; ++i) {
            WriteGpuReg(reg + i - 1, Be32(ring + p + i * 4));
            if (reg + i - 1 >= 0x4000 && reg + i - 1 < 0x4800) {
              WriteGpuAlu(reg + i - 1 - 0x4000, Be32(ring + p + i * 4));
            } else if (reg + i - 1 >= 0x4800 && reg + i - 1 < 0x4800 + 192) {
              WriteGpuFetch(reg + i - 1 - 0x4800, Be32(ring + p + i * 4));
            }
          }
        } else if (opcode == 0x22 || opcode == 0x36) {  // DRAW_INDX / DRAW_INDX_2: only traced
          if ((rs_->reg[0x2208] & 7) == 6) {  // RB_MODECONTROL: copy
            rs_->copy_seen = true;
            rs_->copy_control = rs_->reg[0x2318];
            rs_->copy_depth_clear = rs_->reg[0x231D];
            rs_->copy_color_clear = rs_->reg[0x231E];
          }
          if (Tracing()) {
            const uint32_t init = Be32(ring + p + (opcode == 0x22 ? 4 : 0));
            REXLOG_INFO("[native] trace: PACKET draw dev {:08X} at {:08X} prim {} count {} mode {:X} mask {:X} depth {:08X} "
                        "color info {:08X} surface {:08X} copy {:08X} vs {:08X}/{}",
                        rs_->device, p - 4, init & 0x3F, init >> 16, rs_->reg[0x2208], rs_->reg[0x2104], rs_->reg[0x2200],
                        rs_->reg[0x2001], rs_->reg[0x2000], rs_->reg[0x2318], rs_->vs.address, rs_->vs.size);
          }
        } else if (opcode == 0x27 && count >= 2) {  // IM_LOAD: microcode at a physical address
          const uint32_t address_type = Be32(ring + p);
          if ((address_type & 3) == 0) {
            rs_->vs.address = address_type & 0x1FFFFFFC;
            rs_->vs.size = Be32(ring + p + 4) & 0xFFFF;
            rs_->vs.words.clear();
          }
        } else if (opcode == 0x2B && count >= 2) {  // IM_LOAD_IMMEDIATE: microcode in the packet
          const uint32_t size = Be32(ring + p + 4) & 0xFFFF;
          if ((Be32(ring + p) & 3) == 0 && size && size <= count - 2) {
            const uint32_t* w = reinterpret_cast<const uint32_t*>(ring + p + 8);
            rs_->vs.address = 0;
            rs_->vs.size = size;
            rs_->vs.words.assign(w, w + size);
          }
        } else if (opcode == 0x2F && count >= 3) {  // LOAD_ALU_CONSTANT
          const uint32_t address = Be32(ring + p) & 0x3FFFFFFF;
          const uint32_t offset_type = Be32(ring + p + 4);
          const uint32_t size = Be32(ring + p + 8) & 0xFFF;
          const uint8_t* source = base + 0x100000000ull + (address & 0x1FFFFFFF);
          if (((offset_type >> 16) & 0xFF) == 0) {
            for (uint32_t i = 0; i < size; ++i) {
              WriteGpuAlu((offset_type & 0x7FF) + i, Be32(source + i * 4));
            }
          } else if (((offset_type >> 16) & 0xFF) == 1) {
            for (uint32_t i = 0; i < size; ++i) {
              WriteGpuFetch((offset_type & 0x7FF) + i, Be32(source + i * 4));
            }
          }
        }
      }
      p += count * 4;
    }
  }

  // What a draw needs from its own device and buffers, made without the lock and kept per thread.
  struct Prepared {
    std::vector<uint32_t> indices, raw;  // a triangle list, for what `native` cannot express
    std::vector<uint16_t> native;        // the guest's own 16-bit list or strip
    bool use_native = false, strip = false;
    alignas(64) uint32_t constants[2][kConstantsAligned / 4];  // vertex, pixel
  };
  static Prepared& ThisThreadsDraw() {
    thread_local const std::unique_ptr<Prepared> prepared = std::make_unique<Prepared>();
    return *prepared;
  }

  // Float constants in host order: the shadow wins; the ring's values fill vectors the shadow never
  // got (all four components zero). Ring values never seen are zero.
  static void FloatConstants(const uint8_t* d, uint32_t float_offset, uint32_t* out) {
    uint64_t zero[4] = {};
    SwapVectors(out, d + float_offset, 256, zero);
    const uint32_t* ring = rs_->alu + (float_offset == dev::kPsConstants ? 1024 : 0);
    for (uint32_t part = 0; part < 4; ++part) {
      for (uint64_t left = zero[part]; left; left &= left - 1) {
        const uint32_t v = part * 64 + uint32_t(std::countr_zero(left));
        std::memcpy(&out[v * 4], &ring[v * 4], 16);
      }
    }
  }

  // The guest's 16-bit list or strip as it is, with `base_vertex` added (SV_VertexID does not include
  // D3D12's own base vertex). False when that cannot be done.
  static bool NativeIndices(const uint8_t* data, uint32_t prim, uint32_t count, uint32_t base_vertex, Prepared& out) {
    out.strip = prim == 6;
    if ((prim != 4 && prim != 6) || count < 3 || base_vertex >= 0xFFFF) return false;
    if (prim == 4) count -= count % 3;
    out.native.resize(count);
    uint16_t* to = out.native.data();
    const uint16_t offset = uint16_t(base_vertex);
    uint16_t highest = 0, resets = 0;
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t v;
      std::memcpy(&v, data + size_t(i) * 2, 2);
      v = __builtin_bswap16(v);
      const uint16_t reset = v == 0xFFFF ? 0xFFFF : 0;
      resets |= reset;
      const uint16_t value = v & uint16_t(~reset);
      highest = std::max(highest, value);
      to[i] = uint16_t(value + offset) | reset;
    }
    // A list has no resets in D3D12, and 0xFFFF must stay the reset.
    return uint32_t(highest) + base_vertex < 0xFFFF && (out.strip || !resets);
  }

  // The part of an indexed draw that needs no lock. False: nothing to draw.
  bool PrepareIndexed(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t base_vertex,
                      uint32_t start_index, uint32_t count) {
    if (!ready_ || !count) {
      return false;
    }
    const uint8_t* d = base + device;
    const uint32_t buffer = Be32(d + dev::kIndexBuffer);
    if (!buffer) {
      return false;
    }
    const bool wide = (Be32(base + buffer) & 0x80000000u) != 0;
    const uint32_t address = Be32(base + buffer + 24) + start_index * (wide ? 4 : 2);
    if (address < 0x10000) {
      return false;
    }
    const uint8_t* data = base + address;
    if (index_logged_ < 12 && count > 100) {
      ++index_logged_;
      REXLOG_INFO("[native] indexed draw: prim {} base {} start {} count {} buffer {:08X} word0 {:08X} "
                  "address {:08X} wide {}: {:02X}{:02X} {:02X}{:02X} {:02X}{:02X} {:02X}{:02X}",
                  prim, base_vertex, start_index, count, buffer, Be32(base + buffer), address, wide,
                  data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7]);
    }
    Prepared& out = ThisThreadsDraw();
    static const bool expand = Env("NHL3_EXPAND_INDICES") != nullptr;  // always the triangle list
    static const bool verify = Env("NHL3_VERIFY") != nullptr;          // compare both forms
    out.use_native = !wide && !expand && NativeIndices(data, prim, count, base_vertex, out);
    out.indices.clear();
    if (!out.use_native || verify || Tracing() || LateChecks()) {  // the traces read the list
      out.raw.resize(count);
      for (uint32_t i = 0; i < count; ++i) {
        out.raw[i] = wide ? Be32(data + size_t(i) * 4) : uint32_t(data[i * 2]) << 8 | data[i * 2 + 1];
      }
      auto index = [p = out.raw.data()](uint32_t i) { return p[i]; };
      if (!BuildTriangles(prim, count, base_vertex, index, out.indices, wide ? 0xFFFFFFFFu : 0xFFFFu)) {
        std::lock_guard lock(ring_states_mutex_);
        NoteUnsupportedPrimitive(prim);
        return false;
      }
    }
    if (verify && out.use_native) {
      std::vector<uint32_t> again;
      BuildTriangles(prim, uint32_t(out.native.size()), 0, [&](uint32_t i) { return uint32_t(out.native[i]); }, again, 0xFFFFu);
      static std::atomic<uint64_t> same{0}, different{0};
      ++(again == out.indices ? same : different);
      if ((same + different) % 20000 == 0) REXLOG_INFO("[native] verify: {} native index lists equal, {} differ", same.load(), different.load());
    }
    if (out.use_native && out.strip && std::all_of(out.native.begin(), out.native.end(), [](uint16_t v) { return v == 0xFFFF; })) return false;
    FloatConstants(d, dev::kVsConstants, out.constants[0]);
    FloatConstants(d, dev::kPsConstants, out.constants[1]);
    return true;
  }

  void DrawPrepared(const uint8_t* base, uint32_t device) {
    Prepared& p = ThisThreadsDraw();
    Draw(base, base + device, p.indices, nullptr, false, &p);
  }

  struct UserVertices {
    uint32_t data = 0, size = 0, stride = 0;
    const uint8_t* bytes = nullptr;  // synthesized vertices instead of guest memory
  };

  // Xenos primitive types as triangle lists. `index(i)` is the i-th guest index;
  // `offset` is added to each. False for types not handled (lines, points,
  // rect lists).
  template <class F>
  static bool BuildTriangles(uint32_t prim, uint32_t count, uint32_t offset, F index,
                             std::vector<uint32_t>& out, uint32_t reset = 0xFFFFFFFFu) {
    out.resize(size_t(count) * 3);  // the most any type needs; cut to size at the end
    uint32_t* to = out.data();
    struct Trim {
      std::vector<uint32_t>& out;
      uint32_t*& to;
      ~Trim() { out.resize(size_t(to - out.data())); }
    } trim{out, to};
    auto put = [&](uint32_t i) { *to++ = index(i) + offset; };
    auto is_reset = [&](uint32_t i) { return index(i) == reset; };
    switch (prim) {
      case 4:  // triangle list
        for (uint32_t i = 0; i + 2 < count; i += 3) {
          if (is_reset(i) || is_reset(i + 1) || is_reset(i + 2)) continue;
          put(i), put(i + 1), put(i + 2);
        }
        return true;
      case 5: {  // triangle fan; the reset index starts a new fan
        uint32_t first = 0;
        bool have_first = false;
        for (uint32_t i = 0; i < count; ++i) {
          if (is_reset(i)) {
            have_first = false;
            continue;
          }
          if (!have_first) {
            first = i;
            have_first = true;
            continue;
          }
          if (i > first + 1 && !is_reset(i - 1)) {
            put(first), put(i - 1), put(i);
          }
        }
        return true;
      }
      case 6: {  // triangle strip; the reset index starts a new strip
        uint32_t run = 0;
        for (uint32_t i = 0; i < count; ++i) {
          if (is_reset(i)) {
            run = 0;
            continue;
          }
          ++run;
          if (run >= 3) {
            if (run & 1) {  // odd position in the run: keep the winding
              put(i - 2), put(i - 1), put(i);
            } else {
              put(i - 1), put(i - 2), put(i);
            }
          }
        }
        return true;
      }
      case 0xD:  // quad list
        for (uint32_t i = 0; i + 3 < count; i += 4) {
          put(i), put(i + 1), put(i + 2);
          put(i), put(i + 2), put(i + 3);
        }
        return true;
      default:
        return false;
    }
  }

  void NoteUnsupportedPrimitive(uint32_t prim) {
    if (unsupported_primitives_.insert(prim).second) {
      REXLOG_WARN("[native] primitive type {} is not supported yet", prim);
    }
  }

  // Copies guest bytes into this frame's upload memory, once per frame for a
  // given address and size. Returns the byte offset in the upload buffer, or
  // SIZE_MAX if it does not fit.
  size_t UploadGuestBytes(const uint8_t* source, uint64_t key, size_t size) {
    perf::Scope scope(perf::kVertices);
    auto found = vertex_copies_.find(key);
    if (found != vertex_copies_.end()) {
      return found->second;
    }
    const Upload up = gpu_->Alloc((size + 3) & ~size_t(3), 16);
    if (!up.cpu) {
      return SIZE_MAX;
    }
    std::memcpy(up.cpu, source, size);
    perf::vertex_bytes += size;
    vertex_copies_.emplace(key, up.offset);
    return up.offset;
  }

  // Offscreen render targets -------------------------------------------------
  // The guest renders into EDRAM and resolves to textures. EDRAM is not
  // emulated: a draw's target is a host texture keyed by the EDRAM base of
  // RB_COLOR_INFO and the viewport extent; a resolve copies it to a texture
  // keyed by its guest destination address, which texture fetches then find.
  struct RenderTarget {
    std::unique_ptr<gpu::RenderTarget> gpu;
    uint32_t width = 0, height = 0;
    bool fresh = true;  // not cleared yet
    bool pending_clear = false;  // a resolve read it; cleared before the next draw into it
    uint32_t clear_color = 0, clear_depth = 0;
    uint32_t draws = 0;  // since the last resolve
  };

  RenderTarget* GetOffscreen(const uint8_t* d, float xs, float xo, float ys, float yo) {
    const uint32_t color_base = Be32(d + dev::kColorInfo) & 0xFFF;
    const uint32_t w = uint32_t(std::max(xo + std::fabs(xs) + 0.5f, 1.0f));
    const uint32_t h = uint32_t(std::max(std::fabs(yo) + std::fabs(ys) + 0.5f, 1.0f));
    if (w > 8192 || h > 8192) {
      return nullptr;
    }
    const uint64_t key = uint64_t(color_base) | uint64_t(w) << 16 | uint64_t(h) << 32;
    auto it = offscreen_.find(key);
    if (it == offscreen_.end()) {
      if (offscreen_.size() >= kMaxOffscreen) {
        return nullptr;
      }
      RenderTarget rt;
      rt.width = w;
      rt.height = h;
      rt.gpu = gpu_->CreateRenderTarget(w, h);
      if (!rt.gpu) {
        return nullptr;
      }
      REXLOG_INFO("[native] offscreen target {}x{} at EDRAM base {}", w, h, color_base);
      it = offscreen_.emplace(key, std::move(rt)).first;
    }
    offscreen_by_base_[color_base] = key;
    return &it->second;
  }

  // Makes `rt` the output, cleared if it is due.
  void BindTarget(RenderTarget& rt) {
    gpu_->SetTarget(*rt.gpu);
    if (!rt.fresh && !rt.pending_clear) {
      return;
    }
    gpu::ClearCall clear;
    clear.color = clear.depth = clear.stencil = true;
    clear.right = int32_t(rt.width), clear.bottom = int32_t(rt.height);
    if (!rt.fresh) {
      const uint32_t v = rt.clear_color;
      const float rgba[4] = {float((v >> 16) & 255) / 255.0f, float((v >> 8) & 255) / 255.0f,
                             float(v & 255) / 255.0f, float(v >> 24) / 255.0f};
      std::copy(rgba, rgba + 4, clear.rgba);
      clear.z = float(rt.clear_depth >> 8) / 16777215.0f;
      clear.stencil_value = uint8_t(rt.clear_depth & 0xFF);
    }
    gpu_->Clear(*rt.gpu, clear);
    rt.fresh = rt.pending_clear = false;
  }

  // Writes <NHL3_TEX_DUMP>/<name>.png, opaque, once the frame has run.
  static gpu::Pixels DumpTo(const std::string& name) {
    return [name](uint32_t width, uint32_t height, std::vector<uint8_t> rgba) {
      for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
      WritePng(std::string(Env("NHL3_TEX_DUMP")) + "/" + name + ".png", width, height, rgba);
    };
  }

  // sub_822D3A58, the core of D3DDevice_Clear: a rectangle in the pixels of the bound surface.
  // `mode` is RB_MODECONTROL (4 writes color and depth, 5 only depth).
  void Clear(const uint8_t* base, uint32_t device, const ClearCall& call) {
    if (!ready_ || (main_device_ && device != main_device_)) {
      return;
    }
    BeginFrame();
    if (!frame_open_) {
      return;
    }
    const uint8_t* d = base + device;
    const float xs = BeFloat(d + dev::kViewport), xo = BeFloat(d + dev::kViewport + 4);
    const float ys = BeFloat(d + dev::kViewport + 8), yo = BeFloat(d + dev::kViewport + 12);
    // A pass drawn in EDRAM tiles is cleared with one tile's viewport; its target here is the
    // full-height one.
    RenderTarget* rt = nullptr;
    if ((call.surface >> 16) & 3) {
      const uint32_t color_base = Be32(d + dev::kColorInfo) & 0xFFF, height = uint32_t(std::fabs(yo) + std::fabs(ys) + 0.5f);
      for (auto& [key, target] : offscreen_) {
        if ((key & 0xFFFF) == color_base && target.width == (call.surface & 0x3FFF) && target.height > height &&
            (!rt || target.height > rt->height)) {
          rt = &target;
          offscreen_by_base_[color_base] = key;
        }
      }
    }
    if (!rt) rt = GetOffscreen(d, xs, xo, ys, yo);
    const bool color = call.mode == 4, depth = (call.depth_control & 6) == 6, stencil = call.depth_control & 1;
    if (Tracing()) {
      REXLOG_INFO("[native] trace: CLEAR {}x{} rect {},{} {},{} color {} {} {} {} z {} surface {:08X} color info {:08X} "
                  "depth control {:08X} mode {} mask {:X}",
                  rt ? rt->width : 0, rt ? rt->height : 0, call.x1, call.y1, call.x2, call.y2, call.rgba[0], call.rgba[1],
                  call.rgba[2], call.rgba[3], call.z, call.surface, call.color_info, call.depth_control, call.mode,
                  rs_->reg[0x2104]);
    }
    if (!rt || (!color && !depth && !stencil)) {
      return;
    }
    gpu::ClearCall area;
    area.left = std::max(call.x1, 0), area.top = std::max(call.y1, 0);
    area.right = std::min(call.x2, int32_t(rt->width)), area.bottom = std::min(call.y2, int32_t(rt->height));
    if (area.left >= area.right || area.top >= area.bottom) {
      return;
    }
    // A pass drawn in EDRAM tiles clears one tile's height at a time; here it is one target.
    if (area.left == 0 && area.top == 0 && area.right == int32_t(rt->width)) {
      area.bottom = int32_t(rt->height);
    }
    BindTarget(*rt);
    area.color = color, area.depth = depth, area.stencil = stencil;
    std::copy(call.rgba, call.rgba + 4, area.rgba);
    area.z = std::clamp(call.z, 0.0f, 1.0f);
    area.stencil_value = 0;  // not among the arguments; the game always clears it to 0
    gpu_->Clear(*rt->gpu, area);
  }

  // After sub_822C6300 (D3DDevice_Resolve): copies the color target to the
  // destination texture, then performs the requested clears.
  void Resolve(const uint8_t* base, uint32_t device) {
    perf::Scope scope(perf::kResolve);
    if (!ready_) {
      return;
    }
    BeginFrame();  // menus resolve their (only cleared) scene before the frame's first draw
    if (!frame_open_) {
      return;
    }
    const uint8_t* d = base + device;
    // The device's own copy of RB_COPY_CONTROL is reset by the call; the packet has the real one.
    const bool exact = rs_->copy_seen;
    const uint32_t control = exact ? rs_->copy_control : Be32(d + dev::kCopyControl);
    rs_->copy_seen = false;
    const uint32_t dest = Be32(d + dev::kCopyDestBase);
    const uint32_t pitch_height = Be32(d + dev::kCopyDestPitch);
    const uint32_t command = (control >> 20) & 3;
    const uint32_t source = control & 7;
    const uint32_t color_base = Be32(d + dev::kColorInfo) & 0xFFF;
    auto found = offscreen_by_base_.find(color_base);
    RenderTarget* rt = found == offscreen_by_base_.end() ? nullptr : &offscreen_[found->second];
    if (Tracing()) {
      const uint32_t ring = Be32(d + 48);
      std::string words;
      for (int i = -24; i < 0; ++i) {
        words += std::format(" {:08X}", Be32(base + 0x100000000ull + ((ring + i * 4) & 0x1FFFFFFF)));
      }
      REXLOG_INFO("[native] trace: RESOLVE to {:08X} ({}x{}) pitch/height {:08X} control {:08X} shadow vs ring regs: "
                  "copy ctl {:08X}/{:08X} dest {:08X}/{:08X} color info {:08X}/{:08X} surface {:08X}/{:08X} destinfo {:08X}/{:08X}",
                  dest, rt ? rt->width : 0, rt ? rt->height : 0, pitch_height, control,
                  control, rs_->reg[0x2318], dest, rs_->reg[0x2319], Be32(d + dev::kColorInfo), rs_->reg[0x2001],
                  0u, rs_->reg[0x2000], Be32(d + dev::kCopyDestPitch + 4), rs_->reg[0x231B]);
      REXLOG_INFO("[native] trace: ring before resolve {:08X}:{}", ring, words);
    }
    if (resolves_logged_ < 60 &&
        resolve_keys_.insert(uint64_t(dest) ^ uint64_t(control) << 32 ^ uint64_t(rt != nullptr) << 60)
            .second) {
      ++resolves_logged_;
      REXLOG_INFO("[native] resolve: control {:08X} dest {:08X} pitch/height {:08X} color base {} "
                  "target {}",
                  control, dest, pitch_height, color_base, rt ? "found" : "none");
      {
        std::string words;
        for (uint32_t o = 10760; o < 10830; o += 4) {
          char w[24];
          std::snprintf(w, sizeof(w), " %u:%08X", o, Be32(d + o));
          words += w;
        }
        REXLOG_INFO("[native]   regs{}", words);
      }
      if (rt) {
        REXLOG_INFO("[native]   target {}x{}: {} draws since the last resolve, color clear {:08X}, "
                    "depth clear {:08X}",
                    rt->width, rt->height, rt->draws, Be32(d + dev::kColorClear),
                    Be32(d + dev::kDepthClear));
      }
    }
    if (command != 3 && dest && source < 4 && rt) {
      CachedTexture& out = resolved_[dest & 0x1FFFFFFF];
      if (rt->fresh) BindTarget(*rt);  // never drawn to: black
      if (!out.resource || out.width != rt->width || out.height != rt->height) {
        out.resource = gpu_->CreateTexture({rt->width, rt->height, 1, false, gpu::Format::kRGBA8, gpu::kIdentitySwizzle});
        if (!out.resource) {
          return;
        }
        out.format = gpu::Format::kRGBA8;
        out.width = rt->width;
        out.height = rt->height;
        out.usable = true;
      }
      out.sig_serial = 0;
      out.guest_sig = GuestSig(base + 0x100000000ull + (dest & 0x1FFFFFFF), size_t(rt->width) * rt->height * 4);
      gpu_->CopyTarget(*rt->gpu, *out.resource);
      if (dumps_this_frame_ < 16 && Env("NHL3_TEX_DUMP") && ShouldDumpFrame(next_frame_)) {
        char name[96];
        std::snprintf(name, sizeof(name), "rt_%llu_%02d_%08X_%ux%u", (unsigned long long)next_frame_,
                      dumps_this_frame_, dest, rt->width, rt->height);
        ++dumps_this_frame_;
        gpu_->Read(rt->gpu.get(), DumpTo(name));
      }
      ++resolves_done_;
      rt->draws = 0;
      if (rt->width >= 1200) {
        front_ = dest & 0x1FFFFFFF;
      }
    }
    // Clears take effect on the target the resolve read from.
    const bool clear_color = !exact || (control & 0x100), clear_depth = !exact || (control & 0x200);
    if (rt && (clear_color || clear_depth)) {
      // Deferred to the next draw into the target: several resolves in a row
      // (the game copies one pass to a few textures) must all see its contents.
      rt->pending_clear = true;
      rt->clear_color = exact ? rs_->copy_color_clear : Be32(d + dev::kColorClear);
      rt->clear_depth = exact ? rs_->copy_depth_clear : Be32(d + dev::kDepthClear);
    }
  }

  void NoteAutoFrame(uint64_t frame) {
    if (auto_frame_ && frame == auto_frame_ + 1) {
      REXLOG_INFO("[native] bound vs: used {}, none {}, mismatch {}", bound_stats_[0], bound_stats_[1], bound_stats_[2]);
      REXLOG_INFO("[native] auto frame done");
    }
  }

  void Drop(int where) {
    if (Tracing()) {
      REXLOG_INFO("[native] trace: DROP at point {} (vs {:08X} ps {:08X})", where, cur_vs_id_, cur_ps_id_);
    }
    if (drop_counts_[where]++ == 0) {
      REXLOG_INFO("[native] draw dropped at point {}", where);
    }
  }

  void Draw(const uint8_t* base, const uint8_t* d, const std::vector<uint32_t>& indices,
            const UserVertices* user, bool rect = false, Prepared* prepared = nullptr) {
    const bool native = prepared && prepared->use_native;
    perf::Scope scope(perf::kDraw);
    ++perf::draws;
    ++draws_seen_;
    cur_vs_id_ = Be32(d + dev::kVertexShader);
    cur_ps_id_ = Be32(d + dev::kPixelShader);
    // NHL3_AUTO_FRAME=<n>: trace and dump the frame n frames after the first deferred draw (in a match)
    // (the frame number at which a match starts differs between runs).
    if (!auto_frame_ && !user && main_device_ && rs_->device != main_device_) {
      const char* v = Env("NHL3_AUTO_FRAME");
      auto_frame_ = v ? next_frame_ + std::strtoull(v, nullptr, 10) : UINT64_MAX;
      if (v) {
        trace_frame_ = long(auto_frame_);
        REXLOG_INFO("[native] auto frame: {}", auto_frame_);
      }
    }
    if (indices.empty() && !native) {
      return Drop(1);
    }
    // A deferred command buffer is recorded without knowing its target: it runs with the main
    // device's viewport and render target, and its own device's shadow only holds defaults.
    const bool deferred = !user && main_device_ && rs_->device != main_device_;
    const uint8_t* target = deferred ? base + main_device_ : d;
    const float xs = BeFloat(target + dev::kViewport), xo = BeFloat(target + dev::kViewport + 4);
    const float ys = BeFloat(target + dev::kViewport + 8), yo = BeFloat(target + dev::kViewport + 12);
    const float zs = BeFloat(target + dev::kViewport + 16), zo = BeFloat(target + dev::kViewport + 20);
    if (Tracing()) {
      float g[6];
      std::memcpy(g, &rs_->reg[0x210F], sizeof(g));
      REXLOG_INFO("[native] trace: viewport vs {:08X} user {} ring at {:08X} shadow {} {} {} {} | ring {} {} {} {} | surface {:08X} "
                  "window offset {:08X} scissor {:08X} {:08X} screen {:08X} vte {:08X}/{:08X} dirty {:016X}", cur_vs_id_, user != nullptr,
                  rs_->begin, xs, xo, ys, yo, g[0], g[1], g[2], g[3], rs_->reg[0x2000], rs_->reg[0x2080], rs_->reg[0x2081],
                  rs_->reg[0x2082], rs_->reg[0x200F], Be32(d + dev::kVteControl), rs_->reg[0x2206],
                  uint64_t(Be32(d + 16)) << 32 | Be32(d + 20));
    }
    const bool main_pass = std::fabs(xs) * 2 >= 1200.0f;
    BeginFrame();
    if (!frame_open_) {
      return Drop(3);
    }
    // Every guest pass renders to a host target (as on the console, which draws
    // to EDRAM); the back buffer only receives the final frame in Present.
    (void)main_pass;
    RenderTarget* rt = GetOffscreen(target, xs, xo, ys, yo);
    if (!rt) {
      return Drop(2);
    }
    const Program* vs = user ? nullptr : GetBoundVs(base, Be32(d + dev::kVertexShader));
    if (!user && (bound_stats_[0] + bound_stats_[1] + bound_stats_[2]) % 200000 == 0) {
      REXLOG_INFO("[native] bound vs: used {}, none {}, mismatch {}", bound_stats_[0], bound_stats_[1], bound_stats_[2]);
    }
    if (!vs) vs = GetProgram(base, Be32(d + dev::kVertexShader), true, 0);
    if (!vs || !vs->ok) {
      return Drop(4);
    }
    if (!vs->family.empty() && !vs->meta.vertex_fetches.empty()) {
      // The same shader runs with several vertex layouts; take the variant whose
      // stride fits the vertex buffer (buffer size against the highest index).
      if (auto family = family_programs_.find(vs->family);
          family != family_programs_.end() && family->second.size() > 1) {
        const uint32_t fi = vs->meta.vertex_fetches[0];
        const uint8_t* fc = d + dev::kFetchConstants + (fi / 3) * 24 + (fi % 3) * 8;
        const uint64_t bytes = uint64_t((Be32(fc + 4) >> 2) & 0xFFFFFF) * 4;
        uint32_t max_index = 0;
        for (uint32_t i : indices) max_index = std::max(max_index, i);
        if (native) {
          for (uint16_t i : prepared->native) max_index = std::max<uint32_t>(max_index, i == 0xFFFF ? 0 : i);
        }
        const Program* best = nullptr;
        uint64_t best_waste = UINT64_MAX;
        for (const Program* candidate : family->second) {
          const uint32_t stride = candidate->ok ? StrideOf(*candidate) : 0;
          const uint64_t needed = uint64_t(max_index + 1) * stride;
          if (!stride || needed > bytes || bytes - needed >= best_waste) continue;
          best = candidate;
          best_waste = bytes - needed;
        }
        if (Be32(d + dev::kVertexShader) == 0x40126E70 && LateChecks() && dedicated_logged_++ < 40) {
          REXLOG_INFO("[native] 40126E70 draw: {} indices, max index {}, buffer {} bytes, {} variants, current stride {}, "
                      "chosen stride {}", indices.size(), max_index, bytes, family->second.size(), StrideOf(*vs),
                      best ? StrideOf(*best) : 0);
        }
        if (best && best != vs) {
          if (variant_switch_logged_++ < 20) {
            REXLOG_INFO("[native] vs {:08X}: stride {} fits the buffer ({} bytes, max index {}), not {}",
                        Be32(d + dev::kVertexShader), StrideOf(*best), bytes, max_index, StrideOf(*vs));
          }
          vs = best;
        }
      }
    }
    const Program* ps = GetProgram(base, Be32(d + dev::kPixelShader), false, vs->meta.interpolators);
    if (!ps || !ps->ok) {
      return Drop(5);
    }
    if (vs->meta.vertex_fetches.size() > kVertexBuffers) {
      return Drop(6);
    }
    for (const Program* program : {vs, ps}) {
      for (const auto& t : program->meta.textures) {
        if ((t.dimension > 1 && t.dimension != 3) || t.slot >= kTextureSlots) {
          // only 2D textures are supported so far
          const uint64_t key = uint64_t(Be32(d + dev::kVertexShader)) << 32 | t.dimension << 8 | t.slot;
          if (tex_drop_seen_.insert(key).second && tex_drop_seen_.size() < 60) {
            REXLOG_INFO("[native] draw skipped: {} shader uses texture slot {} dimension {} (vs {:08X} ps {:08X})",
                        program == vs ? "vertex" : "pixel", t.slot, t.dimension,
                        Be32(d + dev::kVertexShader), Be32(d + dev::kPixelShader));
          }
          if (vt_logged_ < 3 && t.slot >= 16) {
            ++vt_logged_;
            rex::xenos::TextureFetch fetch;
            uint32_t* w = &fetch.dword_0;
            for (uint32_t i = 0; i < 6; ++i) w[i] = Be32(d + dev::kFetchConstants + t.slot * 24 + i * 4);
            rex::xenos::TextureInfo info;
            const bool ok = rex::xenos::TextureInfo::FromFetchConstant(fetch, &info);
            REXLOG_INFO("[native]   vertex texture slot {}: words {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} ok {} "
                        "dim {} fmt {} {}x{}", t.slot, w[0], w[1], w[2], w[3], w[4], w[5], ok,
                        ok ? int(info.dimension) : -1, ok ? int(info.format) : -1,
                        ok ? info.width_minus_1 + 1 : 0, ok ? info.height_minus_1 + 1 : 0);
          }
          ++tex_drops_;
          return;
        }
      }
    }
    const uint32_t blend = Be32(d + dev::kBlendControl0);
    const uint32_t mask = Be32(d + dev::kColorMask) & 0xF;
    const uint32_t depth_control = Be32(d + dev::kDepthControl);
    const uint32_t mode_control = rect ? 0 : Be32(d + dev::kSuModeControl);
    gpu::Pipeline* pipeline = GetPipeline(vs, ps, blend, mask, depth_control, mode_control, Be32(d + dev::kStencilRefMask),
                                              native && prepared->strip);
    if (!pipeline) {
      return Drop(7);
    }

    if (rt) {
      static const char* only = Env("NHL3_ONLY_VS");
      if (only && LateChecks() && rt->width >= 1200 &&
          !std::strstr(only, std::format("{:08X}", Be32(d + dev::kVertexShader)).c_str())) {
        return Drop(12);
      }
      static const bool skip_blend = Env("NHL3_SKIP_BLEND") != nullptr;
      if (skip_blend && LateChecks() && rt->width >= 1200 && blend != 0x00010001u) {
        return Drop(12);
      }
      static const int only_n = Env("NHL3_ONLY_N") ? std::atoi(Env("NHL3_ONLY_N")) : -1;
      if (only && only_n >= 0 && next_frame_ == 5800 && rt->width >= 1200) {
        if (only_n_draw_++ != only_n) return Drop(12);
      }
    }
    if (LateChecks() && rt->width >= 1200) {
      const uint64_t k = uint64_t(Be32(d + dev::kVertexShader)) << 32 ^ Be32(d + dev::kPixelShader) ^
                         uint64_t(Be32(d + dev::kColorInfo) & 0xFFF) << 56;
      if (full_seen_.insert(k).second) {
        REXLOG_INFO("[native] full-size pass draw: vs {:08X} ps {:08X} {} indices rect {} color base {} blend {:08X} "
                    "mask {:X}", Be32(d + dev::kVertexShader), Be32(d + dev::kPixelShader), indices.size(), rect,
                    Be32(d + dev::kColorInfo) & 0xFFF, blend, mask);
      }
    }
    // Textures the shaders fetch, decoded and uploaded (null: white).
    const CachedTexture* bound[kTextureSlots] = {};
    bool cube_slot[kTextureSlots] = {};
    std::vector<uint32_t> used_slots;
    for (const Program* program : {vs, ps}) {
      for (const auto& t : program->meta.textures) {
        if (t.dimension == 3) {
          cube_slot[t.slot] = true;
          bound[t.slot] = GetCube(base, d, t.slot);
        } else {
          bound[t.slot] = GetTexture(base, d, t.slot);
        }
        if (t.slot < kSamplerSlots) used_slots.push_back(t.slot);
      }
    }

    {
      if (Tracing()) {
        std::string tex;
        for (const Program* program : {vs, ps}) {
          for (const auto& t : program->meta.textures) {
            if (t.slot >= kTextureSlots) continue;
            const uint8_t* f = d + dev::kFetchConstants + t.slot * 24;
            const uint32_t addr = Be32(f + 4) & 0xFFFFF000u;
            tex += std::format(" {}{}={:08X}{}", program == vs ? "v" : "", t.slot, addr,
                               resolved_.count(addr & 0x1FFFFFFF) ? "(RT)" : bound[t.slot] ? "" : "(WHITE)");
          }
        }
if (user) {
          std::string k;
          for (uint32_t v : {0u, 1u, 2u, 3u, 255u}) {
            k += std::format(" c{}", v);
            for (uint32_t i = 0; i < 4; ++i) k += std::format(" {:.3f}", BeFloat(d + dev::kPsConstants + v * 16 + i * 4));
          }
          for (uint32_t s : used_slots) k += std::format(" | t{} {:08X} {:08X} {:08X} {:08X}", s, Be32(d + dev::kFetchConstants + s * 24), Be32(d + dev::kFetchConstants + s * 24 + 4), Be32(d + dev::kFetchConstants + s * 24 + 8), Be32(d + dev::kFetchConstants + s * 24 + 12));
          REXLOG_INFO("[native] trace: UICONST {} idx{} alpha test {:X} ref {}", indices.size(), k, Be32(d + dev::kColorControl) & 15, BeFloat(d + dev::kAlphaRef));
        }
        for (uint32_t s : used_slots) {
          const uint8_t* f = d + dev::kFetchConstants + s * 24;
          if (((Be32(f) >> 10) & 7) >= 6 || cube_slot[s]) {
            REXLOG_INFO("[native] trace: slot {} cube {} words {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} pc112 {}", s, cube_slot[s],
                        Be32(f), Be32(f + 4), Be32(f + 8), Be32(f + 12), Be32(f + 16), Be32(f + 20),
                        std::bit_cast<float>(Be32(d + 6016 + 112 * 16)));
          }
        }
        REXLOG_INFO("[native] trace: {}x{} vs {:08X} ps {:08X} {} idx mask {:X} blend {:08X} ci {:08X}/{:08X}{}", rt->width,
                    rt->height, Be32(d + dev::kVertexShader), Be32(d + dev::kPixelShader), indices.size(), mask, blend,
                    Be32(d + dev::kColorInfo), rs_->reg[0x2001], tex);
      }
    }
    if (vt_dump_ < 3 && LateChecks() && Env("NHL3_VTX_DEBUG")) {
      for (const auto& t : vs->meta.textures) {
        if (t.slot < 16) continue;
        ++vt_dump_;
        rex::xenos::TextureFetch fetch;
        uint32_t* w = &fetch.dword_0;
        for (uint32_t i = 0; i < 6; ++i) w[i] = Be32(d + dev::kFetchConstants + t.slot * 24 + i * 4);
        rex::xenos::TextureInfo info;
        if (rex::xenos::TextureInfo::FromFetchConstant(fetch, &info)) {
          const uint8_t* p = base + 0x100000000ull + (info.memory.base_address & 0x1FFFFFFF);
          REXLOG_INFO("[native] vertex texture {}x{} tiled {} pitch {} at {:08X}", info.width_minus_1 + 1,
                      info.height_minus_1 + 1, info.is_tiled, info.extent.block_pitch_h,
                      info.memory.base_address);
          for (int i = 0; i < 24; ++i) {
            REXLOG_INFO("[native]   texel {}: {:08X} {:08X} {:08X} {:08X}", i, Be32(p + i * 16),
                        Be32(p + i * 16 + 4), Be32(p + i * 16 + 8), Be32(p + i * 16 + 12));
          }
        }
        break;
      }
    }
    const uint32_t vte = Be32(d + dev::kVteControl);
    if (LateChecks() && vte_seen_.insert(uint64_t(vte) | uint64_t(rt != nullptr) << 40 | uint64_t(rect) << 41).second) {
      REXLOG_INFO("[native] VTE control {:08X} (offscreen {}, rect {}), depth control {:08X}, mode {:08X}",
                  vte, rt != nullptr, rect, depth_control, mode_control);
    }
    // Constants: float constants are guest big-endian.
    auto constants = [&](uint32_t float_offset) -> size_t {
      perf::Scope scope(perf::kConstants);
      const Upload up = gpu_->Alloc(kConstantsAligned, 256);
      if (!up.cpu) {
        return SIZE_MAX;
      }
      // Built here, then copied: upload memory is write-combined, and reading it back is very slow.
      const uint32_t gpu_base = float_offset == dev::kPsConstants ? 1024 : 0;
      alignas(64) uint32_t local[kConstantsAligned / 4];
      uint32_t* const out = prepared ? prepared->constants[gpu_base ? 1 : 0] : local;
      // The shadow wins; the ring/GPU-owned writes only fill constants the
      // shadow never got (all four components zero).
      if (Env("NHL3_CONST_DIFF") && gpu_base == 0 && LateChecks() &&
          cdiff_seen_.insert(Be32(d + dev::kVertexShader)).second) {
        int n = 0;
        for (uint32_t v = 0; v < 256 && n < 12; ++v) {
          if (!rs_->alu_seen[v * 4]) continue;
          bool diff = false;
          for (uint32_t k = 0; k < 4; ++k) {
            diff = diff || Be32(d + float_offset + (v * 4 + k) * 4) != rs_->alu[v * 4 + k];
          }
          if (!diff) continue;
          ++n;
          float s[4], g[4];
          for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t sb = Be32(d + float_offset + (v * 4 + k) * 4);
            std::memcpy(&s[k], &sb, 4);
            std::memcpy(&g[k], &rs_->alu[v * 4 + k], 4);
          }
          REXLOG_INFO("[native] vs {:08X} c{}: shadow {:.3f} {:.3f} {:.3f} {:.3f} ring {:.3f} {:.3f} {:.3f} {:.3f}",
                      Be32(d + dev::kVertexShader), v, s[0], s[1], s[2], s[3], g[0], g[1], g[2], g[3]);
        }
      }
      if (Env("NHL3_CONST_DIFF") && gpu_base == 0 && LateChecks() &&
          c255_seen_.insert(Be32(d + dev::kVertexShader)).second) {
        for (uint32_t v = 250; v < 256; ++v) {
          float s[4], g[4];
          for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t sb = Be32(d + float_offset + (v * 4 + k) * 4);
            std::memcpy(&s[k], &sb, 4);
            std::memcpy(&g[k], &rs_->alu[v * 4 + k], 4);
          }
          REXLOG_INFO("[native] vs {:08X} hi c{}: shadow {:.5f} {:.5f} {:.5f} {:.5f} ring{} {:.5f} {:.5f} {:.5f} {:.5f}",
                      Be32(d + dev::kVertexShader), v, s[0], s[1], s[2], s[3], rs_->alu_seen[v * 4] ? "" : "(unset)",
                      g[0], g[1], g[2], g[3]);
        }
      }
      static const bool ring_wins = Env("NHL3_RING_WINS") != nullptr;
      static const bool experiments = ring_wins || Env("NHL3_CONST_STATS");
      uint64_t zero[4] = {};
      if (experiments) {
        SwapVectors(out, d + float_offset, 256, zero);
      } else if (!prepared) {
        FloatConstants(d, float_offset, out);
      }
      for (uint32_t v = 0; v < 256 && experiments; ++v) {
        const bool shadow_zero = zero[v / 64] >> (v % 64) & 1;
        if (!shadow_zero && !user && Env("NHL3_CONST_STATS") && next_frame_ >= 2500 &&
            rs_->alu_seen[gpu_base + v * 4] && std::memcmp(&out[v * 4], &rs_->alu[gpu_base + v * 4], 16) != 0) {
          const uint64_t k = uint64_t(cur_vs_id_) << 32 | gpu_base | v;
          if (const_diffs_[k]++ == 0 && const_diffs_.size() < 400) {
            float s[4], g[4];
            std::memcpy(s, &out[v * 4], 16);
            std::memcpy(g, &rs_->alu[gpu_base + v * 4], 16);
            REXLOG_INFO("[native] constdiff vs {:08X} {}{}: shadow {:.5f} {:.5f} {:.5f} {:.5f} ring {:.5f} {:.5f} {:.5f} {:.5f}",
                        cur_vs_id_, gpu_base ? "pc" : "vc", v, s[0], s[1], s[2], s[3], g[0], g[1], g[2], g[3]);
          }
        }
        if (shadow_zero || (ring_wins && gpu_base == 0 && v < 11)) {
          for (uint32_t k = 0; k < 4; ++k) {
            if (rs_->alu_seen[gpu_base + v * 4 + k]) out[v * 4 + k] = rs_->alu[gpu_base + v * 4 + k];
          }
        }
      }
      if (gpu_base == 0 && Env("NHL3_FIX_C255") && out[255 * 4 + 1] == 0.0f && out[255 * 4 + 2] == 0.0f &&
          out[255 * 4] > 0.5f && out[255 * 4] < 0.6f) {  // stale literal: use the bone-texture layout
        const float w = 420.0f;
        out[255 * 4] = 0.5f / w, out[255 * 4 + 1] = 1.5f / w, out[255 * 4 + 2] = 2.5f / w, out[255 * 4 + 3] = 1.0f / w;
      }
      if (Env("NHL3_CONST_DIFF") && gpu_base == 0 && LateChecks() &&
          Be32(d + dev::kVertexShader) == 0x40126E70 && final_logged_ < 4) {
        ++final_logged_;
        for (uint32_t v : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 73u, 117u}) {
          float f[4], s[4], g[4];
          for (uint32_t k = 0; k < 4; ++k) {
            std::memcpy(&f[k], &out[v * 4 + k], 4);
            const uint32_t sb = Be32(d + float_offset + (v * 4 + k) * 4);
            std::memcpy(&s[k], &sb, 4);
            std::memcpy(&g[k], &rs_->alu[gpu_base + v * 4 + k], 4);
          }
          REXLOG_INFO("[native] 40126E70 final c{}: {:.4f} {:.4f} {:.4f} {:.4f} (shadow {:.4f} {:.4f} {:.4f} {:.4f}) ring{} {:.4f} {:.4f} {:.4f} {:.4f}",
                      v, f[0], f[1], f[2], f[3], s[0], s[1], s[2], s[3],
                      rs_->alu_seen[gpu_base + v * 4] ? "" : "(unset)", g[0], g[1], g[2], g[3]);
        }
      }
      if (Env("NHL3_CONST_DIFF") && gpu_base == 1024 && LateChecks() && ps_logged_ < 6 &&
          Be32(d + dev::kPixelShader) == 0x40127430) {
        ++ps_logged_;
        for (uint32_t v : {0u, 1u, 2u, 3u, 4u, 117u, 254u, 255u}) {
          float f[4], s[4], g[4];
          for (uint32_t k = 0; k < 4; ++k) {
            std::memcpy(&f[k], &out[v * 4 + k], 4);
            const uint32_t sb = Be32(d + float_offset + (v * 4 + k) * 4);
            std::memcpy(&s[k], &sb, 4);
            std::memcpy(&g[k], &rs_->alu[gpu_base + v * 4 + k], 4);
          }
          REXLOG_INFO("[native] ps 40127430 c{}: final {:.3f} {:.3f} {:.3f} {:.3f} | shadow {:.3f} {:.3f} {:.3f} {:.3f} | ring{} "
                      "{:.3f} {:.3f} {:.3f} {:.3f}", v, f[0], f[1], f[2], f[3], s[0], s[1], s[2], s[3],
                      rs_->alu_seen[gpu_base + v * 4] ? "" : "(unset)", g[0], g[1], g[2], g[3]);
        }
      }
      for (uint32_t i = 0; i < 8; ++i) {  // bool constants, then loop constants
        out[256 * 4 + i] = Be32(d + dev::kBoolLoop + i * 4);
      }
      for (uint32_t i = 0; i < 32; ++i) {
        out[256 * 4 + 8 + i] = Be32(d + dev::kBoolLoop + 32 + i * 4);
      }
      float* vp = reinterpret_cast<float*>(out) + 256 * 4 + 8 + 32;
      vp[0] = xs, vp[1] = ys, vp[2] = xo, vp[3] = yo;
      vp[4] = rect ? 1.0f : 0.0f;  // rect lists carry pixel positions
      // Alpha test: the comparison (7 always) and its reference value.
      const uint32_t color_control = Be32(d + dev::kColorControl);
      vp[5] = (color_control & 8) ? float(color_control & 7) : 7.0f;
      vp[6] = BeFloat(d + dev::kAlphaRef);
      vp[7] = 0.0f;
      std::memcpy(up.cpu, out, kConstantsSize);
      return up.offset;
    };
    const size_t vs_constants = constants(dev::kVsConstants);
    const size_t ps_constants = constants(dev::kPsConstants);

    // Vertex streams: raw guest bytes (the shader swaps them), one SRV per
    // vertex fetch, from the fetch constants or the user memory.
    struct Stream {
      size_t offset = SIZE_MAX;
      size_t size = 0;
    };
    Stream streams[kVertexBuffers];
    for (size_t k = 0; k < vs->meta.vertex_fetches.size(); ++k) {
      const uint32_t fetch_index = vs->meta.vertex_fetches[k];
      if (user) {
        streams[k].size = user->size;
        streams[k].offset =
            user->bytes ? UploadGuestBytes(user->bytes, (3ull << 62) | ++synth_serial_, user->size)
                        : UploadGuestBytes(base + user->data,
                                           (1ull << 62) | (uint64_t(user->data) << 24) | user->size,
                                           user->size);
      } else {
        const uint8_t* fetch =
            d + dev::kFetchConstants + (fetch_index / 3) * 24 + (fetch_index % 3) * 8;
        uint32_t d0 = Be32(fetch), d1 = Be32(fetch + 4);
        {
          const uint32_t fi = (fetch_index / 3) * 6 + (fetch_index % 3) * 2;
          if (rs_->fetch_seen[fi] && rs_->fetch_seen[fi + 1] &&
              (rs_->fetch[fi] != d0 || rs_->fetch[fi + 1] != d1)) {
            static const bool ring_fetch = Env("NHL3_RING_FETCH") != nullptr;
            if (fetch_diff_logged_++ < 40) {
              REXLOG_INFO("[native] vfetch {} of vs {:08X}: shadow {:08X} {:08X} ring {:08X} {:08X}", fetch_index,
                          Be32(d + dev::kVertexShader), d0, d1, rs_->fetch[fi], rs_->fetch[fi + 1]);
            }
            if (ring_fetch) {
              d0 = rs_->fetch[fi];
              d1 = rs_->fetch[fi + 1];
            }
          }
        }
        const uint32_t address = d0 & ~3u;
        const size_t size = size_t((d1 >> 2) & 0xFFFFFF) * 4;
        if ((d0 & 3) != 3 || !address || !size || size > (16u << 20)) {
          return Drop(8);
        }
        streams[k].size = size;
        if (rt && fetch_logged_ < 14 && indices.size() > 3) {
          ++fetch_logged_;
          const uint8_t* bytes = base + 0x100000000ull + (address & 0x1FFFFFFF);
          REXLOG_INFO("[native] 3-index draw fetch {}: d0 {:08X} d1 {:08X} bytes {:08X} {:08X} {:08X} "
                      "{:08X} {:08X} {:08X}",
                      fetch_index, d0, d1, Be32(bytes), Be32(bytes + 4), Be32(bytes + 8),
                      Be32(bytes + 12), Be32(bytes + 16), Be32(bytes + 20));
        }
        streams[k].offset = UploadGuestBytes(
            base + 0x100000000ull + (address & 0x1FFFFFFF), (uint64_t(address) << 24) | size, size);
      }
      if (streams[k].offset == SIZE_MAX) {
        return Drop(9);
      }
    }
    if (!user && LateChecks() && stride_checks_ < 60 && !vs->meta.vertex_fetches.empty()) {
      const uint32_t shader_stride = StrideOf(*vs);
      const uint32_t fi = vs->meta.vertex_fetches[0];
      const uint8_t* fc = d + dev::kFetchConstants + (fi / 3) * 24 + (fi % 3) * 8;
      const uint32_t bytes = ((Be32(fc + 4) >> 2) & 0xFFFFFF) * 4;
      uint32_t max_index = 0;
      for (uint32_t i : indices) max_index = std::max(max_index, i);
      const uint32_t needed = (max_index + 1) * shader_stride;
      if (shader_stride && (needed > bytes || bytes - needed > 64)) {
        ++stride_checks_;
        REXLOG_INFO("[native] stride mismatch: vs {:08X} shader stride {} max index {} buffer {} bytes (implies {:.1f})",
                    Be32(d + dev::kVertexShader), shader_stride, max_index, bytes, double(bytes) / (max_index + 1));
      }
    }
    if (Tracing() && !user && rt && rt->width >= 1200 && StrideOf(*vs) == 40 &&
        skin_trace_++ < 80) {
      const uint8_t* fetch = d + dev::kFetchConstants + (95 / 3) * 24 + (95 % 3) * 8;
      const uint8_t* vb = base + 0x100000000ull + ((Be32(fetch) & ~3u) & 0x1FFFFFFF);
      const uint32_t vb_size = ((Be32(fetch + 4) >> 2) & 0xFFFFFF) * 4;
      uint32_t lo = 0xFFFFFFFF, hi = 0, bad = 0, weight_sum_bad = 0;
      for (uint32_t i : indices) {
        if (uint64_t(i) * 40 + 40 > vb_size) { ++bad; continue; }
        const uint8_t* e = vb + i * 40;
        for (int k = 0; k < 4; ++k) {
          const uint32_t b = (k < 2 ? Be32(e + 24) : Be32(e + 28));
          const uint32_t v = (k & 1) ? (b & 0xFFFF) : (b >> 16);
          lo = std::min(lo, v);
          hi = std::max(hi, v);
        }
      }
      const uint8_t* bt = d + dev::kFetchConstants + (16 / 3) * 24 + (16 % 3) * 8;
      float c255[4];
      for (int k = 0; k < 4; ++k) std::memcpy(&c255[k], &rs_->alu[255 * 4 + k], 4);
      if (skin_trace_ <= 12) {
        rex::xenos::TextureFetch tf16;
        uint32_t* w = &tf16.dword_0;
        for (uint32_t i = 0; i < 6; ++i) w[i] = Be32(d + dev::kFetchConstants + 16 * 24 + i * 4);
        rex::xenos::TextureInfo ti;
        if (rex::xenos::TextureInfo::FromFetchConstant(tf16, &ti)) {
          const uint8_t* p = base + 0x100000000ull + (ti.memory.base_address & 0x1FFFFFFF);
          for (uint32_t bi : {lo, hi}) {
            std::string rows;
            for (uint32_t t = 0; t < 3; ++t) {
              const uint8_t* q = p + (bi + t) * 16;
              rows += std::format(" [{:.3f} {:.3f} {:.3f} {:.3f}]", BeFloat(q), BeFloat(q + 4), BeFloat(q + 8), BeFloat(q + 12));
            }
            REXLOG_INFO("[native] trace:   bone texture {}x{} at {:08X} texel {}:{}", ti.width_minus_1 + 1,
                        ti.height_minus_1 + 1, ti.memory.base_address, bi, rows);
          }
        }
      }
      REXLOG_INFO("[native] trace: skinned draw vs {:08X} {} idx, buffer {} bytes, {} out of range, bone idx raw {}..{}, "
                  "bone tex {:08X} {:08X}, ring c255 {:.5f} {:.5f} {:.5f} {:.5f} shadow c255 {:08X}",
                  Be32(d + dev::kVertexShader), indices.size(), vb_size, bad, lo, hi, Be32(bt), Be32(bt + 4), c255[0],
                  c255[1], c255[2], c255[3], Be32(d + dev::kVsConstants + 255 * 16));
    }
    if (Tracing() && !user && StrideOf(*vs) >= 40 && !vs->meta.textures.empty() &&
        vs->meta.textures.back().slot == 16) {
      // The same skinning on the CPU, straight from guest memory.
      const uint32_t stride = StrideOf(*vs);
      const uint8_t* fetch = d + dev::kFetchConstants + (95 / 3) * 24 + (95 % 3) * 8;
      const uint8_t* vb = base + 0x100000000ull + ((Be32(fetch) & ~3u) & 0x1FFFFFFF);
      const uint8_t* t = d + dev::kFetchConstants + 16 * 24;
      const uint8_t* bones = base + 0x100000000ull + (Be32(t + 4) & 0x1FFFF000);
      const uint32_t at = stride - 16;  // indices, then weights
      float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f}, wlo = 9, whi = -9;
      uint32_t blo = 9999, bhi = 0;
      for (uint32_t i : indices) {
        const uint8_t* e = vb + size_t(i) * stride;
        const float p[4] = {BeFloat(e), BeFloat(e + 4), BeFloat(e + 8), 1.0f};
        float out[3] = {}, sum = 0;
        for (int k = 0; k < 4; ++k) {
          const uint32_t b = uint32_t(e[at + k * 2]) << 8 | e[at + k * 2 + 1];
          const float w = float(uint32_t(e[at + 8 + k * 2]) << 8 | e[at + 9 + k * 2]) / 65535.0f;
          sum += w;
          if (w == 0 || b > 417) continue;
          blo = std::min(blo, b), bhi = std::max(bhi, b);
          for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 4; ++col) out[row] += w * p[col] * BeFloat(bones + (b + row) * 16 + col * 4);
        }
        wlo = std::min(wlo, sum), whi = std::max(whi, sum);
        for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], out[k]), hi[k] = std::max(hi[k], out[k]);
      }
      // Where the centre lands on screen with the shadow's and the ring's camera (c0-c3).
      const float mid[4] = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2, 1.0f};
      float clip[2][4] = {};
      for (int k = 0; k < 4; ++k) {
        for (int col = 0; col < 4; ++col) {
          float ring_value;
          std::memcpy(&ring_value, &rs_->alu[k * 4 + col], 4);
          clip[0][k] += BeFloat(d + dev::kVsConstants + (k * 4 + col) * 4) * mid[col];
          clip[1][k] += ring_value * mid[col];
        }
      }
      auto px = [&](int s, int k) { return k ? yo + ys * clip[s][1] / clip[s][3] : xo + xs * clip[s][0] / clip[s][3]; };
      REXLOG_INFO("[native] trace: camera {}x{} vs {:08X} bones {:08X} idx {} bound {} shadow {:.0f},{:.0f} ring {:.0f},{:.0f}", rt->width,
                  rt->height, cur_vs_id_, Be32(t + 4) & 0x1FFFF000, indices.size(), vs->family.empty(), px(0, 0), px(0, 1), px(1, 0), px(1, 1));
      const uint8_t* e = vb + size_t(indices[0]) * stride;
      std::string raw;
      for (uint32_t k = 0; k < stride; k += 4) raw += std::format("{:08X} ", Be32(e + k));
      REXLOG_INFO("[native] trace: cpuskin {}x{} vs {:08X} stride {} idx {} bones {:08X} d0 {:08X} d2 {:08X} d3 {:08X} b {}..{} wsum {:.3f}..{:.3f} "
                  "x {:.2f}..{:.2f} y {:.2f}..{:.2f} z {:.2f}..{:.2f} | {}", rt->width, rt->height, cur_vs_id_, stride, indices.size(),
                  Be32(t + 4) & 0x1FFFF000, Be32(t), Be32(t + 8), Be32(t + 12), blo, bhi, wlo, whi, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], raw);
    }
    if (skin_debug_ < 3 && LateChecks() && Env("NHL3_VTX_DEBUG") && !user &&
        Be32(d + dev::kVertexShader) == 0x401A7A90 && indices.size() > 30) {
      ++skin_debug_;
      const uint8_t* fetch = d + dev::kFetchConstants + (95 / 3) * 24 + (95 % 3) * 8;
      const uint8_t* vb = base + 0x100000000ull + ((Be32(fetch) & ~3u) & 0x1FFFFFFF);
      const uint32_t vb_size = ((Be32(fetch + 4) >> 2) & 0xFFFFFF) * 4;
      const uint8_t* c255 = d + dev::kVsConstants + 255 * 16;
      REXLOG_INFO("[native] skin debug: {} indices, buffer {} bytes, fc[255] = {} {} {} {}", indices.size(),
                  vb_size, BeFloat(c255), BeFloat(c255 + 4), BeFloat(c255 + 8), BeFloat(c255 + 12));
      {
        std::string nz;
        for (uint32_t k = 0; k < 256; ++k) {
          const uint8_t* q = d + dev::kVsConstants + k * 16;
          if (Be32(q) || Be32(q + 4) || Be32(q + 8) || Be32(q + 12)) nz += std::to_string(k) + " ";
        }
        REXLOG_INFO("[native]   nonzero vs constants: {}", nz.substr(0, 900));
      }
      for (uint32_t k = 0; k < 6; ++k) {
        const uint32_t v = indices[k];
        const uint8_t* e = vb + v * 40;
        REXLOG_INFO("[native]   v{} pos {:.3f} {:.3f} {:.3f} | +24 {:04X} {:04X} {:04X} {:04X} | +32 {:04X} {:04X} {:04X} {:04X}",
                    v, BeFloat(e), BeFloat(e + 4), BeFloat(e + 8), Be32(e + 24) >> 16, Be32(e + 24) & 0xFFFF,
                    Be32(e + 28) >> 16, Be32(e + 28) & 0xFFFF, Be32(e + 32) >> 16, Be32(e + 32) & 0xFFFF,
                    Be32(e + 36) >> 16, Be32(e + 36) & 0xFFFF);
      }
    }
    if (vtx_debug_ < 4 && Env("NHL3_VTX_DEBUG") && !user && Be32(d + dev::kVertexShader) == 0x40126E70 &&
        indices.size() > 100) {
      ++vtx_debug_;
      const uint8_t* fetch = d + dev::kFetchConstants + (95 / 3) * 24 + (95 % 3) * 8;
      const uint8_t* vb = base + 0x100000000ull + ((Be32(fetch) & ~3u) & 0x1FFFFFFF);
      const uint32_t vb_size = ((Be32(fetch + 4) >> 2) & 0xFFFFFF) * 4;
      uint32_t max_index = 0;
      for (uint32_t i : indices) max_index = std::max(max_index, i);
      REXLOG_INFO("[native] vtx fetch slot 95 raw {:08X} {:08X} endian {}", Be32(fetch), Be32(fetch + 4), Be32(fetch + 4) & 3);
      REXLOG_INFO("[native] vtx debug: {} indices, max index {}, buffer {} bytes ({} vertices of 24)",
                  indices.size(), max_index, vb_size, vb_size / 24);
      {
        std::string smalls;
        for (uint32_t off = 0; off < 16384; off += 4) {
          const uint32_t v = Be32(d + off);
          if (v >= 12 && v <= 48 && v % 4 == 0) smalls += std::format("{}:{} ", off, v);
        }
        REXLOG_INFO("[native]   small values: {}", smalls.substr(0, 3000));
      }
      for (uint32_t t = 0; t < 4; ++t) {
        std::string line;
        for (uint32_t k = 0; k < 3; ++k) {
          const uint32_t v = indices[t * 3 + k];
          const float x = BeFloat(vb + v * 24), y = BeFloat(vb + v * 24 + 4), z = BeFloat(vb + v * 24 + 8);
          const uint8_t* c = d + dev::kVsConstants;
          auto row = [&](int r, const float p[4]) {
            return BeFloat(c + r * 16) * p[0] + BeFloat(c + r * 16 + 4) * p[1] +
                   BeFloat(c + r * 16 + 8) * p[2] + BeFloat(c + r * 16 + 12) * p[3];
          };
          const float p[4] = {x, y, z, 1.0f};
          const float w4[4] = {row(4, p), row(5, p), row(6, p), row(7, p)};
          line += std::format("col {:08X} @12 {:08X} @16 {:08X} ", Be32(vb + v * 24 + 20), Be32(vb + v * 24 + 12),
                              Be32(vb + v * 24 + 16));
          line += std::format("[{} ({:.2f} {:.2f} {:.2f}) clip {:.2f} {:.2f} {:.2f} {:.2f}] ", v, x, y, z,
                              row(0, w4), row(1, w4), row(2, w4), row(3, w4));
        }
        REXLOG_INFO("[native]   tri {}: {}", t, line);
      }
    }
    if (Env("NHL3_CPU_WIRE") && Env("NHL3_TEX_DUMP") && !user &&
        Be32(d + dev::kVertexShader) == 0x40126E70) {
      const uint32_t wire_frame = 5800;
      static const int only_draw = Env("NHL3_WIRE_N") ? std::atoi(Env("NHL3_WIRE_N")) : -1;
      if (next_frame_ == wire_frame) {
        if (wire_.empty()) wire_.assign(1280 * 720 * 4, 0);
        const int this_draw = wire_draw_++;
        if (only_draw < 0 || this_draw == only_draw) {
        const uint8_t* fetch = d + dev::kFetchConstants + (95 / 3) * 24 + (95 % 3) * 8;
        const uint8_t* vb = base + 0x100000000ull + ((Be32(fetch) & ~3u) & 0x1FFFFFFF);
        const uint32_t vb_vertices = ((Be32(fetch + 4) >> 2) & 0xFFFFFF) * 4 / 24;
        auto cst = [&](int row, int k) { return BeFloat(d + dev::kVsConstants + row * 16 + k * 4); };
        struct P { float x, y; bool ok; };
        auto project = [&](uint32_t v) {
          P out{0, 0, false};
          if (v >= vb_vertices) return out;
          const float p[4] = {BeFloat(vb + v * 24), BeFloat(vb + v * 24 + 4), BeFloat(vb + v * 24 + 8), 1.0f};
          float w4[4], clip[4];
          for (int i = 0; i < 4; ++i) {
            w4[i] = cst(4 + i, 0) * p[0] + cst(4 + i, 1) * p[1] + cst(4 + i, 2) * p[2] + cst(4 + i, 3) * p[3];
          }
          for (int i = 0; i < 4; ++i) {
            clip[i] = cst(i, 0) * w4[0] + cst(i, 1) * w4[1] + cst(i, 2) * w4[2] + cst(i, 3) * w4[3];
          }
          if (clip[3] <= 0.01f) return out;
          out.x = (clip[0] / clip[3] * 0.5f + 0.5f) * 1280.0f;
          out.y = (1.0f - (clip[1] / clip[3] * 0.5f + 0.5f)) * 720.0f;
          out.ok = true;
          return out;
        };
        auto line = [&](P a, P b) {
          if (!a.ok || !b.ok) return;
          const int steps = int(std::min(2000.0f, std::max(std::fabs(b.x - a.x), std::fabs(b.y - a.y))));
          for (int s = 0; s <= steps; ++s) {
            const float t = steps ? float(s) / steps : 0.0f;
            const int x = int(a.x + (b.x - a.x) * t), y = int(a.y + (b.y - a.y) * t);
            if (x >= 0 && x < 1280 && y >= 0 && y < 720) {
              uint8_t* px = &wire_[(size_t(y) * 1280 + x) * 4];
              px[0] = 255; px[1] = 255; px[2] = 255; px[3] = 255;
            }
          }
        };
        size_t tris = 0, bad = 0, behind = 0;
        uint32_t max_idx = 0;
        for (size_t t = 0; t + 2 < indices.size(); t += 3) {
          const P a = project(indices[t]), b = project(indices[t + 1]), cc = project(indices[t + 2]);
          max_idx = std::max({max_idx, indices[t], indices[t + 1], indices[t + 2]});
          ++tris;
          if (!a.ok || !b.ok || !cc.ok) {
            ++behind;
          } else if (std::hypot(a.x - b.x, a.y - b.y) > 400 || std::hypot(b.x - cc.x, b.y - cc.y) > 400) {
            ++bad;
          }
          line(a, b), line(b, cc), line(cc, a);
        }
        REXLOG_INFO("[native] wire stat {}: tris {} long {} clipped-or-bad {} max index {} buffer {} bytes ({:.1f}/vertex) "
                    "target {}x{}", this_draw, tris, bad, behind, max_idx, vb_vertices * 24,
                    double(vb_vertices * 24) / (max_idx + 1), rt ? rt->width : 0, rt ? rt->height : 0);
        }
      } else if (next_frame_ > wire_frame && !wire_.empty()) {
        for (size_t i = 3; i < wire_.size(); i += 4) wire_[i] = 255;
        WritePng(std::string(Env("NHL3_TEX_DUMP")) + "/wire_5800.png", 1280, 720, wire_);
        wire_.clear();
        wire_.shrink_to_fit();
      }
    }
    const uint32_t index_count = native ? uint32_t(prepared->native.size()) : uint32_t(indices.size());
    const size_t index_bytes = size_t(index_count) * (native ? 2 : 4);
    const Upload index_data = gpu_->Alloc(index_bytes, 4);
    if (vs_constants == SIZE_MAX || ps_constants == SIZE_MAX || !index_data.cpu) {
      return Drop(10);
    }
    std::memcpy(index_data.cpu, native ? static_cast<const void*>(prepared->native.data()) : indices.data(), index_bytes);

    gpu::DrawCall call;
    call.pipeline = pipeline;
    call.vs_constants = vs_constants;
    call.ps_constants = ps_constants;
    call.constants_size = kConstantsAligned;
    static const int white_slot = Env("NHL3_WHITE_SLOT") ? std::atoi(Env("NHL3_WHITE_SLOT")) : -1;
    for (const Program* program : {vs, ps}) {
      for (const auto& t : program->meta.textures) {
        const bool white = int(t.slot) == white_slot && Be32(d + dev::kPixelShader) == 0x40127430;
        auto& slot = call.textures[t.slot];
        slot.used = true;
        slot.cube = cube_slot[t.slot];
        slot.texture = bound[t.slot] && !white ? bound[t.slot]->resource.get() : nullptr;
      }
    }
    call.samplers = SamplerKeys(d, used_slots);
    call.vertex_buffers = uint32_t(vs->meta.vertex_fetches.size());
    for (uint32_t i = 0; i < call.vertex_buffers; ++i) {
      call.vertices[i].offset = streams[i].offset;
      call.vertices[i].size = streams[i].size;
    }
    call.x = xo - std::fabs(xs);
    call.y = yo - std::fabs(ys);
    call.width = std::fabs(xs) * 2;
    call.height = std::fabs(ys) * 2;
    call.min_depth = std::clamp(std::min(zo, zo + zs), 0.0f, 1.0f);
    call.max_depth = std::clamp(std::max(zo, zo + zs), 0.0f, 1.0f);
    call.stencil_ref = uint8_t(Be32(d + dev::kStencilRefMask) & 0xFF);
    call.indices = index_data.offset;
    call.index_count = index_count;
    call.wide_indices = !native;
    if (rt && rt->width == 640) {
      // NHL3_RT_BISECT=<frame>: from that frame on, only the first
      // (frame - <frame>) draws into each scene target are issued.
      static const long bisect = [] {
        const char* v = Env("NHL3_RT_BISECT");
        return v ? std::strtol(v, nullptr, 10) : -1L;
      }();
      if (bisect >= 0 && long(next_frame_) >= bisect && rt->draws >= long(next_frame_) - bisect) {
        return;
      }
    }
    BindTarget(*rt);
    if (!rt && main_draws_logged_ < 3000 && Env("NHL3_TEX_DUMP") && ShouldDumpFrame(next_frame_)) {
      ++main_draws_logged_;
      REXLOG_INFO("[native] main draw f{}: {} indices{}, vs {:08X} ps {:08X}, blend {:08X} mask {:X}, "
                  "depth {:08X}, vte {:08X}, {} tex, vp {} {} {} {}",
                  next_frame_, indices.size(), rect ? " (rect)" : "", Be32(d + dev::kVertexShader),
                  Be32(d + dev::kPixelShader), blend, mask, depth_control, vte,
                  ps->meta.textures.size(), xs, xo, ys, yo);
    }
    if (rt) {
      ++rt->draws;
      if (rt->width == 640 && scene_draws_logged_ < 40) {
        ++scene_draws_logged_;
        REXLOG_INFO("[native] scene draw {}: {} indices{}, vs {:08X} ps {:08X}, blend {:08X} mask {:X}, "
                    "depth {:08X}, vte {:08X}, {} vfetch, {} tex, ps colors {}",
                    rt->draws, indices.size(), rect ? " (rect)" : "", Be32(d + dev::kVertexShader),
                    Be32(d + dev::kPixelShader), blend, mask, depth_control, vte,
                    vs->meta.vertex_fetches.size(), ps->meta.textures.size(), ps->meta.color_targets);
        if (scene_draws_logged_ == 1 || scene_draws_logged_ == 7) {
          for (uint32_t c = 0; c < 8; ++c) {
            float v[4];
            for (int i = 0; i < 4; ++i) {
              const uint32_t w = Be32(d + dev::kVsConstants + c * 16 + i * 4);
              std::memcpy(&v[i], &w, 4);
            }
            REXLOG_INFO("[native]   fc[{}] = {} {} {} {}", c, v[0], v[1], v[2], v[3]);
          }
          REXLOG_INFO("[native]   viewport xs {} xo {} ys {} yo {} zs {} zo {}", xs, xo, ys, yo, zs, zo);
        }
        for (const Program* program : {vs, ps}) {
          for (const auto& t : program->meta.textures) {
            const uint8_t* f = d + dev::kFetchConstants + t.slot * 24;
            REXLOG_INFO("[native]   slot {}: {} words {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", t.slot,
                        bound[t.slot] ? "bound" : "WHITE", Be32(f), Be32(f + 4), Be32(f + 8),
                        Be32(f + 12), Be32(f + 16), Be32(f + 20));
          }
        }
      }
    }
    {
      perf::Scope submit(perf::kDescriptors);
      gpu_->Draw(call);
    }
    ++draws_drawn_;
  }
  // One guest frame done: present what was drawn.
  void Present(uint64_t frame_number) {
    perf::Scope scope(perf::kPresent);
    if (!ready_) {
      return;
    }
    BeginFrame();
    if (!frame_open_) {
      return;
    }
    // NHL3_FRAME_DUMP=<frame>[,<frame>...] writes our own picture of the window (not the desktop)
    // to <NHL3_TEX_DUMP>/frame_<n>.png, to check what was drawn.
    if (ShouldDumpFrame(frame_number)) gpu_->Read(nullptr, DumpTo("frame_" + std::to_string(frame_number)));
    next_frame_ = frame_number + 1;
    // The last full-size resolved texture is the frame the guest finished.
    const auto front = resolved_.find(front_);
    const auto [width, height] = WindowSize();
    {
      perf::Scope swap(perf::kSwap);
      static const bool vsync = !Env("NHL3_NO_VSYNC");  // for measuring
      if (!gpu_->Present(front != resolved_.end() && front->second.usable ? front->second.resource.get() : nullptr, width, height, vsync)) {
        REXLOG_ERROR("[native] the graphics device is lost; drawing stops");
        ready_ = false;
      }
    }
    dumps_this_frame_ = 0;
    frame_open_ = false;
    perf::EndFrame(frame_number);
    if (frame_number % 600 == 0) {
      REXLOG_INFO("[native] frame {}: {} quad draws seen, {} drawn this run, {} programs, {} "
                  "texture uploads",
                  frame_number, draws_seen_, draws_drawn_, programs_count(), textures_uploaded());
    }
  }

  uint64_t textures_uploaded() const {
    return textures_uploaded_;
  }

  size_t programs_count() const {
    return programs_.size();
  }

  static inline uint64_t auto_frame_ = 0;
  uint64_t traced_frame_ = 0;
  static bool ShouldDumpFrame(uint64_t frame) {
    if (frame && frame == auto_frame_) return Env("NHL3_TEX_DUMP") != nullptr;
    static const std::vector<uint64_t> frames = [] {
      std::vector<uint64_t> out;
      const char* v = Env("NHL3_FRAME_DUMP");
      if (v && Env("NHL3_TEX_DUMP")) {
        for (const char* p = v; *p;) {
          out.push_back(std::strtoull(p, nullptr, 10));
          while (*p && *p != ',') ++p;
          if (*p == ',') ++p;
        }
      }
      return out;
    }();
    return std::find(frames.begin(), frames.end(), frame) != frames.end();
  }

  void Shutdown() {
    if (gpu_) gpu_->WaitIdle();
    ready_ = false;
  }

 private:
  // The vertex shader the last microcode load packet bound (guest-order words).
  struct BoundVs {
    uint32_t address = 0;  // physical, 0 when `words` holds the microcode
    uint32_t size = 0;     // dwords
    std::vector<uint32_t> words;
  };
  // What a device's command ring has set. The game records deferred command buffers on worker
  // threads, each with a D3D device of its own, while the main device also draws; every device
  // has its own ring, so nothing here may be shared between them.
  struct RingState {
    bool copy_seen = false;  // the last resolve packet: RB_COPY_CONTROL and the clear values
    uint32_t copy_control = 0, copy_depth_clear = 0, copy_color_clear = 0;
    uint32_t device = 0;
    uint32_t begin = 0, end = 0;  // the current draw's packets
    std::map<uint32_t, uint32_t> last_end;
    BoundVs vs;
    uint32_t reg[0x4000] = {};
    bool reg_seen[0x4000] = {};
    uint32_t fetch[192] = {};
    bool fetch_seen[192] = {};
    uint32_t alu[2048] = {};
    bool alu_seen[2048] = {};
  };
  std::map<uint32_t, std::unique_ptr<RingState>> ring_states_;
  std::mutex ring_states_mutex_;  // for the map; a state itself belongs to its device's thread
  static inline thread_local RingState* rs_ = nullptr;  // of the device this thread's call is for
  uint32_t main_device_ = 0;  // the one that swaps

  static constexpr size_t kDeviceSnapshot = 0x3400;  // covers every offset used
  struct Pending {
    std::vector<uint8_t> device;
    uint32_t owner = 0;  // the guest device
    uint32_t count = 0, stride = 0, data = 0;
    uint32_t prim = 0;
    bool rect = false;
  };
  std::vector<Pending> pending_;
  std::atomic<size_t> pending_count_{0};

  // Starts the frame on first use.
  void BeginFrame() {
    if (frame_open_ || !ready_) {
      return;
    }
    perf::Scope scope(perf::kFence);
    if (!gpu_->BeginFrame()) {
      return;
    }
    vertex_copies_.clear();
    ++frame_serial_;
    frame_open_ = true;
  }

  // The window's size in pixels.
  std::pair<uint32_t, uint32_t> WindowSize() const {
    int width = 0, height = 0;
#if defined(_WIN32)
    RECT rect{};
    GetClientRect(static_cast<HWND>(window_.window), &rect);
    width = rect.right - rect.left, height = rect.bottom - rect.top;
#else
    // The SDK's window is an SDL one, and its SDL library is loaded already.
    static const auto size = [] {
      void* sdl = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_NOLOAD);
      return reinterpret_cast<bool (*)(void*, int*, int*)>(sdl ? dlsym(sdl, "SDL_GetWindowSizeInPixels") : nullptr);
    }();
    if (!size || !window_.sdl || !size(window_.sdl, &width, &height)) width = 1280, height = 720;
#endif
    return {uint32_t(std::max(width, 1)), uint32_t(std::max(height, 1))};
  }

  struct CachedTexture {
    std::shared_ptr<gpu::Texture> resource;
    gpu::Format format = gpu::Format::kUnknown;
    uint32_t width = 0, height = 0;
    uint64_t hash = 0;
    uint64_t checked_serial = 0;
    uint64_t guest_sig = 0;  // resolved targets: signature of the guest memory when the resolve ran
    struct Block {
      uint32_t out, in;
    };
    std::vector<Block> blocks;  // small tiled textures: where each block goes
    uint64_t sig_serial = 0;  // the frame `sig_matches` was last checked in
    bool sig_matches = false;
    bool usable = false;
  };

  static gpu::Format HostFormat(rex::xenos::TextureFormat format) {
    using F = rex::xenos::TextureFormat;
    switch (format) {
      case F::k_8:
      case F::k_8_A:
      case F::k_8_B:
        return gpu::Format::kR8;
      case F::k_8_8:
        return gpu::Format::kRG8;
      case F::k_8_8_8_8:
      case F::k_8_8_8_8_A:
        return gpu::Format::kRGBA8;
      case F::k_5_6_5:
        return gpu::Format::kB5G6R5;
      case F::k_1_5_5_5:
        return gpu::Format::kB5G5R5A1;
      case F::k_4_4_4_4:
        return gpu::Format::kB4G4R4A4;
      case F::k_2_10_10_10:
        return gpu::Format::kRGB10A2;
      case F::k_DXT1:
        return gpu::Format::kBC1;
      case F::k_DXT2_3:
        return gpu::Format::kBC2;
      case F::k_DXT4_5:
        return gpu::Format::kBC3;
      case F::k_DXN:
        return gpu::Format::kBC5;
      case F::k_16_FLOAT:
        return gpu::Format::kR16F;
      case F::k_16_16_FLOAT:
        return gpu::Format::kRG16F;
      case F::k_16_16_16_16_FLOAT:
        return gpu::Format::kRGBA16F;
      case F::k_32_FLOAT:
        return gpu::Format::kR32F;
      case F::k_32_32_FLOAT:
        return gpu::Format::kRG32F;
      case F::k_32_32_32_32_FLOAT:
        return gpu::Format::kRGBA32F;
      default:
        return gpu::Format::kUnknown;
    }
  }

  // Change detection over guest texture memory. Every byte counts: small textures (bone matrices)
  // change in single words, and menu bitmaps reuse addresses.
  static uint64_t SampleHash(const uint8_t* p, size_t size) {
    perf::Scope scope(perf::kTextureHash);
    perf::hashed_bytes += size;
    constexpr size_t kPart = 128u << 10;
    if (size < 2 * kPart) return FastHash(p, size);
    // Large textures: hash the parts on a few threads, then the parts' hashes.
    static std::vector<uint64_t> parts;  // under the renderer's lock
    parts.assign((size + kPart - 1) / kPart, 0);
    HashPool().Run(parts.size(), [&](size_t i) { parts[i] = FastHash(p + i * kPart, std::min(kPart, size - i * kPart)); });
    return FastHash(parts.data(), parts.size() * 8) ^ size;
  }

  // Sparse signature of guest memory, to notice the CPU writing into a resolve destination.
  static uint64_t GuestSig(const uint8_t* p, size_t size) {
    uint64_t h = 1469598103934665603ull ^ size;
    for (size_t i = 0; i + 4 <= size; i += 4 * 61) {
      h = (h ^ Be32(p + i)) * 1099511628211ull;
    }
    return h;
  }

  std::vector<uint8_t> linear_scratch_;

  // The 2D texture in fetch constant `slot` of the device, uploaded and cached.
  // Null when unsupported (the caller binds the white placeholder).
  const CachedTexture* GetTexture(const uint8_t* base, const uint8_t* d, uint32_t slot) {
    perf::Scope scope(perf::kTexture);
    rex::xenos::TextureFetch fetch;
    uint32_t* words = &fetch.dword_0;
    for (uint32_t i = 0; i < 6; ++i) {
      words[i] = Be32(d + dev::kFetchConstants + slot * 24 + i * 4);
    }
    if ((fetch.dword_0 & 3) != 2) {
      return nullptr;  // not a texture fetch constant
    }
    rex::xenos::TextureInfo info;
    if (!rex::xenos::TextureInfo::FromFetchConstant(fetch, &info) || !info.memory.base_address ||
        info.dimension != rex::xenos::DataDimension::k2DOrStacked || info.is_stacked) {
      return nullptr;
    }
    if (Tracing()) {
      auto rr = resolved_.find(info.memory.base_address & 0x1FFFFFFF);
      const uint8_t* g = base + 0x100000000ull + (info.memory.base_address & 0x1FFFFFFF);
      size_t nz = 0;
      for (size_t i = 0; i < 1280 * 720; i += 97) nz += Be32(g + i * 4) != 0;
      REXLOG_INFO("[native] trace: tex {:08X} resolved {} sig match {} nonzero samples {} fmt {} {}x{}", info.memory.base_address,
                  rr != resolved_.end(), rr != resolved_.end() && rr->second.guest_sig == GuestSig(g, size_t(rr->second.width) * rr->second.height * 4),
                  nz, uint32_t(info.format), info.width_minus_1 + 1, info.height_minus_1 + 1);
    }
    if (auto resolved = resolved_.find(info.memory.base_address & 0x1FFFFFFF);
        resolved != resolved_.end() && resolved->second.usable && [&](CachedTexture& t) {
          if (t.sig_serial != frame_serial_) {
            t.sig_serial = frame_serial_;
            t.sig_matches = t.guest_sig == GuestSig(base + 0x100000000ull + (info.memory.base_address & 0x1FFFFFFF),
                                                    size_t(t.width) * t.height * 4);
          }
          return t.sig_matches;
        }(resolved->second)) {
      if (LateChecks() && tex_seen_.insert(uint64_t(info.memory.base_address) << 8 | slot).second) {
        REXLOG_INFO("[native] texture slot {} at {:08X} is a resolved target ({}x{})", slot,
                    info.memory.base_address, resolved->second.width, resolved->second.height);
      }
      return &resolved->second;
    }
    if (LateChecks() && info.width_minus_1 + 1 >= 600 && tex_seen_.insert(uint64_t(info.memory.base_address) << 8 | slot).second) {
      REXLOG_INFO("[native] large texture slot {} at {:08X} ({}x{}) is not a resolved target", slot,
                  info.memory.base_address, info.width_minus_1 + 1, info.height_minus_1 + 1);
    }
    if (Env("NHL3_CONST_DIFF") && LateChecks() && (info.memory.base_address & 0x1FFFFFFF) == 0x14921000 &&
        tex_seen_.insert(0xABCD0000ull + slot).second) {
      REXLOG_INFO("[native] lightmap fetch slot {}: fmt {} swizzle {:03X} sign {:X} {}x{} tiled {} endian {} mips {} d0 {:08X} d1 {:08X} d2 {:08X} d3 {:08X}",
                  slot, uint32_t(info.format), uint32_t(fetch.swizzle), uint32_t(fetch.dword_0 >> 2 & 0xFF), info.width_minus_1 + 1,
                  info.height_minus_1 + 1, info.is_tiled, uint32_t(info.endianness), uint32_t(info.mip_max_level), fetch.dword_0,
                  fetch.dword_1, fetch.dword_2, fetch.dword_3);
    }
    const gpu::Format format = HostFormat(info.format);
    if (format == gpu::Format::kUnknown) {
      if (unsupported_formats_.insert(uint32_t(info.format)).second) {
        REXLOG_WARN("[native] texture format {} is not supported yet", uint32_t(info.format));
      }
      return nullptr;
    }
    CachedTexture& texture = textures_[{0, fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, 0}];
    // Small textures (bone matrices) are rewritten by the game between draws, so re-check them each time.
    const bool small_texture = (info.width_minus_1 + 1) * (info.height_minus_1 + 1) <= 4096;
    if (texture.checked_serial == frame_serial_ && !small_texture) {
      return texture.usable ? &texture : nullptr;
    }
    texture.checked_serial = frame_serial_;
    const rex::xenos::FormatInfo* fi = info.GetFormatInfo();
    const uint32_t bytes_per_block = fi->GetBytesPerBlock();
    const uint32_t width = info.width_minus_1 + 1, height = info.height_minus_1 + 1;
    const uint32_t blocks_w = (width + fi->block_width - 1) / fi->block_width;
    const uint32_t blocks_h = (height + fi->block_height - 1) / fi->block_height;
    const size_t guest_size = size_t(info.extent.GetAllBlocks()) * bytes_per_block;
    const uint8_t* source = base + 0x100000000ull + (info.memory.base_address & 0x1FFFFFFF);
    // Untile or copy rows, byte-swapping per the texture's endianness.
    std::vector<uint8_t>& linear = linear_scratch_;  // kept between calls, so it allocates nothing
    linear.clear();
    const rex::xenos::Endian endian = info.endianness;
    auto decode = [&]() {
      linear.assign(size_t(blocks_w) * blocks_h * bytes_per_block, 0);
      if (info.is_tiled && !texture.blocks.empty()) {
        if (endian == rex::xenos::Endian::k8in32 && bytes_per_block == 16) {  // bone matrices
          for (const auto& b : texture.blocks) SwapVectors(reinterpret_cast<uint32_t*>(&linear[b.out]), source + b.in, 1, nullptr);
        } else {
          for (const auto& b : texture.blocks) rex::xenos::CopySwapBlock(endian, &linear[b.out], source + b.in, bytes_per_block);
        }
      } else if (info.is_tiled) {
        rex::xenos::UntileRegion region{};
        region.width = blocks_w;
        region.height = blocks_h;
        region.input_pitch = info.extent.block_pitch_h;
        region.output_pitch = blocks_w;
        region.input_format_info = fi;
        region.output_format_info = fi;
        bool whole_blocks = true;
        region.copy_callback = [&](void* out, const void* in, size_t length) {
          rex::xenos::CopySwapBlock(endian, out, in, length);
          if (small_texture) {
            whole_blocks = whole_blocks && length == bytes_per_block;
            texture.blocks.push_back({uint32_t(static_cast<uint8_t*>(out) - linear.data()),
                                      uint32_t(static_cast<const uint8_t*>(in) - source)});
          }
        };
        rex::xenos::Untile(linear.data(), source, &region);
        if (!whole_blocks) texture.blocks.clear();
      } else {
        const size_t row = size_t(blocks_w) * bytes_per_block;
        const size_t source_row = size_t(info.extent.block_pitch_h) * bytes_per_block;
        for (uint32_t y = 0; y < blocks_h; ++y) {
          rex::xenos::CopySwapBlock(endian, linear.data() + y * row, source + y * source_row, row);
        }
      }
    };
    uint64_t hash;
    if (small_texture) {
      // Bone matrices change in single words and tiled data is sparse: hash the decoded texels.
      decode();
      hash = FastHash(linear.data(), linear.size());
    } else {
      hash = SampleHash(source, guest_size);
    }
    if (texture.resource && texture.hash == hash) {
      return texture.usable ? &texture : nullptr;
    }
    if (linear.empty()) {
      decode();
    }

    // Create on first use, then copy through the frame's upload memory.
    const uint32_t padded_w = blocks_w * fi->block_width, padded_h = blocks_h * fi->block_height;
    if (!texture.resource || texture.width != padded_w || texture.height != padded_h ||
        texture.format != format) {
      texture.resource = gpu_->CreateTexture({padded_w, padded_h, 1, false, format, fetch.swizzle});
      if (!texture.resource) {
        texture.usable = false;
        return nullptr;
      }
      texture.width = padded_w;
      texture.height = padded_h;
      texture.format = format;
    }
    const uint32_t row_pitch = uint32_t((size_t(blocks_w) * bytes_per_block + 255) & ~size_t(255));
    const Upload staging = gpu_->AllocTexture(size_t(row_pitch) * blocks_h);
    if (!staging.cpu) {
      texture.usable = false;
      return nullptr;
    }
    for (uint32_t y = 0; y < blocks_h; ++y) {
      std::memcpy(staging.cpu + size_t(y) * row_pitch,
                  linear.data() + size_t(y) * blocks_w * bytes_per_block,
                  size_t(blocks_w) * bytes_per_block);
    }
    const gpu::TextureCopy copy{0, 0, padded_w, padded_h, 0, row_pitch};
    gpu_->CopyToTexture(*texture.resource, staging, &copy, 1);
    texture.hash = hash;
    texture.usable = true;
    ++textures_uploaded_;
    static const uint32_t dump_addr = Env("NHL3_TEX_ADDR") ? uint32_t(std::strtoul(Env("NHL3_TEX_ADDR"), nullptr, 16)) : 0;
    if (const char* dump = Env("NHL3_TEX_DUMP");
        dump && (textures_uploaded_ <= 40 || (dump_addr && (info.memory.base_address & 0x1FFFFFFF) == dump_addr))) {
      std::vector<uint8_t> rgba;
      if (DecodeForDump(format, linear, padded_w, padded_h, rgba)) {
        char name[64];
        std::snprintf(name, sizeof(name), "/tex_%02u_%08X.png", unsigned(textures_uploaded_),
                      info.memory.base_address);
        WritePng(std::string(dump) + name, padded_w, padded_h, rgba);
        if (Env("NHL3_TEX_ALPHA")) {
          std::vector<uint8_t> gray(rgba.size());
          for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
            gray[i] = gray[i + 1] = gray[i + 2] = rgba[i + 3];
            gray[i + 3] = 255;
          }
          WritePng(std::string(dump) + name + ".alpha.png", padded_w, padded_h, gray);
        }
      }
    }
    if (textures_uploaded_ <= 12) {
      REXLOG_INFO("[native] texture {}x{} format {} ({}) {} at {:08X}", width, height,
                  uint32_t(info.format), uint32_t(format), info.is_tiled ? "tiled" : "linear",
                  info.memory.base_address);
    }
    return &texture;
  }

  // The cube map in fetch constant `slot`: per level six 2D images in the order +X -X +Y -Y +Z -Z,
  // each starting on a 4 KB boundary. Shaders pick blurry reflections by level, so all are needed.
  // Null: the caller binds the gray cube.
  const CachedTexture* GetCube(const uint8_t* base, const uint8_t* d, uint32_t slot) {
    perf::Scope scope(perf::kTexture);
    rex::xenos::TextureFetch fetch;
    uint32_t* words = &fetch.dword_0;
    for (uint32_t i = 0; i < 6; ++i) {
      words[i] = Be32(d + dev::kFetchConstants + slot * 24 + i * 4);
    }
    rex::xenos::TextureInfo info;
    if ((fetch.dword_0 & 3) != 2 || fetch.dimension != rex::xenos::DataDimension::kCube ||
        !rex::xenos::TextureInfo::FromFetchConstant(fetch, &info) || !info.memory.base_address) {
      return nullptr;
    }
    const gpu::Format format = HostFormat(info.format);
    if (format == gpu::Format::kUnknown) {
      if (unsupported_formats_.insert(uint32_t(info.format)).second) {
        REXLOG_WARN("[native] cube texture format {} is not supported yet", uint32_t(info.format));
      }
      return nullptr;
    }
    CachedTexture& texture = textures_[{1, fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, 0}];
    if (texture.checked_serial == frame_serial_) {
      return texture.usable ? &texture : nullptr;
    }
    texture.checked_serial = frame_serial_;
    const rex::xenos::FormatInfo* fi = info.GetFormatInfo();
    const uint32_t bytes_per_block = fi->GetBytesPerBlock();
    struct Level {
      const uint8_t* data;                 // the first face
      size_t face_size;                    // bytes from one face to the next
      uint32_t pitch, x, y, width, height;  // blocks: row pitch, position in the face, size
    };
    std::vector<Level> levels;
    const uint8_t* physical = base + 0x100000000ull;
    auto face_bytes = [&](const rex::xenos::TextureExtent& e) {
      return (size_t(e.block_pitch_h) * e.block_pitch_v * bytes_per_block + 4095) & ~size_t(4095);
    };
    const uint32_t size_w = info.width_minus_1 + 1, size_h = info.height_minus_1 + 1;
    const uint32_t level_count = info.memory.mip_address && info.is_tiled ? info.mip_max_level + 1 : 1;
    size_t mip_offset = 0;
    uint32_t packed_base = 0;  // the first of the small levels that share one 32x32 tile
    for (uint32_t i = 0; i < level_count && ((size_w | size_h) >> i); ++i) {
      const uint32_t w = std::max(size_w >> i, 1u), h = std::max(size_h >> i, 1u);
      Level level{};
      level.width = (w + fi->block_width - 1) / fi->block_width;
      level.height = (h + fi->block_height - 1) / fi->block_height;
      if (i == 0) {
        level.data = physical + (info.memory.base_address & 0x1FFFFFFF);
        level.pitch = info.extent.block_pitch_h;
        level.face_size = face_bytes(info.extent);
      } else {
        const bool packed = info.has_packed_mips && std::min(w, h) <= 16;
        if (packed && !packed_base) packed_base = i;
        const auto extent = info.GetMipExtent(packed ? packed_base : i, true);
        level.data = physical + (info.memory.mip_address & 0x1FFFFFFF) + mip_offset;
        level.pitch = extent.block_pitch_h;
        level.face_size = face_bytes(extent);
        if (packed) {
          rex::xenos::TextureInfo::GetPackedMipOffset(w, h, fi, i - packed_base, &level.x, &level.y);
        } else {
          mip_offset += level.face_size * 6;
        }
      }
      levels.push_back(level);
    }
    uint64_t hash = 0;
    for (const Level& level : levels) {
      hash = hash * 31 + SampleHash(level.data, level.face_size * 6);
    }
    if (texture.resource && texture.hash == hash) {
      return texture.usable ? &texture : nullptr;
    }
    texture.usable = false;
    if (!texture.resource) {
      texture.width = levels[0].width * fi->block_width;
      texture.height = levels[0].height * fi->block_height;
      texture.resource = gpu_->CreateTexture({texture.width, texture.height, uint32_t(levels.size()), true, format, fetch.swizzle});
      if (!texture.resource) {
        return nullptr;
      }
      texture.format = format;
      REXLOG_INFO("[native] cube texture {}x{} format {} {} at {:08X}, levels {}..{}, mips at {:08X}", texture.width,
                  texture.height, uint32_t(info.format), info.is_tiled ? "tiled" : "linear",
                  info.memory.base_address, info.mip_min_level, info.mip_max_level, info.memory.mip_address);
    }
    const rex::xenos::Endian endian = info.endianness;
    std::vector<uint8_t> area, linear;
    for (uint32_t i = 0; i < levels.size(); ++i) {
      const Level& level = levels[i];
      const size_t row = size_t(level.width) * bytes_per_block;
      const uint32_t row_pitch = uint32_t((row + 255) & ~size_t(255));
      const size_t staging_face = (size_t(row_pitch) * level.height + 511) & ~size_t(511);
      const Upload staging = gpu_->AllocTexture(staging_face * 6);
      if (!staging.cpu) {
        return nullptr;
      }
      // Decode from the face's corner up to the level's far corner, then take the level out of it.
      const uint32_t area_w = level.x + level.width, area_h = level.y + level.height;
      const size_t area_row = size_t(area_w) * bytes_per_block;
      area.resize(area_row * area_h);
      linear.resize(row * level.height);
      gpu::TextureCopy copies[6];
      std::vector<uint8_t> strip;  // the six faces above each other, for NHL3_TEX_DUMP
      for (uint32_t face = 0; face < 6; ++face) {
        const uint8_t* in_face = level.data + face * level.face_size;
        if (info.is_tiled) {
          rex::xenos::UntileRegion region{};
          region.width = area_w;
          region.height = area_h;
          region.input_pitch = level.pitch;
          region.output_pitch = area_w;
          region.input_format_info = fi;
          region.output_format_info = fi;
          region.copy_callback = [endian](void* out, const void* in, size_t length) {
            rex::xenos::CopySwapBlock(endian, out, in, length);
          };
          rex::xenos::Untile(area.data(), in_face, &region);
        } else {
          for (uint32_t y = 0; y < area_h; ++y) {
            rex::xenos::CopySwapBlock(endian, area.data() + y * area_row,
                                      in_face + size_t(y) * level.pitch * bytes_per_block, area_row);
          }
        }
        for (uint32_t y = 0; y < level.height; ++y) {
          const uint8_t* in_row = area.data() + (level.y + y) * area_row + size_t(level.x) * bytes_per_block;
          std::memcpy(linear.data() + y * row, in_row, row);
          std::memcpy(staging.cpu + face * staging_face + size_t(y) * row_pitch, in_row, row);
        }
        copies[face] = {i, face, level.width * fi->block_width, level.height * fi->block_height, face * staging_face, row_pitch};
        std::vector<uint8_t> rgba;
        if (Env("NHL3_TEX_DUMP") && DecodeForDump(format, linear, level.width * fi->block_width,
                                                          level.height * fi->block_height, rgba)) {
          strip.insert(strip.end(), rgba.begin(), rgba.end());
        }
      }
      gpu_->CopyToTexture(*texture.resource, staging, copies, 6);
      if (!strip.empty()) {
        WritePng(std::format("{}/cube_{:08X}_{}.png", Env("NHL3_TEX_DUMP"), info.memory.base_address, i),
                 level.width * fi->block_width, level.height * fi->block_height * 6, strip);
      }
    }
    texture.hash = hash;
    texture.usable = true;
    return &texture;
  }

  // The samplers for the textures a draw uses, from each fetch constant's clamp modes, filters and
  // border (shadow maps rely on a white one: outside the map nothing is in shadow).
  static std::array<uint32_t, kSamplerSlots> SamplerKeys(const uint8_t* d, const std::vector<uint32_t>& slots) {
    std::array<uint32_t, kSamplerSlots> key{};
    for (uint32_t slot : slots) {
      const uint8_t* fetch = d + dev::kFetchConstants + slot * 24;
      key[slot] = gpu::kSamplerUsed | (Be32(fetch) >> 10 & 0x1FF) | (Be32(fetch + 12) >> 19 & 15) << 9 | uint32_t((Be32(fetch + 20) & 3) == 1) << 13;
    }
    return key;
  }

  // The vertex stride the translated shader uses (first "ix_ * N" in its HLSL), 0 if none.
  static uint32_t StrideOf(const Program& p) {
    const size_t at = p.meta.hlsl.find("ix_ * ");
    return at == std::string::npos ? 0 : uint32_t(std::strtoul(p.meta.hlsl.c_str() + at + 6, nullptr, 10));
  }

  // Compiled shaders are named by a hash of their HLSL (so a change to the translator never finds
  // an old one). Under RecompLauncher they go in {data}/cache; otherwise next to the executable.
  // Compiling a match's shaders takes ten seconds. Each file is a checksum followed by the
  // bytecode; a damaged file is compiled again.
  std::filesystem::path ShaderCachePath(const std::string& hlsl, bool vertex) const {
    static const std::filesystem::path folder = [] {
      std::filesystem::path path;
      if (const char* data = std::getenv("RECOMPLAUNCHER_DATA"); data && *data) {
        path = std::filesystem::path(data) / "cache" / "native_shaders";
      } else {
        path = rex::platform::GetExecutableFolder() / "native_shader_cache";
      }
      std::error_code ignored;
      std::filesystem::create_directories(path, ignored);
      return path;
    }();
    return folder / std::format("{}_{:016x}_{}.{}", vertex ? "vs" : "ps", FastHash(hlsl.data(), hlsl.size()), hlsl.size(), gpu_->shader_extension());
  }

  static std::vector<uint8_t> ReadShader(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = file ? std::streamoff(file.tellg()) : 0;
    uint64_t checksum = 0;
    if (size <= 8) return {};
    std::vector<uint8_t> code(size_t(size - 8));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(&checksum), 8);
    file.read(reinterpret_cast<char*>(code.data()), size - 8);
    if (!file || checksum != FastHash(code.data(), code.size())) return {};
    return code;
  }

  static void WriteShader(const std::filesystem::path& path, const std::vector<uint8_t>& code) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    const uint64_t checksum = FastHash(code.data(), code.size());
    file.write(reinterpret_cast<const char*>(&checksum), 8);
    file.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size()));
  }

  // Translates and compiles `words` into `program`.
  void Build(Program& program, const uint8_t* base, const uint32_t* words, size_t kWords, bool vertex,
             uint32_t interpolators, uint32_t object, uint32_t ucode) {
    program.meta = TranslateShader(vertex, words, kWords, true, vertex ? 0 : interpolators);
    if (!vertex && Env("NHL3_LM_SWAP")) {  // experiment: swap lightmap UV components
      const std::string from = "t2.SampleBias(s2, (r[1]).xyyy.xy";
      if (const size_t at = program.meta.hlsl.find(from); at != std::string::npos) {
        program.meta.hlsl.replace(at, from.size(), "t2.SampleBias(s2, (r[1]).yxxx.xy");
      }
    }
    if (!vertex && Env("NHL3_PS_SCALE")) {  // experiment: exposure scale on every pixel shader
      const size_t at = program.meta.hlsl.find("o_.c0 = o_c[0];");
      if (at != std::string::npos) {
        program.meta.hlsl.replace(at, 15, "o_.c0 = float4(o_c[0].rgb * " + std::string(Env("NHL3_PS_SCALE")) + ", o_c[0].a);");
      }
    }
    if (!vertex && !program.meta.color_targets) {
      REXLOG_INFO("[native] pixel object {:08X} has no color output; fields {:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X} {:08X} {:08X}", object, Be32(base + object + 16),
                  Be32(base + object + 20), Be32(base + object + 24), Be32(base + object + 28),
                  Be32(base + object + 32), Be32(base + object + 36), Be32(base + object + 40),
                  Be32(base + object + 44));
      for (uint32_t row = 0; row < 8; ++row) {
        REXLOG_INFO("[native]   ucode {:08X}+{:02X}: {:08X} {:08X} {:08X} {:08X}", ucode, row * 16,
                    Be32(base + ucode + row * 16), Be32(base + ucode + row * 16 + 4),
                    Be32(base + ucode + row * 16 + 8), Be32(base + ucode + row * 16 + 12));
      }
    }
    if (const char* dump = Env("NHL3_TEX_DUMP")) {
      if (FILE* f = std::fopen((std::string(dump) + "/shader_" + (vertex ? "vs_" : "ps_") +
                                std::to_string(programs_.size()) + "_" + [&] {
                                  char hex[16];
                                  std::snprintf(hex, sizeof(hex), "%08X", object);
                                  return std::string(hex);
                                }() + ".hlsl").c_str(), "w")) {
        std::fputs(program.meta.hlsl.c_str(), f);
        for (uint32_t row = 0; row < 16; ++row) {
          std::fprintf(f, "// ucode+%02X: %08X %08X %08X %08X\n", row * 16,
                       Be32(base + ucode + row * 16), Be32(base + ucode + row * 16 + 4),
                       Be32(base + ucode + row * 16 + 8), Be32(base + ucode + row * 16 + 12));
        }
        std::fclose(f);
      }
    }
    if (program.meta.ok) {
      std::string error;
      const std::filesystem::path cached = ShaderCachePath(program.meta.hlsl, vertex);
      std::vector<uint8_t> code = ReadShader(cached);
      const bool from_disk = !code.empty();
      if (!from_disk) code = gpu_->CompileShader(program.meta.hlsl, vertex, error);
      if (!code.empty()) program.shader = gpu_->CreateShader(code, vertex);
      program.ok = program.shader != nullptr;
      if (program.ok && !from_disk) WriteShader(cached, code);
      if (!program.ok) {
        REXLOG_WARN("[native] {} shader at {:08X} failed to compile: {}", vertex ? "vertex" : "pixel", ucode, error.substr(0, 300));
      }
    } else {
      REXLOG_WARN("[native] {} shader at {:08X} not translated: {}", vertex ? "vertex" : "pixel",
                  ucode, program.meta.error);
    }
  }

  // Vertex shaders have placeholder fetches (format 0) that the game patches
  // with its vertex declaration into a copy it writes to the command ring.
  // Finds such a copy of `words` in the ring area.
  // Copies the vertex fetch instructions of `patched` over those of `words` (both raw guest-order
  // dwords). False when a word outside the fetch instructions differs.
  static bool SpliceFetches(const uint32_t* words, const uint32_t* patched, size_t count, std::vector<uint32_t>& out) {
    auto swap = [](uint32_t v) { return __builtin_bswap32(v); };
    std::vector<uint8_t> is_fetch(count, 0);
    size_t program_end = 0;
    for (size_t k = 0; k < 64 && (k / 2) * 3 + 2 < count; ++k) {  // control flow comes first, 2 per 3 dwords
      const size_t j = (k / 2) * 3;
      const uint64_t d0 = swap(words[j]), d1 = swap(words[j + 1]), d2 = swap(words[j + 2]);
      const uint64_t cf = (k % 2 == 0) ? (d0 | (d1 & 0xFFFF) << 32) : ((d1 >> 16) | d2 << 16);
      const uint32_t opcode = uint32_t(cf >> 44) & 0xF;
      const bool exec = (opcode >= 1 && opcode <= 6) || opcode == 14 || opcode == 15 || opcode == 13;
      if (!exec) {
        continue;
      }
      const uint32_t address = uint32_t(cf & 0xFFF), n = uint32_t(cf >> 12) & 7, sequence = uint32_t(cf >> 16) & 0xFFF;
      for (uint32_t i = 0; i < n && i < 6; ++i) {
        const size_t at = (size_t(address) + i) * 3;
        if (at + 3 > count) {
          return false;
        }
        program_end = std::max(program_end, at + 3);
        if ((sequence >> (2 * i)) & 1) {
          if ((swap(words[at]) & 0x1F) == 0) {  // vertex fetch (texture fetches are opcode 1)
            is_fetch[at] = is_fetch[at + 1] = is_fetch[at + 2] = 1;
          }
        }
      }
    }
    if (!program_end) {
      return false;
    }
    {
      static int shown = 0;
      if (program_end > 300 && shown++ < 6) {
        std::string at;
        for (size_t i = 0; i < count; i += 3) if (is_fetch[i]) at += std::to_string(i) + " ";
        REXLOG_INFO("[native] vertex fetch instructions at dwords: {}(program {} words)", at, program_end);
      }
    }
    out.assign(words, words + count);
    // The game copies only the first 192 words; what follows them in the ring is unrelated data.
    for (size_t i = 0; i < std::min<size_t>(program_end, 192); ++i) {
      if (is_fetch[i]) {
        out[i] = patched[i];
      } else if (patched[i] != words[i]) {
        static int logged = 0;
        if (logged++ < 12) {
          REXLOG_INFO("[native] splice rejected: word {} differs ({:08X} vs {:08X}), program {} words, fetch words {}",
                      i, swap(words[i]), swap(patched[i]), program_end, std::count(is_fetch.begin(), is_fetch.end(), uint8_t(1)));
        }
        return false;
      }
    }
    return true;
  }

  bool FindPatchedUcode(const uint8_t* base, const uint32_t* words, size_t count,
                        std::vector<uint32_t>& out) {
    const uint64_t begin = rs_->begin, end = rs_->end;
    if (!rs_->begin || end <= begin || end - begin > 0x40000) {
      return false;
    }
    for (uint64_t off = begin; off < end; off += 4) {
      const uint32_t* w = reinterpret_cast<const uint32_t*>(base + off);
      if (w[0] != words[0] || w[1] != words[1] || w[2] != words[2] || w[3] != words[3]) {
        continue;
      }
      // The patch only rewrites the fetch instructions (up to ~30 words), so
      // most of the first 80 words must still be equal, but not all.
      int same = 0;
      for (int i = 0; i < 80; ++i) same += w[i] == words[i];
      if (same >= 56 && same < 80) {
        // Only the vertex fetch instructions are taken from the copy; every other word of the
        // program must be identical, or the copy belongs to a different shader with a similar head.
        if (!SpliceFetches(words, w, count, out)) {
          continue;
        }
        return true;
      }
    }
    return false;
  }

  // Translates and compiles the shader whose object is at guest address
  // `object`, cached by microcode address and a hash of its first 1 KB.
  const Program* GetProgram(const uint8_t* base, uint32_t object, bool vertex,
                            uint32_t interpolators) {
    perf::Scope scope(perf::kProgram);
    if (!object) {
      return nullptr;
    }
    // The object holds the microcode address: +24 for pixel shaders, and
    // +32 (plus 0x40) for vertex shaders.
    uint32_t ucode = Be32(base + object + (vertex ? 32 : 24));
    if (ucode < 0x10000) {
      return nullptr;
    }
    {
      // Some shader buffers start with 0x40 bytes of zeros and literals before
      // the code; the code starts at the address otherwise.
      bool zero_prefix = true;
      for (uint32_t i = 0; i < 12; ++i) {
        zero_prefix = zero_prefix && Be32(base + ucode + i * 4) == 0;
      }
      if (zero_prefix) {
        ucode += 0x40;
      }
    }
    constexpr size_t kWords = 1024;
    // Covers both places the code may start (see below).
    const uint64_t quick_key[3] = {FastHash(base + ucode, (kWords + 16) * 4), uint64_t(ucode) << 1 | vertex, interpolators};
    const uint64_t quick = FastHash(quick_key, sizeof(quick_key));
    if (auto it = quick_programs_.find(quick); it != quick_programs_.end()) {
      return it->second;
    }
    // A buffer may also start with literal constants before the code: if the
    // shader at the address does nothing useful, try the code 0x40 bytes later.
    // Decided once per address and content.
    {
      const uint32_t* raw = reinterpret_cast<const uint32_t*>(base + ucode);
      const uint64_t raw_hash = FastHash(raw, kWords * 4);
      const std::string offset_key =
          std::string(vertex ? "v" : "p") + std::to_string(ucode) + ":" + std::to_string(raw_hash);
      auto known = code_offsets_.find(offset_key);
      if (known == code_offsets_.end()) {
        auto useful = [&](const uint32_t* w) {
          const TranslatedShader s = TranslateShader(vertex, w, kWords, true, vertex ? 0 : interpolators);
          return s.ok && (vertex ? s.hlsl.find("o_pos.x = ") != std::string::npos ||
                                       s.hlsl.find("o_pos.w = ") != std::string::npos
                                 : s.color_targets != 0);
        };
        const bool later = !useful(raw) && useful(raw + 16);
        if (later || vertex) {
          const TranslatedShader dbg = TranslateShader(vertex, raw + 16, kWords, true, 0);
          REXLOG_INFO("[native] code offset for {} {:08X}: {} (later translation ok {}, {} bytes hlsl)",
                      vertex ? "vs" : "ps", object, later ? "0x40" : "0", dbg.ok, dbg.hlsl.size());
        }
        known = code_offsets_.emplace(offset_key, later ? 0x40u : 0u).first;
      }
      ucode += known->second;
    }
    const uint32_t* words = reinterpret_cast<const uint32_t*>(base + ucode);
    const uint64_t hash = FastHash(words, kWords * 4);
    const std::string key = std::string(vertex ? "v" : "p") + std::to_string(ucode) + ":" +
                            std::to_string(hash) + ":" + std::to_string(interpolators);
    auto it = programs_.find(key);
    if (it != programs_.end()) {
      Program& cached = it->second;
      if (cached.needs_patch) {
        // Every vertex declaration gets its own patched copy; the game writes
        // it to the ring when it binds the declaration and later draws with
        // the same declaration do not repeat it, so the last copy seen is the
        // one in effect.
        std::vector<uint32_t> patched_words;
        if (FindPatchedUcode(base, words, kWords, patched_words)) {
          uint64_t patch_hash = 1469598103934665603ull;
          for (size_t i = 0; i < 80; ++i) patch_hash = (patch_hash ^ patched_words[i]) * 1099511628211ull;
          const std::string variant = key + ":p" + std::to_string(patch_hash);
          if (patched_programs_.find(variant) == patched_programs_.end() && family_programs_[key].size() < 24) {
            Program fresh;
            try {
              Build(fresh, base, patched_words.data(), kWords, vertex, interpolators, object, ucode);
              fresh.patched = true;
              fresh.family = key;
              REXLOG_INFO("[native] vs {:08X}: new patched variant #{} (stride {})", object,
                          ++patch_variants_[key], StrideOf(fresh));
              const Program* added = &patched_programs_.emplace(variant, std::move(fresh)).first->second;
              family_programs_[key].push_back(added);
            } catch (const std::exception& e) {
              REXLOG_WARN("[native] patched build threw: {}", e.what());
            }
          }
          current_patch_[key] = variant;
        }
        if (auto cur = current_patch_.find(key); cur != current_patch_.end()) {
          if (auto pv = patched_programs_.find(cur->second); pv != patched_programs_.end()) {
            return &pv->second;
          }
        }
      } else {
        quick_programs_.emplace(quick, &cached);
      }
      return &cached;
    }
    Program program;
    Build(program, base, words, kWords, vertex, interpolators, object, ucode);
    program.needs_patch = vertex && program.meta.ok;
    program.family = key;
    const Program* added = &programs_.emplace(key, std::move(program)).first->second;
    family_programs_[key].push_back(added);
    return added;
  }

  gpu::Pipeline* GetPipeline(const Program* vs, const Program* ps, uint32_t blend,
                                   uint32_t color_mask, uint32_t depth_control,
                                   uint32_t mode_control, uint32_t stencil_ref_mask, bool strip = false) {
    perf::Scope scope(perf::kPipeline);
    const bool stencil = depth_control & 1;
    const bool z_enable = (depth_control & 2) != 0, z_write = (depth_control & 4) != 0;
    const uint32_t z_func = (depth_control >> 4) & 7;
    const uint32_t cull = mode_control & 3, face = (mode_control >> 2) & 1;
    const std::array<uint64_t, 4> key = {
        reinterpret_cast<uintptr_t>(vs), reinterpret_cast<uintptr_t>(ps), uint64_t(blend) << 32 | color_mask,
        uint64_t(strip) << 60 | uint64_t(z_enable) | uint64_t(z_write) << 1 | uint64_t(z_func) << 2 | uint64_t(cull) << 5 | uint64_t(face) << 7 |
            (stencil ? 1ull << 8 | uint64_t(stencil_ref_mask >> 8 & 0xFFFF) << 9 | uint64_t(depth_control >> 7) << 32 : 0)};
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
      return it->second.get();
    }
    gpu::PipelineDesc desc;
    desc.vs = vs->shader.get();
    desc.ps = ps->shader.get();
    desc.blend = blend;
    desc.color_mask = color_mask;
    desc.depth_control = depth_control;
    desc.mode_control = mode_control;
    desc.stencil_masks = stencil_ref_mask;
    desc.strip = strip;
    return pipelines_.emplace(key, gpu_->CreatePipeline(desc)).first->second.get();
  }

  rex::NativeWindow window_;
  std::unique_ptr<gpu::Device> gpu_;  // before everything that holds its objects
  bool ready_ = false;
  bool frame_open_ = false;
  std::map<uint64_t, size_t> vertex_copies_;  // guest vertex data already uploaded this frame
  std::map<std::string, Program> programs_;
  std::unordered_map<uint64_t, const Program*> quick_programs_, quick_bound_;  // into programs_
  std::map<std::array<uint64_t, 4>, std::unique_ptr<gpu::Pipeline>> pipelines_;
  std::map<std::array<uint32_t, 6>, CachedTexture> textures_;  // cube flag, then fetch constant words
  std::set<uint32_t> unsupported_formats_;
  std::set<uint32_t> unsupported_primitives_;
  std::map<int, uint64_t> drop_counts_;
  std::map<uint64_t, RenderTarget> offscreen_;
  std::map<uint32_t, uint64_t> offscreen_by_base_;  // EDRAM base -> offscreen_ key
  std::map<uint32_t, CachedTexture> resolved_;      // guest address -> resolved target
  int dumps_this_frame_ = 0;
  uint64_t next_frame_ = 1;  // the guest frame being recorded
  std::map<std::string, uint32_t> code_offsets_;
  int resolves_logged_ = 0;
  int vtx_debug_ = 0, skin_debug_ = 0;
  std::set<uint64_t> tex_drop_seen_;
  uint64_t tex_drops_ = 0;
  std::set<uint64_t> tex_seen_, full_seen_;
  std::set<uint32_t> cdiff_seen_, c255_seen_;
  int fetch_diff_logged_ = 0;
  std::atomic<uint64_t> fetch_writes_{0};
  int skin_trace_ = 0;
  uint32_t cur_vs_id_ = 0, cur_ps_id_ = 0;
  int final_logged_ = 0, stride_checks_ = 0, ps_logged_ = 0;
  std::vector<uint8_t> wire_;
  int trace_ring_ = 0, wire_draw_ = 0, only_n_draw_ = 0, variant_switch_logged_ = 0, dedicated_logged_ = 0;
  int vt_logged_ = 0, vt_dump_ = 0, resolved_hits_logged_ = 0, miss_logged_ = 0;
  std::map<std::string, Program> patched_programs_;  // keyed by program key + patched copy hash
  std::map<std::string, std::string> current_patch_;  // program key -> variant in effect
  std::map<std::string, int> patch_variants_;
  std::map<std::string, std::vector<const Program*>> family_programs_;  // unpatched shader + its variants

  int fetch_logged_ = 0;
  uint32_t front_ = 0;  // last full-size resolve destination: the finished frame
  int main_draws_logged_ = 0;
  int index_logged_ = 0;
  int scene_draws_logged_ = 0;
  uint64_t synth_serial_ = 0;
  int rects_logged_ = 0;
  std::set<uint64_t> vte_seen_;
  std::set<uint64_t> resolve_keys_;
  uint64_t resolves_done_ = 0;
  int offscreen_logged_ = 0;
  uint64_t textures_uploaded_ = 0;
  uint64_t frame_serial_ = 0;
  uint64_t draws_seen_ = 0, draws_drawn_ = 0;
  int draws_logged_ = 0;
};

RenderLock g_mutex;
std::atomic<Renderer*> g_renderer{nullptr};
std::atomic<int> g_unlocked_users{0};

// The renderer for work on one guest device's own data, which needs no lock: a guest device belongs
// to one thread at a time. Shutdown waits for these users.
struct UnlockedRenderer {
  UnlockedRenderer() { g_unlocked_users.fetch_add(1); renderer = g_renderer.load(); }
  ~UnlockedRenderer() { g_unlocked_users.fetch_sub(1); }
  Renderer* renderer;
};
bool g_init_failed = false;
uint64_t g_frame = 0;

// Creates the renderer once the SDK's window exists. Null until then.
Renderer* EnsureRenderer() {
  if (g_renderer.load() || g_init_failed) {
    return g_renderer.load();
  }
  auto* ui = nhl3on3::GuestUI();
  if (!ui) {
    return nullptr;
  }
  auto window = ui->GetNativeWindow();
  if (!window || (!window->window && !window->sdl)) {
    return nullptr;  // not open yet; try again next frame
  }
  auto renderer = std::make_unique<Renderer>();
  if (renderer->Init(*window)) {
    g_renderer = renderer.release();
  } else {
    g_init_failed = true;
    REXLOG_ERROR("[native] renderer failed to start; the screen stays blank");
  }
  return g_renderer.load();
}

#endif  // NHL3ON3_HAS_SDK_INTERNALS

}  // namespace

rex::ScopeGuard ConfigureNativeRenderer() {
  auto& config = GetConfig();
  return rex::Bind<bool>(
      [](bool on) {
#if !defined(NHL3ON3_HAS_SDK_INTERNALS)
        if (on) REXLOG_WARN("[native] this build has no native renderer (see NHL3ON3_SDK_SOURCE); using the SDK's");
        on = false;
#endif
        g_enabled = on;
        if (on) {
          // The SDK runs the guest's GPU commands and timing without drawing.
          (void)rex::GetSettingsRegistry().SetText(rex::SettingLayer::kTitle, "gpu.driver", "null");
          REXLOG_INFO("[native] native renderer on: SDK GPU driver set to null");
        }
      },
      config.native_renderer);
}

bool Enabled() {
  return g_enabled.load(std::memory_order_relaxed);
}

void OnUserDraw(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t count,
                uint32_t stride, uint32_t data) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  Renderer* renderer = EnsureRenderer();
  if (renderer) {
    renderer->QueueUserDraw(base, device, prim, count, stride, data);
  }
#else
  (void)base; (void)device; (void)prim; (void)count; (void)stride; (void)data;
#endif
}

void OnDrawVertices(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t start,
                    uint32_t count) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  if (Renderer* renderer = EnsureRenderer()) {
    renderer->SelectDevice(device);
    renderer->DrawVertices(base, device, prim & 0x3F, start, count);
  }
#else
  (void)base; (void)device; (void)prim; (void)start; (void)count;
#endif
}

void OnDrawIndexed(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t base_vertex,
                   uint32_t start_index, uint32_t count) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  {
    perf::Scope prepare(perf::kPrepare);
    UnlockedRenderer use;
    if (use.renderer) {
      use.renderer->SelectDevice(device);
      if (!use.renderer->PrepareIndexed(base, device, prim & 0x3F, base_vertex, start_index, count)) return;
    }
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  if (Renderer* renderer = g_renderer.load()) {
    renderer->SelectDevice(device);
    renderer->DrawPrepared(base, device);
  } else {
    EnsureRenderer();  // the next draw finds it
  }
#else
  (void)base; (void)device; (void)prim; (void)base_vertex; (void)start_index; (void)count;
#endif
}

void OnClear(const uint8_t* base, uint32_t device, const ClearCall& call) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  if (Renderer* renderer = EnsureRenderer()) {
    renderer->SelectDevice(device);
    renderer->Clear(base, device, call);
  }
#else
  (void)base; (void)device; (void)call;
#endif
}

void OnResolve(const uint8_t* base, uint32_t device) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  if (Renderer* renderer = g_renderer.load()) {
    renderer->SelectDevice(device);
    renderer->Resolve(base, device);
  }
#else
  (void)base; (void)device;
#endif
}

void OnRingDelta(const uint8_t* base, uint32_t device, uint32_t begin, uint32_t end) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope prepare(perf::kPrepare);
  if (UnlockedRenderer use; use.renderer) {
    use.renderer->SelectDevice(device);
    use.renderer->SetRingDelta(base, begin, end);
  }
#else
  (void)base; (void)device; (void)begin; (void)end;
#endif
}

void OnRingSegment(const uint8_t* base, uint32_t device, uint32_t old_last, uint32_t new_last) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope prepare(perf::kPrepare);
  if (UnlockedRenderer use; use.renderer) {
    use.renderer->SelectDevice(device);
    use.renderer->RingSegment(base, old_last, new_last);
  }
#else
  (void)base; (void)device; (void)old_last; (void)new_last;
#endif
}

void FlushDraws(const uint8_t* base, uint32_t device) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  {
    UnlockedRenderer use;  // almost always there is nothing to flush
    if (!use.renderer || !use.renderer->HasPending()) return;
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  if (Renderer* renderer = g_renderer.load()) {
    renderer->FlushPending(base, device);
  }
#else
  (void)base; (void)device;
#endif
}

void OnGuestSwap(const uint8_t* base, uint32_t device) {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  if (!Enabled()) {
    return;
  }
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  if (Renderer* renderer = EnsureRenderer()) {
    g_mutex.SetPresenter();
    renderer->SetMainDevice(device);
    renderer->FlushPending(base, 0);
    renderer->Present(++g_frame);
    renderer->NoteAutoFrame(g_frame);
  }
#else
  (void)base; (void)device;
#endif
}

void Shutdown() {
#if defined(NHL3ON3_HAS_SDK_INTERNALS)
  perf::Scope lock_wait(perf::kLock);
  std::lock_guard lock(g_mutex);
  lock_wait.Stop();
  perf::Scope total(perf::kTotal);
  Renderer* const renderer = g_renderer.exchange(nullptr);
  while (g_unlocked_users.load() != 0) std::this_thread::yield();
  delete renderer;
#endif
}

}  // namespace nhl3on3::native
