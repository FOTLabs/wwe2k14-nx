/**
 * @file    gpu/render/texture_replace.h
 * @brief   Load-time texture replacement keyed by content hash, and the DDS dump that finds the keys.
 *
 * Every texture level the renderer uploads is untiled and converted into a staging buffer (textures.cpp, ReadLevel).
 * Right after that, ReplaceTextureFill hashes level 0's staging rows (XXH3, the same on every platform) and, when the
 * hash names a built-in replacement of the same size and host format, overwrites the staging with it before the GPU
 * copies it. The levels after level 0 of the same upload take the replacement's levels too.
 *
 * Built-in replacements (texture_replace_data.inc, made by tools/button_icons/make_icons.py from our own vector art):
 * WWE 2K14's Xbox 360 button prompts drawn as Nintendo Switch buttons. wwe2k14_button_icons picks the set.
 *
 * wwe2k14_tex_dump_dds writes each distinct level 0 it sees (by that same hash) as a .dds next to the executable, to
 * find the hash of a texture to replace.
 */
#pragma once

#include <cstdint>

#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/render/format.h"
#include "renut_engine/gpu/render/texture_layout.h"

namespace renut::gpu {

// One upload of one level (and slice) of a texture of guest size width x height, already in 'dst' (blocks_h rows of
// row_pitch bytes). level 0 decides; later levels of the same texture follow level 0's decision.
void ReplaceTextureFill(const TextureFormatInfo &info, const TextureFetch &fetch, uint32_t width, uint32_t height,
                        uint32_t level, uint32_t slice, uint32_t blocks_w, uint32_t blocks_h, uint8_t *dst,
                        uint32_t row_pitch);

// Whether any replacement or the dump is on (else the call above is skipped).
bool TextureReplaceActive();

}  // namespace renut::gpu
