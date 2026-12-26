#pragma once

#include <cstdint>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>
#include <rex/ui/ui_system.h>

namespace nhl3on3 {

// The running title, set by the app while a title is launched and null
// otherwise. Host code that outlives a launch checks it before use.
void SetTitle(rex::kernel::TitleRuntime* title);
rex::kernel::GuestMemory* GuestMemory();

// The app's UI system (the window), set by the app on init and null after
// shutdown.
void SetUI(rex::ui::IUISystem* ui);
rex::ui::IUISystem* GuestUI();

// Guest memory base of the calling guest thread; null on any other thread.
inline uint8_t* GuestBase() {
  return rex::ppc::GetBoundThread().base;
}

// Allocates `size` bytes of zeroed system memory the guest may keep, and
// returns its guest address (0 when memory is exhausted).
uint32_t AllocGuestBuffer(uint32_t size);

// Copies a NUL-terminated string into system memory the guest may keep, and
// returns its guest address (0 when memory is exhausted).
uint32_t AllocGuestString(const char* text, uint32_t size);

}  // namespace nhl3on3
