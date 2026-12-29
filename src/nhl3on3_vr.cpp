// VR: see nhl3on3_vr.h. Three threads are involved:
//  - game thread: aims the game's camera from the head, so that the game leaves nothing out that
//    could be seen from there (nhl3on3_display.cpp), and keeps time with the headset;
//  - render thread: draws the frame for both eyes (RenderEyes in nhl3on3_native_renderer.cpp);
//  - XR thread: runs the OpenXR frame loop and copies the latest pictures into the headset's
//    swapchains, each with the pose it was drawn from, so that the runtime can correct it to where
//    the head is by then. It goes on while the game loads.
// The GPU work of both goes to the renderer's queue, which keeps it in order.

#include "nhl3on3_vr.h"

#include "nhl3on3_config.h"

#include <rex/logging/log_category.h>

#if !defined(_WIN32)

namespace nhl3on3::vr {

bool Enabled() { return false; }
void SetRink(const float*, const float*) {}
bool Head(HeadInRink&) { return false; }
bool HoldFrame() { return false; }
bool PadGesture(bool, float, float) { return false; }
void Start(void*, void*) {}
bool GetEyes(Eyes&) { return false; }
bool FromGame(const EyeView&, const float[4][4], EyeTransform&) { return false; }
void FromPanel(const EyeView&, EyeTransform&) {}
bool FromSign(const EyeView&, int, EyeTransform&) { return false; }
bool InScoreBox(float, float, float, float) { return false; }
void FromRoom(const EyeView&, EyeTransform&) {}
size_t Room(RoomVertex*) { return 0; }
std::mutex& QueueMutex() {
  static std::mutex mutex;
  return mutex;
}
void Submit(void*, void*, const Eyes*) {}

}  // namespace nhl3on3::vr

#else

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <format>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "nhl3on3_settings.h"

namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using nhl3on3::vr::EyeView;

enum Slot { kLeft = 0, kRight = 1, kScreen = 2, kSlots = 3 };

ID3D12Device* g_device = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
std::atomic<uint32_t> g_eye_width{0}, g_eye_height{0};

// --- matrices and vectors, row-major for column vectors -----------------------

using Vec = std::array<double, 3>;
using Mat = std::array<std::array<double, 4>, 4>;

double Dot(const Vec& a, const Vec& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec Cross(const Vec& a, const Vec& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
Vec Turn(const float q[4], const Vec& v) {
  const Vec axis{q[0], q[1], q[2]};
  Vec t = Cross(axis, v);
  for (double& c : t) c *= 2.0;
  const Vec u = Cross(axis, t);
  return {v[0] + t[0] * q[3] + u[0], v[1] + t[1] * q[3] + u[1], v[2] + t[2] * q[3] + u[2]};
}

Mat operator*(const Mat& a, const Mat& b) {
  Mat out{};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      for (int k = 0; k < 4; ++k) out[r][c] += a[r][k] * b[k][c];
  return out;
}

bool Invert(Mat m, Mat& out) {
  out = {};
  for (int i = 0; i < 4; ++i) out[i][i] = 1.0;
  for (int c = 0; c < 4; ++c) {
    int pivot = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::fabs(m[r][c]) > std::fabs(m[pivot][c])) pivot = r;
    if (std::fabs(m[pivot][c]) < 1e-12) return false;
    std::swap(m[c], m[pivot]);
    std::swap(out[c], out[pivot]);
    const double d = 1.0 / m[c][c];
    for (int k = 0; k < 4; ++k) m[c][k] *= d, out[c][k] *= d;
    for (int r = 0; r < 4; ++r) {
      if (r == c) continue;
      const double f = m[r][c];
      for (int k = 0; k < 4; ++k) m[r][k] -= f * m[c][k], out[r][k] -= f * out[c][k];
    }
  }
  return true;
}

void Store(const Mat& m, float out[4][4]) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) out[r][c] = float(m[r][c]);
}

// --- the headset's state, shared by the threads --------------------------------

std::mutex g_views_mutex;
std::condition_variable g_frame_ready;
std::array<EyeView, 2> g_views{};
bool g_tracking = false;
uint64_t g_frame_count = 0;
double g_floor = -1.5;  // the floor's height in the room (LOCAL starts near the eyes)

// Half the size of what is shown of the arena, in game units: to just outside the boards.
constexpr double kRinkWidth = 10.3, kRinkLength = 24.3;

// Where the rink is in the room: centre ice, the direction of the far end (turned from -z about the
// vertical axis) and metres per game unit.
struct Place {
  Vec centre{0.0, -0.45, -0.95};
  double yaw = 0.0;
  double scale = 0.025;
};
Place g_place;               // under g_views_mutex, like the rest here
Vec g_rink_up{0, 1, 0}, g_rink_ahead{0, 0, -1};
bool g_recenter = false;

Vec HeadPosition() {
  Vec out;
  for (int i = 0; i < 3; ++i) out[i] = (g_views[0].position[i] + g_views[1].position[i]) * 0.5;
  return out;
}

// Puts the rink in front of the player, its long side leading away. Holds g_views_mutex.
void PlaceRink() {
  const Vec head = HeadPosition();
  Vec look = Turn(g_views[0].orientation, {0, 0, -1});
  if (std::hypot(look[0], look[2]) < 0.2) look = Turn(g_views[0].orientation, {0, 1, 0});
  g_place.yaw = std::atan2(-look[0], -look[2]);
  const double distance = NHL3_CFG(vr_table_distance);
  g_place.scale = std::clamp(double(NHL3_CFG(vr_scale)), 0.002, 1.0);
  g_place.centre = {head[0] - std::sin(g_place.yaw) * distance, head[1] - NHL3_CFG(vr_table_height),
                    head[2] - std::cos(g_place.yaw) * distance};
  REXLOG_INFO("VR: rink placed at ({:.2f}, {:.2f}, {:.2f}), {:.2f} m long", g_place.centre[0],
              g_place.centre[1], g_place.centre[2], g_place.scale * 2.0 * kRinkLength);
}

