// Xenos microcode -> HLSL through the SDK's own parser (see the header).

#include "nhl3on3_xenos_hlsl.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <rex/logging/log_category.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/shader/translator.h"

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>

#include <d3dcompiler.h>
#include <wrl/client.h>
#endif

namespace nhl3on3::native {

ShaderInfo AnalyzeShader(bool vertex, const uint32_t* dwords, size_t count, bool guest_endian) {
  ShaderInfo info;
  if (!dwords || !count) {
    info.error = "no microcode";
    return info;
  }
  rex::gpu::Shader shader(vertex ? rex::xenos::ShaderType::kVertex : rex::xenos::ShaderType::kPixel,
                          0, dwords, count, guest_endian ? std::endian::big : std::endian::little);
  rex::string::StringBuffer buffer;
  shader.AnalyzeUcode(buffer, std::string());
  info.ok = true;
  info.disassembly = shader.GetUcodeDisassembly();
  info.texture_bindings = uint32_t(shader.GetTextureBindings().size());
  info.interpolators = shader.GetWritesInterpolators();
  info.color_targets = shader.GetWritesColorTargets();
  info.writes_depth = shader.IsDepthWritten();
  info.dynamic_register_addressing = shader.HasRegisterDynamicAddressing();
  return info;
}

namespace {

bool g_view_shaders = false;  // see SetViewShaders

using namespace rex::gpu;
namespace ucode = rex::xenos::ucode;

const char* kPrelude = R"HLSL(
float xmul1(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }
float4 xmul(float4 a, float4 b) {
  return float4(xmul1(a.x, b.x), xmul1(a.y, b.y), xmul1(a.z, b.z), xmul1(a.w, b.w));
}
float4 selv(bool4 c, float4 a, float4 b) {
  return float4(c.x ? a.x : b.x, c.y ? a.y : b.y, c.z ? a.z : b.z, c.w ? a.w : b.w);
}
float4 xcube(float4 o) {
  float n0 = o.z, n1 = o.w, n2 = o.x;
  float a0 = abs(n0), a1 = abs(n1), a2 = abs(n2);
  float4 r = 0;
  if (a2 >= a0 && a2 >= a1) {
    r.x = -n1; r.z = n2; r.y = n2 < 0 ? -n0 : n0; r.w = n2 < 0 ? 5 : 4;
  } else if (a1 >= a0) {
    r.y = n0; r.z = n1; r.x = n1 < 0 ? -n2 : n2; r.w = n1 < 0 ? 3 : 2;
  } else {
    r.x = -n1; r.z = n0; r.y = n0 < 0 ? n2 : -n2; r.w = n0 < 0 ? 1 : 0;
  }
  r.z *= 2;
  return r;
}
// c: s and t in 1..2 (the shader has divided by the major axis and added 1.5), face index.
float3 xcubedir(float3 c) {
  float s = 2 * c.x - 3, t = 2 * c.y - 3, face = c.z;
  if (face < 0.5) return float3(1, -t, -s);
  if (face < 1.5) return float3(-1, -t, s);
  if (face < 2.5) return float3(s, 1, t);
  if (face < 3.5) return float3(s, -1, -t);
  if (face < 4.5) return float3(s, -t, 1);
  return float3(-s, -t, -1);
}
static uint va_ = 0u;  // vertex fetch address of the last full fetch
uint bswap(uint v) {
  return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}
float xinf(float v, float lo, float hi) {
  return isinf(v) ? (v < 0 ? lo : hi) : v;
}
// The alpha test of RB_COLORCONTROL: f is the comparison, never(0) .. always(7).
bool alpha_passes(float a, float f, float ref) {
  if (f > 6.5) return true;
  if (f < 0.5) return false;
  if (f < 1.5) return a < ref;
  if (f < 2.5) return a == ref;
  if (f < 3.5) return a <= ref;
  if (f < 4.5) return a > ref;
  if (f < 5.5) return a != ref;
  return a >= ref;
}
#define XBOOL(i) (((bc[(i) >> 7][((i) >> 5) & 3] >> ((i) & 31)) & 1u) != 0u)
)HLSL";

class HlslTranslator final : public ShaderTranslator {
 public:
  uint32_t interpolator_mask = 0xFFFF;
  TranslatedShader result;

 protected:
  void Reset() override {
    ShaderTranslator::Reset();
    body_.clear();
    indent_ = 2;
    fatal_.clear();
    textures_.clear();
    vfetches_.clear();
    exec_open_.clear();
    predicated_ = false;
    jump_targets_.clear();
    loop_depth_ = 0;
    cf_address_ = 0;
  }

  void StartTranslation() override { Line("float4 ps = 0;  // previous scalar"); }

