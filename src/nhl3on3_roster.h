#pragma once

#include <filesystem>
#include <string>

namespace nhl3on3 {

// If custom_roster is on and roster/roster.json is found in
// RECOMPLAUNCHER_DATA, beside the executable, or in a parent, and
// roster/headshots/ has images for it, edits the extracted game so those
// players are on the arcade switch list. No-op once that exact roster and
// the current front-end patch are already applied. If custom_roster is off,
// restores the stock arcade files from the pre-roster backups. Must run
// after ApplyUiPatches and before the runtime opens the game files.
void ApplyRoster(const std::filesystem::path& game_dir);

// Downloads the hosted roster pack into RECOMPLAUNCHER_DATA, or beside the
// executable. A failed refresh keeps an already installed pack.
using RosterProgress = void (*)(float amount, const char* text);
bool EnsureCustomRoster(std::string& error, RosterProgress progress = nullptr);

// Windowless RecompLauncher setup step: prints progress lines and exits 0
// when roster/roster.json is in place.
int PrepareCustomRoster();

// Short id shared in the team-play lobby. "stock" when no custom roster is
// applied; otherwise a content hash of version.txt + roster.json + headshots.
// Peers that disagree will desync if they start a match.
std::string RosterOnlineId();

}  // namespace nhl3on3