// The rink's axes in the room.
Vec RoomRight() { return {std::cos(g_place.yaw), 0.0, -std::sin(g_place.yaw)}; }
Vec RoomAhead() { return {-std::sin(g_place.yaw), 0.0, -std::cos(g_place.yaw)}; }

// Room to an eye's clip space (depth 0 to 1).
Mat EyeClip(const EyeView& eye) {
  const Vec right = Turn(eye.orientation, {1, 0, 0}), up = Turn(eye.orientation, {0, 1, 0}),
            ahead = Turn(eye.orientation, {0, 0, -1});
  const Vec at{eye.position[0], eye.position[1], eye.position[2]};
  Mat view{};
  for (int c = 0; c < 3; ++c) view[0][c] = right[c], view[1][c] = up[c], view[2][c] = ahead[c];
  view[0][3] = -Dot(right, at), view[1][3] = -Dot(up, at), view[2][3] = -Dot(ahead, at);
  view[3][3] = 1.0;
  const double l = -eye.tan_left, r = eye.tan_right, t = eye.tan_up, b = -eye.tan_down;
  constexpr double kNear = 0.03, kFar = 60.0;
  Mat projection{};
  projection[0][0] = 2.0 / (r - l), projection[0][2] = -(r + l) / (r - l);
  projection[1][1] = 2.0 / (t - b), projection[1][2] = -(t + b) / (t - b);
  projection[2][2] = kFar / (kFar - kNear), projection[2][3] = -kNear * kFar / (kFar - kNear);
  projection[3][2] = 1.0;
  return projection * view;
}

// --- pictures from the render thread --------------------------------------------

struct Image {
  ComPtr<ID3D12Resource> texture;
  EyeView view{};
};
std::mutex g_queue_mutex;
std::array<Image, kSlots> g_images;  // under g_queue_mutex
bool g_stereo = false;

// --- XR thread ------------------------------------------------------------------

#define NHL3ON3_XR_FUNCTIONS(X)              \
  X(xrDestroyInstance)                       \
  X(xrGetInstanceProperties)                 \
  X(xrGetSystem)                             \
  X(xrGetSystemProperties)                   \
  X(xrGetD3D12GraphicsRequirementsKHR)       \
  X(xrCreateSession)                         \
  X(xrDestroySession)                        \
  X(xrPollEvent)                             \
  X(xrBeginSession)                          \
  X(xrEndSession)                            \
  X(xrEnumerateViewConfigurationViews)       \
  X(xrEnumerateSwapchainFormats)             \
  X(xrCreateSwapchain)                       \
  X(xrDestroySwapchain)                      \
  X(xrEnumerateSwapchainImages)              \
  X(xrAcquireSwapchainImage)                 \
  X(xrWaitSwapchainImage)                    \
  X(xrReleaseSwapchainImage)                 \
  X(xrCreateReferenceSpace)                  \
  X(xrWaitFrame)                             \
  X(xrBeginFrame)                            \
  X(xrEndFrame)                              \
  X(xrLocateViews)                           \
  X(xrLocateSpace)                           \
  X(xrResultToString)

struct Xr {
  PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr = nullptr;
  PFN_xrCreateInstance xrCreateInstance = nullptr;
#define X(name) PFN_##name name = nullptr;
  NHL3ON3_XR_FUNCTIONS(X)
#undef X
};
Xr xr;

XrInstance g_instance = XR_NULL_HANDLE;

std::string ResultName(XrResult result) {
  char buffer[XR_MAX_RESULT_STRING_SIZE] = {};
  if (g_instance && xr.xrResultToString &&
      XR_SUCCEEDED(xr.xrResultToString(g_instance, result, buffer))) {
    return buffer;
  }
  return std::to_string(int(result));
}

bool Check(XrResult result, const char* what) {
  if (XR_FAILED(result)) {
    REXLOG_ERROR("VR: {} failed: {}", what, ResultName(result));
    return false;
  }
  return true;
}

// Draws a texture into a swapchain image with a full-screen triangle,
// converting the guest's gamma-encoded colour for sRGB swapchains.
constexpr char kBlitShader[] = R"(
cbuffer Constants : register(b0) { float2 uv_scale; float decode; float pad; };
Texture2D source : register(t0);
SamplerState linear_clamp : register(s0);
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
  V o;
  float2 uv = float2((id << 1) & 2, id & 2);
  o.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  o.uv = uv;
  return o;
}
float4 ps(V i) : SV_Target {
  float3 c = source.Sample(linear_clamp, i.uv * uv_scale).rgb;
  if (decode > 0.5) {
    c = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
  }
  return float4(c, 1.0);
}
)";

struct Swapchain {
  XrSwapchain handle = XR_NULL_HANDLE;
  int32_t width = 0, height = 0;
  std::vector<ID3D12Resource*> images;
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  UINT rtv_size = 0;
};

struct XrState {
  XrSystemId system = XR_NULL_SYSTEM_ID;
  XrSession session = XR_NULL_HANDLE;
  XrSpace local = XR_NULL_HANDLE, stage = XR_NULL_HANDLE;
  XrSessionState state = XR_SESSION_STATE_UNKNOWN;
  bool running = false;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  bool decode = false;
  Swapchain eyes[2];
  Swapchain screen;

  ComPtr<ID3D12RootSignature> root_signature;
  ComPtr<ID3D12PipelineState> pipeline;
  ComPtr<ID3D12DescriptorHeap> srv_heap;
  UINT srv_size = 0;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  uint64_t fence_value = 0;
  HANDLE event = nullptr;
  std::array<ComPtr<ID3D12Resource>, kSlots> in_use;
};
XrState g_xr;

