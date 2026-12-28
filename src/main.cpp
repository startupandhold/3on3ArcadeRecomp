// nhl3on3 - ReXGlue Recompiled Project

#include "nhl3on3_app.h"

#include <string>
#include <vector>

#include <rex/app/title_app.h>
#include <rex/cli.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

namespace {

int RunTitle(const rex::CLIArgList& raw) {
  std::vector<std::string> kept;
  const auto all = raw.GetAll();
  for (size_t i = 0; i < all.size(); ++i) {
    const std::string& arg = all[i];
    if (arg == "--prepare-roster") {
      return nhl3on3::PrepareCustomRoster();
    }
    if (arg == "--game" && i + 1 < all.size()) {
      nhl3on3::PendingGameArg() = all[++i];
      continue;
    }
    if (arg.rfind("--game=", 0) == 0) {
      nhl3on3::PendingGameArg() = arg.substr(7);
      continue;
    }
    kept.push_back(arg);
  }

  const rex::CLIArgList args = rex::CLIArgList::Parse(kept);
  Nhl3on3App app;
  if (app.Init(args) && app.LaunchTitle()) {
    app.Run();
  }
  return app.Shutdown();
}

}  // namespace

#if REX_PLATFORM_WIN32
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  return rex::app::detail::RunGuarded(
      [] { return RunTitle(rex::app::detail::GetWindowsCommandLine()); });
}
#endif

int main(int argc, char** argv) {
  return rex::app::detail::RunGuarded(
      [&] { return RunTitle(rex::CLIArgList::Parse(argc, argv)); });
}
