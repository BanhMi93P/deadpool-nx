// Copyright 2026 StevensND / nfsmw-nx contributors, Bánh Mì
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Translates Lossless.dll 3.3.0+ DXBC-only LSFG compute shaders into a minimal
// PE carrying SPIR-V 1.0 resources (303..400) compatible with lsfg-deko3d.
// Passes <=3.2.2 DLLs that already contain SPIR-V resources straight through.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace lsfg_dxbc {

bool with_spirv(std::span<const std::uint8_t> dll,
                std::vector<std::uint8_t>& out_pe,
                std::string& err);

}  // namespace lsfg_dxbc