bool LoadOpenXr() {
  HMODULE loader = LoadLibraryW(L"openxr_loader.dll");
  if (!loader) {
    REXLOG_ERROR("VR: openxr_loader.dll not found next to the game");
    return false;
  }
  xr.xrGetInstanceProcAddr =
      reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(loader, "xrGetInstanceProcAddr"));
  if (!xr.xrGetInstanceProcAddr) {
    return false;
  }
  return XR_SUCCEEDED(xr.xrGetInstanceProcAddr(
      XR_NULL_HANDLE, "xrCreateInstance",
      reinterpret_cast<PFN_xrVoidFunction*>(&xr.xrCreateInstance)));
}

bool LoadInstanceFunctions() {
#define X(name)                                                                       \
  if (XR_FAILED(xr.xrGetInstanceProcAddr(g_instance, #name,                           \
                                         reinterpret_cast<PFN_xrVoidFunction*>(&xr.name)))) { \
    REXLOG_ERROR("VR: OpenXR runtime lacks " #name);                                  \
    return false;                                                                     \
  }
  NHL3ON3_XR_FUNCTIONS(X)
#undef X
  return true;
}

bool CreateBlitPipeline() {
  HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile"))
                          : nullptr;
  auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
      GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
  if (!compile || !serialize) {
    REXLOG_ERROR("VR: d3dcompiler_47.dll or D3D12SerializeRootSignature unavailable");
    return false;
  }
  ComPtr<ID3DBlob> vs, ps, errors;
  if (FAILED(compile(kBlitShader, sizeof(kBlitShader) - 1, "vr_blit", nullptr, nullptr, "vs",
                     "vs_5_0", 0, 0, &vs, &errors)) ||
      FAILED(compile(kBlitShader, sizeof(kBlitShader) - 1, "vr_blit", nullptr, nullptr, "ps",
                     "ps_5_0", 0, 0, &ps, &errors))) {
    REXLOG_ERROR("VR: blit shader: {}",
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return false;
  }

  D3D12_DESCRIPTOR_RANGE range = {};
  range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  range.NumDescriptors = 1;
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable.NumDescriptorRanges = 1;
  params[0].DescriptorTable.pDescriptorRanges = &range;
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants.Num32BitValues = 4;
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_STATIC_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC root = {};
  root.NumParameters = 2;
  root.pParameters = params;
  root.NumStaticSamplers = 1;
  root.pStaticSamplers = &sampler;
  ComPtr<ID3DBlob> blob;
  if (FAILED(serialize(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
      FAILED(g_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                           IID_PPV_ARGS(&g_xr.root_signature)))) {
    REXLOG_ERROR("VR: blit root signature failed");
    return false;
  }

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
  pso.pRootSignature = g_xr.root_signature.Get();
  pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pso.SampleMask = UINT_MAX;
  pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pso.RasterizerState.DepthClipEnable = TRUE;
  pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pso.NumRenderTargets = 1;
  pso.RTVFormats[0] = g_xr.format;
  pso.SampleDesc.Count = 1;
  if (FAILED(g_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&g_xr.pipeline)))) {
    REXLOG_ERROR("VR: blit pipeline failed");
    return false;
  }

  D3D12_DESCRIPTOR_HEAP_DESC heap = {};
  heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  heap.NumDescriptors = kSlots;
  heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (FAILED(g_device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&g_xr.srv_heap)))) {
    return false;
  }
  g_xr.srv_size = g_device->GetDescriptorHandleIncrementSize(heap.Type);
  if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&g_xr.allocator))) ||
      FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         g_xr.allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&g_xr.list))) ||
      FAILED(g_xr.list->Close()) ||
      FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_xr.fence)))) {
    return false;
  }
  g_xr.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  return g_xr.event != nullptr;
}

bool CreateSwapchain(Swapchain& swapchain, int32_t width, int32_t height) {
  XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  info.format = g_xr.format;
  info.sampleCount = 1;
  info.width = uint32_t(width);
  info.height = uint32_t(height);
  info.faceCount = 1;
  info.arraySize = 1;
  info.mipCount = 1;
  if (!Check(xr.xrCreateSwapchain(g_xr.session, &info, &swapchain.handle), "xrCreateSwapchain")) {
    return false;
  }
  swapchain.width = width;
  swapchain.height = height;
  uint32_t count = 0;
  xr.xrEnumerateSwapchainImages(swapchain.handle, 0, &count, nullptr);
  std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
  if (!Check(xr.xrEnumerateSwapchainImages(
                 swapchain.handle, count, &count,
                 reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())),
             "xrEnumerateSwapchainImages")) {
    return false;
  }
  D3D12_DESCRIPTOR_HEAP_DESC heap = {};
  heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  heap.NumDescriptors = count;
  if (FAILED(g_device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&swapchain.rtv_heap)))) {
    return false;
  }
  swapchain.rtv_size = g_device->GetDescriptorHandleIncrementSize(heap.Type);
  D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
  rtv.Format = g_xr.format;
  rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  D3D12_CPU_DESCRIPTOR_HANDLE handle = swapchain.rtv_heap->GetCPUDescriptorHandleForHeapStart();
  for (auto& image : images) {
    swapchain.images.push_back(image.texture);
    g_device->CreateRenderTargetView(image.texture, &rtv, handle);
    handle.ptr += swapchain.rtv_size;
  }
  return true;
}

