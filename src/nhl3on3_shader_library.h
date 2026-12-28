#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// The game's compiled Xbox 360 shaders, found in its own files, so that the native renderer can
// compile them before they are first drawn.

namespace nhl3on3::native {

struct GameShader {
  bool vertex = false;
  std::string file;             // shaders of one effect file are drawn with each other
  std::vector<uint32_t> words;  // microcode, guest (big-endian) order
};

// Every compiled shader stored whole at a multiple of 4 bytes in `data`.
void FindShaders(const uint8_t* data, size_t size, const std::string& file, std::vector<GameShader>& out);

// The shaders of the effect files (*.fxo) in the game's boot.big. Empty when it cannot be read.
std::vector<GameShader> ReadEffectShaders(const std::filesystem::path& game_dir);

// How many of `words` belong to the shader: up to the end of the last code its control flow runs.
size_t ShaderLength(const uint32_t* words, size_t count);

// Marks the words of `words` that are vertex fetch instructions.
std::vector<uint8_t> VertexFetchWords(const uint32_t* words, size_t count);

// A compiled vertex shader has no vertex format: the game writes it into the fetch instructions
// when it binds a vertex declaration, and one shader can have several. These return `shader` with
// each layout known for it (from nhl3on3_vertex_layouts.inc and `more`, the numbers of lines in the
// same form), and one line of that file for a shader as the game bound it.
std::vector<std::vector<uint32_t>> WithVertexLayouts(const GameShader& shader, const std::vector<uint32_t>& more = {});
std::string VertexLayoutLine(const uint32_t* words, size_t count);

// What a pipeline is made from: the shaders' identities and the fixed-function state.
struct PipelineRecord {
  uint64_t vs = 0, ps = 0;
  uint32_t blend = 0, color_mask = 0, depth_control = 0, stencil_masks = 0;
  // Culling in bits 0-2, triangle strip in bit 3, samples (their log2) in bits 4-5, alpha to
  // coverage in bit 6, no alpha test in bit 7 (where the graphics API makes that a pipeline of its own).
  uint32_t mode = 0;
  auto operator<=>(const PipelineRecord&) const = default;
};
constexpr size_t kPipelineNumbers = 9;  // in a line of nhl3on3_pipelines.inc
std::string PipelineLine(const PipelineRecord& record);
// The pipelines in nhl3on3_pipelines.inc and in `more`, the numbers of lines in the same form; each with and
// without the alpha test if `split_alpha_test`.
std::vector<PipelineRecord> KnownPipelines(const std::vector<uint32_t>& more, bool split_alpha_test);

// The numbers in a text file of such lines; empty when there is no such file.
std::vector<uint32_t> ReadNumbers(const std::filesystem::path& path);

}  // namespace nhl3on3::native
