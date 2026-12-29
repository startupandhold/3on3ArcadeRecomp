// Fixes a deadlock of the game's own that froze it for good as a match starts.
//
// The game thread hands jobs to three worker threads (sub_82B691D8). At the
// limit, sub_82B39B58 waits for one to finish, and holds the queue's critical
// section all the while. But a worker's first job of this kind takes the same
// critical section, to register the allocator it makes for its thread
// (sub_82B5AD90). When the limit is reached before a worker has done that,
// neither ever goes on. A busy machine is enough: with every core loaded, all
// four consoles tried hung at their first match start, and none of eight since.
//
// Here the wait lets go of the critical section between looks.

#include <chrono>
#include <cstdint>
#include <thread>

#include <rex/ppc/hook.h>

#include "nhl3on3_guest.h"

REX_EXTERN(__imp__RtlEnterCriticalSection);
REX_EXTERN(__imp__RtlLeaveCriticalSection);
REX_EXTERN(sub_82B01BB0);
REX_EXTERN(sub_82B12710);
REX_EXTERN(sub_82B39948);

namespace {

uint32_t Load(const uint8_t* base, uint32_t address) {
  return __builtin_bswap32(*reinterpret_cast<const volatile uint32_t*>(base + address));
}

void Store(uint8_t* base, uint32_t address, uint32_t value) {
  *reinterpret_cast<volatile uint32_t*>(base + address) = __builtin_bswap32(value);
}

}  // namespace

// (queue): critical section at +8, the most jobs at +76, and the vector of
// pending jobs' begin and end at +80 and +84.
REX_HOOK_RAW(sub_82B39B58) {
  const PPCContext caller = ctx;
  const uint32_t queue = ctx.r3.u32;
  const auto call = [&](auto* function, uint32_t argument) {
    ctx.r3.u64 = argument;
    function(ctx, base);
    return ctx.r3.u32;
  };
  ctx.r1.u64 = caller.r1.u32 - 128;  // a frame, as the original has
  Store(base, ctx.r1.u32, caller.r1.u32);
  for (int looks = 0;; ++looks) {
    call(__imp__RtlEnterCriticalSection, queue + 8);
    for (uint32_t i = 0; i < (Load(base, queue + 84) - Load(base, queue + 80)) / 4;) {
      const uint32_t slot = Load(base, queue + 80) + i * 4;
      const uint32_t job = Load(base, slot);
      if (!(call(sub_82B01BB0, job) & 0xFF)) {
        ++i;
        continue;
      }
      // Finished: the last one takes its place.
      const uint32_t last = Load(base, queue + 84) - 4;
      Store(base, slot, Load(base, last));
      Store(base, queue + 84, last);
      call(sub_82B12710, job);
      call(sub_82B39948, job);
    }
    const uint32_t pending = (Load(base, queue + 84) - Load(base, queue + 80)) / 4;
    const bool room = pending < Load(base, queue + 76);
    call(__imp__RtlLeaveCriticalSection, queue + 8);
    if (room) {
      break;
    }
    if (looks < 64) {
      std::this_thread::yield();
    } else {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }
  ctx = caller;
}
