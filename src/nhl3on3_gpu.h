#pragma once

// The graphics API under the native renderer: Direct3D 12 on Windows, Vulkan on Linux (and on
// Windows on request). It holds only what the renderer needs: textures, color + depth targets,
// per-frame upload memory, draws that read raw guest vertices, and the final picture on the window.
//
// Shaders are HLSL (see nhl3on3_xenos_hlsl.h): cbuffer b0 per stage, Texture t<slot> with
// SamplerState s<slot>, and ByteAddressBuffer t<n> in space1 for vertex data.
//
// One thread at a time (the renderer's lock).

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <rex/platform/native_window.h>

#include "nhl3on3_display.h"

namespace nhl3on3::gpu {

constexpr uint32_t kFramesInFlight = 3;
constexpr size_t kUploadSize = 32u << 20;  // per frame in flight
constexpr size_t kKeptSize = 48u << 20;   // for vertices that stay the same
constexpr uint32_t kTextureSlots = 32;
constexpr uint32_t kSamplerSlots = 16;
constexpr uint32_t kVertexBuffers = 4;

// Component order is that of the Xenos format (host-endian texels).
enum class Format : uint8_t {
  kUnknown, kR8, kRG8, kRGBA8, kB5G6R5, kB5G5R5A1, kB4G4R4A4, kRGB10A2, kBC1, kBC2, kBC3, kBC5,
  kR16F, kRG16F, kRGBA16F, kR32F, kRG32F, kRGBA32F
};

// Four 3-bit selectors from bit 0, as in a Xenos fetch constant: 0-3 a component, 4 zero, 5 one.
constexpr uint32_t kIdentitySwizzle = 0 | 1 << 3 | 2 << 6 | 3 << 9;

struct Texture {
  virtual ~Texture() = default;
  uint32_t width = 0, height = 0, levels = 1;
  bool cube = false;
  Format format = Format::kUnknown;
};

struct RenderTarget {  // RGBA8 color with a 32-bit float depth and 8-bit stencil buffer
  virtual ~RenderTarget() = default;
  uint32_t width = 0, height = 0, samples = 1;
};

struct Shader {
  virtual ~Shader() = default;
};

struct Pipeline {
  virtual ~Pipeline() = default;
};

// Memory the CPU writes and this frame's commands read. `cpu` is null when there is no room.
struct Upload {
  uint8_t* cpu = nullptr;
  size_t offset = 0;
  void* buffer = nullptr;  // the backend's
};

struct TextureDesc {
  uint32_t width = 0, height = 0, levels = 1;
  bool cube = false;
  Format format = Format::kUnknown;
  uint32_t swizzle = kIdentitySwizzle;
  bool target = false;  // CopyTarget may write it
};

struct TextureCopy {
  uint32_t level = 0, face = 0;
  uint32_t width = 0, height = 0;  // texels, whole blocks
  size_t offset = 0;               // in the upload, a multiple of 512
  uint32_t row_pitch = 0;          // bytes, a multiple of 256
};

struct ClearCall {
  bool color = false, depth = false, stencil = false;
  float rgba[4] = {};
  float z = 1.0f;
  uint8_t stencil_value = 0;
  int32_t left = 0, top = 0, right = 0, bottom = 0;
};

// Fixed-function state as the game's registers hold it.
struct PipelineDesc {
  const Shader* vs = nullptr;
  const Shader* ps = nullptr;
  uint32_t blend = 0;          // RB_BLENDCONTROL0
  uint32_t color_mask = 0xF;
  uint32_t depth_control = 0;  // RB_DEPTHCONTROL
  uint32_t mode_control = 0;   // PA_SU_SC_MODE_CNTL
  uint32_t stencil_masks = 0;  // RB_STENCILREFMASK
  bool strip = false;          // 16-bit triangle strip, 0xFFFF restarts
  uint32_t samples = 1;        // of the target it draws into
  bool alpha_to_coverage = false;
  bool alpha_test = true;      // false: the draws never use it, so the shader can leave it out
};

// A sampler from a fetch constant: clamp x, y, z in bits 0-8, mag and min filter in bits 9-10 and
// 11-12 (0 is point), white border in bit 13, mip filter in bits 14-15 (2: the base level only),
// anisotropy in bits 16-18 (2 is 2:1, 5 is 16:1), level bias in 1/32 in bits 19-28 (signed). 0 for a
// slot nobody uses.
constexpr uint32_t kSamplerUsed = 1u << 31;
inline uint32_t SamplerAnisotropy(uint32_t key) {
  const uint32_t ratio = key >> 16 & 7;
  return ratio >= 2 && ratio <= 5 && (key >> 11 & 3) ? 1u << (ratio - 1) : 1;
}
inline float SamplerLevelBias(uint32_t key) { return float(int32_t(key << 3) >> 22) / 32.0f; }

struct DrawCall {
  Pipeline* pipeline = nullptr;
  size_t vs_constants = 0, ps_constants = 0;  // offsets in the frame's upload memory
  size_t constants_size = 0;
  size_t view_constants = SIZE_MAX;  // b1 of vertex shaders with SetViewShaders (Direct3D 12)
  bool bind_only = false;  // make the bindings but do not draw (Direct3D 12)
  uint64_t table = 0;  // set by Draw: the bindings, for drawing the same call again in this frame
  struct {
    bool used = false, cube = false;
    const Texture* texture = nullptr;  // null: white, or a gray cube
  } textures[kTextureSlots];
  std::array<uint32_t, kSamplerSlots> samplers{};
  struct {
    size_t offset = 0, size = 0;
    bool kept = false;  // in Keep's memory, not the frame's
  } vertices[kVertexBuffers];
  uint32_t vertex_buffers = 0;
  float x = 0, y = 0, width = 0, height = 0, min_depth = 0, max_depth = 1;
  uint8_t stencil_ref = 0;
  size_t indices = 0;
  uint32_t index_count = 0;
  bool wide_indices = false;
};

// How a target is copied to a texture: its color (to RGBA8) or its depth (to R32F), one sample of
// each pixel or the average of several, multiplied by `scale`.
struct CopyCall {
  bool depth = false;
  uint32_t first_sample = 0, sample_count = 1;
  float scale = 1.0f;
};

using Pixels = std::function<void(uint32_t width, uint32_t height, std::vector<uint8_t> rgba)>;

class Device {
 public:
  virtual ~Device() = default;
  virtual const char* name() const = 0;
  virtual const char* shader_extension() const = 0;  // of CompileShader's output, for the disk cache