  std::vector<u8> CompleteTranslation() override {
    const bool vs = IsVertexShader();
    const Shader& shader = GetCurrentShader();
    std::string out = kPrelude;
    out += "cbuffer XC : register(b0) { float4 fc[256]; uint4 bc[2]; uint4 lc[8]; float4 vp[2]; uint4 gm; float4 rs; float4 cp; };\n";
    if (vs && g_view_shaders) out += "cbuffer VW : register(b1) { float4 vm[4]; float4 vc[6]; float4 vf; };\n";
    // gm: four bits for each texture, the components that are stored in the console's gamma, a curve
    // of four straight lines.
    out += "float4 xgamma(float4 c, uint slot) {\n"
           "  uint mask = gm[slot >> 3] >> ((slot & 7) * 4) & 15;\n"
           "  if (mask == 0) return c;\n"
           "  float4 v = c * 255.0;\n"
           "  float4 l = v < 64.0 ? v * 0.25 : v < 96.0 ? v * 0.5 - 16.0 : v < 192.0 ? v - 64.0 : v * 2.0 - 255.0;\n"
           "  return float4(mask & 1 ? l.x / 255.0 : c.x, mask & 2 ? l.y / 255.0 : c.y, mask & 4 ? l.z / 255.0 : c.z,\n"
           "                mask & 8 ? l.w / 255.0 : c.w);\n"
           "}\n";
    for (const auto& [slot, dim] : textures_) {
      static const char* kTypes[] = {"Texture2D<float4>", "Texture2D<float4>", "Texture3D<float4>",
                                     "TextureCube<float4>"};
      out += std::string(kTypes[dim]) + " t" + std::to_string(slot) + " : register(t" +
             std::to_string(slot) + ", space0);\n";
      out += "SamplerState s" + std::to_string(slot) + " : register(s" + std::to_string(slot) +
             ");\n";
      result.textures.push_back({slot, dim});
    }
    // Vertex buffers are numbered by order of use: vb<fetch index> sits at
    // t<position>, space1, so the root signature needs only a few.
    for (uint32_t index : vfetches_) {
      out += "ByteAddressBuffer vb" + std::to_string(index) + " : register(t" +
             std::to_string(result.vertex_fetches.size()) + ", space1);\n";
      result.vertex_fetches.push_back(index);
    }
    const uint32_t interp = vs ? shader.GetWritesInterpolators() : interpolator_mask;
    result.interpolators = interp;
    result.color_targets = shader.GetWritesColorTargets();
    result.writes_depth = shader.IsDepthWritten();

    out += "struct Out {\n";
    if (vs) {
      out += "  float4 pos : SV_Position;\n";
      for (uint32_t i = 0; i < 16; ++i) {
        if (interp & (1u << i)) {
          out += "  float4 i" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
        }
      }
      out += g_view_shaders ? "  float4 cut : SV_ClipDistance0;\n  float3 cut2 : SV_ClipDistance1;\n"
                            : "  float cut : SV_ClipDistance0;\n";
    } else {
      for (uint32_t i = 0; i < 4; ++i) {
        if (result.color_targets & (1u << i)) {
          out += "  float4 c" + std::to_string(i) + " : SV_Target" + std::to_string(i) + ";\n";
        }
      }
      if (result.writes_depth) {
        out += "  float d : SV_Depth;\n";
      }
    }
    out += "};\n";
    if (!vs) {
      out += "struct In {\n  float4 pos_ : SV_Position;\n";
      for (uint32_t i = 0; i < 16; ++i) {
        if (interp & (1u << i)) {
          out += "  float4 i" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
        }
      }
      out += "  bool front_ : SV_IsFrontFace;\n};\n";
      out += "Out main(In inp) {\n";
    } else {
      out += "Out main(uint vid : SV_VertexID) {\n";
    }
    out += "  Out o_;\n";
    const uint32_t regs = std::max<uint32_t>(GetRegisterCount(), 1);
    out += "  float4 r[" + std::to_string(regs) + "];\n";
    out += "  [unroll] for (int k_ = 0; k_ < " + std::to_string(regs) + "; ++k_) r[k_] = 0;\n";
    out += "  int a0 = 0; int aL = 0; bool p0 = false; float tex_lod = 0;\n";
    out += "  float4 o_pos = 0; float4 o_i[16]; float4 o_c[4]; float o_depth = 0;\n";
    out += "  float3 o_misc = 0;\n";
    out += "  [unroll] for (int j_ = 0; j_ < 16; ++j_) o_i[j_] = 0;\n";
    out += "  [unroll] for (int m_ = 0; m_ < 4; ++m_) o_c[m_] = 0;\n";
    if (vs) {
      out += "  r[0].x = (float)vid;\n";
    } else {
      for (uint32_t i = 0; i < 16 && i < regs; ++i) {
        if (interp & (1u << i)) {
          out += "  r[" + std::to_string(i) + "] = inp.i" + std::to_string(i) + ";\n";
        }
      }
    }
    out += "  do {\n";
    out += body_;
    out += "  } while (false);\n";
    if (vs) {
      // Positions the guest does not transform with the viewport are in pixels.
      out += "  if (vp[1].x != 0) o_pos.xy = (o_pos.xy - vp[0].zw) / vp[0].xy;\n";
      // Direct3D 9 pixel centers are at whole numbers: half a pixel to the right and down.
      if (g_view_shaders) {
        out += "  o_.cut = float4(dot(cp, o_pos), dot(vc[0], o_pos), dot(vc[1], o_pos), dot(vc[2], o_pos));\n"
               "  o_.cut2 = float3(dot(vc[3], o_pos), dot(vc[4], o_pos), dot(vc[5], o_pos));\n"
               "  o_pos = float4(dot(vm[0], o_pos), dot(vm[1], o_pos), dot(vm[2], o_pos), dot(vm[3], o_pos));\n"
               "  o_pos.xy += rs.xy * o_pos.w * vf.x;\n";
      } else {
        out += "  o_.cut = dot(cp, o_pos);\n";  // the top-down camera's roof; zeros keep everything
        out += "  o_pos.xy += rs.xy * o_pos.w;\n";
      }
      out += "  o_.pos = o_pos;\n";
      for (uint32_t i = 0; i < 16; ++i) {
        if (interp & (1u << i)) {
          out += "  o_.i" + std::to_string(i) + " = o_i[" + std::to_string(i) + "];\n";
        }
      }
    } else {
      if (result.color_targets & 1) {
        out += "  if (!alpha_passes(o_c[0].w, vp[1].y, vp[1].z)) discard;\n";
      }
      for (uint32_t i = 0; i < 4; ++i) {
        if (result.color_targets & (1u << i)) {
          out += "  o_.c" + std::to_string(i) + " = o_c[" + std::to_string(i) + "];\n";
        }
      }
      if (result.writes_depth) {
        out += "  o_.d = o_depth;\n";
      }
    }
    out += "  return o_;\n}\n";
    result.hlsl = out;
    result.ok = fatal_.empty();
    result.error = fatal_;
    return std::vector<u8>(out.begin(), out.end());
  }

