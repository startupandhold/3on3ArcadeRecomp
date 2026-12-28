#pragma once

#include <string>

namespace nhl3on3 {

// Makes sure an online player has a gamertag of their own, and saves it. Opens
// the nhl3on3-username window when there is none or online_name_prompt is set;
// a random name is used if that window can't open or is closed. Runs once the
// settings are loaded, before the game's window opens.
void ChooseOnlineName();

}  // namespace nhl3on3