  // Starts recording a frame, first waiting until the GPU is done with that frame's memory.
  virtual bool BeginFrame() = 0;
  // Memory in this frame's upload buffer, at least 16-byte aligned.
  virtual Upload Alloc(size_t size, size_t align) = 0;
  // Memory that keeps its contents from frame to frame, for vertices; null when there is no more. ReleaseKept
  // gives all of it back, which the frames in flight must no longer use.
  virtual Upload Keep(size_t size) = 0;
  virtual void ReleaseKept() = 0;
  // Memory for texture data: at most half of the upload buffer, then more buffers.
  virtual Upload AllocTexture(size_t size) = 0;

  virtual std::shared_ptr<Texture> CreateTexture(const TextureDesc& desc) = 0;
  virtual void CopyToTexture(Texture& texture, const Upload& from, const TextureCopy* copies, size_t count) = 0;
  virtual std::unique_ptr<RenderTarget> CreateRenderTarget(uint32_t width, uint32_t height, uint32_t samples) = 0;
  virtual uint32_t SupportedSamples(uint32_t wanted) const = 0;  // the nearest number of 1, 2 and 4

  virtual void SetTarget(RenderTarget& target) = 0;
  virtual void Clear(RenderTarget& target, const ClearCall& call) = 0;  // the target that is set
  virtual void Draw(DrawCall& call) = 0;
  virtual void CopyTarget(RenderTarget& from, Texture& to, const CopyCall& call) = 0;  // same size

