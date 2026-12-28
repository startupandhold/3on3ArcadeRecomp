#pragma once

#include <filesystem>
#include <string_view>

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
// Takes effect the next time the game uses its settings.
void UseDefaultGameSettings(bool use_defaults);

}  // namespace nhl3on3
