#include "nhl3on3_username.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/file.h>

#include "nhl3on3_config.h"
#include "nhl3on3_settings.h"

#if REX_PLATFORM_WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>

#include <cerrno>
extern char** environ;
#endif

namespace nhl3on3 {
namespace {

// What a gamertag may hold: the lobby's text protocol splits on the rest.
std::string CleanName(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' ||
        c == '_') {
      out += c;
    } else if (c == ' ' && !out.empty()) {
      out += '_';
    }
  }
  out.resize(std::min<size_t>(out.size(), 15));
  return out;
}

// Runs the window and waits for it. False if it couldn't run or no name was
// chosen.
bool RunWindow(const std::string& name, const std::filesystem::path& output) {
#if REX_PLATFORM_WIN32
  const std::filesystem::path program = rex::platform::GetExecutableFolder() / "nhl3on3-username.exe";
  const std::wstring quoted_program = L"\"" + program.wstring() + L"\"";
  // The program reads its arguments as UTF-8. A path can't hold a quote, and
  // this one ends in a file name, not a backslash.
  const std::wstring quoted_output = L"\"" + output.wstring() + L"\"";
  const std::wstring wide_name(name.begin(), name.end());
  return _wspawnl(_P_WAIT, program.c_str(), quoted_program.c_str(), wide_name.c_str(),
                  quoted_output.c_str(), nullptr) == 0;
#else
  const std::string program = (rex::platform::GetExecutableFolder() / "nhl3on3-username").string();
  std::string name_arg = name;
  std::string output_arg = output.string();
  char* argv[] = {const_cast<char*>(program.c_str()), name_arg.data(), output_arg.data(), nullptr};
  pid_t pid = 0;
  if (posix_spawn(&pid, program.c_str(), nullptr, nullptr, argv, environ) != 0) {
    return false;
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      return false;
    }
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

}  // namespace

void ChooseOnlineName() {
  const std::string before = NHL3_CFG(online_gamertag);
  const bool asked = NHL3_CFG(online_name_prompt);
  if (!NHL3_CFG(online) || (!asked && !before.empty())) {
    return;
  }
  std::string name = CleanName(before);
  if (name.empty()) {
    // Otherwise everyone who never set one would be "User".
    name = "Player" + std::to_string(1000 + std::random_device{}() % 9000);
  }
  std::error_code ec;
  const std::filesystem::path output =
      std::filesystem::temp_directory_path(ec) /
      ("nhl3on3-username-" + std::to_string(std::random_device{}()) + ".txt");
  if (!ec && RunWindow(name, output)) {
    std::string chosen;
    std::getline(std::ifstream(output, std::ios::binary), chosen);
    if (chosen = CleanName(chosen); !chosen.empty()) {
      name = chosen;
    }
  } else {
    REXLOG_INFO("[net] no username was chosen");
    if (!before.empty()) {
      name = before;
    }
  }
  std::filesystem::remove(output, ec);
  if (name != before) {
    REXLOG_INFO("[net] online gamertag is now {}", name);
    if (auto set = GetConfig().online_gamertag.Set(rex::SettingLayer::kRuntime, name); !set) {
      REXLOG_WARN("[net] could not set the gamertag");
    }
    SaveSetting("online_gamertag", "\"" + name + "\"");
  }
  if (asked) {
    SaveSetting("online_name_prompt", "false");
  }
}

}  // namespace nhl3on3