bool CreateSession() {
  XrGraphicsRequirementsD3D12KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
  if (!Check(xr.xrGetD3D12GraphicsRequirementsKHR(g_instance, g_xr.system, &requirements),
             "xrGetD3D12GraphicsRequirementsKHR")) {
    return false;
  }
  const LUID luid = g_device->GetAdapterLuid();
  if (luid.LowPart != requirements.adapterLuid.LowPart ||
      luid.HighPart != requirements.adapterLuid.HighPart) {
    REXLOG_WARN("VR: the headset runtime wants a different GPU than the game is using");
  }
  XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
  binding.device = g_device;
  binding.queue = g_queue;
  XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
  info.next = &binding;
  info.systemId = g_xr.system;
  if (!Check(xr.xrCreateSession(g_instance, &info, &g_xr.session), "xrCreateSession")) {
    return false;
  }
  XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  space.poseInReferenceSpace.orientation.w = 1.0f;
  if (!Check(xr.xrCreateReferenceSpace(g_xr.session, &space, &g_xr.local),
             "xrCreateReferenceSpace")) {
    return false;
  }
  space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;  // knows the floor; optional
  if (XR_FAILED(xr.xrCreateReferenceSpace(g_xr.session, &space, &g_xr.stage))) {
    g_xr.stage = XR_NULL_HANDLE;
  }

  uint32_t count = 0;
  xr.xrEnumerateSwapchainFormats(g_xr.session, 0, &count, nullptr);
  std::vector<int64_t> formats(count);
  xr.xrEnumerateSwapchainFormats(g_xr.session, count, &count, formats.data());
  for (DXGI_FORMAT preferred : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}) {
    if (std::find(formats.begin(), formats.end(), int64_t(preferred)) != formats.end()) {
      g_xr.format = preferred;
      break;
    }
  }
  if (g_xr.format == DXGI_FORMAT_UNKNOWN) {
    REXLOG_ERROR("VR: the runtime offers no 8-bit RGBA swapchain format");
    return false;
  }
  g_xr.decode = g_xr.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                g_xr.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

  std::array<XrViewConfigurationView, 2> views{};
  for (auto& view : views) {
    view.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
  }
  count = 2;
  if (!Check(xr.xrEnumerateViewConfigurationViews(g_instance, g_xr.system,
                                                   XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                   &count, views.data()),
             "xrEnumerateViewConfigurationViews") ||
      !CreateBlitPipeline()) {
    return false;
  }
  const double scale = std::clamp(NHL3_CFG(vr_resolution), 0.3, 2.0);
  for (auto& view : views) {
    view.recommendedImageRectWidth =
        std::min(uint32_t(view.recommendedImageRectWidth * scale), view.maxImageRectWidth);
    view.recommendedImageRectHeight =
        std::min(uint32_t(view.recommendedImageRectHeight * scale), view.maxImageRectHeight);
  }
  g_eye_width = views[0].recommendedImageRectWidth;
  g_eye_height = views[0].recommendedImageRectHeight;
  for (int eye = 0; eye < 2; ++eye) {
    if (!CreateSwapchain(g_xr.eyes[eye], int32_t(views[eye].recommendedImageRectWidth),
                         int32_t(views[eye].recommendedImageRectHeight))) {
      return false;
    }
  }
  if (!CreateSwapchain(g_xr.screen, 1920, 1080)) {
    return false;
  }
  REXLOG_INFO("VR: session ready, eyes {}x{}, swapchain format {}{}",
              views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight,
              int(g_xr.format), g_xr.decode ? " (sRGB)" : "");
  return true;
}

void HandleEvents(bool& quit) {
  XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
  while (xr.xrPollEvent(g_instance, &event) == XR_SUCCESS) {
    if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      const auto& changed = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
      g_xr.state = changed.state;
      REXLOG_INFO("VR: session state {}", int(changed.state));
      if (changed.state == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
        begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        g_xr.running = Check(xr.xrBeginSession(g_xr.session, &begin), "xrBeginSession");
      } else if (changed.state == XR_SESSION_STATE_STOPPING) {
        xr.xrEndSession(g_xr.session);
        g_xr.running = false;
      } else if (changed.state == XR_SESSION_STATE_EXITING ||
                 changed.state == XR_SESSION_STATE_LOSS_PENDING) {
        g_xr.running = false;
        quit = true;
      }
    } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
      g_xr.running = false;
      quit = true;
    }
    event = {XR_TYPE_EVENT_DATA_BUFFER};
  }
}

EyeView ToEyeView(const XrView& view) {
  EyeView eye{};
  eye.position[0] = view.pose.position.x;
  eye.position[1] = view.pose.position.y;
  eye.position[2] = view.pose.position.z;
  eye.orientation[0] = view.pose.orientation.x;
  eye.orientation[1] = view.pose.orientation.y;
  eye.orientation[2] = view.pose.orientation.z;
  eye.orientation[3] = view.pose.orientation.w;
  eye.tan_left = std::tan(-view.fov.angleLeft);
  eye.tan_right = std::tan(view.fov.angleRight);
  eye.tan_up = std::tan(view.fov.angleUp);
  eye.tan_down = std::tan(-view.fov.angleDown);
  return eye;
}

XrPosef ToPose(const EyeView& eye) {
  XrPosef pose;
  pose.position = {eye.position[0], eye.position[1], eye.position[2]};
  pose.orientation = {eye.orientation[0], eye.orientation[1], eye.orientation[2],
                      eye.orientation[3]};
  return pose;
}

// The flat screen: behind the rink's place, at the height the eyes had.
XrPosef ScreenPose() {
  std::lock_guard lock(g_views_mutex);
  const Vec ahead = RoomAhead();
  const double distance = NHL3_CFG(vr_screen_distance) - NHL3_CFG(vr_table_distance);
  XrPosef pose{};
  pose.orientation.y = float(std::sin(g_place.yaw * 0.5));
  pose.orientation.w = float(std::cos(g_place.yaw * 0.5));
  pose.position = {float(g_place.centre[0] + ahead[0] * distance),
                   float(g_place.centre[1] + NHL3_CFG(vr_table_height)),
                   float(g_place.centre[2] + ahead[2] * distance)};
  return pose;
}

void FindFloor(XrTime time) {
  if (!g_xr.stage) {
    return;
  }
  XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
  if (XR_SUCCEEDED(xr.xrLocateSpace(g_xr.stage, g_xr.local, time, &location)) &&
      (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
    std::lock_guard lock(g_views_mutex);
    g_floor = location.pose.position.y;
  }
}

void HandleKeys() {
  DWORD process = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &process);
  static bool was_down = false;
  const bool down = process == GetCurrentProcessId() && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
  std::lock_guard lock(g_views_mutex);
  if (g_tracking && ((down && !was_down) || g_recenter)) {
    PlaceRink();
  }
  g_recenter = false;
  was_down = down;
}

