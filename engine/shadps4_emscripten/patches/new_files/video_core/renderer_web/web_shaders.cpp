// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <emscripten.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <magic_enum/magic_enum.hpp>
#include <xxhash.h>
#include "common/logging/log.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/renderer_web/web_resources.h"
#include "video_core/renderer_web/web_shaders.h"

namespace Web {

namespace WGSL = Shader::Backend::WGSL;

struct ShaderCache::Program {
    Program(Shader::HwStage hw, Shader::SwStage sw, const Shader::ShaderParams& params)
        : info{hw, sw, params} {}

    struct Known {
        std::vector<u64> key;
        Permutation* perm;
    };

    void KeepFetch();
    bool HasFetch(const Shader::ShaderParams& params) const;
    void MakeKey(const Shader::RuntimeInfo& runtime_info, std::vector<u64>& key) const;

    Shader::Info info;
    std::vector<u32> fetch_code;
    Shader::Gcn::FetchShaderData fetch;
    std::vector<std::unique_ptr<Permutation>> permutations;
    std::vector<Known> known;
    bool reported{};
};

ShaderCache::ShaderCache() = default;
ShaderCache::~ShaderCache() = default;

namespace {

u64 ImageKey(const AmdGpu::Image& sharp) {
    return u64(sharp.data_format) | u64(sharp.num_format) << 6 | u64(sharp.type) << 22;
}

std::vector<u64> ImageKeys(const Shader::Info& info) {
    std::vector<u64> keys;
    keys.reserve(info.images.size());
    for (const auto& desc : info.images) {
        keys.push_back(ImageKey(desc.GetSharp(info)));
    }
    return keys;
}

template <typename T>
void First(std::vector<T>& list, size_t i) {
    if (i != 0) {
        std::swap(list[0], list[i]);
    }
}

} // namespace

void ShaderCache::Program::KeepFetch() {
    if (Shader::Gcn::ParseFetchShader(info, fetch)) {
        const u32* code = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
        fetch_code.assign(code, code + fetch.size / sizeof(u32));
    }
}

bool ShaderCache::Program::HasFetch(const Shader::ShaderParams& params) const {
    if (!info.has_fetch_shader) {
        return true;
    }
    const u32* code;
    std::memcpy(&code, &params.user_data[info.fetch_shader_sgpr_base], sizeof(code));
    size_t same = 0;
    while (same < fetch_code.size() && fetch_code[same] == code[same]) {
        same++;
    }
    return same == fetch_code.size();
}

void ShaderCache::Program::MakeKey(const Shader::RuntimeInfo& runtime_info, std::vector<u64>& key) const {
    static_assert(sizeof(runtime_info) % sizeof(u64) == 0);
    static_assert(sizeof(AmdGpu::Buffer) == 4 * sizeof(u32));
    key.resize(sizeof(runtime_info) / sizeof(u64) + fetch.attributes.size() + info.buffers.size() +
               info.images.size() + info.fmasks.size() + info.samplers.size());
    u64* to = key.data();
    std::memcpy(to, &runtime_info, sizeof(runtime_info));
    to += sizeof(runtime_info) / sizeof(u64);
    const auto buffer = [&](const AmdGpu::Buffer& sharp) {
        std::array<u32, 4> words;
        std::memcpy(words.data(), &sharp, sizeof(words));
        *to++ = sharp ? 1 | (words[1] & 0xFFFF0000) | u64(words[3]) << 32 : 0;
    };
    for (const auto& desc : fetch.attributes) {
        buffer(desc.GetSharp(info));
    }
    for (const auto& desc : info.buffers) {
        buffer(desc.GetSharp(info));
    }
    for (const auto& desc : info.images) {
        const AmdGpu::Image sharp = desc.GetSharp(info);
        const u64 order = desc.is_written ? sharp.dst_sel_x | u64(sharp.dst_sel_y) << 3 | u64(sharp.dst_sel_z) << 6 | u64(sharp.dst_sel_w) << 9 : 0;
        *to++ = ImageKey(sharp) | order << 10 | (sharp ? u64(sharp.GetViewType(desc.is_array)) << 26 | 1ULL << 31 |
                                                             u64(desc.NumBindings(info)) << 32
                                                       : 0);
    }
    for (const auto& desc : info.fmasks) {
        const AmdGpu::Image sharp = desc.GetSharp(info);
        *to++ = sharp ? 1 | u64(sharp.width) << 1 | u64(sharp.height) << 32 : 0;
    }
    for (const auto& desc : info.samplers) {
        const AmdGpu::Sampler sharp = desc.GetSharp(info);
        *to++ = sharp ? 1 | u64(sharp.force_unnormalized) << 1 | u64(sharp.force_degamma) << 2 : 0;
    }
}

ShaderCache::Result ShaderCache::Get(Shader::HwStage hw, Shader::SwStage sw,
                                     const Shader::ShaderParams& params,
                                     const Shader::RuntimeInfo& runtime_info) {
    static const Shader::Profile profile = WGSL::MakeProfile();
    const auto compile = [&](Shader::Info& info) {
        auto perm = std::make_unique<Permutation>();
        Shader::Pools pools;
        Shader::RuntimeInfo rt = runtime_info;
        const double start = emscripten_get_now();
        const auto program = Shader::TranslateProgram(params.code, pools, info, rt, profile);
        const double translated = emscripten_get_now();
        perm->out = WGSL::EmitWGSL(profile, rt, program);
        perm->usable = perm->out.errors.empty();
        if (perm->usable && std::ranges::any_of(perm->out.log_stores, [](u32 n) { return n != 0; })) {
            perm->logged = WGSL::EmitWGSL(profile, rt, program, perm->out.log_stores);
        }
        if (static const char* dir = std::getenv("SHADPS4_WGSL_DUMP"); dir != nullptr) {
            // One file per translation, for looking at what a game's shaders became.
            static std::atomic<u32> serial{0};
            const std::string path = fmt::format("{}/{}_{:016x}_{}.wgsl", dir,
                                                 magic_enum::enum_name(sw), params.hash,
                                                 serial++);
            if (FILE* f = std::fopen(path.c_str(), "w")) {
                std::fwrite(perm->out.code.data(), 1, perm->out.code.size(), f);
                std::fclose(f);
            }
        }
        LOG_INFO(Render, "WebGPU: {} shader {:#x} -> WGSL ({} bindings){} in {:.1f} ms, {:.1f} of it writing",
                 magic_enum::enum_name(sw), params.hash,
                 perm->out.bindings.size(), perm->usable ? "" : ", not usable",
                 emscripten_get_now() - start, emscripten_get_now() - translated);
        return perm;
    };

    auto& same_code = programs[params.hash];
    const auto with_fetch = std::ranges::find_if(same_code, [&](const auto& p) { return p->HasFetch(params); });
    Permutation* perm = nullptr;
    if (with_fetch == same_code.end()) {
        same_code.push_back(std::make_unique<Program>(hw, sw, params));
        First(same_code, same_code.size() - 1);
        auto& program = *same_code[0];
        auto first = compile(program.info);
        program.KeepFetch();
        first->spec = Shader::StageSpecialization(program.info, runtime_info, profile, {});
        first->image_keys = ImageKeys(program.info);
        perm = first.get();
        program.permutations.push_back(std::move(first));
    } else {
        First(same_code, with_fetch - same_code.begin());
        auto& program = *same_code[0];
        auto& info = program.info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        auto& known = program.known;
        program.MakeKey(runtime_info, key);
        for (size_t i = 0; i < known.size(); i++) {
            if (known[i].key == key) {
                First(known, i);
                perm = known[0].perm;
                break;
            }
        }
        if (perm == nullptr) {
            Shader::StageSpecialization spec(info, runtime_info, profile, {});
            auto keys = ImageKeys(info);
            auto& perms = program.permutations;
            const auto found = std::ranges::find_if(
                perms, [&](const auto& p) { return p->spec == spec && p->image_keys == keys; });
            if (found != perms.end()) {
                perm = found->get();
            } else {
                Shader::Info new_info(hw, sw, params);
                auto next = compile(new_info);
                next->spec = std::move(spec);
                next->image_keys = std::move(keys);
                perm = next.get();
                perms.push_back(std::move(next));
            }
            if (known.size() >= 64) {
                known.clear();
            }
            known.push_back({key, perm});
            First(known, known.size() - 1);
        }
    }
    Program& program = *same_code[0];
    if (!perm->usable) {
        if (!std::exchange(program.reported, true)) {
            for (const auto& error : perm->out.errors) {
                LOG_ERROR(Render, "WebGPU: {} shader {:#x} not usable: {}",
                          magic_enum::enum_name(sw), params.hash, error);
            }
        }
        return {nullptr, &program.info};
    }
    return {perm, &program.info};
}

u32 PageObjects::Module(const std::string& code) {
    const u64 key = std::hash<std::string>{}(code);
    const auto [it, inserted] = modules.try_emplace(key, next_module);
    if (inserted) {
        next_module++;
        Gpu::Build({{"op", "shader"}, {"id", it->second}, {"code", code}});
    }
    return it->second;
}

u32 PageObjects::Pipeline(Gpu::Batch& batch, Gpu::Json desc) {
    const auto [it, inserted] = pipelines.try_emplace(desc.dump(), next_pipeline);
    if (inserted) {
        next_pipeline++;
        desc["op"] = "pipeline";
        desc["id"] = it->second;
        Gpu::Build(desc);
        batch.AddText(fmt::format(R"({{"op":"built","pipeline":{}}})", it->second));
    }
    return it->second;
}

void PageObjects::ForgetGroups(Gpu::Batch& batch) {
    if (groups.size() >= max_groups) {
        groups.clear();
        batch.AddText(R"({"op":"forgetGroups"})");
    }
}

size_t PageObjects::Hash::operator()(const std::string& key) const {
    return XXH3_64bits(key.data(), key.size());
}

u32 PageObjects::Group(Gpu::Batch& batch, const void* layout, const Entries& entries) {
    group_key.assign(reinterpret_cast<const char*>(&layout), sizeof(layout));
    group_key += entries.Bytes();
    const auto [it, inserted] = groups.try_emplace(group_key, next_group);
    if (inserted) {
        next_group++;
        batch.AddText(fmt::format(R"({{"op":"group","id":{},"entries":[{}]}})", it->second, entries.Text()));
    }
    return it->second;
}

PageObjects& GetPageObjects() {
    static PageObjects objects;
    return objects;
}

} // namespace Web
