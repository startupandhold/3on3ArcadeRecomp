#pragma once

namespace rex::ui {
class IUISystem;
}

namespace nhl3on3::window_keys {

// F11 and Alt+Enter switch between fullscreen and a window. UI thread.
void Attach(rex::ui::IUISystem& ui);

// Before the UI system goes away.
void Detach();

}  // namespace nhl3on3::window_keys
