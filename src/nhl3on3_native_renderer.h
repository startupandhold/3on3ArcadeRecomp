#pragma once

#include <cstdint>
#include <filesystem>

#include <rex/utility.h>

// Native renderer: draws the game's frames with our own Direct3D 12 renderer
// instead of the SDK's Xenos emulation. It reads the XDK Direct3D device the
// guest keeps (a Xenos register file, fetch constants and shader objects) from
// the hooks in nhl3on3_d3d_spike.cpp and presents through its own swapchain on
// the SDK's window. The SDK runs with its null GPU driver meanwhile: guest
// timing, fences and interrupts, nothing drawn.
//
// native_renderer = false (default) leaves the SDK's own renderer in charge.

namespace nhl3on3::native {

// Selects the SDK's null GPU driver while native_renderer is on, now and
// whenever the setting changes. Keep the guard. Call while the app configures:
// the driver is chosen when the modules initialize.
rex::ScopeGuard ConfigureNativeRenderer();

// Where the game's files are; its shaders are compiled from there in the background. Call before
// the game starts.
void SetGameFolder(const std::filesystem::path& folder);

// True when the native renderer draws the frames.
bool Enabled();

// A draw begun by sub_822C87C8, after the original ran. `prim` is the Xenos
// primitive type (4 triangle list, 8 rect list, 0xD quad list...); `data` is the vertex memory the call
// returned, which the caller fills in afterwards. The draw is queued with a copy
// of the device state. Guest thread only.
void OnUserDraw(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t count,
                uint32_t stride, uint32_t data);

// Auto-indexed (sub_822C8C70) and indexed (sub_822C9060) draws, after the
// original ran. Guest thread only.
void OnDrawVertices(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t start,
                    uint32_t count);
void OnDrawIndexed(const uint8_t* base, uint32_t device, uint32_t prim, uint32_t base_vertex,
                   uint32_t start_index, uint32_t count);

// One rectangle of a D3DDevice_Clear, from sub_822D3A58's arguments: pixels of the bound surface,
// the Xenos register values it sets and the clear values.
struct ClearCall {
  int32_t x1, y1, x2, y2;
  float rgba[4];
  float z;
  uint32_t surface, color_info, depth_control, mode;
};
void OnClear(const uint8_t* base, uint32_t device, const ClearCall& call);

// After sub_822C6300 (D3DDevice_Resolve): copies the offscreen target to its
// destination texture and applies the clears. Guest thread only.
void OnResolve(const uint8_t* base, uint32_t device);

// The command-ring range a draw call wrote (device +48 before and after): the
// game patches vertex shaders' fetch instructions into it. Call before the
// OnDraw* for the same draw. Guest thread only.
void OnRingDelta(const uint8_t* base, uint32_t device, uint32_t begin, uint32_t end);
// The device continued its command ring in a new segment (both: last dword written).
void OnRingSegment(const uint8_t* base, uint32_t device, uint32_t old_last, uint32_t new_last);

// Runs the queued draws of `device`; called at the start of every draw call and the Swap,
// when the previous draw's vertex data has been written. Guest thread only.
void FlushDraws(const uint8_t* base, uint32_t device);

// Called on the guest thread at the end of each game frame (the D3D Swap).
void OnGuestSwap(const uint8_t* base, uint32_t device);

// Releases the renderer's GPU objects. Before the UI system goes away.
void Shutdown();

}  // namespace nhl3on3::native
