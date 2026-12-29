#pragma once

#include <string_view>

namespace nhl3on3 {

// Starts text a script reply (GetControllerLogin) wants shown as it is, where
// the front end would look a string id up.
inline constexpr std::string_view kLiteralText = "@";

// Whether a front-end screen is up, the pause menu included, rather than play.
bool MenuOpen();

}  // namespace nhl3on3
