// "3 PERIODS + OT" on CREATE SESSION (kNoScoreToWin in nhl3on3_settings.h).
// The arcade rules only end a match when a team has the goals to win; until
// then they add periods, up to 24. With no such score, the clock ends it: the
// team ahead after three periods wins, and a tie goes on until the next goal.
//
// sub_8239A9A0 says whether play goes on: 0 is the end of the match. Everything it is decided from is part of
// the simulation, so every console in an online match ends it at once.

#include <atomic>
#include <cstdint>

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>

#include "nhl3on3_settings.h"

namespace {

constexpr uint32_t kGame = 0x8314AE74;       // pointer to the match
constexpr uint32_t kGameRules = 26076;       // match: pointer to its rules
constexpr uint32_t kRulesScoreToWin = 68;    // s32, also sub_823F37D0
constexpr uint32_t kGameScores[2] = {18320, 21708};  // match: s16 goals of each team
constexpr uint32_t kClock = 0x8314CCF0;
constexpr uint32_t kClockSecondsLeft = 1676;  // u16
constexpr uint32_t kClockPeriod = 1682;       // s16, from 0
constexpr int kLastPeriod = 2;

uint32_t Load32(const uint8_t* base, uint32_t at) {
  const uint8_t* p = base + at;
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

int32_t Load16(const uint8_t* base, uint32_t at) {
  return int16_t(uint16_t(base[at] << 8 | base[at + 1]));
}

bool TimedMatchOver(const uint8_t* base) {
  const uint32_t game = Load32(base, kGame);
  const uint32_t rules = game ? Load32(base, game + kGameRules) : 0;
  if (!rules || int32_t(Load32(base, rules + kRulesScoreToWin)) != nhl3on3::kNoScoreToWin) {
    return false;
  }
  const int32_t first = Load16(base, game + kGameScores[0]), second = Load16(base, game + kGameScores[1]);
  const int32_t period = Load16(base, kClock + kClockPeriod);
  const int32_t seconds = uint16_t(Load16(base, kClock + kClockSecondsLeft));
  if (first == second || period < kLastPeriod || (period == kLastPeriod && seconds > 0)) {
    return false;
  }
  // Asked every frame until the next match begins.
  static std::atomic<int> logged{-1};
  const int result = period << 16 | (first & 0xFF) << 8 | (second & 0xFF);
  if (logged.exchange(result) != result) {
    REXLOG_INFO("[rules] match over {}-{} in period {} with {} s left", first, second, period + 1, seconds);
  }
  return true;
}

}  // namespace

REX_EXTERN(__imp__sub_8239A9A0);
REX_HOOK_RAW(sub_8239A9A0) {
  __imp__sub_8239A9A0(ctx, base);
  if (ctx.r3.s32 != 0 && TimedMatchOver(base)) {
    ctx.r3.u64 = 0;
  }
}
