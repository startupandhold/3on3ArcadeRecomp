#include "nhl3on3_shader_library.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <set>

#include "nhl3on3_ui_patch.h"

namespace nhl3on3::native {

namespace {

// For each layout: words in the shader, hash of the other words (high, low), number of fetch
// words, the fetch words as the game wrote them.
constexpr uint32_t kVertexLayouts[] = {
#include "nhl3on3_vertex_layouts.inc"
    0};

constexpr uint32_t kPipelines[] = {
#include "nhl3on3_pipelines.inc"
    0};

uint32_t Load(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// FNV-1a over the first `count` words that are not vertex fetches.
uint64_t CodeHash(const uint32_t* words, const std::vector<uint8_t>& fetch, size_t count) {
  uint64_t hash = 14695981039346656037ull;
  for (size_t i = 0; i < count; ++i) {
    if (!fetch[i]) hash = (hash ^ words[i]) * 1099511628211ull;
  }
  return hash;
}

}  // namespace

void FindShaders(const uint8_t* data, size_t size, const std::string& file, std::vector<GameShader>& out) {
  for (size_t at = 0; at + 0x24 <= size; at += 4) {
    const uint32_t flags = Load(data + at);
    if ((flags & 0xFFFFFFFE) != 0x102A1100) continue;
    // Header: flags, virtual size, physical size, ..., offset of the shader's own header, which
    // starts with the place and size of the microcode in the physical part.
    const uint64_t virtual_size = Load(data + at + 4), physical_size = Load(data + at + 8);
    const uint64_t header = Load(data + at + 0x18);
    if (virtual_size + physical_size > size - at || header + 8 > virtual_size) continue;
    const uint64_t begin = Load(data + at + header), bytes = Load(data + at + header + 4);
    if (!bytes || bytes % 4 || bytes > 0x4000 || begin + bytes > physical_size) continue;
    GameShader shader;
    shader.vertex = flags & 1;
    shader.file = file;
    shader.words.resize(size_t(bytes / 4));
    std::memcpy(shader.words.data(), data + at + virtual_size + begin, size_t(bytes));
    out.push_back(std::move(shader));
    at += size_t(virtual_size + physical_size + 3) / 4 * 4 - 4;
  }
}

std::vector<GameShader> ReadEffectShaders(const std::filesystem::path& game_dir) {
  std::vector<GameShader> out;
  for (const auto& [name, data] : ReadBigArchive(game_dir / "boot.big", ".fxo")) {
    FindShaders(data.data(), data.size(), name, out);
  }
  return out;
}

size_t ShaderLength(const uint32_t* words, size_t count) {
  size_t code_start = count, end = 0;
  for (size_t k = 0; (k / 2) * 3 + 2 < code_start; ++k) {
    const size_t j = (k / 2) * 3;
    const uint64_t d0 = __builtin_bswap32(words[j]), d1 = __builtin_bswap32(words[j + 1]),
                   d2 = __builtin_bswap32(words[j + 2]);
    const uint64_t cf = (k % 2 == 0) ? (d0 | (d1 & 0xFFFF) << 32) : ((d1 >> 16) | d2 << 16);
    const uint32_t opcode = uint32_t(cf >> 44) & 0xF;
    end = std::max(end, j + 3);
    if (!((opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14)) continue;
    const uint32_t address = uint32_t(cf & 0xFFF), n = uint32_t(cf >> 12) & 7;
    if (!n) continue;
    code_start = std::min(code_start, size_t(address) * 3);
    end = std::max(end, (size_t(address) + n) * 3);
  }
  return std::min(end, count);
}

std::vector<uint8_t> VertexFetchWords(const uint32_t* words, size_t count) {
  std::vector<uint8_t> marks(count, 0);
  size_t code_start = count;  // control flow (2 per 3 dwords) ends where the first exec begins
  for (size_t k = 0; (k / 2) * 3 + 2 < code_start; ++k) {
    const size_t j = (k / 2) * 3;
    const uint64_t d0 = __builtin_bswap32(words[j]), d1 = __builtin_bswap32(words[j + 1]),
                   d2 = __builtin_bswap32(words[j + 2]);
    const uint64_t cf = (k % 2 == 0) ? (d0 | (d1 & 0xFFFF) << 32) : ((d1 >> 16) | d2 << 16);
    const uint32_t opcode = uint32_t(cf >> 44) & 0xF;
    if (!((opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14)) continue;
    const uint32_t address = uint32_t(cf & 0xFFF), n = uint32_t(cf >> 12) & 7;
    const uint32_t sequence = uint32_t(cf >> 16) & 0xFFF;
    if (n) code_start = std::min(code_start, size_t(address) * 3);
    for (uint32_t i = 0; i < n && i < 6; ++i) {
      const size_t at = (size_t(address) + i) * 3;
      if (at + 3 <= count && ((sequence >> (2 * i)) & 1) && (__builtin_bswap32(words[at]) & 0x1F) == 0) {
        marks[at] = marks[at + 1] = marks[at + 2] = 1;
      }
    }
  }
  return marks;
}

std::vector<std::vector<uint32_t>> WithVertexLayouts(const GameShader& shader, const std::vector<uint32_t>& more) {
  std::vector<std::vector<uint32_t>> out;
  const std::vector<uint8_t> fetch = VertexFetchWords(shader.words.data(), shader.words.size());
  const size_t fetches = size_t(std::count(fetch.begin(), fetch.end(), uint8_t(1)));
  std::vector<uint32_t> layouts(std::begin(kVertexLayouts), std::end(kVertexLayouts) - 1);
  layouts.insert(layouts.end(), more.begin(), more.end());
  for (size_t at = 0; at + 4 <= layouts.size() && layouts.size() - at - 4 >= layouts[at + 3]; at += 4 + layouts[at + 3]) {
    const uint32_t* layout = &layouts[at];
    const size_t count = layout[0];
    if (count > shader.words.size() || layout[3] != fetches) continue;
    if (CodeHash(shader.words.data(), fetch, count) != (uint64_t(layout[1]) << 32 | layout[2])) continue;
    std::vector<uint32_t> words = shader.words;
    const uint32_t* next = layout + 4;
    for (size_t i = 0; i < words.size(); ++i) {
      if (fetch[i]) words[i] = *next++;
    }
    out.push_back(std::move(words));
  }
  return out;
}

std::string VertexLayoutLine(const uint32_t* words, size_t count) {
  const std::vector<uint8_t> fetch = VertexFetchWords(words, count);
  const uint64_t hash = CodeHash(words, fetch, count);
  std::string line = std::format("{}, 0x{:08X}, 0x{:08X}, {},", count, uint32_t(hash >> 32), uint32_t(hash),
                                 std::count(fetch.begin(), fetch.end(), uint8_t(1)));
  for (size_t i = 0; i < count; ++i) {
    if (fetch[i]) line += std::format(" 0x{:08X},", words[i]);
  }
  return line;
}

std::string PipelineLine(const PipelineRecord& r) {
  return std::format("0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:X}, 0x{:08X}, 0x{:08X}, 0x{:X},", uint32_t(r.vs >> 32),
                     uint32_t(r.vs), uint32_t(r.ps >> 32), uint32_t(r.ps), r.blend, r.color_mask, r.depth_control,
                     r.stencil_masks, r.mode);
}

std::vector<PipelineRecord> KnownPipelines(const std::vector<uint32_t>& more, bool split_alpha_test) {
  std::vector<uint32_t> n(std::begin(kPipelines), std::end(kPipelines) - 1);
  n.insert(n.end(), more.begin(), more.end());
  std::set<PipelineRecord> out;
  for (size_t i = 0; i + kPipelineNumbers <= n.size(); i += kPipelineNumbers) {
    const uint32_t* p = &n[i];
    PipelineRecord record{uint64_t(p[0]) << 32 | p[1], uint64_t(p[2]) << 32 | p[3], p[4], p[5], p[6], p[7], p[8] & ~0x80u};
    out.insert(record);
    if (split_alpha_test) record.mode |= 0x80, out.insert(record);
  }
  return {out.begin(), out.end()};
}

std::vector<uint32_t> ReadNumbers(const std::filesystem::path& path) {
  std::vector<uint32_t> out;
  std::ifstream file(path);
  for (std::string word; std::getline(file, word, ',');) {
    char* end = nullptr;
    const unsigned long value = std::strtoul(word.c_str(), &end, 0);
    if (end != word.c_str()) out.push_back(uint32_t(value));
  }
  return out;
}

}  // namespace nhl3on3::native
