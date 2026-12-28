// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_fire_heat_haze.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "buffers/direct_buffers.h"
#include "render/vk_constant_ring.h"
#include "shim/bbport_settings.h"

extern "C" bool BbLookupMappedEnd(u64 address, uintptr_t& out_end);

namespace Vulkan {

namespace {

inline float HalfToFloat(u16 h) noexcept {
    const u32 sign = (static_cast<u32>(h & 0x8000u)) << 16u;
    const u32 exp = (h >> 10u) & 0x1Fu;
    const u32 mant = h & 0x03FFu;
    u32 bits = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            u32 m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (static_cast<u32>(e + 127) << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

inline bool DecodeAttrVec4(const u8* ptr, size_t avail, vk::Format fmt, float out[4]) noexcept {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (fmt) {
    case vk::Format::eR32G32B32A32Sfloat:
        if (avail < 16) return false;
        std::memcpy(out, ptr, 16);
        return true;
    case vk::Format::eR32G32B32Sfloat:
        if (avail < 12) return false;
        std::memcpy(out, ptr, 12);
        return true;
    case vk::Format::eR32G32Sfloat:
        if (avail < 8) return false;
        std::memcpy(out, ptr, 8);
        return true;
    case vk::Format::eR16G16B16A16Sfloat: {
        if (avail < 8) return false;
        u16 h[4];
        std::memcpy(h, ptr, 8);
        for (int i = 0; i < 4; ++i) out[i] = HalfToFloat(h[i]);
        return true;
    }
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
        if (avail < 4) return false;
        for (int i = 0; i < 4; ++i) out[i] = static_cast<float>(ptr[i]) * (1.0f / 255.0f);
        return true;
    case vk::Format::eB8G8R8A8Unorm:
        if (avail < 4) return false;
        out[0] = static_cast<float>(ptr[2]) * (1.0f / 255.0f);
        out[1] = static_cast<float>(ptr[1]) * (1.0f / 255.0f);
        out[2] = static_cast<float>(ptr[0]) * (1.0f / 255.0f);
        out[3] = static_cast<float>(ptr[3]) * (1.0f / 255.0f);
        return true;
    case vk::Format::eR16G16B16A16Unorm: {
        if (avail < 8) return false;
        u16 v[4];
        std::memcpy(v, ptr, 8);
        for (int i = 0; i < 4; ++i) out[i] = static_cast<float>(v[i]) * (1.0f / 65535.0f);
        return true;
    }
    default:
        return false;
    }
}

inline bool ResolveMemSlice(u64 addr, u64 sz, ConstantRing* constant_ring, u64 const_ring_vbase,
                            VideoCore::DirectBuffers::Manager* direct_buffers, const u8*& out_ptr,
                            size_t& out_size) noexcept {
    out_ptr = nullptr;
    out_size = 0;
    if (addr == 0ULL || sz == 0ULL) {
        return false;
    }
    if (constant_ring && const_ring_vbase != 0ULL && addr >= const_ring_vbase) {
        const u64 off = addr - const_ring_vbase;
        const u64 cap = ConstantRing::GetCapacity();
        if (off >= cap) {
            return false;
        }
        out_ptr = constant_ring->Data(off);
        out_size = static_cast<size_t>(std::min<u64>(sz, cap - off));
        return out_ptr != nullptr && out_size > 0;
    }
    if (direct_buffers) {
        if (const u8* mirror = direct_buffers->TryGetCpuMirrorPtr(addr, sz)) {
            out_ptr = mirror;
            out_size = static_cast<size_t>(sz);
            return true;
        }
    }
    uintptr_t mapped_end = 0;
    if (!BbLookupMappedEnd(addr, mapped_end) || mapped_end <= addr) {
        return false;
    }
    out_ptr = reinterpret_cast<const u8*>(static_cast<uintptr_t>(addr));
    out_size = static_cast<size_t>(std::min<u64>(sz, static_cast<u64>(mapped_end - addr)));
    return out_ptr != nullptr && out_size > 0;
}

inline bool IsFiniteVec3(float x, float y, float z) noexcept {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
           std::abs(x) < 1.0e5f && std::abs(y) < 1.0e5f && std::abs(z) < 1.0e5f;
}

inline u64 SteadyNowNs() noexcept {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace

FireHeatHazeTracker& FireHeatHazeTracker::Get() noexcept {
    static FireHeatHazeTracker instance;
    return instance;
}

bool FireHeatHazeTracker::Active() noexcept {
    return BbSettings::NativePostFxActive() &&
           BbSettings::Get().fire_heat_haze.load(std::memory_order_relaxed);
}

void FireHeatHazeTracker::Clear() noexcept {
    {
        std::scoped_lock lk{stage_mu_};
        stage_particles_.clear();
        stage_vanilla_.clear();
    }
    {
        std::scoped_lock lk{track_mu_};
        tracked_.clear();
        last_ns_ = 0u;
        last_frame_ns_ = 0u;
        scan_this_frame_.store(true, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lk{lights_mu_};
        warm_lights_.clear();
        has_warm_lights_snapshot_ = false;
    }
}

void FireHeatHazeTracker::UpdateWarmFireLights(std::span<const WarmFireLight> lights) noexcept {
    std::scoped_lock lk{lights_mu_};
    const size_t n = std::min<size_t>(lights.size(), 256u);
    warm_lights_.assign(lights.begin(), lights.begin() + n);
    has_warm_lights_snapshot_ = true;
}

void FireHeatHazeTracker::InspectDraw(
    u64 vs_hash, u64 ps_hash, u32 num_indices, u32 first_vertex, u32 num_instances,
    u32 first_instance, bool is_indexed, VAddr index_va, bool index16, bool prim_restart,
    u32 prim_restart_idx, std::span<const vk::VertexInputAttributeDescription2EXT> attrs,
    std::span<const vk::VertexInputBindingDescription2EXT> bindings,
    std::span<const Gcn::Buffer> guest_vbs, ConstantRing* constant_ring, u64 const_ring_vbase,
    VideoCore::DirectBuffers::Manager* direct_buffers) noexcept {
    if (!Active() || !ShouldInspectThisFrame() || num_indices == 0u || attrs.empty() ||
        guest_vbs.empty()) {
        return;
    }

    const bool is_vanilla = IsVanillaDistortDraw(vs_hash, ps_hash);
    const bool is_flame = !is_vanilla && IsFireFlameDraw(vs_hash, ps_hash);
    if (!is_vanilla && !is_flame) {
        return;
    }

    auto find_attr = [&](u32 loc) -> const vk::VertexInputAttributeDescription2EXT* {
        for (const auto& a : attrs) {
            if (a.location == loc) return &a;
        }
        return nullptr;
    };
    auto find_binding = [&](u32 binding) -> const vk::VertexInputBindingDescription2EXT* {
        for (const auto& b : bindings) {
            if (b.binding == binding) return &b;
        }
        return nullptr;
    };

    const size_t n_vbs = std::min<size_t>(guest_vbs.size(), 16u);
    const vk::VertexInputAttributeDescription2EXT* a_pos = nullptr;
    const vk::VertexInputAttributeDescription2EXT* a_col = nullptr;
    const vk::VertexInputAttributeDescription2EXT* a_m0 = nullptr;
    const vk::VertexInputAttributeDescription2EXT* a_m1 = nullptr;
    const vk::VertexInputAttributeDescription2EXT* a_m2 = nullptr;

    u32 needed_vb_mask = 0u;
    if (is_vanilla) {
        a_pos = find_attr(0u);
        if (!a_pos || a_pos->binding >= n_vbs) return;
        needed_vb_mask = 1u << a_pos->binding;
    } else {
        a_col = find_attr(1u);
        a_m0 = find_attr(5u);
        a_m1 = find_attr(6u);
        a_m2 = find_attr(7u);
        if (!a_m0 || !a_m1 || !a_m2 || a_m0->binding >= n_vbs || a_m1->binding >= n_vbs ||
            a_m2->binding >= n_vbs) {
            return;
        }
        needed_vb_mask |= (1u << a_m0->binding) | (1u << a_m1->binding) | (1u << a_m2->binding);
        if (a_col && a_col->binding < n_vbs) {
            needed_vb_mask |= (1u << a_col->binding);
        }
    }

    struct Slice {
        const u8* ptr = nullptr;
        size_t size = 0;
        u32 stride = 0;
        bool is_instance = false;
    };
    std::array<Slice, 16> slices{};
    for (size_t i = 0; i < n_vbs; ++i) {
        if ((needed_vb_mask & (1u << i)) == 0u) continue;
        ResolveMemSlice(guest_vbs[i].base_address, guest_vbs[i].GetSize(), constant_ring,
                        const_ring_vbase, direct_buffers, slices[i].ptr, slices[i].size);
        if (const auto* b = find_binding(static_cast<u32>(i))) {
            slices[i].stride = b->stride;
            slices[i].is_instance = (b->inputRate == vk::VertexInputRate::eInstance);
        } else {
            slices[i].stride = static_cast<u32>(guest_vbs[i].GetStride());
        }
    }

    auto read_attr = [&](const vk::VertexInputAttributeDescription2EXT* a, u32 idx,
                         float out[4]) -> bool {
        if (!a || a->binding >= n_vbs) return false;
        const auto& sl = slices[a->binding];
        if (!sl.ptr || sl.stride == 0u) return false;
        const size_t off = static_cast<size_t>(idx) * sl.stride + a->offset;
        if (off >= sl.size) return false;
        return DecodeAttrVec4(sl.ptr + off, sl.size - off, a->format, out);
    };

    const bool primary_is_inst =
        is_vanilla ? slices[a_pos->binding].is_instance : slices[a_m0->binding].is_instance;
    const u8* idx_ptr = nullptr;
    size_t idx_size = 0;
    const u32 idx_stride = index16 ? 2u : 4u;
    if (is_indexed && !primary_is_inst && index_va != 0ULL) {
        ResolveMemSlice(index_va, static_cast<u64>(num_indices) * idx_stride, constant_ring,
                        const_ring_vbase, direct_buffers, idx_ptr, idx_size);
    }

    auto resolve_vertex_idx = [&](u32 draw_i, bool is_inst, u32& out_vi) -> bool {
        if (is_inst) {
            out_vi = first_instance + draw_i;
            return true;
        }
        if (!is_indexed) {
            out_vi = first_vertex + draw_i;
            return true;
        }
        if (!idx_ptr) return false;
        const size_t off = static_cast<size_t>(draw_i) * idx_stride;
        if (off + idx_stride > idx_size) return false;
        u32 raw_idx = 0u;
        if (index16) {
            u16 v16 = 0;
            std::memcpy(&v16, idx_ptr + off, 2);
            raw_idx = v16;
        } else {
            std::memcpy(&raw_idx, idx_ptr + off, 4);
        }
        if (prim_restart && raw_idx == prim_restart_idx) {
            return false;
        }
        out_vi = first_vertex + raw_idx;
        return true;
    };

    // Case 1: Vanilla GXFfxdistortionBump (`VS=0x65dd13b5 / PS=0x0150b093`, e.g. Hunter's Torch).
    // Capture its 3D centroid so we never apply double heat haze on top of native distortion.
    if (is_vanilla) {
        const bool is_inst = primary_is_inst;
        const u32 count = std::min<u32>(is_inst ? std::max(1u, num_instances) : num_indices, 64u);
        double sx = 0.0, sy = 0.0, sz = 0.0;
        u32 valid = 0u;
        for (u32 i = 0; i < count; ++i) {
            u32 vi = 0;
            if (!resolve_vertex_idx(i, is_inst, vi)) continue;
            float p[4];
            if (!read_attr(a_pos, vi, p)) continue;
            if (!IsFiniteVec3(p[0], p[1], p[2])) continue;
            if (std::abs(p[0]) < 1e-4f && std::abs(p[1]) < 1e-4f && std::abs(p[2]) < 1e-4f) {
                continue;
            }
            sx += p[0];
            sy += p[1];
            sz += p[2];
            ++valid;
        }
        if (valid > 0u) {
            const float inv = 1.0f / static_cast<float>(valid);
            std::scoped_lock lk{stage_mu_};
            if (stage_vanilla_.size() < 64u) {
                stage_vanilla_.push_back(VanillaHazeCenter{
                    static_cast<float>(sx * inv),
                    static_cast<float>(sy * inv),
                    static_cast<float>(sz * inv),
                });
            }
        }
        return;
    }

    // Case 2: Tessellated warm fire flame draws (`VS=0x4cd21a0f / 0x4dde1a10`,
    // `PS=0xd729c469 / 0x20739372` — both large bonfire core plumes and scattered tongues).
    const bool m0_is_inst = primary_is_inst;
    const u32 elem_count = m0_is_inst ? std::max(1u, num_instances) : num_indices;
    if (elem_count == 0u) {
        return;
    }
    const u32 step = (elem_count > 128u) ? (elem_count / 64u) : 1u;
    const bool swizzle_col_zyxw =
        a_col != nullptr && a_col->format != vk::Format::eB8G8R8A8Unorm;

    std::vector<RawParticle> local;
    local.reserve(std::min<u32>(elem_count / step + 1u, 64u));

    for (u32 i = 0; i < elem_count; i += step) {
        u32 vi = 0;
        if (!resolve_vertex_idx(i, m0_is_inst, vi)) continue;

        float m0[4], m1[4], m2[4];
        if (!read_attr(a_m0, vi, m0) || !read_attr(a_m1, vi, m1) || !read_attr(a_m2, vi, m2)) {
            continue;
        }
        // In DS 7f03e945: row0=(m0), row1=(m1), row2=(m2), world translation=(m0.w, m1.w, m2.w).
        const float wx = m0[3];
        const float wy = m1[3];
        const float wz = m2[3];
        if (!IsFiniteVec3(wx, wy, wz)) continue;
        if (std::abs(wx) < 1e-4f && std::abs(wy) < 1e-4f && std::abs(wz) < 1e-4f) continue;

        const float sx = std::sqrt(m0[0] * m0[0] + m1[0] * m1[0] + m2[0] * m2[0]);
        const float sy = std::sqrt(m0[1] * m0[1] + m1[1] * m1[1] + m2[1] * m2[1]);
        // Reject microscopic sparks and giant ambient haze/sky clouds.
        if (!std::isfinite(sx) || !std::isfinite(sy) || sx < 0.04f || sy < 0.04f ||
            sx > 5.0f || sy > 7.0f) {
            continue;
        }

        float energy = 1.0f;
        bool strongly_warm = false;
        if (a_col) {
            float col[4];
            if (read_attr(a_col, vi, col)) {
                if (swizzle_col_zyxw) {
                    std::swap(col[0], col[2]);
                }
                const float max_c = std::max({col[0], col[1], col[2]});
                if (max_c < 0.015f || col[3] < 0.01f) {
                    continue;
                }
                // Warm-fire / untinted-flame chroma gate: rejects cool Arcane/Bolt blue & poison green.
                if (col[2] > col[0] * 1.08f || col[1] > col[0] * 1.15f) {
                    continue;
                }
                // Distinguish genuinely orange-red flame vertex colors from neutral/white wisps
                // (e.g. corpse item loot drops, soul wisps, lamp mist), which require nearby warm
                // fire PointLight corroboration in BuildRenderPlumes().
                strongly_warm = IsStronglyWarmFlameColor(col[0], col[1], col[2]);
                energy = std::clamp(max_c * col[3], 0.05f, 4.0f);
            }
        }

        const float half_w = std::clamp(sx * 0.5f, 0.04f, 2.4f);
        const float half_h = std::clamp(sy * 0.5f, 0.04f, 3.4f);
        const bool is_large_core = (std::max(sx, sy) >= 0.48f);
        local.push_back(
            RawParticle{wx, wy, wz, half_w, half_h, energy, is_large_core, strongly_warm});
    }

    if (local.empty()) {
        return;
    }
    std::scoped_lock lk{stage_mu_};
    if (stage_particles_.size() < 2048u) {
        const size_t room = 2048u - stage_particles_.size();
        const size_t take = std::min(room, local.size());
        stage_particles_.insert(stage_particles_.end(), local.begin(), local.begin() + take);
    }
}

u32 FireHeatHazeTracker::BuildRenderPlumes(
    const std::array<float, 12>& view_row, const std::array<float, 4>& proj,
    std::array<GpuFireHeatPlume, kMaxPlumes>& out_plumes) noexcept {
    constexpr u64 kScanIntervalNs = 16'000'000ULL; // ~60 Hz vertex-buffer scan cadence
    const bool did_scan = scan_this_frame_.load(std::memory_order_relaxed);
    std::vector<RawParticle> raw;
    std::vector<VanillaHazeCenter> vanilla;
    std::vector<WarmFireLight> warm_lights;
    bool has_warm_lights = false;
    if (did_scan) {
        {
            std::scoped_lock lk{stage_mu_};
            raw.swap(stage_particles_);
            vanilla.swap(stage_vanilla_);
        }
        {
            std::scoped_lock lk{lights_mu_};
            warm_lights = warm_lights_;
            has_warm_lights = has_warm_lights_snapshot_;
        }
    }

    std::scoped_lock tlk{track_mu_};
    const u64 now_ns = SteadyNowNs();
    const u64 frame_dt_ns =
        (last_frame_ns_ != 0u && now_ns > last_frame_ns_)
            ? std::min<u64>(now_ns - last_frame_ns_, 50'000'000ULL)
            : 0ULL;
    last_frame_ns_ = now_ns;

    if (did_scan) {
        float dt_sec = 1.0f / 60.0f;
        if (last_ns_ != 0u && now_ns > last_ns_) {
            dt_sec =
                std::clamp(static_cast<float>(now_ns - last_ns_) * 1e-9f, 1.0f / 500.0f, 0.25f);
        }
        last_ns_ = now_ns;

        if (!raw.empty() || !tracked_.empty()) {
            // 1. Cluster raw flame particles into coherent 3D world fire columns.
            struct Cluster {
                float sum_x = 0.0f, sum_y = 0.0f, sum_z = 0.0f;
                float min_x = 1e9f, max_x = -1e9f;
                float min_y = 1e9f, max_y = -1e9f;
                float min_z = 1e9f, max_z = -1e9f;
                float max_size = 0.0f;
                u32 count = 0u;
                bool is_large_core = false;
                bool strongly_warm = false;
            };
            std::vector<Cluster> clusters;
            clusters.reserve(32u);

            for (const auto& p : raw) {
                int best = -1;
                float best_d2 = 1e9f;
                for (int i = 0; i < static_cast<int>(clusters.size()); ++i) {
                    const auto& c = clusters[i];
                    const float inv = 1.0f / static_cast<float>(c.count);
                    const float dx = p.x - c.sum_x * inv;
                    const float dy = p.y - c.sum_y * inv;
                    const float dz = p.z - c.sum_z * inv;
                    const float d2_xz = dx * dx + dz * dz;
                    // Merge flame particles belonging to the same pyre/bonfire (<= 1.15m XZ, <= 2.4m Y).
                    if (d2_xz <= 1.32f && std::abs(dy) <= 2.40f) {
                        const float score = d2_xz + 0.25f * dy * dy;
                        if (score < best_d2) {
                            best_d2 = score;
                            best = i;
                        }
                    }
                }
                if (best < 0) {
                    if (clusters.size() >= 64u) continue;
                    best = static_cast<int>(clusters.size());
                    clusters.emplace_back();
                }
                auto& c = clusters[best];
                c.sum_x += p.x;
                c.sum_y += p.y;
                c.sum_z += p.z;
                c.min_x = std::min(c.min_x, p.x - p.half_w);
                c.max_x = std::max(c.max_x, p.x + p.half_w);
                c.min_y = std::min(c.min_y, p.y - p.half_h);
                c.max_y = std::max(c.max_y, p.y + p.half_h);
                c.min_z = std::min(c.min_z, p.z - p.half_w);
                c.max_z = std::max(c.max_z, p.z + p.half_w);
                c.max_size = std::max(c.max_size, 2.0f * std::max(p.half_w, p.half_h));
                c.is_large_core = c.is_large_core || p.is_large_core;
                c.strongly_warm = c.strongly_warm || p.strongly_warm;
                ++c.count;
            }

            // 2. Temporally match clusters to persistent tracked plumes (eliminates 0.5s flipbook /
            //    fast-flickering tongue popping while smoothly fading in & out).
            for (auto& t : tracked_) {
                t.matched_this_frame = false;
            }
            const float smooth_pos = 1.0f - std::exp(-dt_sec / 0.14f);
            const float smooth_dim = 1.0f - std::exp(-dt_sec / 0.22f);

            for (const auto& c : clusters) {
                // Filter isolated tiny sparks.
                if (c.count == 1u && c.max_size < 0.26f) {
                    continue;
                }
                const float inv = 1.0f / static_cast<float>(c.count);
                const float cx = c.sum_x * inv;
                const float cz = c.sum_z * inv;
                const float raw_h = std::max(c.max_y - c.min_y, 0.28f);
                const float base_y = c.min_y + 0.22f * raw_h;
                const float rad_xz =
                    std::max(0.5f * std::max(c.max_x - c.min_x, c.max_z - c.min_z), 0.18f);

                // Reject desaturated/white non-fire wisps (item loot drops on corpses, lamp mist,
                // soul wisps) unless physically corroborated by an active warm orange-red fire
                // PointLight at the exact same world location (keeping pre-colored orange bonfire
                // flipbooks with white vertex colors 100% active!).
                if (!c.strongly_warm && has_warm_lights) {
                    const float cy = c.min_y + 0.5f * raw_h;
                    const float lim_xz_cap = c.is_large_core ? 2.60f : 1.45f;
                    const float lim_y_cap = c.is_large_core ? 3.40f : 2.10f;
                    bool near_warm_light = false;
                    for (const auto& wl : warm_lights) {
                        const float dx = cx - wl.x;
                        const float dy = cy - wl.y;
                        const float dz = cz - wl.z;
                        const float max_xz = std::clamp(wl.radius * 0.45f, 1.10f, lim_xz_cap);
                        const float max_y = std::clamp(wl.radius * 0.55f, 1.40f, lim_y_cap);
                        if (dx * dx + dz * dz <= max_xz * max_xz && std::abs(dy) <= max_y) {
                            near_warm_light = true;
                            break;
                        }
                    }
                    if (!near_warm_light) {
                        continue;
                    }
                }

                int best_t = -1;
                float best_d2 = 1.25f * 1.25f;
                for (int i = 0; i < static_cast<int>(tracked_.size()); ++i) {
                    if (tracked_[i].matched_this_frame) continue;
                    const float dx = cx - tracked_[i].base_pos[0];
                    const float dy = base_y - tracked_[i].base_pos[1];
                    const float dz = cz - tracked_[i].base_pos[2];
                    const float d2 = dx * dx + dz * dz + 0.5f * dy * dy;
                    if (d2 < best_d2) {
                        best_d2 = d2;
                        best_t = i;
                    }
                }

                if (best_t >= 0) {
                    auto& t = tracked_[best_t];
                    t.matched_this_frame = true;
                    t.missing_sec = 0.0f;
                    ++t.seen_frames;
                    t.base_pos[0] += (cx - t.base_pos[0]) * smooth_pos;
                    t.base_pos[1] += (base_y - t.base_pos[1]) * smooth_pos;
                    t.base_pos[2] += (cz - t.base_pos[2]) * smooth_pos;
                    t.radius_xz += (rad_xz - t.radius_xz) * smooth_dim;
                    t.height_y += (raw_h - t.height_y) * smooth_dim;
                    t.max_size = std::max(
                        t.max_size * (1.0f - smooth_dim) + c.max_size * smooth_dim,
                        c.max_size * 0.7f);
                    t.is_large_core = t.is_large_core || c.is_large_core;
                    if (t.seen_frames >= 2u) {
                        t.fade = std::min(1.0f, t.fade + dt_sec / 0.16f);
                    }
                } else if (tracked_.size() < 96u) {
                    TrackedPlume nt{};
                    nt.id = next_id_++;
                    nt.base_pos = {cx, base_y, cz};
                    nt.radius_xz = rad_xz;
                    nt.height_y = raw_h;
                    nt.max_size = c.max_size;
                    nt.fade = 0.0f;
                    nt.vanilla_suppress = 1.0f;
                    nt.missing_sec = 0.0f;
                    nt.seen_frames = 1u;
                    nt.is_large_core = c.is_large_core;
                    nt.matched_this_frame = true;
                    tracked_.push_back(nt);
                }
            }

            // 3. Fade out unmatched plumes smoothly (bridges brief tongue gaps cleanly) and check
            //    proximity to active vanilla GXFfxdistortionBump billboards (no double-haze on Torch).
            for (auto& t : tracked_) {
                if (!t.matched_this_frame) {
                    t.missing_sec += dt_sec;
                    if (t.missing_sec > 0.12f) {
                        t.fade = std::max(0.0f, t.fade - dt_sec / 0.35f);
                    }
                }
                bool near_vanilla = false;
                const float cy = t.base_pos[1] + 0.5f * t.height_y;
                for (const auto& vh : vanilla) {
                    const float dx = t.base_pos[0] - vh.x;
                    const float dy = cy - vh.y;
                    const float dz = t.base_pos[2] - vh.z;
                    if (dx * dx + dy * dy + dz * dz <= 0.95f * 0.95f) {
                        near_vanilla = true;
                        break;
                    }
                }
                const float target_sup = near_vanilla ? 0.0f : 1.0f;
                t.vanilla_suppress +=
                    (target_sup - t.vanilla_suppress) * (1.0f - std::exp(-dt_sec / 0.08f));
            }

            tracked_.erase(
                std::remove_if(tracked_.begin(), tracked_.end(),
                               [](const TrackedPlume& t) {
                                   return (!t.matched_this_frame && t.fade <= 0.001f &&
                                           t.missing_sec > 0.15f) ||
                                          t.missing_sec > 1.2f;
                               }),
                tracked_.end());
        }
    }

    bool any_unconfirmed = false;
    for (const auto& t : tracked_) {
        if (t.seen_frames < 2u) {
            any_unconfirmed = true;
            break;
        }
    }
    const u64 since_scan_ns = (last_ns_ != 0u && now_ns >= last_ns_) ? (now_ns - last_ns_) : kScanIntervalNs;
    const bool scan_next = tracked_.empty() || any_unconfirmed ||
                           (since_scan_ns + frame_dt_ns >= kScanIntervalNs);
    scan_this_frame_.store(scan_next, std::memory_order_relaxed);

    if (tracked_.empty()) {
        return 0u;
    }

    // 4. Frustum/distance cull & sort back-to-front so overlapping distant+near plumes blend cleanly.
    struct Candidate {
        float view_z;
        GpuFireHeatPlume gpu;
    };
    std::vector<Candidate> cands;
    cands.reserve(tracked_.size());

    const float abs_px = std::max(std::abs(proj[0]), 0.1f);
    const float abs_py = std::max(std::abs(proj[1]), 0.1f);

    for (const auto& t : tracked_) {
        const float eff_fade = t.fade * t.vanilla_suppress;
        if (eff_fade <= 0.01f) {
            continue;
        }
        const bool big = t.is_large_core || t.height_y >= 0.85f || t.radius_xz >= 0.55f;
        const float plume_r = big ? std::clamp(t.radius_xz * 1.30f + 0.28f, 0.42f, 2.30f)
                                  : std::clamp(t.radius_xz * 1.20f + 0.18f, 0.26f, 0.95f);
        const float plume_h = big ? std::clamp(t.height_y * 1.95f + 0.65f, 1.00f, 5.00f)
                                  : std::clamp(t.height_y * 1.65f + 0.40f, 0.60f, 1.95f);
        const float strength = (big ? 1.00f : 0.72f) * eff_fade;
        const float speed_mult = big ? 1.00f : 1.32f;

        const float cx = t.base_pos[0];
        const float cy = t.base_pos[1] + 0.48f * plume_h;
        const float cz = t.base_pos[2];

        const float vx = view_row[0] * cx + view_row[1] * cy + view_row[2] * cz + view_row[3];
        const float vy = view_row[4] * cx + view_row[5] * cy + view_row[6] * cz + view_row[7];
        const float vz = view_row[8] * cx + view_row[9] * cy + view_row[10] * cz + view_row[11];

        // Cull behind camera or beyond visible shimmer range (45m).
        if (vz < 0.25f || vz > 46.0f) {
            continue;
        }
        const float bound_r = std::max(plume_r, 0.55f * plume_h);
        const float ndc_x = (std::abs(vx) - bound_r) * abs_px / vz;
        const float ndc_y = (std::abs(vy) - bound_r) * abs_py / vz;
        if (ndc_x > 1.25f || ndc_y > 1.25f) {
            continue;
        }

        const float seed = static_cast<float>((t.id * 2654435761u) & 0xFFFFu) * (1.0f / 65536.0f);
        GpuFireHeatPlume gp{};
        gp.base_radius[0] = t.base_pos[0];
        gp.base_radius[1] = t.base_pos[1];
        gp.base_radius[2] = t.base_pos[2];
        gp.base_radius[3] = plume_r;
        gp.height_params[0] = plume_h;
        gp.height_params[1] = strength;
        gp.height_params[2] = speed_mult;
        gp.height_params[3] = seed;
        cands.push_back(Candidate{vz, gp});
    }

    if (cands.empty()) {
        return 0u;
    }
    // Keep nearest kMaxPlumes first, then sort those back-to-front for painter's order blending.
    if (cands.size() > kMaxPlumes) {
        std::nth_element(cands.begin(), cands.begin() + kMaxPlumes, cands.end(),
                         [](const Candidate& a, const Candidate& b) { return a.view_z < b.view_z; });
        cands.resize(kMaxPlumes);
    }
    std::sort(cands.begin(), cands.end(),
              [](const Candidate& a, const Candidate& b) { return a.view_z > b.view_z; });

    const u32 out_n = static_cast<u32>(cands.size());
    for (u32 i = 0; i < out_n; ++i) {
        out_plumes[i] = cands[i].gpu;
    }
    return out_n;
}

} // namespace Vulkan
