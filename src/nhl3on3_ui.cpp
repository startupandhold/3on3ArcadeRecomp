// Front-end tweaks: intro movie skip and menu text overrides.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/ppc/midasm.h>

#include "nhl3on3_chat_keyboard.h"
#include "nhl3on3_config.h"
#include "nhl3on3_guest.h"
#include "nhl3on3_ui.h"

namespace {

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

// The LocalizeString natives keep their result in a string object at sp+80:
// +0 allocator, +4 char* (NUL-terminated UTF-8).
constexpr uint32_t kResultOffset = 80;
constexpr uint32_t kDataOffset = 4;

struct Renames {
  std::mutex mutex;
  std::string source;
  std::unordered_map<std::string, std::string> text;
  std::unordered_map<std::string, uint32_t> guest;  // replacement -> guest copy
};

Renames& GetRenames() {
  static Renames renames;
  return renames;
}

void Parse(Renames& r, const std::string& spec) {
  r.source = spec;
  r.text.clear();
  size_t start = 0;
  while (start <= spec.size()) {
    size_t end = spec.find(';', start);
    if (end == std::string::npos) end = spec.size();
    const std::string pair = spec.substr(start, end - start);
    const size_t eq = pair.find('=');
    if (eq != std::string::npos && eq > 0) {
      r.text[pair.substr(0, eq)] = pair.substr(eq + 1);
    }
    start = end + 1;
  }
  // With team play on, the unranked quick match is the team play queue (an
  // open game that others join until everyone is ready; ranked stays 1v1).
  if (NHL3_CFG(team_play) >= 3) {
    r.text.emplace("UNRANKED VERSUS PLAY", "ONLINE TEAM PLAY");
  }
  // The online menu's PLAY A FRIEND item opens the lobby rooms (see
  // patch_main_menu_items in tools/ui_mod.py).
  r.text.emplace("PLAY A FRIEND", "ONLINE LOBBY");
  // The main menu's quit item exits the game directly (QuitArcadeGame below).
  r.text.emplace("RETURN TO GAME LIBRARY", "QUIT GAME");
}

// The guest copy of `text`, made once. Caller holds r.mutex.
uint32_t GuestCopyLocked(Renames& r, const std::string& text) {
  uint32_t& address = r.guest[text];
  if (!address) {
    address = nhl3on3::AllocGuestString(text.c_str(), uint32_t(text.size() + 1));
  }
  return address;
}

// Returns the guest address of the replacement for `text`, or 0. Trailing
// line breaks (some menu items end in one) are matched loosely and kept.
uint32_t FindReplacement(const std::string& text) {
  Renames& r = GetRenames();
  std::lock_guard lock(r.mutex);
  const std::string spec = NHL3_CFG(menu_renames);
  if (spec != r.source) {
    Parse(r, spec);
  }
  const size_t end = text.find_last_not_of("\r\n");
  const size_t trimmed = end == std::string::npos ? 0 : end + 1;
  const auto it = r.text.find(text.substr(0, trimmed));
  if (it == r.text.end()) {
    return 0;
  }
  const std::string replacement = it->second + text.substr(trimmed);
  return GuestCopyLocked(r, replacement);
}

uint32_t GuestCopy(const std::string& text) {
  Renames& r = GetRenames();
  std::lock_guard lock(r.mutex);
  return GuestCopyLocked(r, text);
}

// Original data pointers swapped out, keyed by the native's stack pointer.
thread_local std::vector<std::pair<uint32_t, uint32_t>> t_swapped;

void AfterLookup(uint32_t sp) {
  uint8_t* base = nhl3on3::GuestBase();
  if (!base) {
    return;
  }
  const uint32_t field = sp + kResultOffset + kDataOffset;
  const uint32_t data = Load32(base, field);
  if (!data) {
    return;
  }
  const std::string text(reinterpret_cast<const char*>(base + data));
  if (NHL3_CFG(log_ui_text)) {
    REXLOG_INFO("[ui] localized '{}'", text);
  }
  // Text of our own a script hands over (nhl3on3::kLiteralText): not a string
  // id, so the lookup gives it back marked as missing ("*id").
  uint32_t replacement = 0;
  if (text.starts_with('*') && std::string_view(text).substr(1).starts_with(nhl3on3::kLiteralText)) {
    replacement = GuestCopy(text.substr(1 + nhl3on3::kLiteralText.size()));
  } else {
    replacement = FindReplacement(text);
  }
  if (replacement) {
    t_swapped.emplace_back(sp, data);
    Store32(base, field, replacement);
    if (NHL3_CFG(log_ui_text)) {
      REXLOG_INFO("[ui]   -> '{}'", reinterpret_cast<const char*>(base + replacement));
    }
  }
}

// The string has been copied into a script value; put the original buffer back
// before the destructor frees it.
void AfterConvert(uint32_t sp) {
  if (t_swapped.empty() || t_swapped.back().first != sp) {
    return;
  }
  if (uint8_t* base = nhl3on3::GuestBase()) {
    Store32(base, sp + kResultOffset + kDataOffset, t_swapped.back().second);
  }
  t_swapped.pop_back();
}

}  // namespace

