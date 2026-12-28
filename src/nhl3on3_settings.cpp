// Keeps the game's options (camera, controls, volumes, rules, ...) between
// sessions. The game only holds them in memory: its save system never runs,
// and the options it would have saved are lost at exit.
//
// Every option goes through the front end's settings adapter
// (FE::CSettingsIonAdapter): sub_82580628(adapter, id) reads setting `id` and
// sub_82580C90(adapter, id, value) changes it, routing each id to the system
// that owns it. Changes made in the options menus are written to the
// game_settings line of nhl3on3.toml as "id=value" pairs and replayed through
// the same setter once the adapter exists. In online games they go back to
// the game's defaults (see UseDefaultGameSettings).

#include "nhl3on3_settings.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/settings_registry.h>

#include "nhl3on3_config.h"

namespace {

// Return address of the setter call in the adapter's "field changed" handler
// (sub_8258B668), i.e. a change the player made in a menu.
constexpr uint32_t kMenuChange = 0x8258B724;
constexpr uint32_t kSetterStart = 0x82580C90, kSetterEnd = 0x825815E0;
constexpr uint32_t kMaxSettingId = 188;

std::mutex g_mutex;
std::filesystem::path g_config_path;
std::map<uint32_t, int32_t> g_saved;
// The game's own value of each setting game_settings or a menu changed, read
// before the first change.
std::map<uint32_t, int32_t> g_defaults;
bool g_loaded = false;
std::atomic<bool> g_restored{false};
std::atomic<bool> g_want_defaults{false};
std::atomic<bool> g_using_defaults{false};

std::map<uint32_t, int32_t> Parse(std::string_view text) {
  std::map<uint32_t, int32_t> out;
  while (!text.empty()) {
    const size_t comma = text.find(',');
    std::string_view pair = text.substr(0, comma);
    text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
    const size_t eq = pair.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    uint32_t id = 0;
    int32_t value = 0;
    const auto key = pair.substr(0, eq), val = pair.substr(eq + 1);
    if (std::from_chars(key.data(), key.data() + key.size(), id).ec == std::errc() &&
        std::from_chars(val.data(), val.data() + val.size(), value).ec == std::errc() &&
        id <= kMaxSettingId) {
      out[id] = value;
    }
  }
  return out;
}

std::string Format(const std::map<uint32_t, int32_t>& settings) {
  std::string out;
  for (const auto& [id, value] : settings) {
    if (!out.empty()) {
      out += ',';
    }
    out += std::format("{}={}", id, value);
  }
  return out;
}

// Caller holds g_mutex.
void LoadOnce() {
  if (!g_loaded) {
    g_loaded = true;
    g_saved = Parse(NHL3_CFG(game_settings));
  }
}

std::string_view Trimmed(std::string_view s) {
  const size_t a = s.find_first_not_of(" \t\r");
  return a == std::string_view::npos ? std::string_view{} : s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

// The key of a "key = value" line, or empty.
std::string_view LineKey(std::string_view line) {
  line = Trimmed(line);
  const size_t eq = line.find('=');
  if (eq == std::string_view::npos || line.front() == '#' || line.front() == '[') {
    return {};
  }
  return Trimmed(line.substr(0, eq));
}

// Rewrites the config file: drops the scoped entry of every setting that is
// also at the top (game_settings, which only the game writes, is newest under
// its scope and moves up instead), then sets `name` at the top, if given.
// Caller holds g_mutex.
void RewriteConfig(std::string_view name, std::string_view value) {
  if (g_config_path.empty()) {
    return;
  }
  std::vector<std::string> top, rest;
  std::string before;
  {
    std::ifstream in(g_config_path, std::ios::binary);
    if (!in && name.empty()) {
      return;
    }
    before.assign(std::istreambuf_iterator<char>(in), {});
    std::istringstream lines(before);
    std::string line;
    bool scoped = false;
    while (std::getline(lines, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      scoped = scoped || Trimmed(line).starts_with('[');
      (scoped ? rest : top).push_back(line);
    }
  }
  const auto set_top = [&top](std::string_view key, std::string_view text) {
    const std::string entry = std::string(key) + " = " + std::string(text);
    for (std::string& line : top) {
      if (LineKey(line) == key) {
        line = entry;
        return;
      }
    }
    while (!top.empty() && Trimmed(top.back()).empty()) {
      top.pop_back();
    }
    top.push_back(entry);
  };
  std::set<std::string, std::less<>> at_top;
  for (const std::string& line : top) {
    at_top.emplace(LineKey(line));
  }
  if (!name.empty()) {
    at_top.emplace(name);
  }
  std::string table;
  std::string moved;  // game_settings' value under its scope
  std::vector<std::string> kept;
  for (const std::string& line : rest) {
    const std::string_view text = Trimmed(line);
    if (text.starts_with('[')) {
      table = text.substr(1, text.find(']') - 1);
    }
    const std::string scoped = table + "." + std::string(LineKey(line));
    if (scoped == "nhl3on3.game_settings") {
      moved = Trimmed(text.substr(text.find('=') + 1));
      continue;
    }
    const auto& names = nhl3on3::FlatNames();
    const auto twin = std::find_if(names.begin(), names.end(), [&](const auto& n) { return n.scoped == scoped; });
    if (twin == names.end() || !at_top.contains(twin->flat)) {
      kept.push_back(line);
    }
  }
  if (!moved.empty()) {
    set_top("game_settings", moved);
  }
  if (!name.empty()) {
    set_top(name, value);
  }
  std::string after;
  for (const std::string& line : top) {
    after += line + "\n";
  }
  if (!kept.empty()) {
    after += (top.empty() || Trimmed(top.back()).empty()) ? "" : "\n";
    for (const std::string& line : kept) {
      after += line + "\n";
    }
  }
  std::string plain = before;
  std::erase(plain, '\r');
  if (after == plain) {
    return;
  }
  // Written beside it and renamed, so a crash can't leave half a file.
  std::filesystem::path temp = g_config_path;
  temp += ".tmp";
  std::error_code ec;
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << after;
    if (!out.flush()) {
      ec = std::make_error_code(std::errc::io_error);
    }
  }
  if (!ec) {
    std::filesystem::rename(temp, g_config_path, ec);
  }
  if (ec) {
    REXLOG_WARN("[settings] could not write {}: {}", g_config_path.string(), ec.message());
  }
}

void Remember(uint32_t id, int32_t value) {
  std::lock_guard lock(g_mutex);
  LoadOnce();
  auto [it, inserted] = g_saved.try_emplace(id, value);
  if (!inserted && it->second == value) {
    return;
  }
  it->second = value;
  const std::string text = Format(g_saved);
  (void)nhl3on3::GetConfig().game_settings.Set(rex::SettingLayer::kRuntime, text);
  RewriteConfig("game_settings", "\"" + text + "\"");
}

}  // namespace

namespace nhl3on3 {

void SetConfigPath(const std::filesystem::path& path) {
  std::lock_guard lock(g_mutex);
  g_config_path = path;
  RewriteConfig({}, {});
}

void SaveSetting(std::string_view name, std::string_view value) {
  std::lock_guard lock(g_mutex);
  RewriteConfig(name, value);
}

void UseDefaultGameSettings(bool use_defaults) {
  g_want_defaults.store(use_defaults);
}

}  // namespace nhl3on3

REX_EXTERN(__imp__sub_82580628);
REX_EXTERN(__imp__sub_82580C90);
REX_EXTERN(__imp__sub_8258B5D0);

namespace {

int32_t ReadSetting(PPCContext& ctx, uint8_t* base, uint32_t adapter, uint32_t id) {
  const PPCContext caller = ctx;
  ctx.r3.u64 = adapter;
  ctx.r4.u64 = id;
  __imp__sub_82580628(ctx, base);
  const int32_t value = ctx.r3.s32;
  ctx = caller;
  return value;
}

void WriteSetting(PPCContext& ctx, uint8_t* base, uint32_t adapter, uint32_t id, int32_t value) {
  const PPCContext caller = ctx;
  ctx.r3.u64 = adapter;
  ctx.r4.u64 = id;
  ctx.r5.s64 = value;
  __imp__sub_82580C90(ctx, base);
  ctx = caller;
}

void NoteDefault(PPCContext& ctx, uint8_t* base, uint32_t adapter, uint32_t id) {
  {
    std::lock_guard lock(g_mutex);
    if (g_defaults.contains(id)) {
      return;
    }
  }
  const int32_t value = ReadSetting(ctx, base, adapter, id);
  std::lock_guard lock(g_mutex);
  g_defaults.try_emplace(id, value);
}

}  // namespace

// Settings adapter setter(adapter, id, value).
REX_HOOK_RAW(sub_82580C90) {
  const uint32_t id = ctx.r4.u32, lr = uint32_t(ctx.lr);
  const int32_t value = ctx.r5.s32;
  if (lr == kMenuChange && id <= kMaxSettingId && ctx.r3.u32) {
    NoteDefault(ctx, base, ctx.r3.u32, id);
  }
  __imp__sub_82580C90(ctx, base);
  if (lr >= kSetterStart && lr < kSetterEnd) {
    return;  // one setting changing others
  }
  if (lr == kMenuChange) {
    REXLOG_INFO("[settings] menu set {} = {}", id, value);
    if (NHL3_CFG(restore_game_settings) && id <= kMaxSettingId) {
      Remember(id, value);
    }
    return;
  }
  static std::atomic<uint32_t> logged{0};
  if (logged++ < 200) {
    REXLOG_INFO("[settings] game set {} = {} from {:08X}", id, value, lr);
  }
}

// Settings adapter instance (created on first use, then fetched for every
// settings access). The saved options are applied through the setter the
// first time it exists, and swapped for or back from the game's defaults when
// UseDefaultGameSettings changes.
REX_HOOK_RAW(sub_8258B5D0) {
  __imp__sub_8258B5D0(ctx, base);
  const uint32_t adapter = ctx.r3.u32;
  if (!adapter) {
    return;
  }
  if (!g_restored.load(std::memory_order_relaxed) && !g_restored.exchange(true)) {
    std::map<uint32_t, int32_t> saved;
    {
      std::lock_guard lock(g_mutex);
      LoadOnce();
      saved = g_saved;
    }
    REXLOG_INFO("[settings] adapter {:08X} created; restoring {} saved settings", adapter,
                NHL3_CFG(restore_game_settings) ? saved.size() : 0);
    if (NHL3_CFG(restore_game_settings)) {
      for (const auto& [id, value] : saved) {
        NoteDefault(ctx, base, adapter, id);
        WriteSetting(ctx, base, adapter, id, value);
        REXLOG_INFO("[settings] restored {} = {}", id, value);
      }
    }
  }
  const bool want_defaults = g_want_defaults.load(std::memory_order_relaxed);
  if (g_using_defaults.load(std::memory_order_relaxed) == want_defaults ||
      g_using_defaults.exchange(want_defaults) == want_defaults) {
    return;
  }
  std::map<uint32_t, int32_t> values;
  {
    std::lock_guard lock(g_mutex);
    if (want_defaults) {
      values = g_defaults;
    } else {
      for (const auto& [id, value] : g_saved) {
        if (g_defaults.contains(id)) {
          values.emplace(id, value);
        }
      }
    }
  }
  REXLOG_INFO("[settings] online game {}: {} settings back to {}",
              want_defaults ? "joined" : "left", values.size(),
              want_defaults ? "the game's defaults" : "their saved values");
  for (const auto& [id, value] : values) {
    WriteSetting(ctx, base, adapter, id, value);
    REXLOG_INFO("[settings]   {} = {}", id, value);
  }
}