void Blit(Swapchain& swapchain, uint32_t image_index, int slot, const Image& image) {
  auto* list = g_xr.list.Get();
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.Format = image.texture->GetDesc().Format;
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Texture2D.MipLevels = 1;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_xr.srv_heap->GetCPUDescriptorHandleForHeapStart();
  cpu.ptr += SIZE_T(slot) * g_xr.srv_size;
  g_device->CreateShaderResourceView(image.texture.Get(), &srv, cpu);
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_xr.srv_heap->GetGPUDescriptorHandleForHeapStart();
  gpu.ptr += UINT64(slot) * g_xr.srv_size;

  D3D12_CPU_DESCRIPTOR_HANDLE rtv = swapchain.rtv_heap->GetCPUDescriptorHandleForHeapStart();
  rtv.ptr += SIZE_T(image_index) * swapchain.rtv_size;
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  const D3D12_VIEWPORT viewport = {0.0f, 0.0f, float(swapchain.width), float(swapchain.height),
                                   0.0f, 1.0f};
  const D3D12_RECT scissor = {0, 0, swapchain.width, swapchain.height};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->SetGraphicsRootDescriptorTable(0, gpu);
  const float constants[4] = {1.0f,
                              1.0f, g_xr.decode ? 1.0f : 0.0f,
                              0.0f};
  list->SetGraphicsRoot32BitConstants(1, 4, constants, 0);
  list->DrawInstanced(3, 1, 0, 0);
}

bool Acquire(Swapchain& swapchain, uint32_t& index) {
  XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (XR_FAILED(xr.xrAcquireSwapchainImage(swapchain.handle, &acquire, &index))) {
    return false;
  }
  XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wait.timeout = XR_INFINITE_DURATION;
  return XR_SUCCEEDED(xr.xrWaitSwapchainImage(swapchain.handle, &wait));
}

void Release(Swapchain& swapchain) {
  XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xr.xrReleaseSwapchainImage(swapchain.handle, &release);
}

void RunFrame() {
  XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState frame{XR_TYPE_FRAME_STATE};
  if (!Check(xr.xrWaitFrame(g_xr.session, &wait_info, &frame), "xrWaitFrame")) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return;
  }
  static XrDuration logged_period = 0;
  if (frame.predictedDisplayPeriod > 0 &&
      std::llabs(frame.predictedDisplayPeriod - logged_period) > 200000) {
    logged_period = frame.predictedDisplayPeriod;
    REXLOG_INFO("VR: headset refresh {:.1f} Hz",
                1e9 / double(logged_period));
  }
  XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
  if (XR_FAILED(xr.xrBeginFrame(g_xr.session, &begin_info))) {
    return;
  }

  XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
  locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  locate.displayTime = frame.predictedDisplayTime;
  locate.space = g_xr.local;
  XrViewState view_state{XR_TYPE_VIEW_STATE};
  std::array<XrView, 2> views{};
  views[0].type = views[1].type = XR_TYPE_VIEW;
  uint32_t view_count = 0;
  const bool located =
      XR_SUCCEEDED(xr.xrLocateViews(g_xr.session, &locate, &view_state, 2, &view_count,
                                    views.data())) &&
      view_count == 2 && (view_state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) &&
      (view_state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT);
  FindFloor(frame.predictedDisplayTime);
  {
    std::lock_guard lock(g_views_mutex);
    ++g_frame_count;
    if (located) {
      g_views = {ToEyeView(views[0]), ToEyeView(views[1])};
      if (!g_tracking) {
        g_tracking = true;
        PlaceRink();
      }
    }
  }
  g_frame_ready.notify_all();

  XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  std::array<XrCompositionLayerProjectionView, 2> projection_views{};
  XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  const XrCompositionLayerBaseHeader* layers[1] = {};
  uint32_t layer_count = 0;

  if (frame.shouldRender) {
    // Swapchain images are waited for before the lock: the renderer must not wait for the headset.
    bool stereo, screen;
    {
      std::lock_guard lock(g_queue_mutex);
      stereo = g_stereo && g_images[kLeft].texture && g_images[kRight].texture;
      screen = !stereo && g_images[kScreen].texture;
    }
    if (stereo || screen) {
      if (g_xr.fence->GetCompletedValue() < g_xr.fence_value) {
        g_xr.fence->SetEventOnCompletion(g_xr.fence_value, g_xr.event);
        WaitForSingleObject(g_xr.event, 1000);
      }
      std::vector<Swapchain*> acquired;
      uint32_t index[2] = {};
      bool ok = true;
      for (int i = 0; i < (stereo ? 2 : 1) && ok; ++i) {
        Swapchain& swapchain = stereo ? g_xr.eyes[i] : g_xr.screen;
        ok = Acquire(swapchain, index[i]);
        if (ok) acquired.push_back(&swapchain);
      }
      std::unique_lock queue_lock(g_queue_mutex);
      const std::array<Image, kSlots> images = g_images;
      g_xr.allocator->Reset();
      auto* list = g_xr.list.Get();
      list->Reset(g_xr.allocator.Get(), g_xr.pipeline.Get());
      list->SetGraphicsRootSignature(g_xr.root_signature.Get());
      ID3D12DescriptorHeap* heaps[] = {g_xr.srv_heap.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

      if (ok && stereo) {
        for (int eye = 0; eye < 2; ++eye) {
          Blit(g_xr.eyes[eye], index[eye], eye, images[eye]);
          const EyeView& drawn = images[eye].view;
          auto& view = projection_views[eye];
          view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
          view.pose = ToPose(drawn);
          view.fov = {-std::atan(drawn.tan_left), std::atan(drawn.tan_right),
                      std::atan(drawn.tan_up), -std::atan(drawn.tan_down)};
          view.subImage.swapchain = g_xr.eyes[eye].handle;
          view.subImage.imageRect = {{0, 0}, {g_xr.eyes[eye].width, g_xr.eyes[eye].height}};
        }
      } else if (ok) {
        Blit(g_xr.screen, index[0], kScreen, images[kScreen]);
      }
      list->Close();
      ID3D12CommandList* lists[] = {list};
      g_queue->ExecuteCommandLists(1, lists);
      g_queue->Signal(g_xr.fence.Get(), ++g_xr.fence_value);
      queue_lock.unlock();
      for (int slot = 0; slot < kSlots; ++slot) {
        g_xr.in_use[slot] = images[slot].texture;
      }
      for (Swapchain* swapchain : acquired) {
        Release(*swapchain);
      }
      if (ok && stereo) {
        projection.space = g_xr.local;
        projection.viewCount = 2;
        projection.views = projection_views.data();
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
      } else if (ok) {
        const float width = float(NHL3_CFG(vr_screen_width));
        quad.space = g_xr.local;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = g_xr.screen.handle;
        quad.subImage.imageRect = {{0, 0}, {g_xr.screen.width, g_xr.screen.height}};
        quad.pose = ScreenPose();
        quad.size = {width, width * 9.0f / 16.0f};
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
      }
    }
  }

  XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
  end_info.displayTime = frame.predictedDisplayTime;
  end_info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  end_info.layerCount = layer_count;
  end_info.layers = layers;
  Check(xr.xrEndFrame(g_xr.session, &end_info), "xrEndFrame");
}