  void EmitTranslationError(const char* message, bool is_fatal = true) override {
    ShaderTranslator::EmitTranslationError(message, is_fatal);
    if (is_fatal && fatal_.empty()) {
      fatal_ = message;
    }
  }

  // Control flow ------------------------------------------------------------

  void ProcessExecInstructionBegin(const ParsedExecInstruction& e) override {
    std::string condition;
    switch (e.type) {
      case ParsedExecInstruction::Type::kConditional:
        condition = std::string(e.condition ? "" : "!") + "XBOOL(" +
                    std::to_string(e.bool_constant_index) + ")";
        break;
      case ParsedExecInstruction::Type::kPredicated:
        condition = std::string(e.condition ? "" : "!") + "p0";
        break;
      default:
        break;
    }
    Line("{  // exec " + std::to_string(e.instruction_address) + " x" +
         std::to_string(e.instruction_count));
    ++indent_;
    if (!condition.empty()) {
      Line("if (" + condition + ") {");
      ++indent_;
    }
    exec_open_.push_back(!condition.empty());
  }

  void ProcessExecInstructionEnd(const ParsedExecInstruction& e) override {
    if (e.is_end) {
      if (loop_depth_) {
        EmitTranslationError("program end inside a loop");
      }
      Line("break;");
    }
    if (exec_open_.back()) {
      --indent_;
      Line("}");
    }
    exec_open_.pop_back();
    --indent_;
    Line("}");
  }

  // A forward jump skips to its label, which is a block here: the code up to
  // the label is wrapped in `if (!jump_taken)`.
  void ProcessJumpInstruction(const ParsedJumpInstruction& j) override {
    std::string taken;
    switch (j.type) {
      case ParsedJumpInstruction::Type::kConditional:
        taken = std::string(j.condition ? "" : "!") + "XBOOL(" +
                std::to_string(j.bool_constant_index) + ")";
        break;
      case ParsedJumpInstruction::Type::kPredicated:
        taken = std::string(j.condition ? "" : "!") + "p0";
        break;
      default:
        taken = "true";
        break;
    }
    if (j.target_address <= cf_address_) {
      EmitTranslationError("backward jumps are not supported");
      return;
    }
    Line("if (!(" + taken + ")) {  // jmp L" + std::to_string(j.target_address));
    ++indent_;
    jump_targets_.push_back(j.target_address);
  }

  void ProcessLabel(u32 cf_index) override {
    while (!jump_targets_.empty() && jump_targets_.back() == cf_index) {
      jump_targets_.pop_back();
      --indent_;
      Line("}  // L" + std::to_string(cf_index));
    }
  }

  void ProcessControlFlowInstructionBegin(u32 cf_index) override { cf_address_ = cf_index; }

  void ProcessLoopStartInstruction(const ParsedLoopStartInstruction& l) override {
    const std::string n = std::to_string(loop_depth_);
    const std::string c = "lc[" + std::to_string(l.loop_constant_index / 4) + "][" +
                          std::to_string(l.loop_constant_index % 4) + "]";
    Line("int aL_saved" + n + " = aL;");
    Line("{ uint lv_ = " + c + "; int cnt_ = (int)(lv_ & 0xFFu); int st_ = (int)(lv_ << 8) >> 24;");
    ++indent_;
    Line("aL = (int)((lv_ >> 8) & 0xFFu);");
    Line("[loop] for (int li" + n + " = 0; li" + n + " < cnt_; ++li" + n + ", aL += st_) {");
    ++indent_;
    ++loop_depth_;
  }

  void ProcessLoopEndInstruction(const ParsedLoopEndInstruction& l) override {
    if (l.is_predicated_break) {
      Line(std::string("if (") + (l.predicate_condition ? "" : "!") + "p0) break;");
    }
    --loop_depth_;
    --indent_;
    Line("}");
    --indent_;
    Line("}");
    Line("aL = aL_saved" + std::to_string(loop_depth_) + ";");
  }

  void ProcessCallInstruction(const ParsedCallInstruction&) override {
    EmitTranslationError("calls are not supported yet");
  }
  void ProcessReturnInstruction(const ParsedReturnInstruction&) override {
    EmitTranslationError("calls are not supported yet");
  }

  // Operands and results ------------------------------------------------------

  static char Comp(SwizzleSource s) { return GetCharForSwizzle(s); }

  static std::string Index(u32 index, InstructionStorageAddressingMode mode) {
    switch (mode) {
      case InstructionStorageAddressingMode::kAddressRegisterRelative:
        return std::to_string(index) + " + a0";
      case InstructionStorageAddressingMode::kLoopRelative:
        return std::to_string(index) + " + aL";
      default:
        return std::to_string(index);
    }
  }

  // The operand as a float4 expression with swizzle, abs and negate applied.
  std::string Operand(const InstructionOperand& op) {
    std::string base;
    switch (op.storage_source) {
      case InstructionStorageSource::kRegister:
        base = "r[" + Index(op.storage_index, op.storage_addressing_mode) + "]";
        break;
      case InstructionStorageSource::kConstantFloat:
        base = "fc[" + Index(op.storage_index, op.storage_addressing_mode) + "]";
        break;
      default:
        EmitTranslationError("unexpected operand storage");
        base = "float4(0,0,0,0)";
        break;
    }
    std::string swz = ".";
    for (u32 i = 0; i < 4; ++i) {
      swz += Comp(op.GetComponent(i));
    }
    std::string e = "(" + base + ")" + swz;
    if (op.is_absolute_value) {
      e = "abs(" + e + ")";
    }
    if (op.is_negated) {
      e = "(-" + e + ")";
    }
    return e;
  }

