#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <emscripten.h>
#include "shader_recompiler/backend/wgsl/emit_wgsl.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_web/web_resources.h"
#include "video_core/renderer_web/web_shaders.h"

namespace {

namespace WGSL = Shader::Backend::WGSL;
using Json = Web::Gpu::Json;

std::vector<u32> shaders;

struct Program {
    std::array<u32, 16> user_data{};
    std::vector<u32> memory;
    Shader::ShaderParams params;

    explicit Program(const Json& job)
        : memory(job["words"].get<std::vector<u32>>()),
          params{.user_data = user_data,
                 .code = std::span{shaders}.subspan(job["at"].get<size_t>(), job["size"].get<size_t>()),
                 .hash = job["hash"].get<u64>()} {
        for (const size_t at : job["pointers"]) {
            const u64 address = reinterpret_cast<u64>(&memory[memory[at]]);
            memory[at] = u32(address);
            memory[at + 1] = (memory[at + 1] & 0xFFFF0000) | u32(address >> 32);
        }
        std::copy_n(memory.begin(), user_data.size(), user_data.begin());
    }
};

template <typename Registers>
void Common(Shader::RuntimeInfo& info, const Json& job) {
    Registers program{};
    const std::array<u32, 2> words{job["rsrc1"].get<u32>(), job["rsrc2"].get<u32>()};
    static_assert(sizeof(program.settings) == sizeof(words));
    std::memcpy(&program.settings, words.data(), sizeof(words));
    info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
    info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
    info.props.fp_round_mode32 = program.settings.fp_round_mode32;
    info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    info.props.num_allocated_vgprs = (program.settings.num_vgprs + 1) * 4;
    info.props.num_user_data = program.settings.num_user_regs;
    info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
    info.props.dx10_clamp = program.settings.dx10_clamp;
}

template <typename T>
T Register(const Json& value) {
    static_assert(sizeof(T) == sizeof(u32));
    return std::bit_cast<T>(value.get<u32>());
}

void Pixel(Shader::RuntimeInfo& info, const Json& job) {
    info.Initialize(Shader::HwStage::Fragment, Shader::SwStage::Fragment);
    Common<AmdGpu::ShaderProgram>(info, job);
    auto& fs = info.hw.fs;
    const auto depth = Register<AmdGpu::DepthShaderControl>(job["depthControl"]);
    fs.en_flags = Register<AmdGpu::PsInput>(job["inputEna"]);
    fs.addr_flags = Register<AmdGpu::PsInput>(job["inputAddr"]);
    fs.front_face_all_bits = Register<AmdGpu::BarycentricControl>(job["barycentric"]).front_face_all_bits;
    fs.depth_before_shader = depth.depth_before_shader;
    fs.num_samples = 1;
    fs.z_export_format = AmdGpu::ShaderExportFormat(job["zFormat"].get<u32>());
    const u8 stencil = depth.stencil_op_val_export_enable | depth.stencil_test_val_export_enable;
    fs.mrtz_mask = depth.z_export_enable | (stencil << 1) | (depth.mask_export_enable << 2) | (depth.coverage_to_mask_enable << 3);
    fs.dual_source_blending = false;
    fs.num_inputs = job["inputs"].size();
    for (u32 i = 0; i < fs.num_inputs; i++) {
        const auto in = Register<AmdGpu::PsInputControl>(job["inputs"][i]);
        fs.inputs[i] = {.param_index = u16(in.input_offset),
                        .is_default = u16(in.use_default),
                        .is_flat = u16(in.flat_shade),
                        .default_value = u16(in.default_value)};
    }
    const AmdGpu::ColorExportFormat exports{job["colorFormat"].get<u32>()};
    for (u32 cb = 0; cb < job["colors"].size(); cb++) {
        const auto& color = job["colors"][cb];
        if (color.is_null()) {
            continue;
        }
        AmdGpu::ColorBuffer buffer{};
        buffer.info.raw = color.get<u32>();
        auto& out = fs.color_buffers[cb];
        out.data_format = buffer.GetDataFmt();
        out.num_format = buffer.GetNumberFmt();
        out.num_conversion = buffer.GetNumberConversion();
        out.export_format = exports.GetFormat(cb);
        out.swizzle = buffer.Swizzle();
    }
}

void Vertex(Shader::RuntimeInfo& info, const Json& job) {
    using Shader::Output;
    info.Initialize(Shader::HwStage::Vertex, Shader::SwStage::Vertex);
    Common<AmdGpu::ShaderProgram>(info, job);
    auto& vs = info.hw.vs;
    const auto ctl = Register<AmdGpu::VsOutputControl>(job["outControl"]);
    for (u32 set = 0; set < 2; set++) {
        if (set == 0 ? !ctl.vs_out_ccdist0_enable : !ctl.vs_out_ccdist1_enable) {
            continue;
        }
        auto& dist = vs.outputs[vs.num_outputs++];
        for (u32 i = 0; i < 4; i++) {
            const u32 n = set * 4 + i;
            dist[i] = ctl.IsClipDistEnabled(n)   ? Output(u32(Output::ClipDist0) + n)
                      : ctl.IsCullDistEnabled(n) ? Output(u32(Output::CullDist0) + n)
                                                 : Output::None;
        }
    }
    vs.user_clip_plane_mask = job["clipPlanes"].get<u32>();
    vs.clip_disable = job["clipDisable"].get<bool>();
    info.sw.vs.step_rate_0 = job["stepRate0"].get<u32>();
    info.sw.vs.step_rate_1 = job["stepRate1"].get<u32>();
}

std::vector<u8> ReadFile(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: forecast_shaders <shaders> <jobs> <results> [first job]\n");
        return 2;
    }
    const auto bytes = ReadFile(argv[1]);
    shaders.resize(bytes.size() / sizeof(u32));
    std::memcpy(shaders.data(), bytes.data(), shaders.size() * sizeof(u32));
    const size_t first = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 0;

