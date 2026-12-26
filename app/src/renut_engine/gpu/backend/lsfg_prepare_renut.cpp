// Copyright 2026 StevensND / nfsmw-nx contributors, Bánh Mì
// SPDX-License-Identifier: GPL-3.0-or-later
//
// On-Switch LSFG shader preparer adapted for ReXGlue / reNut + plume_deko3d.
// Routes all uam compute compiles through plume::Deko3DCompileCompute() so
// Mesa/uam is only ever touched by plume's single 8 MB-stack compileThread.
#include <lsfg/common/prepare.hpp>

#include "lsfg_dxbc.hpp"

#include <plume_deko3d.h>
#include <rex/logging.h>

#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/pe_resources.hpp>
#include <lsfg/common/sha256.hpp>
#include <lsfg/common/shader_set.hpp>
#include <lsfg/common/spirv_module.hpp>
#include <lsfg/common/translate.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

namespace blur {
extern std::atomic<bool> g_renut_game_menu_open;
}

namespace lsfg::dksh {

bool compiler_available() noexcept { return true; }

ErrorCode compile(const std::string_view glsl, Blob& out) {
  out = Blob{};
  const std::string src(glsl);
  std::vector<std::uint8_t> dksh;
  const bool throttle = !blur::g_renut_game_menu_open.load(std::memory_order_relaxed);
  if (!plume::Deko3DCompileCompute(src, dksh, out.log, throttle) || dksh.empty()) {
    return ErrorCode::shader_compile_failed;
  }
  if (const ErrorCode rc = validate(dksh, out.program); !succeeded(rc)) {
    return rc;
  }
  out.bytes = std::move(dksh);
  return ErrorCode::ok;
}

}  // namespace lsfg::dksh

