// F11 and Alt+Enter. The SDK's window follows its ui.fullscreen setting, but
// no key changes that. The change lasts until the game closes; the next start
// uses the launcher's setting again.

#include "nhl3on3_window_keys.h"

#include <string>

#include <rex/input_keys.h>
#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>

namespace nhl3on3::window_keys {
namespace {

class Listener : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent&) override {}

  void OnInputEvent(rex::InputEvent& e) override {
    if (e.type != rex::InputEvent::Type::kKeyDown || e.handled) {
      return;
    }
    const bool alt_enter = e.key == rex::VirtualKey::kReturn && rex::HasFlags(e.modifiers, rex::KeyModifiers::kAlt);
    if (e.key != rex::VirtualKey::kF11 && !alt_enter) {
      return;
    }
    e.handled = true;  // Enter is also Start with the keyboard as controller
    if (e.repeat) {
      return;
    }
    auto& settings = rex::GetSettingsRegistry();
    const auto current = settings.Find("ui.fullscreen");
    if (!current) {
      return;
    }
    const bool fullscreen = (*current)->GetText() != "true";
    if (auto set = settings.SetText(rex::SettingLayer::kRuntime, "ui.fullscreen", fullscreen ? "true" : "false"); !set) {
      REXLOG_WARN("[display] could not switch to {}", fullscreen ? "fullscreen" : "a window");
      return;
    }
    REXLOG_INFO("[display] switched to {}", fullscreen ? "fullscreen" : "a window");
  }
};

Listener g_listener;
rex::ScopeGuard g_guard;

}  // namespace

void Attach(rex::ui::IUISystem& ui) { g_guard = ui.AddEventListener(g_listener); }

void Detach() { g_guard.Reset(); }

}  // namespace nhl3on3::window_keys
