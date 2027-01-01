// Single items on or off, as the host of a session chose on CREATE SESSION.
//
// sub_823FFAB0 picks the item that appears next, by chance and by what is
// already in effect. One that is off is picked again, which keeps the others
// as likely as they were. The chance comes from the simulation's own random
// numbers, and every console has the same list, so all of them pick alike.

#include <bit>
#include <cstdint>

#include <rex/ppc/hook.h>

#include "nhl3on3_settings.h"

REX_EXTERN(__imp__sub_823FFAB0);
REX_EXTERN(sub_8231B680);  // f1 = random, 0 to 1

// r3 = item system, r4 = team or -1. Returns the item, from 1.
REX_HOOK_RAW(sub_823FFAB0) {
  const uint32_t allowed = nhl3on3::SessionItems();
  const auto is_allowed = [&](uint32_t item) { return item >= 1 && item <= nhl3on3::kItemCount && (allowed >> (item - 1) & 1); };
  const PPCContext caller = ctx;
  __imp__sub_823FFAB0(ctx, base);
  if (allowed == nhl3on3::kAllItems || !allowed) {
    return;
  }
  constexpr int kTries = 32;
  for (int i = 0; i < kTries && !is_allowed(ctx.r3.u32); ++i) {
    ctx = caller;
    __imp__sub_823FFAB0(ctx, base);
  }
  if (is_allowed(ctx.r3.u32)) {
    return;
  }
  // The rules keep the rest from being picked now: any that is on.
  ctx = caller;
  sub_8231B680(ctx, base);
  const int count = std::popcount(allowed);
  int skip = int(ctx.f1.f64 * count);
  skip = skip < 0 ? 0 : skip >= count ? count - 1 : skip;
  uint32_t item = 1;
  while (!is_allowed(item) || skip-- > 0) {
    ++item;
  }
  ctx.r3.u64 = item;
}