void XrThread() {
  if (!LoadOpenXr()) {
    return;
  }
  const char* extensions[] = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME};
  XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
  std::snprintf(create.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE,
                "NHL 3on3");
  create.applicationInfo.applicationVersion = 1;
  std::snprintf(create.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "ReXGlue");
  create.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  create.enabledExtensionCount = 1;
  create.enabledExtensionNames = extensions;
  const XrResult created = xr.xrCreateInstance(&create, &g_instance);
  if (XR_FAILED(created)) {
    REXLOG_ERROR("VR: no OpenXR runtime ({}); is the headset connected and an OpenXR runtime "
                 "set active?",
                 int(created));
    return;
  }
  if (!LoadInstanceFunctions()) {
    return;
  }
  XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
  xr.xrGetInstanceProperties(g_instance, &properties);
  REXLOG_INFO("VR: OpenXR runtime {}", properties.runtimeName);

  XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
  system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  while (true) {
    const XrResult result = xr.xrGetSystem(g_instance, &system, &g_xr.system);
    if (XR_SUCCEEDED(result)) {
      break;
    }
    if (result != XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
      Check(result, "xrGetSystem");
      return;
    }
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXLOG_INFO("VR: waiting for the headset");
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  XrSystemProperties system_properties{XR_TYPE_SYSTEM_PROPERTIES};
  xr.xrGetSystemProperties(g_instance, g_xr.system, &system_properties);
  REXLOG_INFO("VR: headset {}", system_properties.systemName);
  if (!CreateSession()) {
    return;
  }
  bool quit = false;
  while (!quit) {
    HandleEvents(quit);
    HandleKeys();
    if (g_xr.running) {
      RunFrame();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  REXLOG_INFO("VR: session ended");
  std::lock_guard lock(g_views_mutex);
  g_tracking = false;
}

}  // namespace

namespace nhl3on3::vr {

bool Enabled() {
  static const bool enabled = [] {
    if (!NHL3_CFG(vr)) return false;
    if (NHL3_CFG(legacy_renderer)) {
      REXLOG_WARN("VR: does not work with legacy_renderer; VR is off");
      return false;
    }
    return true;
  }();
  return enabled;
}

void SetRink(const float up[3], const float ahead[3]) {
  std::lock_guard lock(g_views_mutex);
  g_rink_up = {up[0], up[1], up[2]};
  g_rink_ahead = {ahead[0], ahead[1], ahead[2]};
}

bool Head(HeadInRink& out) {
  std::lock_guard lock(g_views_mutex);
  if (!g_tracking) {
    return false;
  }
  const Vec head = HeadPosition(), right = RoomRight(), ahead = RoomAhead();
  const Vec from{head[0] - g_place.centre[0], head[1] - g_place.centre[1], head[2] - g_place.centre[2]};
  const Vec look = Turn(g_views[0].orientation, {0, 0, -1}), top = Turn(g_views[0].orientation, {0, 1, 0});
  auto to_rink = [&](const Vec& v, double scale, float to[3]) {
    to[0] = float(Dot(v, right) * scale), to[1] = float(v[1] * scale), to[2] = float(Dot(v, ahead) * scale);
  };
  to_rink(from, 1.0 / g_place.scale, out.position);
  to_rink(look, 1.0, out.ahead);
  to_rink(top, 1.0, out.up);
  // "Up" is away from the player, across the rink. It follows where they stand and not where they
  // look, or a glance to the side would turn a skater. Leaning over centre ice keeps the last one.
  static double last[2] = {0.0, 1.0};
  const double x = -Dot(from, right), z = -Dot(from, ahead), length = std::hypot(x, z);
  if (length > 0.2) {
    last[0] = x / length, last[1] = z / length;
  }
  out.stick_up[0] = float(last[0]), out.stick_up[1] = float(last[1]);
  return true;
}

bool HoldFrame() {
  static uint64_t seen = 0;
  std::unique_lock lock(g_views_mutex);
  if (!g_tracking) {
    return false;
  }
  const bool next = g_frame_ready.wait_for(lock, std::chrono::milliseconds(50),
                                           [] { return g_frame_count != seen; });
  seen = g_frame_count;
  return next;
}

bool PadGesture(bool both, float left_y, float right_y) {
  static bool was_down = false, moved = false;
  static Clock::time_point last;
  const Clock::time_point now = Clock::now();
  if (both) {
    if (!was_down) {
      moved = false;
      last = now;
    }
    const double seconds = std::min(std::chrono::duration<double>(now - last).count(), 0.1);
    last = now;
    std::lock_guard lock(g_views_mutex);
    if (std::fabs(right_y) > 0.4f) {
      g_place.centre[1] += right_y * 0.35 * seconds;
      moved = true;
    }
    if (std::fabs(left_y) > 0.4f) {
      g_place.scale = std::clamp(g_place.scale * std::exp(left_y * 0.7 * seconds), 0.005, 1.0);
      moved = true;
    }
  } else if (was_down) {
    std::unique_lock lock(g_views_mutex);
    if (!moved) {
      g_recenter = true;
    } else {
      const double scale = g_place.scale, height = HeadPosition()[1] - g_place.centre[1];
      lock.unlock();
      nhl3on3::SaveSetting("vr_scale", std::format("{:.4f}", scale));
      nhl3on3::SaveSetting("vr_table_height", std::format("{:.3f}", height));
    }
  }
  was_down = both;
  return both;
}

void Start(void* device, void* queue) {
  g_device = static_cast<ID3D12Device*>(device);
  g_queue = static_cast<ID3D12CommandQueue*>(queue);
  REXLOG_INFO("VR: starting OpenXR");
  std::thread(XrThread).detach();
}

bool GetEyes(Eyes& out) {
  std::lock_guard lock(g_views_mutex);
  out.view[0] = g_views[0], out.view[1] = g_views[1];
  out.width = g_eye_width, out.height = g_eye_height;
  return g_tracking && out.width && out.height;
}

bool FromGame(const EyeView& eye, const float game[4][4], EyeTransform& out) {
  Mat to_clip, to_world;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) to_clip[r][c] = game[r][c];
  if (!Invert(to_clip, to_world)) {
    return false;
  }
  std::lock_guard lock(g_views_mutex);
  const Vec up = g_rink_up, ahead = g_rink_ahead;
  // Which way right is follows from the game's own picture: its matrix has the directions of
  // screen right, screen up and the view in its first, second and last row.
  auto row = [&](int r) { return Vec{to_clip[r][0], to_clip[r][1], to_clip[r][2]}; };
  Vec right = Cross(up, ahead);
  if (Dot(Cross(row(1), row(3)), row(0)) < 0.0) {
    for (double& c : right) c = -c;
  }
  const Vec room_right = RoomRight(), room_ahead = RoomAhead();
  Mat room{};
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      room[r][c] = g_place.scale * (room_right[r] * right[c] + (r == 1 ? up[c] : 0.0) + room_ahead[r] * ahead[c]);
    }
    room[r][3] = g_place.centre[r];
  }
  room[3][3] = 1.0;
  Store(EyeClip(eye) * room * to_world, out.view);
  // The boards and the glass, a little above the ice and below it (its reflections).
  constexpr double kLength = kRinkLength, kWidth = kRinkWidth, kTop = 5.0, kBottom = 4.2;
  const bool all = NHL3_CFG(vr_show_arena);
  const std::array<std::array<double, 4>, kCuts> planes{{{right[0], right[1], right[2], kWidth},
                                                         {-right[0], -right[1], -right[2], kWidth},
                                                         {ahead[0], ahead[1], ahead[2], kLength},
                                                         {-ahead[0], -ahead[1], -ahead[2], kLength},
                                                         {-up[0], -up[1], -up[2], kTop},
                                                         {up[0], up[1], up[2], kBottom}}};
  for (int i = 0; i < kCuts; ++i) {
    for (int c = 0; c < 4; ++c) {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k) sum += planes[i][k] * to_world[k][c];
      out.cut[i][c] = all ? 0.0f : float(sum);
    }
  }
  return true;
}