  // These three may be called from any thread.
  // HLSL to the API's bytecode, empty with `error` set on failure; and a shader from bytecode.
  virtual std::vector<uint8_t> CompileShader(const std::string& hlsl, bool vertex, std::string& error) = 0;
  virtual std::unique_ptr<Shader> CreateShader(const std::vector<uint8_t>& code, bool vertex) = 0;
  virtual std::unique_ptr<Pipeline> CreatePipeline(const PipelineDesc& desc) = 0;

  // Reads back an RGBA8 texture, or the window's picture (null), as of now; `done` runs in Present.
  virtual void Read(const Texture* texture, Pixels done) = 0;
  // The same, but runs what was recorded so far and waits for it: `done` has run on return. The
  // target must be set again afterwards.
  virtual bool ReadNow(const Texture& texture, Pixels done) = 0;
  // Shows `front` letterboxed in the window (null: black) and ends the frame. False: device lost.
  virtual bool Present(const Texture* front, uint32_t window_width, uint32_t window_height, PresentMode mode) = 0;
  virtual void WaitIdle() = 0;
  // Direct3D 12 only, null elsewhere: ID3D12Device*, ID3D12CommandQueue* and a texture's ID3D12Resource*.
  virtual void* NativeDevice() const { return nullptr; }
  virtual void* NativeQueue() const { return nullptr; }
  virtual void* NativeTexture(const Texture&) const { return nullptr; }
  // Whether PipelineDesc::alpha_test makes a difference.
  virtual bool SplitsAlphaTest() const { return false; }
  // For NHL3_PERF: how long the GPU worked on the last frame that is done (0: not measured), and of the
  // current frame the render passes begun and the texture copies that had to interrupt one.
  struct Stats {
    double gpu_ms = 0.0;
    uint32_t passes = 0, late_copies = 0;
  };
  virtual Stats GetStats() const { return {}; }
};

struct DeviceDesc {
  rex::NativeWindow window;
  uint32_t width = 1, height = 1;
  bool debug = false;  // the API's validation messages go to the log
  bool timing = false;  // measure Stats::gpu_ms
};

// Null when the API is not available; the reason is logged.
std::unique_ptr<Device> CreateD3D12Device(const DeviceDesc& desc);
std::unique_ptr<Device> CreateVulkanDevice(const DeviceDesc& desc);

// The last picture's place in the window: centered, with its own shape.
struct Letterbox {
  float x, y, width, height;
};
inline Letterbox FitPicture(const Texture& picture, uint32_t window_width, uint32_t window_height) {
  const float aspect = float(picture.width) / float(picture.height ? picture.height : 1);
  float w = float(window_width), h = w / aspect;
  if (h > float(window_height)) h = float(window_height), w = h * aspect;
  return {(float(window_width) - w) * 0.5f, (float(window_height) - h) * 0.5f, w, h};
}

// The full-window copy, entry points `vs` and `ps`.
inline constexpr char kBlitHlsl[] = R"(
Texture2D<float4> t0 : register(t0);
SamplerState s0 : register(s0);
struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };
#ifdef VERTEX
V main(uint id : SV_VertexID) {
  V o; float2 uv = float2((id << 1) & 2, id & 2);
  o.uv = uv; o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
#else
float4 main(V i) : SV_Target { return float4(t0.Sample(s0, i.uv).rgb, 1); }
#endif
)";

// The pixel shader of CopyTarget, drawn with the vertex shader above. SAMPLES is 1, 2 or 4.
inline constexpr char kCopyHlsl[] = R"(
cbuffer C : register(b0) { int first; int count; float scale; float unused; };
#if SAMPLES > 1
Texture2DMS<float4> t0 : register(t0);
#define LOAD(p, i) t0.Load(p, i)
#else
Texture2D<float4> t0 : register(t0);
#define LOAD(p, i) t0.Load(int3(p, 0))
#endif
struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };
float4 main(V i) : SV_Target {
  int2 p = int2(i.p.xy);
  float4 sum = float4(0, 0, 0, 0);
  for (int s = 0; s < count; ++s) sum += LOAD(p, first + s);
  return sum * (scale / float(count));
}
)";
struct CopyConstants {
  int32_t first, count;
  float scale, unused;
};

}  // namespace nhl3on3::gpu