  // Writes `value` (a float4 expression) per the result's mask and swizzle.
  void Store(const InstructionResult& res, const std::string& value) {
    const u32 mask = res.GetUsedWriteMask();
    if (!mask) {
      return;
    }
    std::string target;
    switch (res.storage_target) {
      case InstructionStorageTarget::kRegister:
        target = "r[" + Index(res.storage_index, res.storage_addressing_mode) + "]";
        break;
      case InstructionStorageTarget::kInterpolator:
        target = "o_i[" + std::to_string(res.storage_index) + "]";
        break;
      case InstructionStorageTarget::kPosition:
        target = "o_pos";
        break;
      case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex:
        target = "o_misc";
        break;
      case InstructionStorageTarget::kColor:
        target = "o_c[" + std::to_string(res.storage_index) + "]";
        break;
      case InstructionStorageTarget::kDepth:
        target = "o_depth";
        break;
      default:
        // Memory export is not supported; the write is dropped.
        EmitTranslationError("memexport is not supported", false);
        return;
    }
    Line("{ float4 w_ = " + (res.is_clamped ? "saturate(" + value + ")" : value) + ";");
    static const char kNames[] = {'x', 'y', 'z', 'w'};
    const bool depth = res.storage_target == InstructionStorageTarget::kDepth;
    for (u32 i = 0; i < 4; ++i) {
      if (!(mask & (1u << i))) {
        continue;
      }
      std::string src;
      switch (res.components[i]) {
        case SwizzleSource::k0:
          src = "0.0";
          break;
        case SwizzleSource::k1:
          src = "1.0";
          break;
        default:
          src = std::string("w_.") + Comp(res.components[i]);
          break;
      }
      Line(" " + target + (depth ? std::string() : std::string(".") + kNames[i]) + " = " + src +
           ";");
    }
    Line("}");
  }

  void Predicate(bool predicated, bool condition) {
    if (predicated) {
      Line(std::string("if (") + (condition ? "" : "!") + "p0) {");
      ++indent_;
      predicated_ = true;
    }
  }
  void EndPredicate() {
    if (predicated_) {
      --indent_;
      Line("}");
      predicated_ = false;
    }
  }

  // ALU ----------------------------------------------------------------------

  static const char* CompareOp(ucode::AluVectorOpcode op) {
    using O = ucode::AluVectorOpcode;
    switch (op) {
      case O::kSeq:
      case O::kKillEq:
      case O::kSetpEqPush:
        return "==";
      case O::kSgt:
      case O::kKillGt:
      case O::kSetpGtPush:
        return ">";
      case O::kSge:
      case O::kKillGe:
      case O::kSetpGePush:
        return ">=";
      default:
        return "!=";
    }
  }

  // The vector operation as a float4 expression, "" if it has no value.
  std::string VectorOp(const ParsedALUInstruction& in) {
    using O = ucode::AluVectorOpcode;
    std::string a, b, c;
    if (in.vector_operand_count > 0) a = Operand(in.vector_operands[0]);
    if (in.vector_operand_count > 1) b = Operand(in.vector_operands[1]);
    if (in.vector_operand_count > 2) c = Operand(in.vector_operands[2]);
    switch (in.vector_opcode) {
      case O::kAdd:
        return a + " + " + b;
      case O::kMul:
        return "xmul(" + a + ", " + b + ")";
      case O::kMad:
        return "xmul(" + a + ", " + b + ") + " + c;
      case O::kMax:
        return "selv(" + a + " >= " + b + ", " + a + ", " + b + ")";
      case O::kMin:
        return "selv(" + a + " < " + b + ", " + a + ", " + b + ")";
      case O::kMaxA:
        Line("a0 = (int)clamp(floor(" + a + ".w + 0.5), -256.0, 255.0);");
        return "selv(" + a + " >= " + b + ", " + a + ", " + b + ")";
      case O::kSeq:
      case O::kSgt:
      case O::kSge:
      case O::kSne:
        return "selv(" + a + " " + CompareOp(in.vector_opcode) + " " + b +
               ", float4(1,1,1,1), float4(0,0,0,0))";
      case O::kFrc:
        return "frac(" + a + ")";
      case O::kTrunc:
        return "trunc(" + a + ")";
      case O::kFloor:
        return "floor(" + a + ")";
      case O::kCndEq:
        return "selv(" + a + " == 0, " + b + ", " + c + ")";
      case O::kCndGe:
        return "selv(" + a + " >= 0, " + b + ", " + c + ")";
      case O::kCndGt:
        return "selv(" + a + " > 0, " + b + ", " + c + ")";
      case O::kDp4: {
        const std::string t = "xmul(" + a + ", " + b + ")";
        return "(" + t + ".x + " + t + ".y + " + t + ".z + " + t + ".w).xxxx";
      }
      case O::kDp3: {
        const std::string t = "xmul(" + a + ", " + b + ")";
        return "(" + t + ".x + " + t + ".y + " + t + ".z).xxxx";
      }
      case O::kDp2Add: {
        const std::string t = "xmul(" + a + ", " + b + ")";
        return "(" + t + ".x + " + t + ".y + " + c + ".x).xxxx";
      }
      case O::kCube:
        return "xcube(" + a + ")";
      case O::kMax4:
        return "max(max(" + a + ".x, " + a + ".y), max(" + a + ".z, " + a + ".w)).xxxx";
      case O::kSetpEqPush:
      case O::kSetpNePush:
      case O::kSetpGtPush:
      case O::kSetpGePush: {
        const char* op = CompareOp(in.vector_opcode);
        Line(std::string("p0 = (") + a + ".w == 0.0) && (" + b + ".w " + op + " 0.0);");
        return "(((" + a + ".x == 0.0 && " + b + ".x " + op + " 0.0) ? -1.0 : " + a +
               ".x) + 1.0).xxxx";
      }
      case O::kKillEq:
      case O::kKillGt:
      case O::kKillGe:
      case O::kKillNe:
        Line("bool kill_ = any(" + a + " " + CompareOp(in.vector_opcode) + " " + b +
             "); if (kill_) discard;");
        return "(kill_ ? 1.0 : 0.0).xxxx";
      case O::kDst:
        return "float4(1.0, xmul1(" + a + ".y, " + b + ".y), " + a + ".z, " + b + ".w)";
    }
    EmitTranslationError("unknown vector ALU opcode");
    return "";
  }