// The score box in the 2D picture's clip space.
constexpr double kScoreX = -0.64, kScoreY = 0.66;

bool InScoreBox(float x0, float y0, float x1, float y1) {
  return x0 > kScoreX - 0.2 && x1 < kScoreX + 0.2 && y0 > kScoreY - 0.2 && y1 < kScoreY + 0.2;
}

void FromPanel(const EyeView& eye, EyeTransform& out) {
  out = {};
  std::lock_guard lock(g_views_mutex);
  // Over the far side of the rink as the player sees it, facing them.
  const Vec head = HeadPosition();
  double x = g_place.centre[0] - head[0], z = g_place.centre[2] - head[2];
  static double last[2] = {0.0, -1.0};
  if (const double length = std::hypot(x, z); length > 0.2) last[0] = x / length, last[1] = z / length;
  x = last[0], z = last[1];
  // Beyond the rink's edge on that side.
  const double across = std::fabs(Dot({x, 0, z}, RoomRight())), along = std::fabs(Dot({x, 0, z}, RoomAhead()));
  const double back = (std::min(kRinkWidth / std::max(across, 1e-3), kRinkLength / std::max(along, 1e-3)) + 2.0) * g_place.scale;
  const double half = NHL3_CFG(vr_hud_width) * 0.5;
  const double height = 5.0 * g_place.scale + half * 9.0 / 16.0;
  Mat panel{};
  panel[0][0] = -z * half, panel[2][0] = x * half;
  panel[1][1] = half * 9.0 / 16.0;
  panel[0][3] = g_place.centre[0] + x * back;
  panel[1][3] = g_place.centre[1] + height;
  panel[2][3] = g_place.centre[2] + z * back;
  panel[3][3] = 1.0;
  Mat clip = EyeClip(eye) * panel;
  clip[2] = {};  // in front of everything
  Store(clip, out.view);
}

// The scoreboard, in game units: half its width (all four sides are alike) and its height.
constexpr double kSignHalf = 6.4, kSignTall = 6.4;

// How far over the ice it hangs: above the eyes of whoever stands at the table, so that it never
// covers the play. It goes by the settings and not by the head, so it does not move with the player.
double SignBottom() {
  return std::max(16.0, NHL3_CFG(vr_table_height) / g_place.scale + 2.5);
}

