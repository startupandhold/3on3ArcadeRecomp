#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Xenos shader microcode -> HLSL for the native renderer. Built only with
// NHL3ON3_SDK_SOURCE (the SDK's internal parser and shader analysis).

namespace nhl3on3::native {

struct ShaderInfo {
  bool ok = false;
  std::string error;
  std::string disassembly;  // D3D-format disassembly from the SDK's analysis
  uint32_t texture_bindings = 0;
  uint32_t interpolators = 0;   // bit mask of interpolators a vertex shader writes
  uint32_t color_targets = 0;   // bit mask of color targets a pixel shader writes
  bool writes_depth = false;
  bool dynamic_register_addressing = false;
};

// Analyses microcode. `dwords` are guest big-endian if `guest_endian`, else
// host order (as the SDK's shader dumps are).
ShaderInfo AnalyzeShader(bool vertex, const uint32_t* dwords, size_t count, bool guest_endian);

struct TranslatedShader {
  bool ok = false;
  std::string error;  // first fatal error
  std::string hlsl;   // main() is `main`; compile as vs_5_1 / ps_5_1
  // Bindings the shader uses. Textures: Texture<dim> t<slot> (space0) with
  // sampler s<slot>; vertex fetch: ByteAddressBuffer vb<index> (space1, t<index>).
  struct Texture {
    uint32_t slot;
    uint32_t dimension;  // xenos::FetchOpDimension: 0 1D, 1 2D, 2 3D/stacked, 3 cube
  };
  std::vector<Texture> textures;
  std::vector<uint32_t> vertex_fetches;
  uint32_t interpolators = 0;  // vertex: written; pixel: read (as given)
  uint32_t color_targets = 0;
  bool writes_depth = false;
};

// Translates microcode to HLSL. Constants are `cbuffer XC : register(b0)`
// { float4 fc[256]; uint4 bc[2]; uint4 lc[8]; }. For a pixel shader,
// `interpolator_mask` is the set of vertex-shader outputs it receives.
TranslatedShader TranslateShader(bool vertex, const uint32_t* dwords, size_t count,
                                 bool guest_endian, uint32_t interpolator_mask);

// Vertex shaders translated from now on move their position to another view: `cbuffer VW :
// register(b1) { float4 vm[4]; float4 vc[6]; float4 vf; }`, the rows of a matrix for the game's clip
// position, planes that cut it, and in vf.x 0 to leave out the half pixel. For VR.
void SetViewShaders(bool on);

// Analyses every *.ucode.bin.vert / *.ucode.bin.frag in a directory (the SDK's
// gpu.xenos.dump_shaders output) and logs the results. For development.
void SelfTest(const std::string& directory);

}  // namespace nhl3on3::native
