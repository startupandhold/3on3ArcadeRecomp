// The game polls each controller for chatpad keystrokes (XamInputGetKeystrokeEx
// with XINPUT_FLAG_KEYBOARD) and hands them to the on-screen keyboard
// (stdvirkb): Backspace, Enter, Shift, Caps Lock, Escape and Space by virtual
// key, anything else by its character. While that keyboard is shown, keys
// typed on the PC are queued here as such keystrokes, and kept from the
// keyboard-as-controller emulation.

#include "nhl3on3_chat_keyboard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string_view>

#include <rex/bit.h>
#include <rex/input_keys.h>
#include <rex/logging/log_category.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>

namespace nhl3on3::chat_keyboard {
namespace {

using rex::KeyModifiers;
using rex::VirtualKey;

constexpr uint8_t kDevTypeKeyboard = 2;
constexpr uint16_t kKeystrokeKeyDown = 0x0001;
constexpr size_t kMaxQueued = 64;
// The game keeps one typed character until the keyboard has taken it, and
// drops any keystroke it polls meanwhile; it polls and consumes once a frame.
constexpr auto kKeystrokeInterval = std::chrono::milliseconds(40);

struct Keystroke {
  uint16_t virtual_key;
  uint16_t unicode;
};

std::atomic<bool> g_shown{false};
std::mutex g_mutex;
std::deque<Keystroke> g_queue;
std::chrono::steady_clock::time_point g_last_pop;
rex::ScopeGuard g_listener_guard;

void StoreBE16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}

void Queue(uint16_t virtual_key, uint16_t unicode) {
  std::lock_guard lock(g_mutex);
  if (g_queue.size() < kMaxQueued) {
    g_queue.push_back({virtual_key, unicode});
  }
}

class Listener : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent&) override {}

  void OnInputEvent(rex::InputEvent& e) override {
    if (!g_shown) {
      return;
    }
    if (e.type == rex::InputEvent::Type::kKeyDown) {
      if (rex::HasFlags(e.modifiers, KeyModifiers::kAlt) ||
          rex::HasFlags(e.modifiers, KeyModifiers::kCtrl)) {
        return;
      }
      const auto key = e.key;
      if (key >= VirtualKey::kF1 && key <= VirtualKey::kF24) {
        return;
      }
      if (key == VirtualKey::kBack || key == VirtualKey::kReturn || key == VirtualKey::kEscape) {
        Queue(uint16_t(key), 0);
      }
      // Characters arrive as kKeyChar.
      e.handled = true;
    } else if (e.type == rex::InputEvent::Type::kKeyChar) {
      const uint32_t c = e.character;
      if (c < 0x20 || c > 0xFFFF || c == 0x7F) {
        return;
      }
      // Only Space goes by virtual key; 0 keeps a character from being read as
      // one of the function keys.
      Queue(c == ' ' ? uint16_t(VirtualKey::kSpace) : 0, uint16_t(c));
      e.handled = true;
    }
  }
};

Listener g_listener;

}  // namespace

void Attach(rex::ui::IUISystem& ui) {
  g_listener_guard = ui.AddEventListener(g_listener);
}

void Detach() {
  g_listener_guard.Reset();
}

void NoteUiTrace(std::string_view text) {
  bool shown;
  if (text.starts_with("showKeyBoardGui(")) {
    shown = true;
  } else if (text.starts_with("hideKeyBoardGui()")) {
    shown = false;
  } else {
    return;
  }
  if (g_shown.exchange(shown) == shown) {
    return;
  }
  if (!shown) {
    std::lock_guard lock(g_mutex);
    g_queue.clear();
  }
  REXLOG_INFO("[ui] on-screen keyboard {}; PC keyboard typing {}", shown ? "shown" : "hidden",
              shown ? "on" : "off");
}

bool GetCapabilities(uint8_t* base, uint32_t capabilities) {
  if (!g_shown || !capabilities) {
    return false;
  }
  uint8_t* caps = base + capabilities;
  std::fill(caps, caps + 20, uint8_t(0));
  caps[0] = kDevTypeKeyboard;
  return true;
}

bool PopKeystroke(uint8_t* base, uint32_t keystroke, uint8_t user_index) {
  if (!g_shown || !keystroke) {
    return false;
  }
  std::lock_guard lock(g_mutex);
  const auto now = std::chrono::steady_clock::now();
  if (g_queue.empty() || now - g_last_pop < kKeystrokeInterval) {
    return false;
  }
  g_last_pop = now;
  const Keystroke event = g_queue.front();
  g_queue.pop_front();
  uint8_t* out = base + keystroke;
  StoreBE16(out, event.virtual_key);
  StoreBE16(out + 2, event.unicode);
  StoreBE16(out + 4, kKeystrokeKeyDown);
  out[6] = user_index;
  out[7] = 0;
  return true;
}

}  // namespace nhl3on3::chat_keyboard