    Web::ShaderCache cache;
    std::deque<Program> programs;
    Web::RuntimeInfoStorage vs_info, ps_info;
    std::ifstream jobs(argv[2]);
    std::FILE* results = std::fopen(argv[3], first ? "ab" : "wb");
    std::string line;
    for (size_t i = 0; std::getline(jobs, line); i++) {
        if (i < first) {
            continue;
        }
        const Json job = Json::parse(line);
        Json result{{"job", i}};
        Web::ShaderCache::Result ps{}, vs{};
        const bool has_ps = !job["ps"].is_null();
        if (has_ps) {
            Pixel(ps_info.Get(), job["ps"]);
            ps = cache.Get(Shader::HwStage::Fragment, Shader::SwStage::Fragment, programs.emplace_back(job["ps"]).params, ps_info.Get());
        }
        Vertex(vs_info.Get(), job["vs"]);
        vs = cache.Get(Shader::HwStage::Vertex, Shader::SwStage::Vertex, programs.emplace_back(job["vs"]).params, vs_info.Get());
        if (vs.perm != nullptr && (ps.perm != nullptr || !has_ps)) {
            WGSL::VertexLink link;
            if (has_ps) {
                link.inputs = ps.perm->out.inputs;
            }
            result["vertex"] = WGSL::LinkVertexShader(vs.perm->out, link);
            result["fragment"] = has_ps ? Json(ps.perm->out.code) : Json(nullptr);
            result["layouts"] = {Web::LayoutOf(vs.perm->out), has_ps ? Web::LayoutOf(ps.perm->out) : Json::array(),
                                 Json{{{"b", 0}, {"kind", "uniform"}, {"type", "DrawInfo"}}}};
            result["targets"] = has_ps ? ps.perm->out.color_output_mask : 0;
        }
        const std::string text = result.dump() + "\n";
        std::fwrite(text.data(), 1, text.size(), results);
        std::fflush(results);
    }
    std::fclose(results);
    std::fflush(stdout);
    MAIN_THREAD_EM_ASM({ process.exit(0); });
}