// sub_82A11638 polls a movie player's state (r3, returned by the player's
// vtable +88) and fires _MoviePlayingCallback on 2 and _MovieStopCallback on 4.
// The boot movie is the first one ever played; reporting it as "stopped" while
// it plays runs the front end's normal end-of-movie path. A stop issued within
// a few dozen ms of playback starting is lost by the native player, whose
// shutdown then never finishes and the boot flow hangs, so let it play briefly.
void Nhl3on3MovieStateHook(PPCRegister& r3) {
  using Clock = std::chrono::steady_clock;
  static std::atomic<bool> handled{false};
  static Clock::time_point playing_since{};
  if (r3.u32 != 2 || handled.load(std::memory_order_relaxed)) {
    return;
  }
  const auto now = Clock::now();
  if (playing_since == Clock::time_point{}) {
    playing_since = now;
  }
  if (NHL3_CFG(skip_intro) && now - playing_since < std::chrono::milliseconds(250)) {
    return;
  }
  handled.store(true, std::memory_order_relaxed);
  if (NHL3_CFG(skip_intro)) {
    REXLOG_INFO("Intro movie skipped");
    r3.u64 = 4;
  }
}

// ION_Arcade.QuitArcadeGame script native (the main menu's quit item; see
// patch_pimp_full_nhl in tools/ui_mod.py). Stock, it returns to the dashboard
// through XamLoaderLaunchTitle, which only stops the title and leaves the
// window open; exit the process the way closing the window does.
REX_HOOK_RAW(sub_829CBE38) {
  (void)ctx;
  (void)base;
  REXLOG_INFO("Quit game selected; exiting.");
  rex::log::Flush();
  std::_Exit(0);
}

// The Apt trace action (VM state): converts the top of the script stack to a
// string (sub_82C00AA0, which returns a pointer to the string object; its
// characters start at +8) and prints it through the host's debug print,
// which the retail game leaves silent. The conversion made during a trace is
// logged instead, and passed to the chat keyboard.
namespace {
thread_local bool g_in_ui_trace = false;
std::atomic<bool> g_menu_open{false};

// The screen manager reports each screen it opens; "blank" is what is up
// while playing.
void NoteScreen(std::string_view text) {
  constexpr std::string_view kChange = "Changing screen to: ";
  if (text.starts_with(kChange)) {
    g_menu_open.store(!text.substr(kChange.size()).starts_with("game/screens/blank"));
  }
}
}  // namespace

bool nhl3on3::MenuOpen() {
  return g_menu_open.load(std::memory_order_relaxed);
}

REX_EXTERN(__imp__sub_82C11FD8);
REX_HOOK_RAW(sub_82C11FD8) {
  g_in_ui_trace = true;
  __imp__sub_82C11FD8(ctx, base);
  g_in_ui_trace = false;
}

REX_EXTERN(__imp__sub_82C00AA0);
REX_HOOK_RAW(sub_82C00AA0) {
  __imp__sub_82C00AA0(ctx, base);
  if (!g_in_ui_trace) {
    return;
  }
  g_in_ui_trace = false;
  const auto load = [&](uint32_t at) {
    const uint8_t* p = base + at;
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  if (const uint32_t object = ctx.r3.u32 ? load(ctx.r3.u32) : 0) {
    const char* chars = reinterpret_cast<const char*>(base + object + 8);
    const std::string_view text(chars, strnlen(chars, 512));
    nhl3on3::chat_keyboard::NoteUiTrace(text);
    NoteScreen(text);
    if (NHL3_CFG(log_ui_trace)) {
      REXLOG_INFO("[ui] trace: {}", text);
    }
  }
}

// A hook's ctx.r1 sits a red zone below the guest's sp.
void Nhl3on3LocalizeLookupHook(PPCContext& ctx) {
  AfterLookup(ctx.r1.u32 + rex::ppc::kRedZone);
}

void Nhl3on3LocalizeConvertHook(PPCContext& ctx) {
  AfterConvert(ctx.r1.u32 + rex::ppc::kRedZone);
}
