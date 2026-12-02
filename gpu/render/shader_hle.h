// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: compute shaders done by the renderer instead of being translated. Only the
// game's buffer copy shader (from its profile), when the game's memory is not in place.
#pragma once

#include <utility>
#include <vector>

#include "common/types.h"

namespace Gcn {
struct ComputeProgram;
union Regs;
} // namespace Gcn

namespace Shader {
struct Info;
}

namespace Vulkan {

class Rasterizer;

/// Control record read by the game's scatter-gather buffer copy compute shader (`fefebf9f`).
struct CopyShaderControlRecord {
    u32 dst_idx;
    u32 src_idx;
    u32 end;
};
static_assert(sizeof(CopyShaderControlRecord) == 12);

/// Validated byte offsets and size decoded from one `CopyShaderControlRecord` in 64-bit arithmetic.
struct DecodedCopyShaderRecord {
    u64 src_offset;
    u64 dst_offset;
    u64 byte_size;
};

/// Decodes and bounds-checks one `fefebf9f` control record in 64-bit arithmetic against
/// `src_buf_size` and `dst_buf_size`. Rejects `end == 0xFFFFFFFFu`, zero stride/size,
/// integer overflow, and out-of-range offsets.
bool DecodeCopyShaderRecord(const CopyShaderControlRecord& rec, u64 stride, u64 src_buf_size,
                            u64 dst_buf_size, DecodedCopyShaderRecord& out) noexcept;

/// True if the dispatch was done here.
bool ExecuteShaderHLE(const Shader::Info& info, const Gcn::Regs& regs,
                      const Gcn::ComputeProgram& cs_program, Rasterizer& rasterizer);

/// The game's buffer copy shader (its profile's BufferCopyShader): the destination ranges its
/// control list names for `groups` work groups, sorted and merged where less than `gap` bytes
/// apart, into `out`. False (nothing added) for another shader or an unexpected shape. Its bound
/// destination spans tens of MiB while each dispatch writes a few KiB.
bool CopyShaderDestinations(
    const Shader::Info& info, u32 groups, u64 gap,
    std::vector<std::pair<unsigned long long, unsigned long long>>& out,
    std::vector<std::pair<unsigned long long, unsigned long long>>* reads_out = nullptr);

/// BB_COPY_DEST_GAP: the merge gap for CopyShaderDestinations (default 256 bytes, the granule of the
/// queued-write table); BB_COPY_DEST_PRECISE=0: the whole bound destination counts as written.
bool CopyDestinationsPrecise();
unsigned long long CopyDestinationGap();

void FlushPendingHleCopies(Rasterizer& rasterizer);
bool HasPendingHleCopies();
bool PendingHleCopiesConflict(unsigned long long addr, unsigned long long size,
                              bool is_write = false);

} // namespace Vulkan
