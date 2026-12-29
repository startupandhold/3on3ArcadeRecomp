// Direct3D 12 behind the native renderer (see nhl3on3_gpu.h).

#include "nhl3on3_gpu.h"

#if defined(_WIN32)

#define NOMINMAX
#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <future>
#include <map>

#include <rex/logging/log_category.h>

namespace nhl3on3::gpu {
namespace {

using Microsoft::WRL::ComPtr;

constexpr DXGI_FORMAT kColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
constexpr UINT kDescriptorsPerFrame = 262144;
constexpr UINT kSamplersPerFrame = 2048;
constexpr UINT kViews = 16384;    // textures ever alive at once
constexpr UINT kTargets = 64;
constexpr UINT kTableSize = kTextureSlots + kVertexBuffers;

DXGI_FORMAT HostFormat(Format format) {
  switch (format) {
    case Format::kR8: return DXGI_FORMAT_R8_UNORM;
    case Format::kRG8: return DXGI_FORMAT_R8G8_UNORM;
    case Format::kRGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case Format::kB5G6R5: return DXGI_FORMAT_B5G6R5_UNORM;
    case Format::kB5G5R5A1: return DXGI_FORMAT_B5G5R5A1_UNORM;
    case Format::kB4G4R4A4: return DXGI_FORMAT_B4G4R4A4_UNORM;
    case Format::kRGB10A2: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case Format::kBC1: return DXGI_FORMAT_BC1_UNORM;
    case Format::kBC2: return DXGI_FORMAT_BC2_UNORM;
    case Format::kBC3: return DXGI_FORMAT_BC3_UNORM;
    case Format::kBC5: return DXGI_FORMAT_BC5_UNORM;
    case Format::kR16F: return DXGI_FORMAT_R16_FLOAT;
    case Format::kRG16F: return DXGI_FORMAT_R16G16_FLOAT;
    case Format::kRGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case Format::kR32F: return DXGI_FORMAT_R32_FLOAT;
    case Format::kRG32F: return DXGI_FORMAT_R32G32_FLOAT;
    case Format::kRGBA32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

D3D12_BLEND BlendFactor(uint32_t f, bool alpha) {
  switch (f) {
    case 0: return D3D12_BLEND_ZERO;
    case 1: return D3D12_BLEND_ONE;
    case 4: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case 5: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 6: return D3D12_BLEND_SRC_ALPHA;
    case 7: return D3D12_BLEND_INV_SRC_ALPHA;
    case 8: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case 9: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 10: return D3D12_BLEND_DEST_ALPHA;
    case 11: return D3D12_BLEND_INV_DEST_ALPHA;
    case 12: return D3D12_BLEND_BLEND_FACTOR;
    case 13: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 14: return D3D12_BLEND_BLEND_FACTOR;
    case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
    default: return D3D12_BLEND_ONE;
  }
}

D3D12_BLEND_OP BlendOp(uint32_t op) {
  switch (op) {
    case 1: return D3D12_BLEND_OP_SUBTRACT;
    case 2: return D3D12_BLEND_OP_MIN;
    case 3: return D3D12_BLEND_OP_MAX;
    case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
    default: return D3D12_BLEND_OP_ADD;
  }
}

D3D12_RESOURCE_DESC BufferDesc(UINT64 size) {
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = size;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return desc;
}

D3D12_RESOURCE_DESC ImageDesc(UINT width, UINT height, UINT layers, UINT levels, DXGI_FORMAT format,
                              D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE, UINT samples = 1) {
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = UINT16(layers);
  desc.MipLevels = UINT16(levels);
  desc.Format = format;
  desc.SampleDesc.Count = samples;
  desc.Flags = flags;
  return desc;
}

class D3D12Device;

// Textures are placed in large blocks of memory: giving each an allocation of its own took the
// driver 0.4 ms, and a match starts with a hundred new ones. A block is used from start to end, and
// again once every texture in it is gone.
struct TextureHeap {
  static constexpr UINT64 kSize = 64ull << 20;
  ComPtr<ID3D12Heap> heap;
  UINT64 used = 0;
};

struct D3D12Texture final : Texture {
  ~D3D12Texture() override;
  D3D12Device* device = nullptr;
  std::shared_ptr<TextureHeap> heap;  // null: memory of its own
  ComPtr<ID3D12Resource> resource;
  UINT view = 0;  // in the views heap
};

struct D3D12Target final : RenderTarget {
  ComPtr<ID3D12Resource> color, depth;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv{}, dsv{};
  UINT color_view = 0, depth_view = 0;  // in the views heap
};

struct D3D12Shader final : Shader {
  std::vector<uint8_t> code;
};

struct D3D12Pipeline final : Pipeline {
  ComPtr<ID3D12PipelineState> state;
  bool strip = false;
};

class D3D12Device final : public Device {
 public:
  ~D3D12Device() override {
    WaitIdle();
    if (fence_event_) CloseHandle(fence_event_);
  }

  const char* name() const override { return "Direct3D 12"; }
  const char* shader_extension() const override { return "bin"; }

  bool Init(const DeviceDesc& desc) {
    UINT factory_flags = 0;
    if (desc.debug) {
      ComPtr<ID3D12Debug> debug;
      const bool on = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
      if (on) {
        debug->EnableDebugLayer();
        factory_flags = DXGI_CREATE_FACTORY_DEBUG;
      }
      REXLOG_INFO("[native] D3D12 debug layer {}", on ? "on" : "unavailable");
    }
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(&factory)))) return Fail("CreateDXGIFactory2");
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_)))) return Fail("D3D12CreateDevice");
    if (desc.debug) device_.As(&info_queue_);
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue_)))) return Fail("CreateCommandQueue");
    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return Fail("CreateFence");
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    width_ = desc.width, height_ = desc.height;
    const HWND window = static_cast<HWND>(desc.window.window);
    DXGI_SWAP_CHAIN_DESC1 swap{};
    swap.Width = width_;
    swap.Height = height_;
    swap.Format = kColorFormat;
    swap.SampleDesc.Count = 1;
    swap.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap.BufferCount = kFramesInFlight;
    swap.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swap.Scaling = DXGI_SCALING_STRETCH;
    ComPtr<IDXGIFactory5> tearing;
    BOOL allowed = FALSE;
    tearing_ = SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&tearing))) &&
               SUCCEEDED(tearing->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowed, sizeof(allowed))) && allowed;
    if (tearing_) swap.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    ComPtr<IDXGISwapChain1> swapchain;
    if (FAILED(factory->CreateSwapChainForHwnd(queue_.Get(), window, &swap, nullptr, nullptr, &swapchain)) ||
        FAILED(swapchain.As(&swapchain_))) {
      return Fail("CreateSwapChainForHwnd");
    }
    factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);

    srv_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtv_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dsv_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    sampler_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    if (!MakeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFramesInFlight + kTargets + 1, false, rtvs_) ||
        !MakeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kTargets, false, dsvs_) ||
        !MakeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews + kTableSize, false, views_) || !MakeBackBuffers()) {
      return Fail("descriptor heaps");
    }
    for (Frame& frame : frames_) {
      if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator))) ||
          !(frame.upload = MakeBuffer(kUploadSize, D3D12_HEAP_TYPE_UPLOAD)) ||
          FAILED(frame.upload->Map(0, nullptr, reinterpret_cast<void**>(&frame.upload_ptr))) ||
          !MakeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDescriptorsPerFrame, true, frame.views) ||
          !MakeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplersPerFrame, true, frame.samplers)) {
        return Fail("frame memory");
      }
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&list_))) ||
        FAILED(list_->Close()) || !MakeRootSignature() || !MakePlaceholders() || !MakeCopyPipelines()) {
      return Fail("static resources");
    }
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 info{};
    if (SUCCEEDED(factory->EnumAdapterByLuid(device_->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(adapter->GetDesc1(&info))) {
      REXLOG_INFO("[native] D3D12 renderer on {} ({}x{})",
                  std::string(info.Description, info.Description + wcslen(info.Description)), width_, height_);
    }
    return true;
  }

  bool BeginFrame() override {
    if (open_) return true;
    if (lost_) return false;
    index_ = swapchain_->GetCurrentBackBufferIndex();
    Frame& frame = frames_[index_];
    WaitFor(frame.fence);
    frame.allocator->Reset();
    frame.used = 0;
    frame.more = {};
    frame.descriptors = frame.sampler_count = 0;
    frame.sampler_sets.clear();
    frame.retired.clear();
    frame.retired_heaps.clear();
    for (UINT view : frame.free_views) free_views_.push_back(view);
    frame.free_views.clear();
    overflow_logged_ = false;
    list_->Reset(frame.allocator.Get(), nullptr);
    ForgetState();
    target_ = nullptr;
    open_ = true;
    return true;
  }

  Upload Alloc(size_t size, size_t align) override {
    Frame& frame = frames_[index_];
    const size_t at = (frame.used + align - 1) & ~(align - 1);
    if (at + size > kUploadSize) {
      if (!overflow_logged_) REXLOG_WARN("[native] upload buffer full; draws dropped this frame");
      overflow_logged_ = true;
      return {};
    }
    frame.used = at + size;
    return {frame.upload_ptr + at, at, frame.upload.Get()};
  }

  Upload Keep(size_t size) override {
    if (!kept_ptr_) {
      if (kept_failed_ || !(kept_ = MakeBuffer(kKeptSize, D3D12_HEAP_TYPE_UPLOAD)) ||
          FAILED(kept_->Map(0, nullptr, reinterpret_cast<void**>(&kept_ptr_)))) {
        kept_failed_ = true;
        return {};
      }
    }
    const size_t at = (kept_used_ + 15) & ~size_t(15);
    if (at + size > kKeptSize) return {};
    kept_used_ = at + size;
    return {kept_ptr_ + at, at, kept_.Get()};
  }
  void ReleaseKept() override { kept_used_ = 0; }

  Upload AllocTexture(size_t size) override {
    Frame& frame = frames_[index_];
    if (frame.used + size < kUploadSize / 2) return Alloc(size, 512);
    if (!frame.more.cpu || frame.more_used + size > frame.more_size) {
      frame.more_size = std::max(size, size_t(16) << 20);
      frame.more_used = 0;
      frame.more = {};
      ComPtr<ID3D12Resource> buffer = MakeBuffer(frame.more_size, D3D12_HEAP_TYPE_UPLOAD);
      uint8_t* cpu = nullptr;
      if (!buffer || FAILED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&cpu)))) return {};
      frame.more = {cpu, 0, buffer.Get()};
      frame.retired.push_back(std::move(buffer));
    }
    const Upload up{frame.more.cpu + frame.more_used, frame.more_used, frame.more.buffer};
    frame.more_used = (frame.more_used + size + 511) & ~size_t(511);
    return up;
  }

  std::shared_ptr<Texture> CreateTexture(const TextureDesc& desc) override {
    auto texture = std::make_shared<D3D12Texture>();
    const DXGI_FORMAT format = HostFormat(desc.format);
    if (free_views_.empty() && next_view_ >= kViews) return nullptr;
    if (!PlaceTexture(*texture, ImageDesc(desc.width, desc.height, desc.cube ? 6 : 1, desc.levels, format,
                                          desc.target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE))) {
      return nullptr;
    }
    texture->view = NewView();
    texture->device = this;
    texture->width = desc.width, texture->height = desc.height, texture->levels = desc.levels;
    texture->cube = desc.cube, texture->format = desc.format;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = format;
    auto component = [&](int i) { return std::min<uint32_t>((desc.swizzle >> (i * 3)) & 7, 5); };
    view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(component(0), component(1), component(2), component(3));
    if (desc.cube) {
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
      view.TextureCube.MipLevels = UINT(-1);
    } else {
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      view.Texture2D.MipLevels = desc.levels;
    }
    device_->CreateShaderResourceView(texture->resource.Get(), &view, View(texture->view));
    return texture;
  }

  void Retire(D3D12Texture& texture) {  // the GPU may still read it
    Frame& frame = frames_[index_];
    frame.retired.push_back(std::move(texture.resource));
    if (texture.heap) frame.retired_heaps.push_back(std::move(texture.heap));
    frame.free_views.push_back(texture.view);
  }

  void CopyToTexture(Texture& texture, const Upload& from, const TextureCopy* copies, size_t count) override {
    ID3D12Resource* resource = static_cast<D3D12Texture&>(texture).resource.Get();
    Barrier(resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    for (size_t i = 0; i < count; ++i) {
      const TextureCopy& copy = copies[i];
      D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
      dst.pResource = resource;
      dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = copy.level + copy.face * texture.levels;
      src.pResource = static_cast<ID3D12Resource*>(from.buffer);
      src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint.Offset = from.offset + copy.offset;
      src.PlacedFootprint.Footprint = {HostFormat(texture.format), copy.width, copy.height, 1, copy.row_pitch};
      list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    Barrier(resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }

  uint32_t SupportedSamples(uint32_t wanted) const override {
    for (uint32_t samples = wanted; samples <= 4; samples *= 2) {
      bool ok = true;
      for (DXGI_FORMAT format : {kColorFormat, kDepthFormat}) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{format, samples};
        ok = ok && SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))) && levels.NumQualityLevels;
      }
      if (ok) return samples;
    }
    return 1;
  }

  std::unique_ptr<RenderTarget> CreateRenderTarget(uint32_t width, uint32_t height, uint32_t samples) override {
    if (targets_made_ >= kTargets || next_view_ + 2 > kViews) return nullptr;
    auto target = std::make_unique<D3D12Target>();
    target->width = width, target->height = height, target->samples = samples;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc = ImageDesc(width, height, 1, 1, kColorFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, samples);
    D3D12_CLEAR_VALUE clear{};
    clear.Format = kColorFormat;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                IID_PPV_ARGS(&target->color)))) {
      return nullptr;
    }
    desc = ImageDesc(width, height, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, samples);
    clear.Format = kDepthFormat;
    clear.DepthStencil = {1.0f, 0};
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                                IID_PPV_ARGS(&target->depth)))) {
      return nullptr;
    }
    target->rtv = Rtv(kFramesInFlight + targets_made_);
    target->dsv = dsvs_->GetCPUDescriptorHandleForHeapStart();
    target->dsv.ptr += SIZE_T(targets_made_) * dsv_size_;
    ++targets_made_;
    device_->CreateRenderTargetView(target->color.Get(), nullptr, target->rtv);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = kDepthFormat;
    dsv.ViewDimension = samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    device_->CreateDepthStencilView(target->depth.Get(), &dsv, target->dsv);
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.ViewDimension = samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    if (samples == 1) view.Texture2D.MipLevels = 1;
    view.Format = kColorFormat;
    target->color_view = NewView();
    device_->CreateShaderResourceView(target->color.Get(), &view, View(target->color_view));
    view.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    target->depth_view = NewView();
    device_->CreateShaderResourceView(target->depth.Get(), &view, View(target->depth_view));
    return target;
  }

  void SetTarget(RenderTarget& target) override {
    if (target_ == &target) return;
    target_ = &target;
    auto& t = static_cast<D3D12Target&>(target);
    list_->OMSetRenderTargets(1, &t.rtv, FALSE, &t.dsv);
  }

  void Clear(RenderTarget& target, const ClearCall& call) override {
    auto& t = static_cast<D3D12Target&>(target);
    const D3D12_RECT area{call.left, call.top, call.right, call.bottom};
    if (call.color) list_->ClearRenderTargetView(t.rtv, call.rgba, 1, &area);
    if (call.depth || call.stencil) {
      const auto flags = D3D12_CLEAR_FLAGS((call.depth ? D3D12_CLEAR_FLAG_DEPTH : 0) | (call.stencil ? D3D12_CLEAR_FLAG_STENCIL : 0));
      list_->ClearDepthStencilView(t.dsv, flags, call.z, call.stencil_value, 1, &area);
    }
  }

  void* NativeDevice() const override { return device_.Get(); }
  void* NativeQueue() const override { return queue_.Get(); }
  void* NativeTexture(const Texture& texture) const override { return static_cast<const D3D12Texture&>(texture).resource.Get(); }

  void Draw(DrawCall& call) override {
    Frame& frame = frames_[index_];
    const D3D12_GPU_DESCRIPTOR_HANDLE samplers = SamplerTable(call.samplers);
    if (!samplers.ptr) return;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{call.table};
    if (!gpu.ptr) {
      if (frame.descriptors + kTableSize > kDescriptorsPerFrame) return;
      // Textures, then vertex buffers: the table with nothing bound, then what is used.
      D3D12_CPU_DESCRIPTOR_HANDLE cpu = frame.views->GetCPUDescriptorHandleForHeapStart();
      gpu = frame.views->GetGPUDescriptorHandleForHeapStart();
      cpu.ptr += SIZE_T(frame.descriptors) * srv_size_;
      gpu.ptr += UINT64(frame.descriptors) * srv_size_;
      frame.descriptors += kTableSize;
      device_->CopyDescriptorsSimple(kTableSize, cpu, View(kViews), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      for (UINT i = 0; i < kTextureSlots; ++i) {
        const auto& slot = call.textures[i];
        const Texture* texture = slot.texture ? slot.texture : slot.used && slot.cube ? gray_cube_.get() : nullptr;
        if (texture) CopyView(static_cast<const D3D12Texture*>(texture)->view, cpu, i);
      }
      for (UINT i = 0; i < call.vertex_buffers; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE dest = cpu;
        dest.ptr += SIZE_T(kTextureSlots + i) * srv_size_;
        D3D12_SHADER_RESOURCE_VIEW_DESC view = RawBufferView();
        view.Buffer.FirstElement = call.vertices[i].offset / 4;
        view.Buffer.NumElements = UINT((call.vertices[i].size + 3) / 4);
        device_->CreateShaderResourceView(call.vertices[i].kept ? kept_.Get() : frame.upload.Get(), &view, dest);
      }
      call.table = gpu.ptr;
    }
    if (call.bind_only) return;
    if (!list_ready_) {
      ID3D12DescriptorHeap* heaps[] = {frame.views.Get(), frame.samplers.Get()};
      list_->SetDescriptorHeaps(2, heaps);
      list_->SetGraphicsRootSignature(root_.Get());
      list_ready_ = true;
    }
    const auto& pipeline = *static_cast<D3D12Pipeline*>(call.pipeline);
    const D3D12_PRIMITIVE_TOPOLOGY topology = pipeline.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    if (topology != list_topology_) list_->IASetPrimitiveTopology(topology);
    list_topology_ = topology;
    if (pipeline.state.Get() != list_pso_) list_->SetPipelineState(pipeline.state.Get());
    list_pso_ = pipeline.state.Get();
    if (samplers.ptr != list_samplers_) list_->SetGraphicsRootDescriptorTable(4, samplers);
    list_samplers_ = samplers.ptr;
    list_->OMSetStencilRef(call.stencil_ref);
    const D3D12_GPU_VIRTUAL_ADDRESS upload = frame.upload->GetGPUVirtualAddress();
    list_->SetGraphicsRootConstantBufferView(0, upload + call.vs_constants);
    list_->SetGraphicsRootConstantBufferView(1, upload + call.ps_constants);
    if (call.view_constants != SIZE_MAX) list_->SetGraphicsRootConstantBufferView(5, upload + call.view_constants);
    list_->SetGraphicsRootDescriptorTable(2, gpu);
    gpu.ptr += UINT64(kTextureSlots) * srv_size_;
    list_->SetGraphicsRootDescriptorTable(3, gpu);
    const D3D12_VIEWPORT viewport{call.x, call.y, call.width, call.height, call.min_depth, call.max_depth};
    const D3D12_RECT scissor{0, 0, LONG(target_->width), LONG(target_->height)};
    list_->RSSetViewports(1, &viewport);
    list_->RSSetScissorRects(1, &scissor);
    const D3D12_INDEX_BUFFER_VIEW indices{upload + call.indices, call.index_count * (call.wide_indices ? 4 : 2),
                                          call.wide_indices ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
    list_->IASetIndexBuffer(&indices);
    list_->DrawIndexedInstanced(call.index_count, 1, 0, 0, 0);
  }

  void CopyTarget(RenderTarget& from, Texture& to, const CopyCall& call) override {
    if (call.depth || from.samples > 1 || call.scale != 1.0f) return DrawCopy(static_cast<D3D12Target&>(from), static_cast<D3D12Texture&>(to), call);
    ID3D12Resource* source = static_cast<D3D12Target&>(from).color.Get();
    ID3D12Resource* dest = static_cast<D3D12Texture&>(to).resource.Get();
    Barrier(source, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(dest, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(dest, source);
    Barrier(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Barrier(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  }

  std::vector<uint8_t> CompileShader(const std::string& hlsl, bool vertex, std::string& error) override {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(hlsl.data(), hlsl.size(), "xenos", nullptr, nullptr, "main", vertex ? "vs_5_1" : "ps_5_1",
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &errors))) {
      error = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "failed";
      return {};
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {bytes, bytes + code->GetBufferSize()};
  }

  std::unique_ptr<Shader> CreateShader(const std::vector<uint8_t>& code, bool) override {
    auto shader = std::make_unique<D3D12Shader>();
    shader->code = code;
    return shader;
  }

  std::unique_ptr<Pipeline> CreatePipeline(const PipelineDesc& in) override {
    const auto& vs = static_cast<const D3D12Shader*>(in.vs)->code;
    const auto& ps = static_cast<const D3D12Shader*>(in.ps)->code;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = BasePipeline(vs, ps);
    if (in.strip) desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
    const uint32_t cull = in.mode_control & 3;
    desc.RasterizerState.FrontCounterClockwise = (in.mode_control & 4) ? FALSE : TRUE;
    desc.RasterizerState.CullMode = cull == 1 ? D3D12_CULL_MODE_FRONT : cull == 2 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    desc.DSVFormat = kDepthFormat;
    desc.SampleDesc.Count = in.samples;
    desc.RasterizerState.MultisampleEnable = in.samples > 1;
    desc.BlendState.AlphaToCoverageEnable = in.alpha_to_coverage && in.samples > 1;
    static const D3D12_COMPARISON_FUNC kFuncs[8] = {
        D3D12_COMPARISON_FUNC_NEVER,         D3D12_COMPARISON_FUNC_LESS,      D3D12_COMPARISON_FUNC_EQUAL,
        D3D12_COMPARISON_FUNC_LESS_EQUAL,    D3D12_COMPARISON_FUNC_GREATER,   D3D12_COMPARISON_FUNC_NOT_EQUAL,
        D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS};
    const uint32_t depth = in.depth_control;
    desc.DepthStencilState.DepthEnable = (depth & 2) != 0;
    desc.DepthStencilState.DepthWriteMask = (depth & 4) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = kFuncs[(depth >> 4) & 7];
    if (depth & 1) {  // the menus' and the scoreboard's masks
      static const D3D12_STENCIL_OP kOps[8] = {D3D12_STENCIL_OP_KEEP,     D3D12_STENCIL_OP_ZERO,   D3D12_STENCIL_OP_REPLACE,
                                               D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT,
                                               D3D12_STENCIL_OP_INCR,     D3D12_STENCIL_OP_DECR};
      auto side = [&](uint32_t bits) {  // function, then the fail, pass and depth fail operations
        return D3D12_DEPTH_STENCILOP_DESC{kOps[(bits >> 3) & 7], kOps[(bits >> 9) & 7], kOps[(bits >> 6) & 7], kFuncs[bits & 7]};
      };
      desc.DepthStencilState.StencilEnable = TRUE;
      desc.DepthStencilState.StencilReadMask = UINT8(in.stencil_masks >> 8);
      desc.DepthStencilState.StencilWriteMask = UINT8(in.stencil_masks >> 16);
      desc.DepthStencilState.FrontFace = side(depth >> 8);
      desc.DepthStencilState.BackFace = side((depth & 0x80) ? depth >> 20 : depth >> 8);
    }
    auto& rt = desc.BlendState.RenderTarget[0];
    const uint32_t src = in.blend & 0x1F, op = (in.blend >> 5) & 7, dst = (in.blend >> 8) & 0x1F;
    const uint32_t asrc = (in.blend >> 16) & 0x1F, aop = (in.blend >> 21) & 7, adst = (in.blend >> 24) & 0x1F;
    rt.BlendEnable = !(src == 1 && dst == 0 && op == 0 && asrc == 1 && adst == 0 && aop == 0);
    rt.SrcBlend = BlendFactor(src, false);
    rt.DestBlend = BlendFactor(dst, false);
    rt.BlendOp = BlendOp(op);
    rt.SrcBlendAlpha = BlendFactor(asrc, true);
    rt.DestBlendAlpha = BlendFactor(adst, true);
    rt.BlendOpAlpha = BlendOp(aop);
    rt.RenderTargetWriteMask = UINT8(in.color_mask & 0xF);
    auto pipeline = std::make_unique<D3D12Pipeline>();
    pipeline->strip = in.strip;
    const HRESULT hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline->state));
    if (FAILED(hr)) {
      REXLOG_WARN("[native] pipeline creation failed ({:08X})", uint32_t(hr));
      return nullptr;
    }
    return pipeline;
  }

  void Read(const Texture* texture, Pixels done) override {
    if (!texture) {
      window_reads_.push_back(std::move(done));
      return;
    }
    ID3D12Resource* color = static_cast<const D3D12Texture*>(texture)->resource.Get();
    Barrier(color, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ReadResource(color, std::move(done));
    Barrier(color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }

  bool ReadNow(const Texture& texture, Pixels done) override {
    if (!open_ || lost_) return false;
    Read(&texture, std::move(done));
    list_->Close();
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_.Get(), ++fence_value_);
    FinishReads();
    list_->Reset(frames_[index_].allocator.Get(), nullptr);  // the frame goes on in the same memory
    ForgetState();
    target_ = nullptr;
    return true;
  }

  bool Present(const Texture* front, uint32_t window_width, uint32_t window_height, PresentMode mode) override {
    if (!open_) return !lost_;
    ID3D12Resource* back = back_buffers_[index_].Get();
    Barrier(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = Rtv(index_);
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    list_->ClearRenderTargetView(rtv, black, 0, nullptr);
    list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    if (front) Blit(*front);
    if (!window_reads_.empty()) {
      Barrier(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (Pixels& done : window_reads_) ReadResource(back, std::move(done));
      window_reads_.clear();
      Barrier(back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    Barrier(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    list_->Close();
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const HRESULT presented = swapchain_->Present(mode == PresentMode::kVsync ? 1 : 0, mode == PresentMode::kTearing && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
    frames_[index_].fence = ++fence_value_;
    queue_->Signal(fence_.Get(), fence_value_);
    open_ = false;
    FinishReads();
    LogMessages();
    if (FAILED(presented)) {
      REXLOG_ERROR("[native] Present failed ({:08X}, device {:08X})", uint32_t(presented), uint32_t(device_->GetDeviceRemovedReason()));
      lost_ = true;
    }
    if (!lost_ && (window_width != width_ || window_height != height_)) {
      WaitFor(fence_value_);
      for (auto& buffer : back_buffers_) buffer.Reset();
      width_ = window_width, height_ = window_height;
      if (FAILED(swapchain_->ResizeBuffers(kFramesInFlight, width_, height_, kColorFormat, tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0)) || !MakeBackBuffers()) {
        REXLOG_ERROR("[native] resize to {}x{} failed", width_, height_);
        lost_ = true;
      }
    }
    return !lost_;
  }

  void WaitIdle() override {
    if (!fence_ || !queue_) return;
    queue_->Signal(fence_.Get(), ++fence_value_);
    WaitFor(fence_value_);
  }

 private:
  struct Frame {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> upload;
    uint8_t* upload_ptr = nullptr;
    size_t used = 0;
    Upload more;  // a further buffer for textures, among `retired`
    size_t more_used = 0, more_size = 0;
    ComPtr<ID3D12DescriptorHeap> views, samplers;
    UINT descriptors = 0, sampler_count = 0;
    std::map<std::array<uint32_t, kSamplerSlots>, D3D12_GPU_DESCRIPTOR_HANDLE> sampler_sets;
    std::vector<ComPtr<ID3D12Resource>> retired;  // released when the frame is reused
    std::vector<std::shared_ptr<TextureHeap>> retired_heaps;
    std::vector<UINT> free_views;
    uint64_t fence = 0;
  };
  struct PendingRead {
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    Pixels done;
  };

  bool Fail(const char* what) {
    REXLOG_ERROR("[native] Direct3D 12: {} failed", what);
    return false;
  }

  ComPtr<ID3D12Resource> MakeBuffer(size_t size, D3D12_HEAP_TYPE type) {
    const D3D12_HEAP_PROPERTIES heap{type};
    const D3D12_RESOURCE_DESC desc = BufferDesc(size);
    ComPtr<ID3D12Resource> buffer;
    device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                     type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ,
                                     nullptr, IID_PPV_ARGS(&buffer));
    return buffer;
  }

  std::shared_ptr<TextureHeap> MakeTextureHeap() {
    D3D12_HEAP_DESC desc{};
    desc.SizeInBytes = TextureHeap::kSize;
    desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    auto heap = std::make_shared<TextureHeap>();
    return FAILED(device_->CreateHeap(&desc, IID_PPV_ARGS(&heap->heap))) ? nullptr : heap;
  }

  UINT NewView() {
    if (free_views_.empty()) return next_view_++;
    const UINT view = free_views_.back();
    free_views_.pop_back();
    return view;
  }

  bool PlaceTexture(D3D12Texture& texture, D3D12_RESOURCE_DESC image) {
    constexpr auto kState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    // 4 KB steps are for textures of up to 64 KB: 64 x 64 texels of any format.
    const bool fine_steps = !image.Flags && image.Width <= 64 && image.Height <= 64;
    image.Alignment = fine_steps ? D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT : 0;
    D3D12_RESOURCE_ALLOCATION_INFO size = device_->GetResourceAllocationInfo(0, 1, &image);
    if (fine_steps && size.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      image.Alignment = 0;
      size = device_->GetResourceAllocationInfo(0, 1, &image);
    }
    if (!image.Flags && size.SizeInBytes <= TextureHeap::kSize / 4) {
      auto place = [&](const std::shared_ptr<TextureHeap>& heap) {
        const UINT64 at = (heap->used + size.Alignment - 1) & ~(size.Alignment - 1);
        if (at + size.SizeInBytes > TextureHeap::kSize ||
            FAILED(device_->CreatePlacedResource(heap->heap.Get(), at, &image, kState, nullptr, IID_PPV_ARGS(&texture.resource)))) {
          return false;
        }
        heap->used = at + size.SizeInBytes;
        texture.heap = heap;
        return true;
      };
      if (!texture_heaps_.empty() && place(texture_heaps_.back())) return true;
      // The block is full: take one that has no textures left, or the one made ahead of time.
      std::shared_ptr<TextureHeap> next;
      for (size_t i = 0; i < texture_heaps_.size() && !next; ++i) {
        if (texture_heaps_[i].use_count() != 1) continue;
        next = std::move(texture_heaps_[i]);
        next->used = 0;
        texture_heaps_.erase(texture_heaps_.begin() + ptrdiff_t(i));
      }
      if (!next) {
        next = next_heap_.valid() ? next_heap_.get() : MakeTextureHeap();
        next_heap_ = std::async(std::launch::async, [this] { return MakeTextureHeap(); });
      }
      if (next) {
        texture_heaps_.push_back(next);
        if (place(next)) return true;
      }
    }
    image.Alignment = 0;
    const D3D12_HEAP_PROPERTIES memory{D3D12_HEAP_TYPE_DEFAULT};
    return SUCCEEDED(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &image, kState, nullptr, IID_PPV_ARGS(&texture.resource)));
  }

  bool MakeHeap(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible, ComPtr<ID3D12DescriptorHeap>& out) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = count;
    desc.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    return SUCCEEDED(device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&out)));
  }

  D3D12_CPU_DESCRIPTOR_HANDLE Rtv(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = rtvs_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(i) * rtv_size_;
    return handle;
  }

  // Views of every texture; from kViews on, a draw's table with nothing bound.
  D3D12_CPU_DESCRIPTOR_HANDLE View(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = views_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(i) * srv_size_;
    return handle;
  }

  void CopyView(UINT view, D3D12_CPU_DESCRIPTOR_HANDLE table, UINT slot) {
    table.ptr += SIZE_T(slot) * srv_size_;
    device_->CopyDescriptorsSimple(1, table, View(view), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  }

  static D3D12_SHADER_RESOURCE_VIEW_DESC RawBufferView() {
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32_TYPELESS;
    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Buffer.NumElements = 1;
    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return view;
  }

  void Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list_->ResourceBarrier(1, &barrier);
  }

  void ForgetState() {
    list_ready_ = false;
    list_pso_ = nullptr;
    list_samplers_ = 0;
    list_topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  }

  void WaitFor(uint64_t value) {
    if (fence_->GetCompletedValue() < value) {
      fence_->SetEventOnCompletion(value, fence_event_);
      WaitForSingleObject(fence_event_, 1000);
    }
  }

  bool MakeBackBuffers() {
    for (UINT i = 0; i < kFramesInFlight; ++i) {
      if (FAILED(swapchain_->GetBuffer(i, IID_PPV_ARGS(&back_buffers_[i])))) return false;
      device_->CreateRenderTargetView(back_buffers_[i].Get(), nullptr, Rtv(i));
    }
    return true;
  }

  // b0 vertex constants, b0 pixel constants, textures t0-t31 (space0), vertex buffers t0-t3 (space1),
  // samplers s0-s15, b1 vertex constants (VR).
  bool MakeRootSignature() {
    const D3D12_DESCRIPTOR_RANGE textures{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kTextureSlots, 0, 0, 0};
    const D3D12_DESCRIPTOR_RANGE vertices{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kVertexBuffers, 0, 1, 0};
    const D3D12_DESCRIPTOR_RANGE samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kSamplerSlots, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[6]{};
    params[0].ParameterType = params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2].ParameterType = params[3].ParameterType = params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &textures};
    params[3].DescriptorTable = {1, &vertices};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[4].DescriptorTable = {1, &samplers};
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[5].Descriptor.ShaderRegister = 1;
    params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 6;
    desc.pParameters = params;
    ComPtr<ID3DBlob> blob, error;
    return SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) &&
           SUCCEEDED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)));
  }

  bool MakePlaceholders() {
    if (!BeginFrame()) return false;
    white_ = CreateTexture({1, 1, 1, false, Format::kRGBA8, kIdentitySwizzle});
    gray_cube_ = CreateTexture({1, 1, 1, true, Format::kRGBA8, kIdentitySwizzle});
    const Upload up = Alloc(7 * 512, 512);
    if (!white_ || !gray_cube_ || !up.cpu) return false;
    std::memset(up.cpu, 0x80, 6 * 512);
    std::memset(up.cpu + 6 * 512, 0xFF, 512);
    TextureCopy faces[6], white{0, 0, 1, 1, 6 * 512, 256};
    for (uint32_t i = 0; i < 6; ++i) faces[i] = {0, i, 1, 1, i * 512, 256};
    CopyToTexture(*gray_cube_, up, faces, 6);
    CopyToTexture(*white_, up, &white, 1);
    const D3D12_SHADER_RESOURCE_VIEW_DESC none = RawBufferView();
    for (UINT i = 0; i < kTextureSlots; ++i) {
      device_->CopyDescriptorsSimple(1, View(kViews + i), View(static_cast<D3D12Texture&>(*white_).view),
                                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    for (UINT i = 0; i < kVertexBuffers; ++i) device_->CreateShaderResourceView(nullptr, &none, View(kViews + kTextureSlots + i));
    list_->Close();
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    frames_[index_].fence = fence_value_ + 1;
    open_ = false;
    WaitIdle();
    return true;
  }

  D3D12_GPU_DESCRIPTOR_HANDLE SamplerTable(const std::array<uint32_t, kSamplerSlots>& keys) {
    Frame& frame = frames_[index_];
    if (auto found = frame.sampler_sets.find(keys); found != frame.sampler_sets.end()) return found->second;
    if (frame.sampler_count + kSamplerSlots > kSamplersPerFrame) return {};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = frame.samplers->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = frame.samplers->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(frame.sampler_count) * sampler_size_;
    gpu.ptr += UINT64(frame.sampler_count) * sampler_size_;
    for (uint32_t key : keys) {
      auto address = [&](int shift) {
        switch ((key >> shift) & 7) {
          case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
          case 2: case 4: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
          case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
          case 6: case 7: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
          default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        }
      };
      D3D12_SAMPLER_DESC s{};
      const uint32_t mip = key >> 14 & 3, anisotropy = SamplerAnisotropy(key);
      s.Filter = !key             ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                 : anisotropy > 1 ? D3D12_FILTER_ANISOTROPIC
                                  : D3D12_ENCODE_BASIC_FILTER((key >> 11 & 3) ? 1 : 0, (key >> 9 & 3) ? 1 : 0, mip == 1 ? 1 : 0, 0);
      s.MaxAnisotropy = anisotropy;
      s.MipLODBias = SamplerLevelBias(key);
      s.AddressU = address(0), s.AddressV = address(3), s.AddressW = address(6);
      s.MaxLOD = mip == 2 ? 0.0f : D3D12_FLOAT32_MAX;
      s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      if (key >> 13 & 1) std::fill(std::begin(s.BorderColor), std::end(s.BorderColor), 1.0f);
      device_->CreateSampler(&s, cpu);
      cpu.ptr += sampler_size_;
    }
    frame.sampler_count += kSamplerSlots;
    frame.sampler_sets.emplace(keys, gpu);
    return gpu;
  }

  D3D12_GRAPHICS_PIPELINE_STATE_DESC BasePipeline(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root_.Get();
    desc.VS = {vs.data(), vs.size()};
    desc.PS = {ps.data(), ps.size()};
    desc.SampleMask = UINT_MAX;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = kColorFormat;
    desc.SampleDesc.Count = 1;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = FALSE;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    return desc;
  }

  // CopyTarget's pipelines, for 1, 2 and 4 samples, to color and to depth textures. Made at the
  // start, as a match needs them in its first frame.
  bool MakeCopyPipelines() {
    std::string error;
    const auto vs = CompileShader(std::string("#define VERTEX\n") + kBlitHlsl, true, error);
    for (UINT i = 0; i < 3; ++i) {
      const auto ps = CompileShader("#define SAMPLES " + std::to_string(1 << i) + "\n" + kCopyHlsl, false, error);
      if (vs.empty() || ps.empty()) {
        REXLOG_ERROR("[native] Direct3D 12: the copy shader failed: {}", error);
        return false;
      }
      for (UINT depth = 0; depth < 2; ++depth) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = BasePipeline(vs, ps);
        desc.RTVFormats[0] = depth ? DXGI_FORMAT_R32_FLOAT : kColorFormat;
        if (FAILED(device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&copy_[i][depth])))) return false;
      }
    }
    return true;
  }

  void DrawCopy(D3D12Target& from, D3D12Texture& to, const CopyCall& call) {
    Frame& frame = frames_[index_];
    const Upload constants = Alloc(256, 256);
    if (!constants.cpu || frame.descriptors + kTableSize > kDescriptorsPerFrame) return;
    const CopyConstants values{int32_t(call.first_sample), int32_t(call.sample_count), call.scale, 0.0f};
    std::memcpy(constants.cpu, &values, sizeof(values));
    ID3D12Resource* source = call.depth ? from.depth.Get() : from.color.Get();
    const D3D12_RESOURCE_STATES drawn = call.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    Barrier(source, drawn, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Barrier(to.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = Rtv(kFramesInFlight + kTargets);  // read when the command is recorded
    device_->CreateRenderTargetView(to.resource.Get(), nullptr, rtv);
    list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = frame.views->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = frame.views->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(frame.descriptors) * srv_size_;
    gpu.ptr += UINT64(frame.descriptors) * srv_size_;
    frame.descriptors += kTableSize;
    device_->CopyDescriptorsSimple(kTableSize, cpu, View(kViews), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CopyView(call.depth ? from.depth_view : from.color_view, cpu, 0);
    ID3D12DescriptorHeap* heaps[] = {frame.views.Get(), frame.samplers.Get()};
    list_->SetDescriptorHeaps(2, heaps);
    list_->SetGraphicsRootSignature(root_.Get());
    list_->SetPipelineState(copy_[from.samples / 2][to.format == Format::kR32F].Get());
    list_->SetGraphicsRootConstantBufferView(1, frame.upload->GetGPUVirtualAddress() + constants.offset);
    list_->SetGraphicsRootDescriptorTable(2, gpu);
    const D3D12_VIEWPORT viewport{0, 0, float(to.width), float(to.height), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(to.width), LONG(to.height)};
    list_->RSSetViewports(1, &viewport);
    list_->RSSetScissorRects(1, &scissor);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list_->DrawInstanced(3, 1, 0, 0);
    Barrier(to.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Barrier(source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, drawn);
    target_ = nullptr;
    ForgetState();
  }

  void Blit(const Texture& front) {
    if (!blit_) {
      std::string error;
      const auto vs = CompileShader(std::string("#define VERTEX\n") + kBlitHlsl, true, error);
      const auto ps = CompileShader(kBlitHlsl, false, error);
      const D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = BasePipeline(vs, ps);
      if (vs.empty() || ps.empty() || FAILED(device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&blit_)))) return;
    }
    Frame& frame = frames_[index_];
    const D3D12_GPU_DESCRIPTOR_HANDLE samplers = SamplerTable({});
    if (frame.descriptors + kTableSize > kDescriptorsPerFrame || !samplers.ptr) return;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = frame.views->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = frame.views->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(frame.descriptors) * srv_size_;
    gpu.ptr += UINT64(frame.descriptors) * srv_size_;
    frame.descriptors += kTableSize;
    device_->CopyDescriptorsSimple(kTableSize, cpu, View(kViews), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CopyView(static_cast<const D3D12Texture&>(front).view, cpu, 0);
    const Letterbox box = FitPicture(front, width_, height_);
    const D3D12_VIEWPORT viewport{box.x, box.y, box.width, box.height, 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(width_), LONG(height_)};
    ID3D12DescriptorHeap* heaps[] = {frame.views.Get(), frame.samplers.Get()};
    list_->SetDescriptorHeaps(2, heaps);
    list_->SetGraphicsRootSignature(root_.Get());
    list_->SetPipelineState(blit_.Get());
    list_->SetGraphicsRootDescriptorTable(2, gpu);
    list_->SetGraphicsRootDescriptorTable(4, samplers);
    list_->RSSetViewports(1, &viewport);
    list_->RSSetScissorRects(1, &scissor);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list_->DrawInstanced(3, 1, 0, 0);
    ForgetState();
  }

  void ReadResource(ID3D12Resource* resource, Pixels done) {  // in the COPY_SOURCE state
    PendingRead read;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &read.footprint, nullptr, nullptr, &total);
    read.buffer = MakeBuffer(total, D3D12_HEAP_TYPE_READBACK);
    if (!read.buffer) return;
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = read.buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = read.footprint;
    src.pResource = resource;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    read.done = std::move(done);
    reads_.push_back(std::move(read));
  }

  void FinishReads() {
    if (reads_.empty()) return;
    WaitFor(fence_value_);
    for (PendingRead& read : reads_) {
      uint8_t* mapped = nullptr;
      if (FAILED(read.buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) continue;
      const auto& f = read.footprint.Footprint;
      std::vector<uint8_t> rgba(size_t(f.Width) * f.Height * 4);
      for (UINT y = 0; y < f.Height; ++y) {
        std::memcpy(&rgba[size_t(y) * f.Width * 4], mapped + read.footprint.Offset + size_t(y) * f.RowPitch, size_t(f.Width) * 4);
      }
      read.buffer->Unmap(0, nullptr);
      read.done(f.Width, f.Height, std::move(rgba));
    }
    reads_.clear();
  }

  void LogMessages() {
    if (!info_queue_) return;
    const UINT64 count = info_queue_->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i) {
      SIZE_T length = 0;
      info_queue_->GetMessage(i, nullptr, &length);
      std::vector<uint8_t> storage(length);
      auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
      if (SUCCEEDED(info_queue_->GetMessage(i, message, &length)) && logged_[int(message->ID)]++ < 5) {  // per kind
        REXLOG_WARN("[native] D3D12 sev {} id {}: {}", int(message->Severity), int(message->ID), message->pDescription);
      }
    }
    info_queue_->ClearStoredMessages();
  }

  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<IDXGISwapChain3> swapchain_;
  bool tearing_ = false;  // the system can show frames without waiting
  ComPtr<ID3D12InfoQueue> info_queue_;
  std::map<int, int> logged_;
  ComPtr<ID3D12Fence> fence_;
  HANDLE fence_event_ = nullptr;
  uint64_t fence_value_ = 0;
  UINT srv_size_ = 0, rtv_size_ = 0, dsv_size_ = 0, sampler_size_ = 0;
  ComPtr<ID3D12DescriptorHeap> rtvs_, dsvs_, views_;
  UINT next_view_ = 0, targets_made_ = 0;
  std::vector<UINT> free_views_;
  std::vector<std::shared_ptr<TextureHeap>> texture_heaps_;  // the last one is being filled
  std::future<std::shared_ptr<TextureHeap>> next_heap_;
  ComPtr<ID3D12Resource> back_buffers_[kFramesInFlight];
  uint32_t width_ = 1, height_ = 1;
  Frame frames_[kFramesInFlight];
  ComPtr<ID3D12Resource> kept_;
  uint8_t* kept_ptr_ = nullptr;
  size_t kept_used_ = 0;
  bool kept_failed_ = false;
  UINT index_ = 0;
  bool open_ = false, lost_ = false, overflow_logged_ = false;
  ComPtr<ID3D12GraphicsCommandList> list_;
  ComPtr<ID3D12RootSignature> root_;
  ComPtr<ID3D12PipelineState> blit_, copy_[3][2];
  RenderTarget* target_ = nullptr;
  bool list_ready_ = false;  // the list has the draws' heaps and root signature
  ID3D12PipelineState* list_pso_ = nullptr;
  UINT64 list_samplers_ = 0;
  D3D12_PRIMITIVE_TOPOLOGY list_topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  std::vector<PendingRead> reads_;
  std::vector<Pixels> window_reads_;
  std::shared_ptr<Texture> white_, gray_cube_;  // last: their destructors use the frames
};

D3D12Texture::~D3D12Texture() {
  if (device && resource) device->Retire(*this);
}

}  // namespace

std::unique_ptr<Device> CreateD3D12Device(const DeviceDesc& desc) {
  auto device = std::make_unique<D3D12Device>();
  if (desc.window.type != rex::NativeWindow::Type::kWin32 || !device->Init(desc)) return nullptr;
  return device;
}

}  // namespace nhl3on3::gpu

#else

namespace nhl3on3::gpu {
std::unique_ptr<Device> CreateD3D12Device(const DeviceDesc&) {
  return nullptr;
}
}  // namespace nhl3on3::gpu

#endif
