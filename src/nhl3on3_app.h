// nhl3on3 - ReXGlue Recompiled Project
//
// The title app: finds and prepares the game files, and sets this project's
// defaults for the SDK's settings.

#pragma once

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#include <rex/app/title_app.h>
#include <rex/filesystem/file_system_provider.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/platform/file.h>
#include <rex/result.h>
#include <rex/settings_registry.h>

#include "generated/default/nhl3on3_init.h"
#include "nhl3on3_chat_keyboard.h"
#include "nhl3on3_config.h"
#include "nhl3on3_display.h"
#include "nhl3on3_guest.h"
#include "nhl3on3_native_renderer.h"
#ifdef NHL3ON3_HAS_SDK_INTERNALS
#include "nhl3on3_xenos_hlsl.h"
#endif
#include "nhl3on3_roster.h"
#include "nhl3on3_settings.h"
#include "nhl3on3_stfs.h"
#include "nhl3on3_ui_patch.h"
#include "nhl3on3_username.h"
#include "nhl3on3_window_keys.h"

namespace nhl3on3 {

// Set by main when --game is given, before the SDK sees the command line.
inline std::string& PendingGameArg() {
  static std::string value;
  return value;
}

}  // namespace nhl3on3

class Nhl3on3App : public rex::app::TitleApp {
 public:
  Nhl3on3App() : TitleApp("nhl3on3", kPPCImageConfig) {}

 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    nhl3on3::RegisterConfig(settings);
    display_guard_ = nhl3on3::ConfigureDisplay();
    native_guard_ = nhl3on3::native::ConfigureNativeRenderer();

    // Full XBLA license instead of the trial (same as Xenia's license_mask=1).
    SetDefault(settings, "kernel.license_mask", "1");

    // RecompLauncher keeps saves, settings, caches and logs in its data folder.
    if (const char* data = std::getenv("RECOMPLAUNCHER_DATA"); data && *data) {
      SetDefault(settings, "app.root", data);
      SetDefault(settings, "app.cache_root", (std::filesystem::path(data) / "cache").string());
    }

    // Steam Deck sessions are fullscreen; gamescope already owns the display.
    if (const char* deck = std::getenv("SteamDeck"); deck && deck[0] == '1') {
      SetDefault(settings, "ui.fullscreen", "true");
    }

    // --game is a file or a folder. Without it, look for game/ (installed
    // layout) or game/extracted/ (dev checkout) beside the executable or in
    // any parent.
    std::filesystem::path root;
    if (!nhl3on3::PendingGameArg().empty()) {
      root = ResolveGamePath(std::filesystem::path(nhl3on3::PendingGameArg()));
    } else {
      root = FindGameRoot();
    }
    SetDefault(settings, "title.game_root",
               (root.empty() ? rex::platform::GetExecutableFolder() / "game" : root).string());
    return rex::Ok();
  }

  // The one hook between the settings being loaded and the window opening.
  rex::platform::CrashReporterOptions GetCrashOptions() override {
    nhl3on3::SetConfigPath(REX_PATHS().config_file.Get());
    nhl3on3::ChooseOnlineName();
    return TitleApp::GetCrashOptions();
  }

  rex::Result<void> OnInit() override {
    nhl3on3::window_keys::Attach(GetUI());
    nhl3on3::chat_keyboard::Attach(GetUI());
    nhl3on3::SetUI(&GetUI());
#ifdef NHL3ON3_HAS_SDK_INTERNALS
    if (const char* dir = std::getenv("NHL3_XENOS_SELFTEST")) {
      nhl3on3::native::SelfTest(dir);
    }
#endif
    return TitleApp::OnInit();
  }

  void OnShutdown() override {
    nhl3on3::native::Shutdown();
    nhl3on3::SetUI(nullptr);
    nhl3on3::chat_keyboard::Detach();
    nhl3on3::window_keys::Detach();
    TitleApp::OnShutdown();
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    nhl3on3::SetTitle(&title);
    return TitleApp::OnTitleLaunch(title);
  }

  void OnStop() override {
    TitleApp::OnStop();
    nhl3on3::SetTitle(nullptr);
  }

  // A game/ folder holding the Xbox 360 package instead of the extracted
  // files is unpacked here, on first launch, and the front-end mod is
  // applied. Runs before the runtime opens the game files; the folder itself
  // is mounted afterwards, as title.game_root says.
  rex::Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>> CreateGameSource() override {
    std::filesystem::path root;
    if (auto found = rex::GetSettingsRegistry().Find("title.game_root")) {
      root = (*found)->GetText();
    }
    std::error_code ec;
    if (!root.empty() && !std::filesystem::is_regular_file(root / "default.xex", ec)) {
      nhl3on3::ExtractGamePackage(root);
    }
    nhl3on3::ApplyUiPatches(root);
    nhl3on3::ApplyRoster(root);
    nhl3on3::InstallTextFont(root);
    nhl3on3::native::SetGameFolder(root);
    REXLOG_INFO("[game] saves in {}", REX_PATHS().user_root.Get().string());
    return rex::Ok(std::shared_ptr<rex::filesystem::IFileSystemProvider>{});
  }

 private:
  rex::ScopeGuard display_guard_;
  rex::ScopeGuard native_guard_;

  static std::filesystem::path ResolveGamePath(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
      return path.parent_path();
    }
    if (std::filesystem::is_regular_file(path / "default.xex", ec) || HasGamePackage(path)) {
      return path;
    }
    if (std::filesystem::is_regular_file(path / "extracted" / "default.xex", ec)) {
      return path / "extracted";
    }
    return path;
  }

  static std::filesystem::path FindGameRoot() {
    std::error_code ec;
    for (auto dir = rex::platform::GetExecutableFolder(); !dir.empty(); dir = dir.parent_path()) {
      for (const auto& candidate : {dir / "game", dir / "game" / "extracted"}) {
        if (std::filesystem::is_regular_file(candidate / "default.xex", ec)) {
          return candidate;
        }
        // An STFS package dropped in game/ is unpacked on first launch.
        if (candidate.filename() == "game" && HasGamePackage(candidate)) {
          return candidate;
        }
      }
      if (dir == dir.parent_path()) {
        break;
      }
    }
    return {};
  }

  static bool HasGamePackage(const std::filesystem::path& game_dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(game_dir, ec)) return false;
    for (const auto& item : std::filesystem::directory_iterator(game_dir, ec)) {
      if (!item.is_regular_file(ec) || item.file_size(ec) < 0x10000) continue;
      std::ifstream in(item.path(), std::ios::binary);
      char magic[4]{};
      if (in.read(magic, 4) && (std::memcmp(magic, "CON ", 4) == 0 ||
                                std::memcmp(magic, "LIVE", 4) == 0 ||
                                std::memcmp(magic, "PIRS", 4) == 0)) {
        return true;
      }
    }
    return false;
  }

  // Sets a default at the title layer, which a value from the config file, the
  // environment or the command line overrides.
  static void SetDefault(rex::SettingsRegistry& settings, std::string_view name,
                         std::string_view value) {
    if (auto set = settings.SetText(rex::SettingLayer::kTitle, name, value); !set) {
      REXLOG_WARN("[config] could not default {} to {}", name, value);
    }
  }
};