bool FromSign(const EyeView& eye, int side, EyeTransform& out) {
  out = {};
  std::lock_guard lock(g_views_mutex);
  const Vec right = RoomRight(), ahead = RoomAhead();
  const double s = g_place.scale, sign = side & 1 ? -1.0 : 1.0;
  const Vec& axis = side & 2 ? right : ahead;
  const Vec normal{axis[0] * sign, 0.0, axis[2] * sign};
  const Vec centre{g_place.centre[0] + normal[0] * kSignHalf * s,
                   g_place.centre[1] + (SignBottom() + kSignTall * 0.5) * s,
                   g_place.centre[2] + normal[2] * kSignHalf * s};
  if (Dot({eye.position[0] - centre[0], 0.0, eye.position[2] - centre[2]}, normal) <= 0.0) {
    return false;
  }
  const Vec along = Cross({0, 1, 0}, normal);  // to the right for whoever faces this side
  // The score box is 0.29 of half the picture wide.
  const double half = (kSignHalf - 0.7) * 2.0 / 0.29 * s, tall = half * 9.0 / 16.0;
  Mat face{};
  for (int i = 0; i < 3; ++i) {
    face[i][0] = along[i] * half;
    face[i][1] = i == 1 ? tall : 0.0;
    face[i][3] = centre[i] - along[i] * half * kScoreX - (i == 1 ? tall * kScoreY : 0.0);
  }
  face[3][3] = 1.0;
  Mat clip = EyeClip(eye) * face;
  clip[2] = {};
  Store(clip, out.view);
  return true;
}

void FromRoom(const EyeView& eye, EyeTransform& out) {
  out = {};
  Store(EyeClip(eye), out.view);
}

size_t Room(RoomVertex out[kRoomVertices]) {
  std::lock_guard lock(g_views_mutex);
  const Vec right = RoomRight(), ahead = RoomAhead();
  size_t n = 0;
  auto quad = [&](const Vec (&p)[4], const Vec& normal, const Vec& color) {
    for (int i : {0, 1, 2, 0, 2, 3}) {
      RoomVertex& v = out[n++];
      for (int k = 0; k < 3; ++k) {
        v.position[k] = float(p[i][k]), v.color[k] = float(color[k]), v.normal[k] = float(normal[k]);
      }
    }
  };
  // A box: its middle and half size along the rink's right and ahead, and its height over the ice.
  auto box = [&](double cx, double cz, double w, double l, double top, double bottom, const Vec& color, bool lid) {
    auto corner = [&](double x, double y, double z) {
      x += cx, z += cz;
      return Vec{g_place.centre[0] + right[0] * x + ahead[0] * z, g_place.centre[1] + y,
                 g_place.centre[2] + right[2] * x + ahead[2] * z};
    };
    const Vec back{-ahead[0], 0, -ahead[2]}, left{-right[0], 0, -right[2]};
    quad({corner(w, top, -l), corner(w, top, l), corner(w, bottom, l), corner(w, bottom, -l)}, right, color);
    quad({corner(-w, top, -l), corner(-w, top, l), corner(-w, bottom, l), corner(-w, bottom, -l)}, left, color);
    quad({corner(-w, top, l), corner(w, top, l), corner(w, bottom, l), corner(-w, bottom, l)}, ahead, color);
    quad({corner(-w, top, -l), corner(w, top, -l), corner(w, bottom, -l), corner(-w, bottom, -l)}, back, color);
    quad({corner(-w, bottom, -l), corner(w, bottom, -l), corner(w, bottom, l), corner(-w, bottom, l)}, {0, -1, 0}, color);
    if (lid) quad({corner(-w, top, -l), corner(w, top, -l), corner(w, top, l), corner(-w, top, l)}, {0, 1, 0}, color);
  };
  const double s = g_place.scale, floor = std::min(g_floor - g_place.centre[1], -6.0 * s - 0.1);
  const Vec body{0.10, 0.13, 0.20}, trim{0.75, 0.08, 0.10};
  if (!NHL3_CFG(vr_show_arena)) {
    const double w = kRinkWidth * s + 0.002, l = kRinkLength * s + 0.002;
    box(0, 0, w, l, 0.0, -5.0 * s, body, false);                             // the cabinet, open at the ice
    box(0, 0, w + 0.006, l + 0.006, -4.4 * s, -5.0 * s, trim, true);         // its trim
    box(0, 0, w * 0.5, l * 0.6, -5.0 * s, floor, {0.05, 0.06, 0.09}, false);  // the foot
    const Vec c{g_place.centre[0], g_place.centre[1] + floor, g_place.centre[2]};
    quad({Vec{c[0] - 6, c[1], c[2] - 6}, Vec{c[0] + 6, c[1], c[2] - 6}, Vec{c[0] + 6, c[1], c[2] + 6},
          Vec{c[0] - 6, c[1], c[2] + 6}}, {0, 2, 0}, {0.06, 0.07, 0.10});
  }
  // The scoreboard on its cables.
  const double sign_bottom = SignBottom(), sign_top = sign_bottom + kSignTall;
  const double h = kSignHalf * s, rim = h + 0.25 * s;
  box(0, 0, h, h, sign_top * s, sign_bottom * s, {0.035, 0.045, 0.07}, true);
  box(0, 0, rim, rim, (sign_top + 0.5) * s, sign_top * s, trim, true);
  box(0, 0, rim, rim, sign_bottom * s, (sign_bottom - 0.5) * s, trim, true);
  for (const double x : {-0.8, 0.8}) {
    for (const double z : {-0.8, 0.8}) {
      box(x * h, z * h, 0.06 * s, 0.06 * s, 90.0 * s, sign_top * s, {0.30, 0.32, 0.36}, false);
    }
  }
  return n;
}

std::mutex& QueueMutex() { return g_queue_mutex; }

void Submit(void* left, void* right, const Eyes* eyes) {
  g_stereo = eyes != nullptr;
  if (!eyes) {
    g_images[kScreen].texture = static_cast<ID3D12Resource*>(left);
    return;
  }
  g_images[kLeft] = {static_cast<ID3D12Resource*>(left), eyes->view[0]};
  g_images[kRight] = {static_cast<ID3D12Resource*>(right), eyes->view[1]};
}

}  // namespace nhl3on3::vr

#endif