  // The scalar operation as a float expression, "" for retain-previous.
  std::string ScalarOp(const ParsedALUInstruction& in) {
    using O = ucode::AluScalarOpcode;
    std::string o0, o1;
    if (in.scalar_operand_count > 0) o0 = Operand(in.scalar_operands[0]);
    if (in.scalar_operand_count > 1) o1 = Operand(in.scalar_operands[1]);
    const std::string A = o0 + ".x", B = o0 + ".y";
    const std::string kMax = "3.402823466e38";
    switch (in.scalar_opcode) {
      case O::kAdds:
        return A + " + " + B;
      case O::kAddsPrev:
        return A + " + ps.x";
      case O::kMuls:
        return "xmul1(" + A + ", " + B + ")";
      case O::kMulsPrev:
        return "xmul1(" + A + ", ps.x)";
      case O::kMulsPrev2:
        return "((ps.x != -" + kMax + " && -abs(ps.x) >= -" + kMax + " && -abs(" + B + ") >= -" +
               kMax + " && " + B + " > 0.0) ? xmul1(" + A + ", ps.x) : -" + kMax + ")";
      case O::kMaxs:
        return "((" + A + ") >= (" + B + ") ? " + A + " : " + B + ")";
      case O::kMins:
        return "((" + A + ") < (" + B + ") ? " + A + " : " + B + ")";
      case O::kMaxAs:
        Line("a0 = (int)clamp(floor(" + A + " + 0.5), -256.0, 255.0);");
        return "((" + A + ") >= (" + B + ") ? " + A + " : " + B + ")";
      case O::kMaxAsf:
        Line("a0 = (int)clamp(floor(" + A + "), -256.0, 255.0);");
        return "((" + A + ") >= (" + B + ") ? " + A + " : " + B + ")";
      case O::kSeqs:
        return "((" + A + ") == 0.0 ? 1.0 : 0.0)";
      case O::kSgts:
        return "((" + A + ") > 0.0 ? 1.0 : 0.0)";
      case O::kSges:
        return "((" + A + ") >= 0.0 ? 1.0 : 0.0)";
      case O::kSnes:
        return "((" + A + ") != 0.0 ? 1.0 : 0.0)";
      case O::kFrcs:
        return "frac(" + A + ")";
      case O::kTruncs:
        return "trunc(" + A + ")";
      case O::kFloors:
        return "floor(" + A + ")";
      case O::kExp:
        return "exp2(" + A + ")";
      case O::kLog:
        return "log2(" + A + ")";
      case O::kLogc:
        return "xinf(log2(" + A + "), -" + kMax + ", " + kMax + ")";
      case O::kRcp:
        return "(1.0 / (" + A + "))";
      case O::kRcpc:
        return "xinf(1.0 / (" + A + "), -" + kMax + ", " + kMax + ")";
      case O::kRcpf:
        return "xinf(1.0 / (" + A + "), 0.0, 0.0)";
      case O::kRsq:
        return "rsqrt(" + A + ")";
      case O::kRsqc:
        return "xinf(rsqrt(" + A + "), -" + kMax + ", " + kMax + ")";
      case O::kRsqf:
        return "xinf(rsqrt(" + A + "), 0.0, 0.0)";
      case O::kSqrt:
        return "sqrt(" + A + ")";
      case O::kSubs:
        return A + " - " + B;
      case O::kSubsPrev:
        return A + " - ps.x";
      case O::kSetpEq:
      case O::kSetpNe:
      case O::kSetpGt:
      case O::kSetpGe: {
        const char* op = in.scalar_opcode == O::kSetpEq   ? "=="
                         : in.scalar_opcode == O::kSetpNe ? "!="
                         : in.scalar_opcode == O::kSetpGt ? ">"
                                                          : ">=";
        Line(std::string("p0 = (") + A + ") " + op + " 0.0;");
        return "(p0 ? 0.0 : 1.0)";
      }
      case O::kSetpInv:
        Line("p0 = (" + A + ") == 1.0;");
        return "(p0 ? 0.0 : ((" + A + ") == 0.0 ? 1.0 : " + A + "))";
      case O::kSetpPop:
        Line("p0 = ((" + A + ") - 1.0) <= 0.0;");
        return "(p0 ? 0.0 : (" + A + ") - 1.0)";
      case O::kSetpClr:
        Line("p0 = false;");
        return kMax;
      case O::kSetpRstr:
        Line("p0 = (" + A + ") == 0.0;");
        return "(p0 ? 0.0 : " + A + ")";
      case O::kKillsEq:
      case O::kKillsGt:
      case O::kKillsGe:
      case O::kKillsNe:
      case O::kKillsOne: {
        const char* op = in.scalar_opcode == O::kKillsEq   ? "== 0.0"
                         : in.scalar_opcode == O::kKillsGt ? "> 0.0"
                         : in.scalar_opcode == O::kKillsGe ? ">= 0.0"
                         : in.scalar_opcode == O::kKillsNe ? "!= 0.0"
                                                           : "== 1.0";
        Line("bool kills_ = (" + A + ") " + op + "; if (kills_) discard;");
        return "(kills_ ? 1.0 : 0.0)";
      }
      case O::kMulsc0:
      case O::kMulsc1:
        return "xmul1(" + A + ", " + o1 + ".x)";
      case O::kAddsc0:
      case O::kAddsc1:
        return A + " + " + o1 + ".x";
      case O::kSubsc0:
      case O::kSubsc1:
        return A + " - " + o1 + ".x";
      case O::kSin:
        return "sin(" + A + ")";
      case O::kCos:
        return "cos(" + A + ")";
      case O::kRetainPrev:
        return "";
    }
    EmitTranslationError("unknown scalar ALU opcode");
    return "";
  }

