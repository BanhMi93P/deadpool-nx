// Copyright 2026 StevensND / nfsmw-nx contributors, Bánh Mì
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Translates LSFG SPIR-V 1.0 compute shaders to GLSL 450 suitable for uam.
// Compiled with -fexceptions so SPIRV-Cross CompilerError is caught safely.
#include <lsfg/common/translate.hpp>

#include <lsfg/common/spirv_module.hpp>
#include <spirv_glsl.hpp>

#include <algorithm>
#include <cstring>
#include <exception>
#include <unordered_map>
#include <vector>

namespace lsfg::translate {

std::string_view slot_kind_name(const SlotKind kind) noexcept {
    switch (kind) {
    case SlotKind::uniform_buffer: return "uniform-buffer";
    case SlotKind::texture: return "texture";
    case SlotKind::storage_image: return "storage-image";
    }
    return "unknown";
}

ErrorCode to_glsl(
    const std::span<const std::uint8_t> module_bytes,
    const Options& options,
    Module& out) {
    out = Module{};

    if (module_bytes.size() < spirv::header_words * sizeof(std::uint32_t) ||
        (module_bytes.size() % sizeof(std::uint32_t)) != 0) {
        return ErrorCode::invalid_argument;
    }

    std::vector<std::uint32_t> words(module_bytes.size() / sizeof(std::uint32_t));
    std::memcpy(words.data(), module_bytes.data(), module_bytes.size());

    if (const ErrorCode rc = spirv::patch_storage_image_format(
            words, options.unformatted_storage_image_format, out.patch);
        !succeeded(rc)) {
        return rc;
    }

    spirv::Inventory inv;
    if (const ErrorCode rc = spirv::inspect(words, inv); !succeeded(rc)) {
        return rc;
    }
    if (inv.execution_model != static_cast<std::uint32_t>(spirv::ExecutionModel::gl_compute)) {
        return ErrorCode::unsupported;
    }
    out.local_size_x = inv.local_size_x;
    out.local_size_y = inv.local_size_y;
    out.local_size_z = inv.local_size_z;

    try {
        spirv_cross::CompilerGLSL compiler(words.data(), words.size());

        spirv_cross::CompilerGLSL::Options opts;
        opts.version = options.glsl_version;
        opts.es = false;
        opts.enable_420pack_extension = true;
        opts.vulkan_semantics = false;
        compiler.set_common_options(opts);

        const spirv_cross::ShaderResources res = compiler.get_shader_resources();

        std::unordered_map<std::uint32_t, std::uint32_t> orig_binding;
        auto record_bindings = [&](const auto& list) {
            for (const auto& r : list) {
                orig_binding[static_cast<std::uint32_t>(r.id)] =
                    compiler.get_decoration(r.id, spv::DecorationBinding);
            }
        };
        record_bindings(res.uniform_buffers);
        record_bindings(res.separate_images);
        record_bindings(res.separate_samplers);
        record_bindings(res.sampled_images);
        record_bindings(res.storage_images);

        const spirv_cross::VariableID dummy_id = compiler.build_dummy_sampler_for_combined_images();
        out.needed_dummy_sampler = (static_cast<std::uint32_t>(dummy_id) != 0u);
        compiler.build_combined_image_samplers();

        // 1. Uniform buffers -> dense slots 0..N-1
        struct UboItem {
            spirv_cross::VariableID id;
            std::uint32_t binding;
            std::string name;
        };
        std::vector<UboItem> ubos;
        ubos.reserve(res.uniform_buffers.size());
        for (const auto& r : res.uniform_buffers) {
            ubos.push_back(UboItem{
                .id = r.id,
                .binding = orig_binding[static_cast<std::uint32_t>(r.id)],
                .name = r.name,
            });
        }
        std::sort(ubos.begin(), ubos.end(), [](const UboItem& a, const UboItem& b) {
            return a.binding < b.binding;
        });
        if (ubos.size() > options.limits.uniform_buffers) {
            return ErrorCode::unsupported;
        }
        for (std::uint32_t i = 0; i < ubos.size(); ++i) {
            compiler.set_decoration(ubos[i].id, spv::DecorationBinding, i);
            compiler.unset_decoration(ubos[i].id, spv::DecorationDescriptorSet);
            out.slots.push_back(SlotAssignment{
                .kind = SlotKind::uniform_buffer,
                .slot = i,
                .spirv_binding = ubos[i].binding,
                .spirv_sampler_binding = 0u,
                .uses_dummy_sampler = false,
                .name = std::move(ubos[i].name),
            });
        }
        out.uniform_buffer_count = static_cast<std::uint32_t>(ubos.size());

        // 2. Combined image samplers (separate_images + separate_samplers) -> dense texture slots 0..M-1
        struct TexItem {
            spirv_cross::VariableID combined_id;
            std::uint32_t image_binding;
            std::uint32_t sampler_binding;
            bool uses_dummy;
            std::string name;
        };
        std::vector<TexItem> texs;
        for (const auto& cis : compiler.get_combined_image_samplers()) {
            const bool is_dummy = out.needed_dummy_sampler && (cis.sampler_id == dummy_id);
            const std::uint32_t img_b = orig_binding[static_cast<std::uint32_t>(cis.image_id)];
            const std::uint32_t samp_b = is_dummy ? 0u : orig_binding[static_cast<std::uint32_t>(cis.sampler_id)];
            std::string name = compiler.get_name(cis.image_id);
            texs.push_back(TexItem{
                .combined_id = cis.combined_id,
                .image_binding = img_b,
                .sampler_binding = samp_b,
                .uses_dummy = is_dummy,
                .name = std::move(name),
            });
        }
        for (const auto& r : res.sampled_images) {
            const std::uint32_t b = orig_binding[static_cast<std::uint32_t>(r.id)];
            texs.push_back(TexItem{
                .combined_id = r.id,
                .image_binding = b,
                .sampler_binding = b,
                .uses_dummy = false,
                .name = r.name,
            });
        }
        std::sort(texs.begin(), texs.end(), [](const TexItem& a, const TexItem& b) {
            if (a.image_binding != b.image_binding) return a.image_binding < b.image_binding;
            const std::uint32_t sa = a.uses_dummy ? 0xffffffffu : a.sampler_binding;
            const std::uint32_t sb = b.uses_dummy ? 0xffffffffu : b.sampler_binding;
            return sa < sb;
        });
        if (texs.size() > options.limits.textures) {
            return ErrorCode::unsupported;
        }
        for (std::uint32_t i = 0; i < texs.size(); ++i) {
            compiler.set_decoration(texs[i].combined_id, spv::DecorationBinding, i);
            compiler.unset_decoration(texs[i].combined_id, spv::DecorationDescriptorSet);
            out.slots.push_back(SlotAssignment{
                .kind = SlotKind::texture,
                .slot = i,
                .spirv_binding = texs[i].image_binding,
                .spirv_sampler_binding = texs[i].sampler_binding,
                .uses_dummy_sampler = texs[i].uses_dummy,
                .name = std::move(texs[i].name),
            });
        }
        out.texture_count = static_cast<std::uint32_t>(texs.size());

        // 3. Storage images -> dense image slots 0..K-1
        struct ImgItem {
            spirv_cross::VariableID id;
            std::uint32_t binding;
            std::string name;
        };
        std::vector<ImgItem> imgs;
        imgs.reserve(res.storage_images.size());
        for (const auto& r : res.storage_images) {
            imgs.push_back(ImgItem{
                .id = r.id,
                .binding = orig_binding[static_cast<std::uint32_t>(r.id)],
                .name = r.name,
            });
        }
        std::sort(imgs.begin(), imgs.end(), [](const ImgItem& a, const ImgItem& b) {
            return a.binding < b.binding;
        });
        if (imgs.size() > options.limits.storage_images) {
            return ErrorCode::unsupported;
        }
        for (std::uint32_t i = 0; i < imgs.size(); ++i) {
            compiler.set_decoration(imgs[i].id, spv::DecorationBinding, i);
            compiler.unset_decoration(imgs[i].id, spv::DecorationDescriptorSet);
            out.slots.push_back(SlotAssignment{
                .kind = SlotKind::storage_image,
                .slot = i,
                .spirv_binding = imgs[i].binding,
                .spirv_sampler_binding = 0u,
                .uses_dummy_sampler = false,
                .name = std::move(imgs[i].name),
            });
        }
        out.storage_image_count = static_cast<std::uint32_t>(imgs.size());

        out.glsl = compiler.compile();
        if (out.glsl.empty()) {
            return ErrorCode::shader_compile_failed;
        }
    } catch (const std::exception&) {
        return ErrorCode::shader_compile_failed;
    }

    return ErrorCode::ok;
}

}  // namespace lsfg::translate
