// Keeps an online match going when the game's own links between consoles fail.
//
// Each console links to the host (DirtySDK ConnApi), and the game ends the
// match when its first such link closes or hears nothing for 10 s: one
// player's bad connection, slow loading or departure ends it for others too.
// The server carries everything a match needs (nhl3on3_lockstep_relay) and
// knows who is still in it, so while it does, the links do not matter.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>

#include "nhl3on3_lockstep_relay.h"

bool Nhl3on3TunnelActive();
uint32_t Nhl3on3TunnelServerVersion();
std::string Nhl3on3GuestBacktrace(const PPCContext& ctx, const uint8_t* base);

namespace {

uint32_t Load32(const uint8_t* base, uint32_t address) {
  const uint8_t* p = base + address;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

void Store32(uint8_t* base, uint32_t address, uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    base[address + i] = uint8_t(value >> (24 - 8 * i));
  }
}

}  // namespace

// ConnApi's update of one peer (connapi, client, index) -> whether it is still
// there. connapi+220 is how long a peer may be silent in ms; client+154 its
// game link's state, 3 once connected.
REX_EXTERN(__imp__sub_827602F0);
REX_HOOK_RAW(sub_827602F0) {
  constexpr uint32_t kTimeout = 220, kState = 154;
  constexpr uint32_t kPatience = 60000;  // as long as the server keeps a place
  constexpr uint8_t kConnected = 3;
  const uint32_t connapi = ctx.r3.u32, client = ctx.r4.u32;
  if (Nhl3on3TunnelActive() && Nhl3on3TunnelServerVersion() >= 4) {
    if (base[client + kState] == kConnected && nhl3on3::lockstep_relay::KeepsMatch()) {
      ctx.r3.u64 = 1;
      return;
    }
    if (Load32(base, connapi + kTimeout) < kPatience) {
      Store32(base, connapi + kTimeout, kPatience);
    }
  }
  __imp__sub_827602F0(ctx, base);
}

// Match module (module) -> whether its link is up (module+12); destroys the
// match's dist object once it is not.
REX_EXTERN(__imp__sub_825122D0);
REX_HOOK_RAW(sub_825122D0) {
  const uint32_t module = ctx.r3.u32;
  if (base[module + 12] && nhl3on3::lockstep_relay::KeepsMatch()) {
    ctx.r3.u64 = 1;
    return;
  }
  __imp__sub_825122D0(ctx, base);
}

// Input module's tick (module): plays the frames that arrived. module+3476 is
// when the last one did, in ms; it shows "waiting for user" 1.5 s after that
// and gives the match up after 10 s.
REX_EXTERN(__imp__sub_8251B700);
REX_HOOK_RAW(sub_8251B700) {
  using Clock = std::chrono::steady_clock;
  constexpr uint32_t kLastFrame = 3476;
  constexpr auto kHoldAt = std::chrono::seconds(3);
  static uint32_t last = 0;
  static Clock::time_point since;
  const uint32_t at = ctx.r3.u32 + kLastFrame;
  const uint32_t value = Load32(base, at);
  const auto now = Clock::now();
  if (value != last) {
    last = value;
    since = now;
  } else if (value && now - since > kHoldAt && nhl3on3::lockstep_relay::KeepsMatch()) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - since - kHoldAt);
    since += ms;
    last = value + uint32_t(ms.count());
    Store32(base, at, last);
  }
  __imp__sub_8251B700(ctx, base);
}

// The game's own desync check. Consoles attach records of their game state to
// their inputs, and the game compares every player's n-th record; one that
// differs takes everyone out of the match. The server discards an input that
// comes too late (it already played the frame without it), and its records with
// it, so from then on the n-th records are of different moments: a lag spike
// looked like a desync. In a relayed match they are compared by their number
// instead, which leaves gaps harmless.
struct SyncRecord {
  uint32_t player;
  uint8_t type;
  uint32_t hash;
};
std::map<uint32_t, SyncRecord> g_sync_records;  // by number: the first one seen
uint32_t g_sync_compared = 0;
std::mutex g_sync_mutex;
bool g_sync_failed = false;

// Flags of the console's own player: 8 and 0x10000 once it found a desync. The
// match ends when every player has the second.
REX_EXTERN(sub_82684F88);

// Sync state (state, player, record, players, player list) -> whether stored.
// Record: u8 type, u8 flags, u32 hash at +4, u32 number at +8.
REX_EXTERN(__imp__sub_82511C10);
REX_HOOK_RAW(sub_82511C10) {
  if (!nhl3on3::lockstep_relay::TunnelMatch()) {
    __imp__sub_82511C10(ctx, base);
    return;
  }
  constexpr size_t kKept = 1024;
  constexpr uint32_t kDesyncFlags = 0x10008;
  const uint32_t player = ctx.r4.u32, record = ctx.r5.u32;
  const uint32_t number = Load32(base, record + 8);
  const SyncRecord now{player, base[record], Load32(base, record + 4)};
  std::lock_guard lock(g_sync_mutex);
  const auto [it, fresh] = g_sync_records.try_emplace(number, now);
  if (!fresh && it->second.player != player) {
    ++g_sync_compared;
    const SyncRecord& first = it->second;
    if ((first.type != now.type || first.hash != now.hash) && !g_sync_failed) {
      g_sync_failed = true;
      REXLOG_ERROR("[match] DESYNC at record {}: player {} has {}:{:08X}, player {} has {}:{:08X}",
                   number, first.player, first.type, first.hash, player, now.type, now.hash);
      PPCContext call = ctx;
      call.r4.u64 = kDesyncFlags;
      sub_82684F88(call, base);
    }
  }
  if (g_sync_records.size() > kKept) {
    g_sync_records.erase(g_sync_records.begin());
  }
  ctx.r3.u64 = 1;
}

// Sync state (state): starts over, for a new match.
REX_EXTERN(__imp__sub_82511A30);
REX_HOOK_RAW(sub_82511A30) {
  std::lock_guard lock(g_sync_mutex);
  if (g_sync_compared) {
    REXLOG_INFO("[match] {} sync records compared", g_sync_compared);
  }
  g_sync_records.clear();
  g_sync_compared = 0;
  g_sync_failed = false;
  __imp__sub_82511A30(ctx, base);
}

// Input module (module, player index): takes a player out of the match from the
// next frame on, on every console alike.
REX_EXTERN(__imp__sub_82514568);
REX_HOOK_RAW(sub_82514568) {
  REXLOG_INFO("[match] player {} is taken out of the match; backtrace: {}", ctx.r4.u32,
              Nhl3on3GuestBacktrace(ctx, base));
  __imp__sub_82514568(ctx, base);
}