  void ProcessALUInstruction(const ParsedALUInstruction& in, u8) override {
    if (in.IsNop()) {
      return;
    }
    Predicate(in.is_predicated, in.predicate_condition);
    Line("{");
    ++indent_;
    const std::string v = VectorOp(in);
    Line("float4 v_ = " + (v.empty() ? std::string("0") : v) + ";");
    const std::string s = ScalarOp(in);
    Line("float s_ = " + (s.empty() ? std::string("ps.x") : s) + ";");
    Store(in.vector_and_constant_result, "v_");
    Store(in.scalar_result, "float4(s_, s_, s_, s_)");
    if (!s.empty()) {
      Line("ps = float4(s_, s_, s_, s_);");
    }
    --indent_;
    Line("}");
    EndPredicate();
  }

  // Fetches ------------------------------------------------------------------

  void ProcessVertexFetchInstruction(const ParsedVertexFetchInstruction& in) override {
    using F = rex::xenos::VertexFormat;
    // A full fetch sets the address (index * stride; just the buffer start when
    // the stride is 0) and a mini fetch, which inherits the fetch constant,
    // adds its offset to the address of the last full fetch.
    const auto& at = in.attributes;
    if (!in.is_mini_fetch) {
      last_full_index_ = in.operands[1].storage_index;
    }
    const u32 index = last_full_index_;
    vfetches_.insert(index);
    Predicate(in.is_predicated, in.predicate_condition);
    Line("{");
    ++indent_;
    const std::string vb = "vb" + std::to_string(index);
    if (!in.is_mini_fetch) {
      if (at.stride) {
        Line("uint ix_ = (uint)(" + Operand(in.operands[0]) + ".x" +
             std::string(at.is_index_rounded ? " + 0.5" : "") + ");");
        Line("va_ = ix_ * " + std::to_string(at.stride * 4) + "u;");
      } else {
        Line("va_ = 0u;");
      }
    }
    if (!in.result.GetUsedResultComponents()) {
      --indent_;
      Line("}");
      EndPredicate();
      return;
    }
    Line("uint ad_ = va_ + " + std::to_string(at.offset * 4) + "u;");
    Line("float4 f_ = float4(0, 0, 0, 1);");
    auto word = [&](int n) {
      return "bswap(" + vb + ".Load(ad_ + " + std::to_string(n * 4) + "))";
    };
    auto set = [&](int i, const std::string& value) {
      Line("f_[" + std::to_string(i) + "] = " + value + ";");
    };
    auto lanes8 = [&](int count) {
      Line("{ uint w_ = " + word(0) + ";");
      for (int i = 0; i < count; ++i) {
        const std::string raw = "((w_ >> " + std::to_string(8 * i) + ") & 0xFFu)";
        if (at.is_signed) {
          const std::string v = "((float)((int)(" + raw + " << 24) >> 24))";
          set(i, at.is_integer ? v : "max(" + v + " / 127.0, -1.0)");
        } else {
          set(i, "(float)" + raw + (at.is_integer ? "" : " / 255.0"));
        }
      }
      Line("}");
    };
    auto lanes16 = [&](int count) {
      for (int i = 0; i < count; ++i) {
        Line("{ uint w_ = " + word(i / 2) + ";");
        const std::string raw =
            std::string("((w_ >> ") + ((i % 2 != 0) != (std::getenv("NHL3_LANES16_HIGH") != nullptr) ? "16" : "0") + ") & 0xFFFFu)";
        if (at.is_signed) {
          const std::string v = "((float)((int)(" + raw + " << 16) >> 16))";
          set(i, at.is_integer ? v : "max(" + v + " / 32767.0, -1.0)");
        } else {
          set(i, "(float)" + raw + (at.is_integer ? "" : " / 65535.0"));
        }
        Line("}");
      }
    };
    auto half16 = [&](int count) {
      for (int i = 0; i < count; ++i) {
        Line("{ uint w_ = " + word(i / 2) + ";");
        set(i, std::string("f16tof32((w_ >> ") + (i % 2 ? "16" : "0") + ") & 0xFFFFu)");
        Line("}");
      }
    };
    auto words32 = [&](int count, bool is_float) {
      for (int i = 0; i < count; ++i) {
        if (is_float) {
          set(i, "asfloat(" + word(i) + ")");
        } else if (at.is_signed) {
          set(i, "(float)(int)" + word(i));
        } else {
          set(i, "(float)" + word(i));
        }
      }
    };
    switch (at.data_format) {
      case F::k_8_8_8_8:
        lanes8(4);
        break;
      case F::k_16_16:
        lanes16(2);
        break;
      case F::k_16_16_16_16:
        lanes16(4);
        break;
      case F::k_16_16_FLOAT:
        half16(2);
        break;
      case F::k_16_16_16_16_FLOAT:
        half16(4);
        break;
      case F::k_32:
        words32(1, false);
        break;
      case F::k_32_32:
        words32(2, false);
        break;
      case F::k_32_32_32_32:
        words32(4, false);
        break;
      case F::k_32_FLOAT:
        words32(1, true);
        break;
      case F::k_32_32_FLOAT:
        words32(2, true);
        break;
      case F::k_32_32_32_FLOAT:
        words32(3, true);
        break;
      case F::k_32_32_32_32_FLOAT:
        words32(4, true);
        break;
      case F::k_2_10_10_10: {
        Line("{ uint w_ = " + word(0) + ";");
        for (int i = 0; i < 3; ++i) {
          const std::string raw = "((w_ >> " + std::to_string(i * 10) + ") & 0x3FFu)";
          if (at.is_signed) {
            const std::string v = "((float)((int)(" + raw + " << 22) >> 22))";
            set(i, at.is_integer ? v : "max(" + v + " / 511.0, -1.0)");
          } else {
            set(i, "(float)" + raw + (at.is_integer ? "" : " / 1023.0"));
          }
        }
        set(3, "(float)(w_ >> 30)" + std::string(at.is_integer ? "" : " / 3.0"));
        Line("}");
        break;
      }
      case F::kUndefined:  // an address-only fetch
        Line("f_ = float4(0, 0, 0, 0);");
        break;
      case F::k_10_11_11:
      case F::k_11_11_10: {
        const bool first_10 = at.data_format == F::k_10_11_11;
        const int widths[3] = {first_10 ? 10 : 11, 11, first_10 ? 11 : 10};
        Line("{ uint w_ = " + word(0) + ";");
        int shift = 0;
        for (int i = 0; i < 3; ++i) {
          const int bits = widths[i];
          const std::string mask = std::to_string((1 << bits) - 1) + "u";
          const std::string raw = "((w_ >> " + std::to_string(shift) + ") & " + mask + ")";
          const std::string up = std::to_string(32 - bits);
          const std::string max = std::to_string((1 << (bits - 1)) - 1) + ".0";
          if (at.is_signed) {
            const std::string v = "((float)((int)(" + raw + " << " + up + ") >> " + up + "))";
            set(i, at.is_integer ? v : "max(" + v + " / " + max + ", -1.0)");
          } else {
            set(i, "(float)" + raw + (at.is_integer ? "" : " / " + std::to_string((1 << bits) - 1) + ".0"));
          }
          shift += bits;
        }
        Line("}");
        break;
      }
      default:
        EmitTranslationError(
            ("unsupported vertex fetch format " + std::to_string(uint32_t(at.data_format))).c_str());
        break;
    }
    if (at.exp_adjust) {
      Line("f_ *= exp2(" + std::to_string(at.exp_adjust) + ".0);");
    }
    Store(in.result, "f_");
    --indent_;
    Line("}");
    EndPredicate();
  }

