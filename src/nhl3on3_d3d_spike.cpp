// Feasibility spike for a native renderer: counts calls into the XDK Direct3D
// library (0x822C0000-0x822F0000) per frame, to confirm which entry points are
// draws, resolves and the swap. Hooks call the original first, so the SDK's
// Xenos path keeps running unchanged. Enabled with draw_trace.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>

#include "nhl3on3_config.h"
#include "nhl3on3_native_renderer.h"

namespace {

struct Counter {
  const char* name;
  std::atomic<uint32_t> frame{0};
  std::atomic<uint64_t> total{0};
  std::atomic<int> logged{0};
};

enum Entry {
  kDraw5230, kDraw6300, kDraw87C8, kDraw8C70, kDraw9060,
  kSwap, kCand4008, kCand4C10, kCand3E98, kCandD0E10, kCandD95F8, kCandDDE80,
  kEntries
};

std::array<Counter, kEntries> g_entries{{
    {"draw_5230"}, {"draw_6300"}, {"draw_87C8"}, {"draw_8C70"}, {"draw_9060"},
    {"swap_D5328"}, {"cand_4008"}, {"cand_4C10"}, {"cand_3E98"}, {"cand_D0E10"},
    {"cand_D95F8"}, {"cand_DDE80"}}};

std::atomic<uint32_t> g_frames{0};

void Note(Entry e, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
  if (!NHL3_CFG(draw_trace)) {
    return;
  }
  Counter& c = g_entries[e];
  c.frame.fetch_add(1, std::memory_order_relaxed);
  c.total.fetch_add(1, std::memory_order_relaxed);
  if (c.logged.fetch_add(1) < 6) {
    REXLOG_INFO("[d3d] {}({:X}, {:X}, {:X}, {:X})", c.name, r3, r4, r5, r6);
  }
}

void EndFrame() {
  if (!NHL3_CFG(draw_trace)) {
    return;
  }
  static std::string last;
  static int logged = 0;
  const uint32_t frame = g_frames.fetch_add(1) + 1;
  std::string line;
  for (auto& c : g_entries) {
    line += std::string(c.name) + "=" + std::to_string(c.frame.exchange(0)) + " ";
  }
  // A frame with a call mix not seen in the previous frame, or every 600th.
  if ((line != last && logged < 400) || frame % 600 == 0) {
    ++logged;
    REXLOG_INFO("[d3d] frame {}: {}", frame, line);
  }
  last = line;
}

// Capture of one frame: NHL3_D3D_CAPTURE=<frame> logs every state flush call
// of that frame to d3d_capture.txt and dumps the device struct to
// d3d_device_<frame>_<n>.bin at the first draws (at most 3).
std::atomic<bool> g_capturing{false};
std::mutex g_capture_mutex;
std::vector<std::string> g_capture_log;
uint32_t g_capture_frame = [] {
  const char* v = std::getenv("NHL3_D3D_CAPTURE");
  return v ? uint32_t(std::strtoul(v, nullptr, 10)) : 0u;
}();
std::atomic<int> g_dumps{0};
constexpr uint32_t kDeviceSize = 0x6000;

void CaptureCall(const char* name, uint32_t lr, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                 uint32_t e) {
  if (!g_capturing.load(std::memory_order_relaxed)) {
    return;
  }
  char line[160];
  std::snprintf(line, sizeof(line), "%s(%08X, %08X, %08X, %08X, %08X) from %08X", name, a, b, c, d,
                e, lr);
  std::lock_guard lock(g_capture_mutex);
  g_capture_log.emplace_back(line);
}

void CaptureDevice(const uint8_t* base, uint32_t device) {
  if (!g_capturing.load(std::memory_order_relaxed) || g_dumps.load() >= 3) {
    return;
  }
  char path[64];
  std::snprintf(path, sizeof(path), "d3d_device_%u_%d.bin", g_capture_frame, g_dumps.fetch_add(1));
  if (FILE* f = std::fopen(path, "wb")) {
    std::fwrite(base + device, 1, kDeviceSize, f);
    std::fclose(f);
  }
  // The bound shader objects (device +12692 pixel, +12696 vertex), 4 KB each.
  auto be32 = [&](uint32_t o) {
    const uint8_t* p = base + device + o;
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  for (uint32_t o : {12692u, 12696u}) {
    const uint32_t obj = be32(o);
    if (!obj) {
      continue;
    }
    std::snprintf(path, sizeof(path), "d3d_shader_%u_%d_%u.bin", g_capture_frame, g_dumps.load() - 1,
                  o);
    if (FILE* f = std::fopen(path, "wb")) {
      std::fwrite(base + obj, 1, 4096, f);
      std::fclose(f);
    }
  }
  // Microcode: the word at +24 of the pixel object and +32 of the vertex object.
  for (auto [o, field] : {std::pair{12692u, 24u}, std::pair{12696u, 32u}}) {
    const uint32_t obj = be32(o);
    if (!obj) {
      continue;
    }
    const uint8_t* p = base + obj + field;
    const uint32_t ucode = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    if (ucode < 0x20000000) {
      continue;
    }
    std::snprintf(path, sizeof(path), "d3d_ucode_%u_%d_%u.bin", g_capture_frame, g_dumps.load() - 1,
                  o);
    if (FILE* f = std::fopen(path, "wb")) {
      std::fwrite(base + ucode, 1, 4096, f);
      std::fclose(f);
    }
  }
}

void CaptureFrameEnd(uint32_t frame) {
  if (!g_capture_frame) {
    return;
  }
  if (g_capturing.load() && frame >= g_capture_frame) {
    g_capturing = false;
    std::lock_guard lock(g_capture_mutex);
    if (FILE* f = std::fopen("d3d_capture.txt", "w")) {
      for (const auto& l : g_capture_log) {
        std::fprintf(f, "%s\n", l.c_str());
      }
      std::fclose(f);
    }
    REXLOG_INFO("[d3d] captured frame {}: {} calls", frame, g_capture_log.size());
    g_capture_frame = 0;
  } else if (frame + 1 == g_capture_frame) {
    g_capturing = true;
  }
}

}  // namespace

#define NHL3ON3_D3D_HOOK(addr, entry)                                                  \
  REX_EXTERN(__imp__sub_##addr);                                                       \
  REX_HOOK_RAW(sub_##addr) {                                                           \
    nhl3on3::native::FlushDraws(base, ctx.r3.u32);                                                 \
    Note(entry, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);                       \
    CaptureCall("sub_" #addr, uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,    \
                ctx.r6.u32, ctx.r7.u32);                                               \
    if ((entry) >= kDraw5230 && (entry) <= kDraw9060) CaptureDevice(base, ctx.r3.u32); \
    __imp__sub_##addr(ctx, base);                                                      \
  }

#define NHL3ON3_STATE_HOOK(addr)                                                    \
  REX_EXTERN(__imp__sub_##addr);                                                    \
  REX_HOOK_RAW(sub_##addr) {                                                        \
    CaptureCall("sub_" #addr, uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, \
                ctx.r6.u32, ctx.r7.u32);                                            \
    __imp__sub_##addr(ctx, base);                                                   \
  }

NHL3ON3_STATE_HOOK(822DE988)
NHL3ON3_STATE_HOOK(822DED20)
NHL3ON3_STATE_HOOK(822DEBC8)
NHL3ON3_STATE_HOOK(822DEA48)
NHL3ON3_STATE_HOOK(822DE5F0)
NHL3ON3_STATE_HOOK(822DFB40)

// The two D3D functions that continue a device's command ring elsewhere: sub_822D1288(device)
// closes the current segment and sub_822D06D0(device, dwords) starts one with enough room. The
// first may call the second; a move is reported once, by the innermost.
namespace {
thread_local uint32_t t_reported_ring = 0;

uint32_t RingPointer(const uint8_t* base, uint32_t device) {  // last dword written
  return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48));
}

void ReportRingMove(const uint8_t* base, uint32_t device, uint32_t before) {
  const uint32_t after = RingPointer(base, device);
  if (after != before && after != t_reported_ring) {
    nhl3on3::native::OnRingSegment(base, device, before, after);
    t_reported_ring = after;
  }
}
}  // namespace

#define NHL3ON3_RING_HOOK(addr)                          \
  REX_EXTERN(__imp__sub_##addr);                         \
  REX_HOOK_RAW(sub_##addr) {                             \
    const uint32_t device = ctx.r3.u32;                  \
    const uint32_t before = RingPointer(base, device);   \
    t_reported_ring = 0;                                 \
    __imp__sub_##addr(ctx, base);                        \
    ReportRingMove(base, device, before);                \
  }
NHL3ON3_RING_HOOK(822D1288)
NHL3ON3_RING_HOOK(822D06D0)

NHL3ON3_D3D_HOOK(822C5230, kDraw5230)
// The core of D3DDevice_Clear: (device, x1, y1, x2, y2, color float4*, z in f1, surface info in r10;
// on the stack color info +84, depth control +92, mode control +108).
REX_EXTERN(__imp__sub_822D3A58);
REX_HOOK_RAW(sub_822D3A58) {
  const auto word = [&](uint32_t at) { return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + at)); };
  const uint32_t device = ctx.r3.u32, sp = ctx.r1.u32;
  nhl3on3::native::ClearCall call{};
  call.x1 = ctx.r4.s32, call.y1 = ctx.r5.s32, call.x2 = ctx.r6.s32, call.y2 = ctx.r7.s32;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t bits = word(ctx.r8.u32 + i * 4);
    std::memcpy(&call.rgba[i], &bits, 4);
  }
  call.z = float(ctx.f1.f64);
  call.surface = ctx.r10.u32;
  call.color_info = word(sp + 84), call.depth_control = word(sp + 92), call.mode = word(sp + 108);
  nhl3on3::native::FlushDraws(base, device);
  __imp__sub_822D3A58(ctx, base);
  nhl3on3::native::OnClear(base, device, call);
}
// D3DDevice_Resolve(device, flags, source rect, dest texture, ...)
REX_EXTERN(__imp__sub_822C6300);
REX_HOOK_RAW(sub_822C6300) {
  nhl3on3::native::FlushDraws(base, ctx.r3.u32);
  Note(kDraw6300, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  CaptureCall("sub_822C6300", uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
              ctx.r7.u32);
  CaptureDevice(base, ctx.r3.u32);
  const uint32_t device = ctx.r3.u32;
  const uint32_t ring_begin = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48));
  __imp__sub_822C6300(ctx, base);
  nhl3on3::native::OnRingDelta(base, device, ring_begin,
                               __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48)));
  nhl3on3::native::OnResolve(base, device);
}
// Begins a draw with vertex memory the caller fills: (device, prim, count, stride) -> memory.
REX_EXTERN(__imp__sub_822C87C8);
REX_HOOK_RAW(sub_822C87C8) {
  Note(kDraw87C8, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  CaptureCall("sub_822C87C8", uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
              ctx.r7.u32);
  CaptureDevice(base, ctx.r3.u32);
  nhl3on3::native::FlushDraws(base, ctx.r3.u32);
  const uint32_t device = ctx.r3.u32, prim = ctx.r4.u32, count = ctx.r5.u32, stride = ctx.r6.u32;
  const uint32_t ring_begin = RingPointer(base, device);
  __imp__sub_822C87C8(ctx, base);
  // Before the draw is queued: its packets also load the literal constants of its shaders.
  nhl3on3::native::OnRingDelta(base, device, ring_begin, RingPointer(base, device));
  nhl3on3::native::OnUserDraw(base, device, prim, count, stride, ctx.r3.u32);  // r3: vertex memory
}
// (device, prim, start vertex, vertex count)
REX_EXTERN(__imp__sub_822C8C70);
REX_HOOK_RAW(sub_822C8C70) {
  nhl3on3::native::FlushDraws(base, ctx.r3.u32);
  Note(kDraw8C70, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  CaptureCall("sub_822C8C70", uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
              ctx.r7.u32);
  CaptureDevice(base, ctx.r3.u32);
  const uint32_t device = ctx.r3.u32, prim = ctx.r4.u32, start = ctx.r5.u32, count = ctx.r6.u32;
  const uint32_t ring_begin = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48));
  __imp__sub_822C8C70(ctx, base);
  nhl3on3::native::OnRingDelta(base, device, ring_begin,
                               __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48)));
  nhl3on3::native::OnDrawVertices(base, device, prim, start, count);
}
// (device, prim, base vertex, start index, index count)
REX_EXTERN(__imp__sub_822C9060);
REX_HOOK_RAW(sub_822C9060) {
  nhl3on3::native::FlushDraws(base, ctx.r3.u32);
  Note(kDraw9060, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  CaptureCall("sub_822C9060", uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
              ctx.r7.u32);
  CaptureDevice(base, ctx.r3.u32);
  const uint32_t device = ctx.r3.u32, prim = ctx.r4.u32, base_vertex = ctx.r5.u32,
                 start_index = ctx.r6.u32, count = ctx.r7.u32;
  static const bool ring_debug = std::getenv("NHL3_RING_DEBUG") != nullptr;
  const uint32_t ring_begin = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48));
  uint32_t pre[4] = {};
  if (ring_debug) {
    for (int i = 0; i < 4; ++i) pre[i] = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48 + i * 4));
  }
  __imp__sub_822C9060(ctx, base);
  if (ring_debug) {
    static int logged = 0;
    uint32_t post[4];
    for (int i = 0; i < 4; ++i) post[i] = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48 + i * 4));
    const uint32_t vs = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 12696));
    if ((vs == 0x401A7A90 || vs == 0x40176850 || vs == 0x401887B0 || vs == 0x40197620) && logged++ < 40) {
      REXLOG_INFO("[ring] draw vs {:08X}: ptrs pre {:08X} {:08X} {:08X} {:08X} post {:08X} {:08X} {:08X} {:08X}",
                  vs, pre[0], pre[1], pre[2], pre[3], post[0], post[1], post[2], post[3]);
    }
  }
  nhl3on3::native::OnRingDelta(base, device, ring_begin,
                               __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + 48)));
  nhl3on3::native::OnDrawIndexed(base, device, prim, base_vertex, start_index, count);
}
NHL3ON3_D3D_HOOK(822C4008, kCand4008)
NHL3ON3_D3D_HOOK(822C4C10, kCand4C10)
NHL3ON3_D3D_HOOK(822C3E98, kCand3E98)
NHL3ON3_D3D_HOOK(822D0E10, kCandD0E10)
NHL3ON3_D3D_HOOK(822D95F8, kCandD95F8)
NHL3ON3_D3D_HOOK(822DDE80, kCandDDE80)

REX_EXTERN(__imp__sub_822D5328);
REX_HOOK_RAW(sub_822D5328) {
  const uint32_t device = ctx.r3.u32;
  Note(kSwap, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  __imp__sub_822D5328(ctx, base);
  nhl3on3::native::OnGuestSwap(base, device);
  EndFrame();
  CaptureFrameEnd(g_frames.load());
}
