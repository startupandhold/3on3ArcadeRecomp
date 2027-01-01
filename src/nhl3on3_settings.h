#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string_view>

#include <rex/ppc/hook.h>

namespace nhl3on3 {

// The config file game_settings is written back to when an option changes. A
// setting that is in it twice (see SaveSetting) is reduced to one entry.
void SetConfigPath(const std::filesystem::path& path);

// Sets one setting at the top of the config file, where the launchers keep
// theirs; `value` is TOML. The rest of the file stays as it is. The SDK's own
// save writes every setting again under its scope, and those copies then
// override what a launcher changes at the top.
void SaveSetting(std::string_view name, std::string_view value);

// In an online game every console runs the same simulation, so options
// (CPU difficulty, rules, ...) must agree; nothing sends one console's to the
// others. While true, the options game_settings changed are back at the
// game's defaults, the same on every console; false restores the saved ones.
// Players' own controls (preset, shooting controls) are kept either way.
// Takes effect at the next ApplyGameSettings; ends the session's settings.
void UseDefaultGameSettings(bool use_defaults);

// Period length in minutes, the goals that win a match, and power-ups on (1)
// or off (0).
inline constexpr uint32_t kPeriodLengthSetting = 10, kScoreToWinSetting = 26,
                          kPowerUpsSetting = 27;
// A score to win that no match reaches, so only the clock ends it (3 periods,
// then overtime). The game takes 0 as already reached.
inline constexpr int32_t kNoScoreToWin = 99;

// The items that can appear on the ice: bit n is item n + 1 of the game.
inline constexpr uint32_t kItemCount = 8, kAllItems = (1u << kItemCount) - 1;
inline constexpr const char* kItemNames[kItemCount] = {
    "SHRINK GOALIE", "SUPER SHOT", "FREEZE", "BIG PLAYER",
    "SUPER SPEED", "DOUBLE SCORE", "BANANA PEEL", "BIG GOALIE"};

// What the online session's host chose (setting id -> value, and the items
// that are on), used on top of the defaults until the session is left. Every
// console gets the same ones.
void SetSessionSettings(const std::map<uint32_t, int32_t>& settings, uint32_t items);

// The items that are on; all of them outside such a session.
uint32_t SessionItems();

// The value the game itself has for a setting now, or `fallback` before the
// front end has made its settings. Guest threads.
int32_t ReadGameSetting(const PPCContext& ctx, uint8_t* base, uint32_t id, int32_t fallback);

// Puts the changes above into effect. Guest threads that run the front end.
void ApplyGameSettings(PPCContext& ctx, uint8_t* base);

// The same as an online match starts, whether anything changed or not: the
// game has just put some settings back itself.
void ApplyMatchSettings(PPCContext& ctx, uint8_t* base);

// The value game_settings holds for one in-game option, or `fallback`.
int32_t SavedGameSetting(uint32_t id, int32_t fallback);

}  // namespace nhl3on3