  void ProcessTextureFetchInstruction(const ParsedTextureFetchInstruction& in) override {
    using Op = ucode::FetchOpcode;
    if (in.opcode == Op::kSetTextureLOD) {
      Predicate(in.is_predicated, in.predicate_condition);
      Line("tex_lod = " + Operand(in.operands[0]) + ".x;");
      EndPredicate();
      return;
    }
    if (in.opcode == Op::kSetTextureGradientsHorz || in.opcode == Op::kSetTextureGradientsVert) {
      return;  // no shader of the game samples with them
    }
    Predicate(in.is_predicated, in.predicate_condition);
    const bool lod_query = in.opcode == Op::kGetTextureComputedLOD && in.dimension == rex::xenos::FetchOpDimension::k2D;
    if ((lod_query || in.opcode == Op::kGetTextureGradients) && !IsVertexShader() && !in.attributes.unnormalized_coordinates) {
      const std::string c = Operand(in.operands[0]) + ".xy";
      Line("{");
      if (in.opcode == Op::kGetTextureGradients) {
        Line("float2 h_ = ddx(" + c + "), v_ = ddy(" + c + "); float4 f_ = float4(h_.x, v_.x, h_.y, v_.y);");
      } else {
        const std::string n = std::to_string(in.operands[1].storage_index);
        textures_[in.operands[1].storage_index] = uint32_t(in.dimension);
        Line("float4 f_ = float4(t" + n + ".CalculateLevelOfDetailUnclamped(s" + n + ", " + c + "), 0, 0, 0);");
      }
      Store(in.result, "f_");
      Line("}");
      EndPredicate();
      return;
    }
    if (in.opcode != Op::kTextureFetch) {
      EmitTranslationError(("texture fetch opcode " + std::to_string(uint32_t(in.opcode)) + " is not supported yet").c_str(), false);
      Line("{ float4 f_ = 0;");
      Store(in.result, "f_");
      Line("}");
      EndPredicate();
      return;
    }
    const u32 slot = in.operands[1].storage_index;
    const uint32_t dim = uint32_t(in.dimension);
    textures_[slot] = dim;
    const std::string t = "t" + std::to_string(slot), s = "s" + std::to_string(slot);
    const std::string coords = Operand(in.operands[0]);
    Line("{");
    ++indent_;
    // The level is the sum of the computed one, the register and the bias, each if it is used.
    const bool explicit_lod = IsVertexShader() || !in.attributes.use_computed_lod;
    const std::string lod = (in.attributes.use_register_lod ? "tex_lod + " : "") + std::to_string(in.attributes.lod_bias);
    auto call = [&](const std::string& c) {
      return explicit_lod ? t + ".SampleLevel(" + s + ", " + c + ", " + lod + ")"
                          : t + ".SampleBias(" + s + ", " + c + ", " + lod + ")";
    };
    std::string sample;
    switch (in.dimension) {
      case rex::xenos::FetchOpDimension::k1D:
        // 1D textures are 2D textures one texel high (vertex data such as
        // bone matrices). Vertex shaders read them by texel, without a sampler.
        if (IsVertexShader()) {
          Line("float tw_, th_; " + t + ".GetDimensions(tw_, th_);");
          Line("int tx_ = int(floor(" + coords + ".x" +
               (in.attributes.unnormalized_coordinates ? "" : " * tw_") + "));");
          sample = t + ".Load(int3(clamp(tx_, 0, int(tw_) - 1), 0, 0))";
        } else {
          sample = call("float2(" + coords + ".x, 0.5)");
        }
        break;
      case rex::xenos::FetchOpDimension::k2D:
        if (in.attributes.unnormalized_coordinates || in.attributes.offset_x || in.attributes.offset_y) {
          const std::string offset = "float2(" + std::to_string(in.attributes.offset_x) + ", " + std::to_string(in.attributes.offset_y) + ")";
          // Copies of targets are enlarged by rs.xy, square ones (bits of rs.w) by the smaller of the two.
          Line("float tw_, th_; " + t + ".GetDimensions(tw_, th_);");
          Line("if (asuint(rs.z) >> " + std::to_string(slot) + " & 1) { tw_ /= rs.x; th_ /= rs.y; }");
          Line("if (asuint(rs.w) >> " + std::to_string(slot) + " & 1) { tw_ /= min(rs.x, rs.y); th_ /= min(rs.x, rs.y); }");
          sample = in.attributes.unnormalized_coordinates ? call("((" + coords + ".xy + " + offset + ") / float2(tw_, th_))")
                                                          : call("(" + coords + ".xy + " + offset + " / float2(tw_, th_))");
        } else {
          sample = call(coords + ".xy");
        }
        break;
      case rex::xenos::FetchOpDimension::k3DOrStacked:
        sample = call(coords + ".xyz");
        break;
      case rex::xenos::FetchOpDimension::kCube:
        sample = call("xcubedir(" + coords + ".xyz)");
        break;
    }
    // Colors stored in gamma are made linear after filtering, as the console does.
    Line("float4 f_ = " + (IsVertexShader() || in.dimension == rex::xenos::FetchOpDimension::k1D
                               ? sample : "xgamma(" + sample + ", " + std::to_string(slot) + "u)") + ";");
    Store(in.result, "f_");
    --indent_;
    Line("}");
    EndPredicate();
  }

