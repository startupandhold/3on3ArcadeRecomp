// Traces the lockstep input stream (DirtySDK NetGameDist) of an online match.
//
// The dist object keeps 64-entry input rings and, in multi mode, exchanges
// frames holding one input blob per slot:
//   +1124 local slot index    +1128 slot count    +1136 multi mode flag
//   +1068 frames consumed     +2360 last local packet (type byte + data)
// sub_827582E8(dist, data, length)               local input, single buffer
// sub_82758F40(dist, types, datas, lengths, n)   local input, per-slot arrays
// sub_82758BE8(dist, types, datas, lengths)      next frame, per-slot arrays;
//                                                returns the frame number
// Slot types: 0/2/3 carry data, 1 means "unchanged" (no data).

#include <format>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>


#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>

#include "nhl3on3_lockstep_relay.h"
#include "nhl3on3_team_lobby.h"
#include "nhl3on3_config.h"
#include "nhl3on3_settings.h"

namespace relay = nhl3on3::lockstep_relay;

bool Nhl3on3RankedSearch();
int Nhl3on3GameConsoles();
bool Nhl3on3TunnelActive();
uint32_t Nhl3on3TunnelServerVersion();

extern "C" {
REX_FUNC(__imp__sub_827582E8);
REX_FUNC(__imp__sub_82758F40);
REX_FUNC(__imp__sub_82758BE8);
REX_FUNC(__imp__sub_82519D08);
}