namespace lsfg::prepare {
namespace {

cache::Revision make_revision(const std::string_view tag) noexcept {
  cache::Revision rev{};
  std::memcpy(rev.data(), tag.data(), std::min(tag.size(), rev.size()));
  return rev;
}

}  // namespace

std::string directory_for(const std::string_view root, const Result& result) {
  return cache::directory_for(root, result.key);
}

ErrorCode run(const std::span<const std::uint8_t> image,
              const Options& options,
              Result& out,
              const Progress& progress) {
  out = Result{};
  if (image.empty()) return ErrorCode::invalid_argument;

  std::vector<std::uint8_t> pe_buf;
  std::string dxbc_err;
  if (!lsfg_dxbc::with_spirv(image, pe_buf, dxbc_err)) {
    REXLOG_WARN("[lsfg] dxbc error: {}", dxbc_err);
    return ErrorCode::shader_set_unknown;
  }

  const std::span<const std::uint8_t> pe_view(pe_buf.data(), pe_buf.size());

  pe::ResourceTable table;
  if (const ErrorCode rc = pe::enumerate_resources(pe_view, table); !succeeded(rc)) {
    REXLOG_WARN("[lsfg] pe enumerate failed: {}", error_name(rc));
    return rc;
  }
  if (const ErrorCode rc = shaders::identify(pe_view, table.resources, out.set); !succeeded(rc)) {
    REXLOG_WARN("[lsfg] shader set identify failed: {}", error_name(rc));
    return rc;
  }

  std::vector<shaders::ModuleRequest> requests;
  if (const ErrorCode rc = shaders::required_modules(
          out.set, options.precision, options.graph.performance, requests);
      !succeeded(rc)) {
    REXLOG_WARN("[lsfg] required_modules failed: {}", error_name(rc));
    return rc;
  }
  if (const ErrorCode rc = graph::build(options.graph, out.contents.graph); !succeeded(rc)) {
    REXLOG_WARN("[lsfg] graph build failed: {}", error_name(rc));
    return rc;
  }

  out.dll_hash = sha256(image);
  out.key = cache::cache_key(cache::CacheKeyInputs{
      .dll_bytes = image,
      .extractor_version = cache::extractor_version,
      .spirv_cross_revision = "spirv-cross-nfsmw",
      .uam_revision = "uam-1.1.0",
      .translation_options = options.translation.glsl_version,
      .graph_options = cache::pack_options(
          options.precision == shaders::Precision::low ? cache::Precision::low : cache::Precision::high,
          options.graph),
      .backend_abi_version = cache::backend_abi_version,
  });

  out.modules.reserve(requests.size());
  out.reports.reserve(requests.size());
  out.contents.passes.reserve(requests.size());

  std::uint32_t total_slots = 0;

  for (const shaders::ModuleRequest& req : requests) {
    const pe::Resource* res_ptr = nullptr;
    for (const pe::Resource& r : table.resources) {
      if (r.type == pe::resource_type_rcdata && r.id == req.resource_id) {
        res_ptr = &r;
        break;
      }
    }
    if (!res_ptr) {
      REXLOG_WARN("[lsfg] missing RCDATA resource {} ({})", req.resource_id, req.name);
      return ErrorCode::shader_set_unknown;
    }

    const std::span<const std::uint8_t> spv_bytes = pe::resource_data(pe_view, *res_ptr);
    spirv::Inventory inv;
    if (const ErrorCode rc = spirv::inspect_bytes(spv_bytes, inv); !succeeded(rc)) {
      return rc;
    }
    const spirv::DescriptorCounts counts = spirv::count_descriptors(inv);

    translate::Module translated;
    if (const ErrorCode rc = translate::to_glsl(spv_bytes, options.translation, translated);
        !succeeded(rc)) {
      REXLOG_WARN("[lsfg] SPIRV->GLSL failed for {} (id={})", req.name, req.resource_id);
      return rc;
    }

    dksh::Blob blob;
    if (const ErrorCode rc = dksh::compile(translated.glsl, blob); !succeeded(rc)) {
      REXLOG_WARN("[lsfg] uam failed for {} (id={}): {}", req.name, req.resource_id,
                  blob.log.substr(0, 512));
      return rc;
    }

    std::vector<cache::SlotEntry> slots;
    slots.reserve(translated.slots.size());
    for (const translate::SlotAssignment& s : translated.slots) {
      cache::SlotEntry se{};
      se.slot = static_cast<std::uint8_t>(s.slot);
      switch (s.kind) {
        case translate::SlotKind::uniform_buffer:
          se.kind = static_cast<std::uint8_t>(cache::SlotKind::uniform_buffer);
          se.ordinal = static_cast<std::uint8_t>(
              s.spirv_binding >= shaders::binding_base_uniform_buffer
                  ? s.spirv_binding - shaders::binding_base_uniform_buffer
                  : s.spirv_binding);
          break;
        case translate::SlotKind::texture:
          se.kind = static_cast<std::uint8_t>(cache::SlotKind::texture);
          se.ordinal = static_cast<std::uint8_t>(
              s.spirv_binding >= shaders::binding_base_image
                  ? s.spirv_binding - shaders::binding_base_image
                  : s.spirv_binding);
          se.sampler_ordinal = s.uses_dummy_sampler
                                   ? cache::introduced_sampler
                                   : static_cast<std::uint8_t>(
                                         s.spirv_sampler_binding >= shaders::binding_base_sampler
                                             ? s.spirv_sampler_binding - shaders::binding_base_sampler
                                             : s.spirv_sampler_binding);
          break;
        case translate::SlotKind::storage_image:
          se.kind = static_cast<std::uint8_t>(cache::SlotKind::storage_image);
          se.ordinal = static_cast<std::uint8_t>(
              s.spirv_binding >= shaders::binding_base_storage_image
                  ? s.spirv_binding - shaders::binding_base_storage_image
                  : s.spirv_binding);
          break;
      }
      slots.push_back(se);
    }

    cache::PassEntry entry{};
    entry.resource_id = req.resource_id;
    entry.block_index = req.block_index;
    entry.dksh_size = static_cast<std::uint32_t>(blob.bytes.size());
    entry.scratch_memory_bytes = blob.program.per_warp_scratch_bytes;
    entry.dksh_hash = sha256(blob.bytes);
    entry.workgroup_x = static_cast<std::uint16_t>(blob.program.block_dim_x);
    entry.workgroup_y = static_cast<std::uint16_t>(blob.program.block_dim_y);
    entry.workgroup_z = static_cast<std::uint16_t>(blob.program.block_dim_z);
    entry.image_count = counts.separate_images;
    entry.storage_image_count = counts.storage_images;
    entry.sampler_count = counts.samplers;
    entry.uniform_buffer_count = counts.uniform_buffers;
    entry.texture_slot_count = translated.texture_count;
    entry.slot_first = total_slots;
    entry.slot_count = static_cast<std::uint32_t>(slots.size());
    entry.register_count = blob.program.gprs;
    entry.shared_memory_bytes = blob.program.shared_memory_bytes;
    total_slots += entry.slot_count;

    ModuleReport report{};
    report.name = std::string(req.name);
    report.resource_id = req.resource_id;
    report.block_index = req.block_index;
    report.spirv_bytes = spv_bytes.size();
    report.glsl_bytes = translated.glsl.size();
    report.dksh_bytes = blob.bytes.size();
    report.registers = blob.program.gprs;
    report.scratch_bytes = blob.program.per_warp_scratch_bytes;
    report.shared_memory_bytes = blob.program.shared_memory_bytes;
    report.needed_introduced_sampler = translated.needed_dummy_sampler;
    report.storage_images_formatted = translated.patch.images_formatted;
    if (options.keep_glsl) report.glsl = std::move(translated.glsl);

    out.modules.push_back(std::move(blob.bytes));
    const std::vector<std::uint8_t>& stored = out.modules.back();
    out.contents.passes.push_back(cache::PassInput{
        .entry = entry,
        .slots = std::move(slots),
        .dksh = std::span<const std::uint8_t>(stored.data(), stored.size()),
    });
    out.reports.push_back(std::move(report));
    if (progress) progress(out.reports.back());
  }

  cache::initialize(out.contents.header);
  out.contents.header.dll_hash = out.dll_hash;
  out.contents.header.dll_size = static_cast<std::uint64_t>(image.size());
  out.contents.header.spirv_cross_revision = make_revision("spirv-cross-nfsmw");
  out.contents.header.uam_revision = make_revision("uam-1.1.0");
  out.contents.header.translation_options = options.translation.glsl_version;
  out.contents.header.shader_first_resource_id = out.set.first_resource_id;
  out.contents.header.shader_block_size = out.set.block_size;
  out.contents.header.shader_precision = static_cast<std::uint32_t>(
      options.precision == shaders::Precision::low ? cache::Precision::low : cache::Precision::high);
  out.contents.header.options = cache::pack_options(
      options.precision == shaders::Precision::low ? cache::Precision::low : cache::Precision::high,
      options.graph);
  out.contents.header.pass_count = static_cast<std::uint32_t>(out.contents.passes.size());
  out.contents.header.slot_count = total_slots;
  cache::describe(out.contents.header, out.contents.graph);

  std::vector<cache::PassEntry> pass_entries;
  std::vector<cache::SlotEntry> flat_slots;
  pass_entries.reserve(out.contents.passes.size());
  flat_slots.reserve(total_slots);
  for (const auto& p : out.contents.passes) {
    auto pe = p.entry;
    pe.slot_first = static_cast<std::uint32_t>(flat_slots.size());
    pass_entries.push_back(pe);
    flat_slots.insert(flat_slots.end(), p.slots.begin(), p.slots.end());
  }
  if (const ErrorCode rc = cache::validate(
          out.contents.header, pass_entries, flat_slots, out.contents.graph);
      !succeeded(rc)) {
    REXLOG_WARN("[lsfg] manifest validate failed: {}", error_name(rc));
    return rc;
  }
  return ErrorCode::ok;
}

}  // namespace lsfg::prepare