 private:
  void Line(const std::string& s) {
    body_.append(size_t(indent_) * 2, ' ');
    body_ += s;
    body_ += '\n';
  }

  std::string body_;
  int indent_ = 2;
  bool predicated_ = false;
  int loop_depth_ = 0;
  u32 cf_address_ = 0;
  std::vector<u32> jump_targets_;
  std::string fatal_;
  std::map<uint32_t, uint32_t> textures_;
  std::set<uint32_t> vfetches_;
  uint32_t last_full_index_ = 0;
  std::vector<bool> exec_open_;
};

#if defined(_WIN32)
// Compiles with the D3D compiler; returns the error text, empty on success.
std::string CompileHlsl(const std::string& hlsl, bool vertex) {
  Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
  const HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), "xenos", nullptr, nullptr, "main",
                                vertex ? "vs_5_1" : "ps_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0,
                                &code, &errors);
  if (SUCCEEDED(hr)) {
    return std::string();
  }
  return errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()),
                              errors->GetBufferSize())
                : std::string("compile failed");
}
#endif

}  // namespace

namespace {
struct TranslateJob {
  bool vertex;
  const uint32_t* dwords;
  size_t count;
  bool guest_endian;
  uint32_t interpolator_mask;
  TranslatedShader out;
};

void RunTranslate(void* context) {
  TranslateJob& job = *static_cast<TranslateJob*>(context);
  TranslatedShader& out = job.out;
  try {
    rex::gpu::Shader shader(job.vertex ? rex::xenos::ShaderType::kVertex : rex::xenos::ShaderType::kPixel,
                            0, job.dwords, job.count,
                            job.guest_endian ? std::endian::big : std::endian::little);
    rex::string::StringBuffer buffer;
    shader.AnalyzeUcode(buffer, std::string());
    rex::gpu::Shader::Translation translation(shader, 0);
    HlslTranslator translator;
    translator.interpolator_mask = job.interpolator_mask;
    translator.TranslateAnalyzedShader(translation);
    out = std::move(translator.result);
  } catch (const std::exception& e) {
    // The SDK's disassembler throws on vertex formats it has no name for, which
    // happens when data that is not code is analyzed.
    out = TranslatedShader();
    out.error = std::string("analysis threw: ") + e.what();
  }
}

// Analysis of data that is not code can read outside the microcode; reject it
// instead of taking the process down.
bool RunGuarded(void (*fn)(void*), void* context) {
#if defined(_WIN32)
  __try {
    fn(context);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
#else
  fn(context);
  return true;
#endif
}
}  // namespace

void SetViewShaders(bool on) { g_view_shaders = on; }

TranslatedShader TranslateShader(bool vertex, const uint32_t* dwords, size_t count,
                                 bool guest_endian, uint32_t interpolator_mask) {
  TranslatedShader out;
  if (!dwords || !count) {
    out.error = "no microcode";
    return out;
  }
  TranslateJob job{vertex, dwords, count, guest_endian, interpolator_mask, {}};
  if (!RunGuarded(&RunTranslate, &job)) {
    out.error = "analysis faulted (not a valid shader)";
    return out;
  }
  out = std::move(job.out);
  if (!out.ok && out.error.empty()) {
    out.error = "translation failed";
  }
  return out;
}

void SelfTest(const std::string& directory) {
  namespace fs = std::filesystem;
  uint32_t total = 0, ok = 0, translate_failed = 0, compiled = 0, compile_failed = 0;
  for (const auto& entry : fs::directory_iterator(directory)) {
    const std::string name = entry.path().filename().string();
    bool vertex;
    if (name.ends_with(".ucode.bin.vert")) {
      vertex = true;
    } else if (name.ends_with(".ucode.bin.frag")) {
      vertex = false;
    } else {
      continue;
    }
    std::ifstream file(entry.path(), std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    ++total;
    const ShaderInfo info = AnalyzeShader(vertex, words.data(), words.size(), false);
    if (info.ok) {
      ++ok;
    }
    const TranslatedShader tr = TranslateShader(vertex, words.data(), words.size(), false, 0xFFFF);
    if (!tr.ok) {
      ++translate_failed;
      if (translate_failed <= 5) {
        REXLOG_INFO("[xenos] translate failed {}: {}", name, tr.error);
      }
      continue;
    }
#if defined(_WIN32)
    const std::string error = CompileHlsl(tr.hlsl, vertex);
    if (error.empty()) {
      ++compiled;
    } else {
      ++compile_failed;
      if (compile_failed <= 3) {
        const std::string path = "xenos_fail_" + std::to_string(compile_failed) + ".hlsl";
        std::ofstream(path) << tr.hlsl;
        REXLOG_INFO("[xenos] compile failed {} (see {}): {}", name, path, error.substr(0, 400));
      }
    }
#endif
  }
  REXLOG_INFO(
      "[xenos] self test: {} of {} shaders analysed; translated and compiled {}, translate "
      "failures {}, compile failures {}",
      ok, total, compiled, translate_failed, compile_failed);
}

}  // namespace nhl3on3::native