namespace {

constexpr int kMaxSlots = 12;

// Side of this console's (first) player in the match's own numbering: 0 home
// (red), 1 away (blue), -1 not in an online match. The lobby counts the other
// way round.
std::atomic<int> g_local_side{-1};
// Dist of a new 1v1 match, until the roster shows which side this console is.
std::atomic<uint32_t> g_pair_dist{0};

uint32_t Load32(const uint8_t* base, uint32_t address) {
  const uint8_t* p = base + address;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

void Store32(uint8_t* base, uint32_t address, uint32_t value) {
  uint8_t* p = base + address;
  p[0] = uint8_t(value >> 24);
  p[1] = uint8_t(value >> 16);
  p[2] = uint8_t(value >> 8);
  p[3] = uint8_t(value);
}

std::string Hex(const uint8_t* base, uint32_t address, uint32_t length) {
  const uint32_t shown = std::min<uint32_t>(length, uint32_t(NHL3_CFG(dist_trace_bytes)));
  std::string out;
  for (uint32_t i = 0; i < shown; ++i) {
    std::format_to(std::back_inserter(out), "{:02X}", base[address + i]);
  }
  if (shown < length) {
    out += "..";
  }
  return out;
}

int SlotCount(const uint8_t* base, uint32_t dist) {
  const int count = int(Load32(base, dist + 1128));
  return count < 1 ? 1 : count > kMaxSlots ? kMaxSlots : count;
}

void LogMode(const uint8_t* base, uint32_t dist) {
  static std::mutex mutex;
  static std::unordered_set<uint64_t> seen;
  const uint32_t local = Load32(base, dist + 1124);
  const uint32_t slots = Load32(base, dist + 1128);
  const uint32_t multi = Load32(base, dist + 1136);
  const uint64_t key = (uint64_t(dist) << 32) ^ (uint64_t(local) << 16) ^ (slots << 1) ^ !!multi;
  std::lock_guard lock(mutex);
  if (seen.insert(key).second) {
    REXLOG_INFO("[dist] {:08X} mode: local slot {} of {} slots, multi {:X}", dist, local, slots,
                multi);
  }
}

bool ShouldLog(uint32_t frame) {
  const int every = NHL3_CFG(dist_trace);
  return every > 0 && frame % uint32_t(every) == 0;
}

}  // namespace

// Match start: (module slot, peer dist, mode). Builds the game's one
// NETWORK::DistModule around the first peer's dist (mode 3 selects the 12-slot
// multi module); later peers find the slot taken and are ignored.
// The game always picks the 2-console mode 6; a team play match with 3 or
// more consoles in the session (session+224) needs mode 3 instead.
REX_HOOK_RAW(sub_82519D08) {
  const uint32_t slot = ctx.r3.u32, dist = ctx.r4.u32;
  const uint32_t game_mode = ctx.r5.u32;
  const uint32_t session = Load32(base, 0x8317A710);
  const int32_t consoles =
      std::max<int32_t>(session ? int8_t(base[session + 224]) : 0, Nhl3on3GameConsoles());
  int32_t forced = NHL3_CFG(dist_mode);
  if (forced <= 0 && NHL3_CFG(team_play) >= 3 && !Nhl3on3RankedSearch() && consoles >= 3) {
    forced = 3;
  }
  if (forced > 0) {
    ctx.r5.u32 = uint32_t(forced);
    Store32(base, 0x82FB600C, uint32_t(forced));
  }
  const uint32_t mode = ctx.r5.u32;
  nhl3on3::ApplyMatchSettings(ctx, base);
  REXLOG_INFO("[settings] match starts with period length {}, items {} ({:02X}), score to win {}",
              nhl3on3::ReadGameSetting(ctx, base, nhl3on3::kPeriodLengthSetting, -1),
              nhl3on3::ReadGameSetting(ctx, base, nhl3on3::kPowerUpsSetting, -1), nhl3on3::SessionItems(),
              nhl3on3::ReadGameSetting(ctx, base, nhl3on3::kScoreToWinSetting, -1));
  const uint32_t existing = slot ? Load32(base, slot) : 0;
  __imp__sub_82519D08(ctx, base);
  if (!existing && mode != 3 && consoles == 2) {
    g_pair_dist.store(dist);
  }
  if (!existing) {
    REXLOG_INFO("[dist] team play: {} consoles (session {}, lobby {}), ranked {}, lockstep "
                "mode {} -> {}",
                consoles, session ? int8_t(base[session + 224]) : -1, Nhl3on3GameConsoles(),
                Nhl3on3RankedSearch(), int32_t(game_mode), int32_t(mode));
  }
  if (NHL3_CFG(dist_trace) > 0 || NHL3_CFG(dist_mode) > 0) {
    const uint32_t users = Load32(base, 0x8317D498);
    REXLOG_INFO("[dist] module for dist {:08X} mode {} (game chose {}, settings {:02X} {:02X} "
                "{:02X}, users+168 {}): {}; dist slot {} of {} multi {:X}",
                dist, int32_t(mode), int32_t(game_mode), base[0x82FB6008], base[0x82FB6009],
                base[0x82FB600A], users ? int32_t(Load32(base, users + 168)) : -1,
                existing ? std::format("ignored, module {:08X} exists", existing)
                         : std::format("created {:08X}", slot ? Load32(base, slot) : 0),
                int32_t(Load32(base, dist + 1124)), int32_t(Load32(base, dist + 1128)),
                Load32(base, dist + 1136));
  }
}

std::string Nhl3on3GuestBacktrace(const PPCContext& ctx, const uint8_t* base);

namespace {

// The current game mode object (*0x8317D494) runs a small state machine:
// +64 current, +68 requested, +72 previous. Any non-zero state during an
// online match makes the flow post substate 11 ("opponent has left").
std::array<uint32_t, 2> GameModeState(const uint8_t* base) {
  const uint32_t mode = Load32(base, 0x8317D494);
  if (!mode) {
    return {~0u, ~0u};
  }
  return {Load32(base, mode + 64), Load32(base, mode + 68)};
}

void TraceGameModeState(const char* name, const PPCContext& entry, const uint8_t* base,
                        const std::array<uint32_t, 2>& before) {
  const auto after = GameModeState(base);
  if (after == before || after[0] == ~0u || before[0] == ~0u) {
    return;
  }
  REXLOG_INFO("[mode] {} changed game mode state {}/{} -> {}/{} (current/requested); "
              "called from {:08X}",
              name, int32_t(before[0]), int32_t(before[1]), int32_t(after[0]), int32_t(after[1]),
              uint32_t(entry.lr));
}

}  // namespace

#define GAME_MODE_STATE_WRITER(name)                                           \
  extern "C" REX_FUNC(__imp__##name);                                          \
  REX_HOOK_RAW(name) {                                                  \
    if (NHL3_CFG(dist_trace) <= 0) {                                        \
      __imp__##name(ctx, base);                                                \
      return;                                                                  \
    }                                                                          \
    const PPCContext entry = ctx;                                              \
    const auto before = GameModeState(base);                                   \
    __imp__##name(ctx, base);                                                  \
    TraceGameModeState(#name, entry, base, before);                            \
  }

namespace {

bool IsGuestStack(uint32_t address) {
  return address >= 0x70000000 && address < 0x80000000;
}

// Logs a NetGameDist call whenever its arguments, result or pointed-to outputs
// differ from the previous call on the same object (at most 40 lines each).
void TraceDistCall(const char* name, const uint8_t* base, uint32_t self, uint32_t r4,
                   uint32_t r5, uint32_t r6, uint32_t result) {
  static std::mutex mutex;
  static std::unordered_map<uint64_t, std::pair<std::array<uint32_t, 6>, int>> last;
  const uint32_t out4 = IsGuestStack(r4) ? Load32(base, r4) : 0;
  const uint32_t out5 = IsGuestStack(r5) ? Load32(base, r5) : 0;
  const std::array<uint32_t, 6> now{r4, r5, r6, result, out4, out5};
  const uint64_t key = (uint64_t(self) << 32) ^ std::hash<std::string_view>{}(name);
  std::lock_guard lock(mutex);
  auto& [seen, count] = last[key];
  if (seen == now || count >= 40) {
    return;
  }
  seen = now;
  ++count;
  REXLOG_INFO("[dist] {}({:08X}, {:08X}, {:08X}, {:08X}) -> {:08X}{}", name, self, r4, r5, r6,
              result,
              IsGuestStack(r4) || IsGuestStack(r5)
                  ? std::format("  [r4]={:08X} [r5]={:08X}", out4, out5)
                  : std::string());
}

}  // namespace

#define DIST_CALL(name)                                                        \
  extern "C" REX_FUNC(__imp__##name);                                          \
  REX_HOOK_RAW(name) {                                                  \
    const uint32_t self = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32,        \
                   r6 = ctx.r6.u32;                                            \
    __imp__##name(ctx, base);                                                  \
    if (NHL3_CFG(dist_trace) > 0) {                                         \
      TraceDistCall(#name, base, self, r4, r5, r6, ctx.r3.u32);                \
    }                                                                          \
  }

DIST_CALL(sub_82757E48)
DIST_CALL(sub_82757EC0)
DIST_CALL(sub_82757FC8)
DIST_CALL(sub_82758058)
DIST_CALL(sub_82758098)
DIST_CALL(sub_827580B8)
// Dist destroy (owner, dist); logged with who tore the match down.
REX_EXTERN(__imp__sub_82758228);
REX_HOOK_RAW(sub_82758228) {
  REXLOG_INFO("[dist] destroy dist {:08X} (owner {:08X}); backtrace: {}", ctx.r4.u32,
              ctx.r3.u32, Nhl3on3GuestBacktrace(ctx, base));
  relay::OnDistDestroyed(ctx.r3.u32);
  g_pair_dist.store(0);
  g_local_side.store(-1);
  __imp__sub_82758228(ctx, base);
}

// Multi setup (dist, local slot, slot count).
REX_EXTERN(__imp__sub_827582D8);
REX_HOOK_RAW(sub_827582D8) {
  const uint32_t self = ctx.r3.u32, slot = ctx.r4.u32, count = ctx.r5.u32;
  __imp__sub_827582D8(ctx, base);
  if (NHL3_CFG(dist_trace) > 0) {
    TraceDistCall("sub_827582D8", base, self, slot, count, 0, ctx.r3.u32);
  }
  relay::OnMultiSetup(self, slot, count);
}

// The dist's input rate in ms (NetGameDistInputRate); 0 until the game sets it.
constexpr uint32_t kDistInputRate = 1080;

// Send window (dist, int* wait ms, int* queued); the game sends when wait <= 0.
REX_EXTERN(__imp__sub_827591B0);
REX_HOOK_RAW(sub_827591B0) {
  const uint32_t self = ctx.r3.u32, wait = ctx.r4.u32, queued = ctx.r5.u32;
  if (relay::Carries(self)) {
    uint32_t ready = 0;
    const int32_t ms = relay::SendWait(self, Load32(base, self + kDistInputRate), ready);
    if (wait) {
      Store32(base, wait, uint32_t(ms));
    }
    if (queued) {
      Store32(base, queued, ready);
    }
    relay::DeliverMessages(ctx, base);
    ctx.r3.u64 = uint32_t(ms);
    return;
  }
  __imp__sub_827591B0(ctx, base);
  if (NHL3_CFG(dist_trace) > 0) {
    TraceDistCall("sub_827591B0", base, self, wait, queued, 0, ctx.r3.u32);
  }
}

DIST_CALL(sub_82758338)
DIST_CALL(sub_82758348)  // multi reset
DIST_CALL(sub_82758370)

// Dist update: pumps the link, where stream messages are normally received.
REX_EXTERN(__imp__sub_827586A0);
REX_HOOK_RAW(sub_827586A0) {
  const uint32_t self = ctx.r3.u32;
  const PPCContext entry = ctx;
  __imp__sub_827586A0(ctx, base);
  if (relay::Carries(self)) {
    relay::DeliverMessages(entry, base);
  }
  if (NHL3_CFG(dist_trace) > 0) {
    TraceDistCall("sub_827586A0", base, self, entry.r4.u32, entry.r5.u32, entry.r6.u32,
                  ctx.r3.u32);
  }
}

// Match module control message send (module, {u32 type, u32 length, data*}):
// "gamedata" + type + payload on the dist's 'osdk' stream. Returns 2 if sent.
REX_EXTERN(__imp__sub_82512398);
REX_HOOK_RAW(sub_82512398) {
  const uint32_t module = ctx.r3.u32, message = ctx.r4.u32;
  const uint32_t dist = module ? Load32(base, module + 4) : 0;
  if (message && relay::CarriesMessages(dist)) {
    ctx.r3.u64 = uint32_t(relay::SendControl(base, dist, uint8_t(Load32(base, message)),
                                             Load32(base, message + 8),
                                             Load32(base, message + 4)));
    return;
  }
  __imp__sub_82512398(ctx, base);
}
DIST_CALL(sub_82758A18)
DIST_CALL(sub_82758A78)
DIST_CALL(sub_82758AF8)
DIST_CALL(sub_82758B00)
DIST_CALL(sub_82758B10)
DIST_CALL(sub_82759460)
// Match start: arms the input poll (*0x8317A724 +8) through the network game
// object at +8, which must exist.
REX_EXTERN(__imp__sub_8251B280);
REX_HOOK_RAW(sub_8251B280) {
  const uint32_t self = ctx.r3.u32;
  if (NHL3_CFG(dist_trace) > 0 && self) {
    REXLOG_INFO("[dist] match start: net {:08X} game {:08X} +16 {:08X}", self,
                Load32(base, self + 8), Load32(base, self + 16));
  }
  __imp__sub_8251B280(ctx, base);
  if (NHL3_CFG(dist_trace) > 0) {
    const uint32_t poll = Load32(base, 0x8317A724);
    REXLOG_INFO("[dist] match start done: input poll {:08X} armed {}", poll,
                poll ? base[poll + 8] : 0);
  }
}

namespace {

// The network game object (*0x8317A720 +8) +68: set when lockstep is given up
// and the match falls back to a local timer instead of the dist module.
uint8_t LockstepFallback(const uint8_t* base) {
  const uint32_t net = Load32(base, 0x8317A720);
  const uint32_t game = net ? Load32(base, net + 8) : 0;
  return game ? base[game + 68] : 0xFF;
}

}  // namespace

#define LOCKSTEP_FALLBACK_WRITER(name)                                         \
  extern "C" REX_FUNC(__imp__##name);                                          \
  REX_HOOK_RAW(name) {                                                  \
    if (NHL3_CFG(dist_trace) <= 0) {                                        \
      __imp__##name(ctx, base);                                                \
      return;                                                                  \
    }                                                                          \
    const PPCContext entry = ctx;                                              \
    const uint8_t before = LockstepFallback(base);                             \
    __imp__##name(ctx, base);                                                  \
    const uint8_t after = LockstepFallback(base);                              \
    if (after != before) {                                                     \
      REXLOG_INFO("[dist] {} changed lockstep fallback {} -> {}; backtrace: {}", \
                  #name, before, after, Nhl3on3GuestBacktrace(entry, base));   \
    }                                                                          \
  }

LOCKSTEP_FALLBACK_WRITER(sub_82517B70)
LOCKSTEP_FALLBACK_WRITER(sub_8251E890)
LOCKSTEP_FALLBACK_WRITER(sub_825139E8)
LOCKSTEP_FALLBACK_WRITER(sub_8251FA30)
LOCKSTEP_FALLBACK_WRITER(sub_8251D8C8)
LOCKSTEP_FALLBACK_WRITER(sub_8251F068)

namespace {

// Network manager match setup status (*0x8317A720 +28); 9 = failed, which
// creates the network game in local-timer fallback mode.
uint32_t NetSetupStatus(const uint8_t* base) {
  const uint32_t net = Load32(base, 0x8317A720);
  return net ? Load32(base, net + 28) : ~0u;
}

}  // namespace

#define NET_SETUP_STATUS_WRITER(name)                                          \
  extern "C" REX_FUNC(__imp__##name);                                          \
  REX_HOOK_RAW(name) {                                                  \
    if (NHL3_CFG(dist_trace) <= 0) {                                        \
      __imp__##name(ctx, base);                                                \
      return;                                                                  \
    }                                                                          \
    const PPCContext entry = ctx;                                              \
    const uint32_t before = NetSetupStatus(base);                              \
    __imp__##name(ctx, base);                                                  \
    const uint32_t after = NetSetupStatus(base);                               \
    if (after != before) {                                                     \
      REXLOG_INFO("[dist] {} changed net setup status {} -> {}; backtrace: {}", \
                  #name, int32_t(before), int32_t(after),                      \
                  Nhl3on3GuestBacktrace(entry, base));                         \
    }                                                                          \
  }

// Ready barrier: waits until barrier+8 (ready peers) reaches r4 (players - 1).
// barrier+4 points at a 12-slot per-peer table; session+8 is the link module.
// A created session leaves the Xbox member count (session+224) at 0, so the
// caller passes -1. The count never equals that, the 15s wait fails, and net
// setup status is set to 9, which runs the sim locally and then reports that
// the opponent left. The lobby console count is the number of peers to wait for.
REX_EXTERN(__imp__sub_8251CDF0);
REX_HOOK_RAW(sub_8251CDF0) {
  relay::DeliverMessages(ctx, base);
  const int32_t consoles = Nhl3on3GameConsoles();
  if (ctx.r4.s32 < 0 && consoles >= 2) {
    static bool announced = false;
    if (!announced) {
      announced = true;
      REXLOG_INFO("[dist] ready barrier target {} -> {} ({} consoles in the lobby)", ctx.r4.s32,
                  consoles - 1, consoles);
    }
    ctx.r4.s64 = uint32_t(consoles - 1);
  }
  if (Nhl3on3TunnelActive() && Nhl3on3TunnelServerVersion() >= 4) {
    // Wait for slow machines: the server says when one is really gone, and
    // those no longer count.
    constexpr uint32_t kSlowestLoad = 90000;
    ctx.r5.u64 = std::max(ctx.r5.u32, kSlowestLoad);
    if (const int gone = relay::GoneConsoles(); gone && ctx.r4.s32 > 0) {
      const int32_t ready = int32_t(Load32(base, ctx.r3.u32 + 8));
      ctx.r4.s64 = std::max(ctx.r4.s32 - gone, 1);
      if (ready > ctx.r4.s32) {
        ctx.r4.s64 = ready;  // one that was ready has left since
      }
    }
  }
  if (NHL3_CFG(dist_trace) <= 0) {
    __imp__sub_8251CDF0(ctx, base);
    return;
  }
  const uint32_t barrier = ctx.r3.u32;
  const int32_t target = ctx.r4.s32;
  __imp__sub_8251CDF0(ctx, base);
  const uint32_t session = Load32(base, 0x8317A710);
  const uint32_t module = session ? Load32(base, session + 8) : 0;
  const uint32_t table = Load32(base, barrier + 4);
  std::string slots;
  for (int i = 0; table && i < 12; ++i) {
    slots += std::format("{}{:X}", i ? " " : "", Load32(base, table + i * 4));
  }
  const std::string state = std::format(
      "count {} target {} result {} players {} link {:08X} connected {} slots [{}]",
      int32_t(Load32(base, barrier + 8)), target, ctx.r3.s32,
      session ? int8_t(base[session + 224]) : -1, module,
      module ? base[module + 12] : 0xFF, slots);
  static std::string last;
  if (state != last) {
    last = state;
    REXLOG_INFO("[dist] ready barrier {:08X}: {}", barrier, state);
  }
}

namespace {

void LogOnChangeKeyed(const char* what, uint64_t key, const std::string& text) {
  static std::mutex mutex;
  static std::unordered_map<uint64_t, std::string> last;
  std::lock_guard lock(mutex);
  auto& seen = last[key ^ std::hash<std::string_view>{}(what)];
  if (seen != text) {
    seen = text;
    REXLOG_INFO("[dist] {} {}", what, text);
  }
}

}  // namespace

// Queues a control message (queue, {u32 type, u32 length, data*}).
REX_EXTERN(__imp__sub_8251CBA8);
REX_HOOK_RAW(sub_8251CBA8) {
  const uint32_t message = ctx.r4.u32;
  if (NHL3_CFG(dist_trace) > 0 && message) {
    const uint32_t length = Load32(base, message + 4), data = Load32(base, message + 8);
    REXLOG_INFO("[dist] queue message type {} len {} {}", int32_t(Load32(base, message)),
                length, data ? Hex(base, data, length) : "-");
  }
  __imp__sub_8251CBA8(ctx, base);
}

// Sends one queued control message (module, message); 2 = sent.
REX_EXTERN(__imp__sub_82514FE8);
REX_HOOK_RAW(sub_82514FE8) {
  const uint32_t message = ctx.r4.u32;
  const uint32_t type = message ? Load32(base, message) : ~0u;
  __imp__sub_82514FE8(ctx, base);
  if (NHL3_CFG(dist_trace) > 0) {
    LogOnChangeKeyed("send queued message", 0,
                     std::format("type {} -> {}", int32_t(type), int32_t(ctx.r3.u32)));
  }
}

namespace {

// Match mode global (+4: 3 = EASHL multi-console) and the session member
// attribute keys the roster step uses: side, lineup slot, pad.
constexpr uint32_t kMatchMode = 0x82FB6008;
constexpr uint32_t kSideKey = 0x82FB559C;
constexpr uint32_t kLineupKey = 0x82FB55A4;
constexpr uint32_t kPadKey = 0x82FB55A8;
// 'P' value the team play roster step gives a side's goalie. The entry step
// (sub_825190B8) maps P through sub_82512D88 to a position (1 C, 2 LW, 3 RW,
// else none), so the value is swapped for none there and the entry built
// next gets the goalie position.
constexpr uint32_t kGoaliePad = 7;
thread_local bool g_next_entry_goalie = false;

// Mode 3 expects each member's side to come from lobby team selection, which
// team play skips; the roster step then waits on it until it times out.
// Members are visited in session order on every console, so each gets the
// side picked for that session index on Select Sides (nhl3on3_team_lobby),
// set just before the step writes its pad.
// The step's lineup slot (side 0 even, side 1 odd) is derived from a lobby
// index only the local member has, so consoles disagree on who plays which
// skater; it is replaced with the member's rank on its side.
// Each member's position lock comes from a lobby record lookup that only
// finds the local member, and is then mapped through a six-skater table
// (lock k -> pad 7 - k) where gameplay (sub_825190B8) only honours pads 1..3
// as the raw lock. The pad is written as the lock shared on Starting
// Lineups instead, which the step first waits for.
struct SideAssign {
  bool active = false;
  uint32_t next = 0;
  uint32_t member = 0, lineup = 0;  // the member whose pad was just written
};
SideAssign g_side_assign;

constexpr auto kLockWait = std::chrono::seconds(3);
std::chrono::steady_clock::time_point g_lock_wait_start{};
bool g_lock_waiting = false;

}  // namespace

// Mode setup roster step (status +16); true once every session member is known.
REX_EXTERN(__imp__sub_8251D0D0);
REX_HOOK_RAW(sub_8251D0D0) {
  const uint32_t self = ctx.r3.u32;
  const uint8_t sent_before = base[self + 4];
  g_side_assign = {};
  g_side_assign.active =
      !sent_before && NHL3_CFG(team_play) >= 3 && Load32(base, kMatchMode + 4) == 3;
  if (g_side_assign.active) {
    const auto now = std::chrono::steady_clock::now();
    if (!g_lock_waiting) {
      g_lock_waiting = true;
      g_lock_wait_start = now;
    }
    if (!nhl3on3::team_lobby::PositionsReady(ctx, base)) {
      if (now - g_lock_wait_start < kLockWait) {
        g_side_assign.active = false;
        ctx.r3.u64 = 0;
        return;
      }
      LogOnChangeKeyed("roster step", self ^ 1,
                       "team play: position locks missing, unknown ones are none");
    }
  }
  __imp__sub_8251D0D0(ctx, base);
  if (g_side_assign.active) {
    g_lock_waiting = false;
    nhl3on3::team_lobby::ClearPositions();
  }
  g_side_assign.active = false;
  if (NHL3_CFG(dist_trace) > 0) {
    LogOnChangeKeyed("roster step", self,
                     std::format("{:08X}: sent {} -> {}, done {}", self, sent_before,
                                 base[self + 4], ctx.r3.u32 & 0xFF));
  }
}

// Member attribute change notice (member, key, value), virtual 52 of the
// member: posts the key on the "ctrl" channel of the service the root object
// (*0x83216B34) returns from its virtual 148. Arcade never creates that
// service, so the mode 3 roster step's 'L'/'P' attribute sets would read
// through null; the notice is dropped instead.
REX_EXTERN(__imp__sub_82AD0A80);
REX_HOOK_RAW(sub_82AD0A80) {
  const uint32_t root = Load32(base, 0x83216B34);
  uint32_t service = 0;
  if (root) {
    if (PPCFunc* get = rex::ppc::ResolveFunction(
            Load32(base, Load32(base, root) + 148))) {
      PPCContext call = ctx;
      call.r3.u64 = root;
      get(call, base);
      service = call.r3.u32;
    }
  }
  if (!service) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
      REXLOG_INFO("[dist] member attribute '{}' notice dropped: no ctrl service",
                  ctx.r4.u32 ? reinterpret_cast<const char*>(base + ctx.r4.u32) : "");
    }
    return;
  }
  __imp__sub_82AD0A80(ctx, base);
}

// Roster lookup (roster, member id, -1) -> index or -1.
REX_EXTERN(__imp__sub_82512C20);
REX_HOOK_RAW(sub_82512C20) {
  const uint32_t self = ctx.r3.u32, id = ctx.r4.u32, extra = ctx.r5.u32;
  __imp__sub_82512C20(ctx, base);
  if (NHL3_CFG(dist_trace) > 0) {
    const uint32_t vtable = id ? Load32(base, id) : 0;
    const uint32_t key = Load32(base, 0x82FB559C);
    std::string key_name;
    for (uint32_t i = 0; key && i < 32 && base[key + i]; ++i) {
      key_name += char(base[key + i]);
    }
    LogOnChangeKeyed("roster lookup", (uint64_t(self) << 32) ^ id ^ (uint64_t(extra) << 20),
                     std::format("{:08X} member {:08X} '{}' (default {}) -> {}; member vtable "
                                 "{:08X} get {:08X} set {:08X}",
                                 self, id, key_name, int32_t(extra), int32_t(ctx.r3.u32), vtable,
                                 vtable ? Load32(base, vtable + 4) : 0,
                                 vtable ? Load32(base, vtable + 52) : 0));
  }
}

namespace {

constexpr uint32_t kSessionMemberVtable = 0x821DED80;

std::string GuestString(const uint8_t* base, uint32_t address) {
  std::string text;
  for (uint32_t i = 0; address && i < 32 && base[address + i]; ++i) {
    text += char(base[address + i]);
  }
  return text;
}

}  // namespace

// Session member attribute get (member, key, default) -> value.
REX_EXTERN(__imp__sub_82B80738);
REX_HOOK_RAW(sub_82B80738) {
  const uint32_t self = ctx.r3.u32, key = ctx.r4.u32, fallback = ctx.r5.u32;
  __imp__sub_82B80738(ctx, base);
  if (NHL3_CFG(dist_trace) > 0 && self && Load32(base, self) == kSessionMemberVtable) {
    LogOnChangeKeyed("member get", (uint64_t(self) << 32) ^ key ^ (uint64_t(fallback) << 16),
                     std::format("{:08X} '{}' ({:08X}, default {}) -> {}", self,
                                 GuestString(base, key), key, int32_t(fallback),
                                 int32_t(ctx.r3.u32)));
  }
}

// Session member attribute set (member, key, value).
REX_EXTERN(__imp__sub_82B80820);
REX_HOOK_RAW(sub_82B80820) {
  const uint32_t self = ctx.r3.u32, key = ctx.r4.u32, value = ctx.r5.u32;
  SideAssign& assign = g_side_assign;
  if (assign.active && key && key == Load32(base, kPadKey)) {
    const uint32_t index = assign.next++;
    const uint32_t side = nhl3on3::team_lobby::SideOf(index);
    const int lock = nhl3on3::team_lobby::LockOf(index);
    assign.member = self;
    assign.lineup = nhl3on3::team_lobby::LineupOf(index);
    if (lock >= 0) {
      ctx.r5.u64 = uint32_t(lock);
    }
    if (nhl3on3::team_lobby::IsGoalie(index)) {
      ctx.r5.u64 = kGoaliePad;
    }
    REXLOG_INFO("[dist] team play: member {:08X} (#{}) on side {}, lineup {}, position {} "
                "(stock {})",
                self, assign.next - 1, side, assign.lineup, ctx.r5.s32, int32_t(value));
    PPCContext set = ctx;
    set.r4.u64 = Load32(base, kSideKey);
    set.r5.u64 = side;
    __imp__sub_82B80820(set, base);
  } else if (assign.active && key && key == Load32(base, kLineupKey) && self == assign.member) {
    ctx.r5.u64 = assign.lineup;
  }
  if (NHL3_CFG(dist_trace) > 0 && self && Load32(base, self) == kSessionMemberVtable) {
    LogOnChangeKeyed("member set", (uint64_t(self) << 32) ^ key,
                     std::format("{:08X} owner {:08X} '{}' = {}; backtrace: {}", self,
                                 Load32(base, self + 8), GuestString(base, key), int32_t(value),
                                 Nhl3on3GuestBacktrace(ctx, base)));
  }
  __imp__sub_82B80820(ctx, base);
}

int Nhl3on3LocalSide() { return g_local_side.load(); }

// Player entry builder (table, side, r5, r6, position, name, flag): appends a
// 60-byte entry (position at +48) to the 12-slot user table at 0x82FB6014,
// whose count is at +48. Positions follow the game's name table at
// 0x82066C74: G 0, LD 1, RD 2, LW 3, C 4, RW 5; arcade locks give C 4,
// "LW" 1 and "RW" 2, and -1 is no lock. Each console adds its own players
// first, so entry order differs between consoles; the side does not.
REX_EXTERN(__imp__sub_82513E98);
REX_HOOK_RAW(sub_82513E98) {
  const uint32_t table = ctx.r3.u32;
  const uint32_t index = Load32(base, table + 48);
  const int32_t stock = ctx.r7.s32;
  // r5 is the controller of a local player, -1 for the others'.
  if (index == 0) {
    g_local_side.store(-1);
  }
  if (ctx.r5.s32 >= 0 && g_local_side.load() < 0) {
    g_local_side.store(ctx.r4.s32);
    if (const uint32_t dist = g_pair_dist.exchange(0)) {
      relay::OnPairSetup(dist, ctx.r4.u32);
    }
  }
  if (g_next_entry_goalie) {
    g_next_entry_goalie = false;
    ctx.r7.u64 = 0;
  }
  REXLOG_INFO("[roster] entry #{}: side {}, r5 {}, r6 {}, position {}{}, name {:08X}, flag {}",
              index, ctx.r4.s32, ctx.r5.s32, ctx.r6.s32, ctx.r7.s32,
              ctx.r7.s32 != stock ? std::format(" (goalie, stock {})", stock) : "",
              ctx.r8.u32, ctx.r9.u32 & 0xFF);
  __imp__sub_82513E98(ctx, base);
}

// Member 'P' attribute (roster, member, default) -> value; see kGoaliePad.
REX_EXTERN(__imp__sub_82512D88);
REX_HOOK_RAW(sub_82512D88) {
  constexpr uint32_t kEntryStepStart = 0x825190B8, kEntryStepEnd = 0x825191C0;
  const uint32_t lr = uint32_t(ctx.lr);
  __imp__sub_82512D88(ctx, base);
  if (ctx.r3.u32 == kGoaliePad) {
    ctx.r3.u64 = 0;
    if (lr >= kEntryStepStart && lr < kEntryStepEnd) {
      g_next_entry_goalie = true;
    }
  }
}

// Be-A-Pro cameras. The camera mode setters (sub_8250F0B0, sub_8250F328,
// sub_8250F8A8) switch to Be-A-Pro mode when sub_823FAED8(5) or sub_8250E110()
// is true, which a human goalie makes so, and then pick camera 8, 9 or 10
// (sub_8250F018 chooses between them). Those are placed for a full-size rink
// and end up outside the arcade rink's boards; answering false to the setters
// keeps them on the camera chosen in the options.
namespace {
constexpr uint32_t kCameraSettersStart = 0x8250F0B0, kCameraSettersEnd = 0x8250FB60;

bool KeepNormalCamera(const PPCContext& ctx) {
  const uint32_t lr = uint32_t(ctx.lr);
  return !NHL3_CFG(goalie_camera) && lr >= kCameraSettersStart && lr < kCameraSettersEnd;
}
}  // namespace

REX_EXTERN(__imp__sub_823FAED8);
REX_HOOK_RAW(sub_823FAED8) {
  if (KeepNormalCamera(ctx)) {
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_823FAED8(ctx, base);
}

REX_EXTERN(__imp__sub_8250E110);
REX_HOOK_RAW(sub_8250E110) {
  if (KeepNormalCamera(ctx)) {
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_8250E110(ctx, base);
}

// Camera behind a human goalie (sub_824F8B48, picked over sub_82509DE8's AI
// goalie camera by sub_8250D900). It reads one of four 120-byte float tables
// at 0x82FB3E28 (stride 0x78, chosen by sub_8250DFA0 and the high/low flag).
// +64 is the distance from centre ice to the end boards it places the camera
// against: 30, a full-size rink, which is outside the arcade rink's boards.
constexpr uint32_t kHumanGoalieCamTables[] = {0x82FB3E28, 0x82FB3EA0, 0x82FB3F18, 0x82FB3F90};

REX_EXTERN(__imp__sub_824F8B48);
REX_HOOK_RAW(sub_824F8B48) {
  static std::string applied;
  const std::string tune = NHL3_CFG(goalie_cam_tune);
  if (tune != applied) {
    applied = tune;
    std::string_view rest = tune;
    while (!rest.empty()) {
      const size_t comma = rest.find(',');
      const std::string_view pair = rest.substr(0, comma);
      rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
      const size_t eq = pair.find('=');
      if (eq == std::string_view::npos) {
        continue;
      }
      const uint32_t offset = uint32_t(std::strtoul(std::string(pair.substr(0, eq)).c_str(), nullptr, 0));
      const float value = std::strtof(std::string(pair.substr(eq + 1)).c_str(), nullptr);
      if (offset >= 120 || offset % 4) {
        continue;
      }
      uint32_t bits;
      std::memcpy(&bits, &value, 4);
      for (const uint32_t table : kHumanGoalieCamTables) {
        Store32(base, table + offset, bits);
      }
      REXLOG_INFO("[camera] goalie camera +{} = {}", offset, value);
    }
  }
  __imp__sub_824F8B48(ctx, base);
}

// Render camera pose getter (camera, &a, &b, &c, &d, &e, &f): copies six
// floats from camera +40..+60, a position (+40..+48) and three angles in
// degrees, for the render setup (sub_82B76100). While the goalie camera
// (type 9 or 10) is on, goalie_cam_pose is added to them and they are logged.
REX_EXTERN(__imp__sub_82B78528);
REX_HOOK_RAW(sub_82B78528) {
  __imp__sub_82B78528(ctx, base);
  const uint32_t type = Load32(base, 0x83178600 + 36);
  if (type != 9 && type != 10) {
    return;
  }
  const uint32_t out[6] = {ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                           ctx.r7.u32, ctx.r8.u32, ctx.r9.u32};
  auto get = [&](int i) {
    const uint32_t bits = Load32(base, out[i]);
    float v;
    std::memcpy(&v, &bits, 4);
    return v;
  };
  static std::string parsed_text;
  static float offsets[6] = {};
  const std::string text = NHL3_CFG(goalie_cam_pose);
  if (text != parsed_text) {
    parsed_text = text;
    std::string_view rest = text;
    for (float& o : offsets) {
      const size_t comma = rest.find(',');
      o = rest.empty() ? 0.0f : std::strtof(std::string(rest.substr(0, comma)).c_str(), nullptr);
      rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
    }
  }
  for (int i = 0; i < 6; ++i) {
    if (offsets[i] != 0.0f) {
      const float v = get(i) + offsets[i];
      uint32_t bits;
      std::memcpy(&bits, &v, 4);
      Store32(base, out[i], bits);
    }
  }
  static std::chrono::steady_clock::time_point last{};
  const auto now = std::chrono::steady_clock::now();
  if (now - last >= std::chrono::seconds(2)) {
    last = now;
    REXLOG_INFO("[camera] goalie pose (camera {:08X}): position {:.2f} {:.2f} {:.2f}, "
                "angles {:.1f} {:.1f} {:.1f}",
                ctx.r3.u32, get(0), get(1), get(2), get(3), get(4), get(5));
  }
}

REX_EXTERN(__imp__sub_8250F018);
REX_HOOK_RAW(sub_8250F018) {
  if (KeepNormalCamera(ctx)) {
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_8250F018(ctx, base);
}

NET_SETUP_STATUS_WRITER(sub_825127A8)
NET_SETUP_STATUS_WRITER(sub_825155A8)
NET_SETUP_STATUS_WRITER(sub_825159E8)
NET_SETUP_STATUS_WRITER(sub_82515B38)
NET_SETUP_STATUS_WRITER(sub_8251ABC0)
NET_SETUP_STATUS_WRITER(sub_8251C018)
NET_SETUP_STATUS_WRITER(sub_8251CC40)
NET_SETUP_STATUS_WRITER(sub_8251D058)
NET_SETUP_STATUS_WRITER(sub_8251DF10)
NET_SETUP_STATUS_WRITER(sub_8251DFC8)
NET_SETUP_STATUS_WRITER(sub_8251E4D8)
NET_SETUP_STATUS_WRITER(sub_8251F3E0)
NET_SETUP_STATUS_WRITER(sub_8251F4C8)
NET_SETUP_STATUS_WRITER(sub_8251F8E0)

DIST_CALL(sub_82517FF8)  // arms the input poll
DIST_CALL(sub_82517CE8)  // per-frame "may send input" poll
DIST_CALL(sub_82517548)
DIST_CALL(sub_82514EF0)  // module: ready to send input

// Online flow update while the game mode state is non-zero; with a non-zero
// player index (+52 -> +168) and +12 clear it posts flow substate 11.
REX_EXTERN(__imp__sub_825518A0);
REX_HOOK_RAW(sub_825518A0) {
  if (NHL3_CFG(dist_trace) > 0) {
    static std::mutex mutex;
    static std::array<uint32_t, 4> last{};
    const uint32_t self = ctx.r3.u32;
    const uint32_t mode = Load32(base, 0x8317D494);
    const uint32_t users = Load32(base, 0x8317D498);
    const std::array<uint32_t, 4> now{mode ? Load32(base, mode + 64) : ~0u,
                                      users ? Load32(base, users + 168) : ~0u, base[self + 12],
                                      Load32(base, Load32(base, self + 4) + 128)};
    std::lock_guard lock(mutex);
    if (now != last) {
      last = now;
      REXLOG_INFO("[mode] online flow update: state {} player index {} +12 {} +4->+128 {}",
                  int32_t(now[0]), int32_t(now[1]), now[2], now[3]);
    }
  }
  __imp__sub_825518A0(ctx, base);
}

GAME_MODE_STATE_WRITER(sub_82676E18)  // commit requested state
GAME_MODE_STATE_WRITER(sub_82677370)
GAME_MODE_STATE_WRITER(sub_8254BC58)
GAME_MODE_STATE_WRITER(sub_8254E2A0)
GAME_MODE_STATE_WRITER(sub_8254F928)
GAME_MODE_STATE_WRITER(sub_8254FEB0)
GAME_MODE_STATE_WRITER(sub_82550AB0)
GAME_MODE_STATE_WRITER(sub_82551678)
GAME_MODE_STATE_WRITER(sub_82551B00)
GAME_MODE_STATE_WRITER(sub_82551C88)
GAME_MODE_STATE_WRITER(sub_825533D0)
GAME_MODE_STATE_WRITER(sub_82553628)
GAME_MODE_STATE_WRITER(sub_82554FE8)
GAME_MODE_STATE_WRITER(sub_825552C8)
GAME_MODE_STATE_WRITER(sub_825557A8)
GAME_MODE_STATE_WRITER(sub_82555B68)
GAME_MODE_STATE_WRITER(sub_825607C8)
GAME_MODE_STATE_WRITER(sub_8239AEE8)
GAME_MODE_STATE_WRITER(sub_824081D0)
GAME_MODE_STATE_WRITER(sub_82408280)
GAME_MODE_STATE_WRITER(sub_824083B0)
GAME_MODE_STATE_WRITER(sub_8240FAF0)
GAME_MODE_STATE_WRITER(sub_8240FBD0)
GAME_MODE_STATE_WRITER(sub_82696BE0)
GAME_MODE_STATE_WRITER(sub_82699F98)
GAME_MODE_STATE_WRITER(sub_8269A1F8)

REX_HOOK_RAW(sub_827582E8) {
  const uint32_t dist = ctx.r3.u32, data = ctx.r4.u32, length = ctx.r5.u32;
  if (relay::Carries(dist)) {
    ctx.r3.u64 = uint32_t(relay::SendInput(base, dist, 2, data, length));
    return;
  }
  if (NHL3_CFG(dist_trace) > 0 && dist) {
    LogMode(base, dist);
    static uint32_t sent = 0;
    if (ShouldLog(sent++)) {
      REXLOG_INFO("[dist] tx1 #{} len {} {}", sent - 1, length,
                  data ? Hex(base, data, length) : "-");
    }
  }
  __imp__sub_827582E8(ctx, base);
}

REX_HOOK_RAW(sub_82758F40) {
  const uint32_t dist = ctx.r3.u32, types = ctx.r4.u32, datas = ctx.r5.u32,
                 lengths = ctx.r6.u32, count = ctx.r7.u32;
  // The match module sends one blob per call, in slot 0 of the arrays.
  if (relay::Carries(dist) && types && datas && lengths) {
    ctx.r3.u64 = uint32_t(relay::SendInput(base, dist, base[types], Load32(base, datas),
                                           Load32(base, lengths)));
    return;
  }
  if (NHL3_CFG(dist_trace) > 0 && dist && types && datas && lengths) {
    LogMode(base, dist);
    static uint32_t sent = 0;
    if (ShouldLog(sent++)) {
      const uint32_t local = Load32(base, dist + 1124);
      const uint32_t multi = Load32(base, dist + 1136);
      const uint32_t slot = multi ? local : 0;
      const uint32_t length = Load32(base, lengths + slot * 4);
      const uint32_t data = Load32(base, datas + slot * 4);
      REXLOG_INFO("[dist] txM #{} n {} slot {} type {} len {} {}", sent - 1, count, slot,
                  base[types + slot], length, data ? Hex(base, data, length) : "-");
    }
  }
  __imp__sub_82758F40(ctx, base);
}

namespace {

// How evenly lockstep frames reach the game: the time between frames played,
// logged every kPaceReport frames, so a player's log shows the waits they saw.
constexpr uint32_t kPaceReport = 600;

struct Pace {
  uint32_t dist = 0, frames = 0, waits = 0;
  double longest_ms = 0, waited_ms = 0, total_ms = 0;
  std::chrono::steady_clock::time_point last{};
};
std::mutex g_pace_mutex;
Pace g_pace;

void NotePace(uint32_t dist, uint32_t rate_ms, int32_t frame) {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(g_pace_mutex);
  Pace& p = g_pace;
  if (p.dist != dist || frame <= 1) {
    p = Pace{};
    p.dist = dist;
    p.last = now;
    return;
  }
  const double gap = std::chrono::duration<double, std::milli>(now - p.last).count();
  p.last = now;
  p.total_ms += gap;
  p.longest_ms = std::max(p.longest_ms, gap);
  if (gap >= 100) {
    ++p.waits;
    p.waited_ms += gap - rate_ms;
  }
  if (++p.frames < kPaceReport) {
    return;
  }
  REXLOG_INFO("[pace] to frame {}: {:.1f} ms per frame (input rate {} ms), longest gap {:.0f} ms, "
              "{} gaps over 100 ms ({:.0f} ms lost)",
              frame, p.total_ms / p.frames, rate_ms, p.longest_ms, p.waits, p.waited_ms);
  p = Pace{.dist = dist, .last = now};
}

}  // namespace

REX_HOOK_RAW(sub_82758BE8) {
  const uint32_t dist = ctx.r3.u32, types = ctx.r4.u32, datas = ctx.r5.u32,
                 lengths = ctx.r6.u32;
  if (relay::Carries(dist)) {
    ctx.r3.u64 = uint32_t(relay::QueryFrame(base, dist, types, datas, lengths));
  } else {
    __imp__sub_82758BE8(ctx, base);
  }
  const int32_t frame = int32_t(ctx.r3.u32);
  if (frame > 0) {
    NotePace(dist, Load32(base, dist + kDistInputRate), frame);
  }
  if (NHL3_CFG(dist_trace) <= 0 || frame <= 0 || !dist || !types || !lengths ||
      !ShouldLog(uint32_t(frame))) {
    return;
  }
  LogMode(base, dist);
  std::string line = std::format("[dist] rx frame {}", frame);
  const int slots = SlotCount(base, dist);
  for (int i = 0; i < slots; ++i) {
    const uint8_t type = base[types + i];
    const uint32_t length = Load32(base, lengths + i * 4);
    const uint32_t data = datas ? Load32(base, datas + i * 4) : 0;
    std::format_to(std::back_inserter(line), " | s{} t{} len {} {}", i, type, length,
                   type != 1 && data && length ? Hex(base, data, length) : "-");
  }
  REXLOG_INFO("{}", line);
}

// Arcade does not call offsides. The linesman (sub_8239BF50) counts skaters
// past the blue line into two bytes at 0x831541E4. The call right after it
// (sub_823A6B78) treats a positive count as a delayed offside. The count is
// cleared after the scan so that path never arms.
//
// The byte at 0x8314D395 that also gates the linesman is the "play stopped"
// flag (set on every whistle, cleared at the puck drop). Forcing it on keeps
// the faceoff from ever dropping and the session times out.
//
// The rulebook whistle (sub_82468E48 returning 128) and the warning presenter
// (sub_82657F30 states 0 and 1; sub_8265E4D8 reason byte 6) stay swallowed so a
// count that lands some other way still cannot call it.
REX_EXTERN(__imp__sub_8239BF50);
REX_HOOK_RAW(sub_8239BF50) {
  __imp__sub_8239BF50(ctx, base);
  constexpr uint32_t kOffside = 0x831541E4;
  if (base[kOffside + 8] == 0 && base[kOffside + 9] == 0) {
    return;
  }
  static bool announced = false;
  if (!announced) {
    announced = true;
    REXLOG_INFO("[rules] offside count {} {} cleared", base[kOffside + 8], base[kOffside + 9]);
  }
  base[kOffside + 8] = 0;
  base[kOffside + 9] = 0;
}

// Per-tick offside state machine. It owns the "team is offside" bytes at
// 0x8314B87C that the whistle, the scorebug light and the AI all read. It only
// runs when the offside rule word ([[0x8314AE74] + 26076] + 16) is non-zero;
// at 0 it clears both teams and returns. Ranked queue and team play carry 0.
// A created session carries the delayed-offside default, so the rule is
// forced off before the tick.
REX_EXTERN(__imp__sub_82349388);
REX_HOOK_RAW(sub_82349388) {
  const uint32_t game = Load32(base, 0x8314AE74);
  const uint32_t rules = game ? Load32(base, game + 26076) : 0;
  if (rules && Load32(base, rules + 16) != 0) {
    static bool announced = false;
    if (!announced) {
      announced = true;
      REXLOG_INFO("[rules] offside rule {} -> off", Load32(base, rules + 16));
    }
    Store32(base, rules + 16, 0);
  }
  __imp__sub_82349388(ctx, base);
}

REX_EXTERN(__imp__sub_82468E48);
REX_HOOK_RAW(sub_82468E48) {
  __imp__sub_82468E48(ctx, base);
  if (ctx.r3.u32 != 128) {
    return;
  }
  static bool announced = false;
  if (!announced) {
    announced = true;
    REXLOG_INFO("[rules] offside not called");
  }
  ctx.r3.s64 = 1;
}

REX_EXTERN(__imp__sub_82657F30);
REX_HOOK_RAW(sub_82657F30) {
  const uint32_t state = ctx.r3.u32 ? Load32(base, ctx.r3.u32) : ~0u;
  if (state < 2) {
    return;
  }
  __imp__sub_82657F30(ctx, base);
}

REX_EXTERN(__imp__sub_8265E4D8);
REX_HOOK_RAW(sub_8265E4D8) {
  if (ctx.r3.u32 && base[ctx.r3.u32 + 29] == 6) {
    return;
  }
  __imp__sub_8265E4D8(ctx, base);
}
