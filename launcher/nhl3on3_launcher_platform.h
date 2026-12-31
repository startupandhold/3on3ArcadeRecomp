#pragma once

#include <filesystem>
#include <string>

// What the launcher needs from the operating system. One file per system:
// nhl3on3_launcher_platform_win.cpp (WinHTTP, CryptoAPI NG, Windows' tar.exe)
// and nhl3on3_launcher_platform_posix.cpp (curl or wget, sha256sum, tar,
// python3), so the launcher links nothing new.
namespace platform {

// File names in the install folder, and of the release's archive for this system.
extern const char* const kGameName;
extern const char* const kLauncherName;
extern const char* const kArchiveSuffix;

// UTF-8 text (what ImGui and SDL use) to a path and back.
std::filesystem::path Path(const std::string& utf8);
std::string Utf8(const std::filesystem::path& path);
// An environment variable in UTF-8; empty when unset.
std::string Env(const char* name);

// The body of `url`; false on any error or a status other than 200.
bool HttpGet(const std::string& url, std::string& out, int timeout_sec);
bool HttpDownload(const std::string& url, const std::filesystem::path& dest);
// Makes running and later HTTP calls fail, so the launcher can close.
void CancelHttp();

// Lower case hex digest; empty when the file can't be read.
std::string Sha256(const std::filesystem::path& file);
// Unpacks a .zip or .tar.gz into an existing folder.
bool Unpack(const std::filesystem::path& archive, const std::filesystem::path& dir);

// Puts `from` in the place of `to`, which may be a running program's file.
bool InstallFile(const std::filesystem::path& from, const std::filesystem::path& to);
// Once at start: removes what InstallFile left behind and, on Windows, the
// "downloaded from the internet" mark that makes it ask before every start.
void PrepareFolder(const std::filesystem::path& dir);

bool GameRunning(const std::filesystem::path& exe);
// Starts a program that outlives the launcher. `args` is a command line tail.
bool StartProgram(const std::filesystem::path& exe, const std::string& args, std::string& error);

}  // namespace platform
