// SPDX-License-Identifier: GPL-2.0-or-later
/* The draw configurations the game's own data implies (A274): every technique of the WADs with the vertex streams of
 * the meshes that draw it and the textures of the materials that use it, as recipe lines for tools/aot (lines.tsv),
 * so a program is pre-loaded whether or not anyone met it in play. Ported from GOW3rehooked (GPL-2.0-or-later,
 * github.com/cuesta4/GOW3rehooked): src/gpu/shaders/shader_catalog.cpp and shader_contract.cpp. */
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Contrato {
/* the EBOOT's tables (vertex formats, texture semantics, pass views); false with `error` set when the EBOOT is not
 * CUSA01623 01.02 or cannot be read */
bool LoadEboot(const uint8_t* data, size_t size, std::string& error);
/* one WAD's records: its techniques, materials, textures and models (kept until Finish) */
void ScanWad(const std::string& name, const uint8_t* data, size_t size);
/* the configurations of every WAD scanned, one line each (tools/aot recipe line: PSIN, COL, CTEX, CVTX, RFETCH) */
void Finish(std::vector<std::string>& lines);
std::string Report();
} // namespace Contrato
