#include "nhl3on3_guest.h"

#include <atomic>
#include <cstddef>
#include <span>

namespace nhl3on3 {

namespace {
std::atomic<rex::kernel::TitleRuntime*> g_title{nullptr};
}  // namespace

void SetTitle(rex::kernel::TitleRuntime* title) {
  g_title.store(title, std::memory_order_release);
}

namespace {
std::atomic<rex::ui::IUISystem*> g_ui{nullptr};
}  // namespace

void SetUI(rex::ui::IUISystem* ui) {
  g_ui.store(ui, std::memory_order_release);
}

rex::ui::IUISystem* GuestUI() {
  return g_ui.load(std::memory_order_acquire);
}

rex::kernel::GuestMemory* GuestMemory() {
  auto* title = g_title.load(std::memory_order_acquire);
  return title ? &title->GetGuestMemory() : nullptr;
}

uint32_t AllocGuestBuffer(uint32_t size) {
  auto* memory = GuestMemory();
  if (!memory) {
    return 0;
  }
  auto address = memory->Allocate(size, 16, rex::kernel::GuestProtect::kReadWrite,
                                  rex::kernel::GuestHeap::kSystem);
  return address ? *address : 0;
}

uint32_t AllocGuestString(const char* text, uint32_t size) {
  const uint32_t address = AllocGuestBuffer(size);
  if (!address) {
    return 0;
  }
  if (!GuestMemory()->CopyTo(address, std::as_bytes(std::span(text, size)))) {
    (void)GuestMemory()->Free(address);
    return 0;
  }
  return address;
}

}  // namespace nhl3on3
