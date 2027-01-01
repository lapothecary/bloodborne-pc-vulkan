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

std::atomic<bool> FireHeatHazeTracker::s_rt_emissive_active_{false};

FireHeatHazeTracker& FireHeatHazeTracker::Get() noexcept {
    static FireHeatHazeTracker instance;
    return instance;
}

void FireHeatHazeTracker::SetRtEmissiveActive(bool active) noexcept {
    s_rt_emissive_active_.store(active, std::memory_order_relaxed);
}

bool FireHeatHazeTracker::RtEmissiveActive() noexcept {
    return s_rt_emissive_active_.load(std::memory_order_relaxed);
}

bool FireHeatHazeTracker::Active() noexcept {
    return (BbSettings::NativePostFxActive() &&
            BbSettings::Get().fire_heat_haze.load(std::memory_order_relaxed)) ||
           s_rt_emissive_active_.load(std::memory_order_relaxed);
}

void FireHeatHazeTracker::Clear() noexcept {
    {
        std::scoped_lock lk{stage_mu_};
        stage_particles_.clear();
        stage_vanilla_.clear();
        stage_vfx_glow_.clear();
    }
    {
        std::scoped_lock lk{track_mu_};
        tracked_.clear();
        tracked_torches_.clear();
        tracked_vfx_glows_.clear();
        has_cam_frustum_ = false;
        last_ns_ = 0u;
        last_frame_ns_ = 0u;
        scan_this_frame_.store(true, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lk{lights_mu_};
        warm_lights_.clear();
        scene_point_lights_.clear();
        has_warm_lights_snapshot_ = false;
    }
}

void FireHeatHazeTracker::UpdateCameraFrustum(const std::array<float, 12>& view_row,
                                              const std::array<float, 4>& proj,
                                              const float (&cam_eye)[3]) noexcept {
    if (!IsFiniteVec3(cam_eye[0], cam_eye[1], cam_eye[2])) {
        return;
    }
    std::scoped_lock tlk{track_mu_};
    if (has_cam_frustum_) {
        const float dx = cam_eye[0] - last_cam_eye_[0];
        const float dy = cam_eye[1] - last_cam_eye_[1];
        const float dz = cam_eye[2] - last_cam_eye_[2];
        // Clear persistent off-screen world emitters immediately on map warp / Lamp teleport.
        if (dx * dx + dy * dy + dz * dz > 28.0f * 28.0f) {
            tracked_.clear();
            tracked_torches_.clear();
            tracked_vfx_glows_.clear();
        }
    }
    last_cam_view_ = view_row;
    last_cam_proj_ = proj;
    last_cam_eye_ = {cam_eye[0], cam_eye[1], cam_eye[2]};
    has_cam_frustum_ = true;
}

bool FireHeatHazeTracker::IsClearlyInFrontAndCloseLocked(float x, float y, float z) const noexcept {
    if (!has_cam_frustum_) {
        return true;
    }
    const float vx = last_cam_view_[0] * x + last_cam_view_[1] * y + last_cam_view_[2] * z +
                     last_cam_view_[3];
    const float vy = last_cam_view_[4] * x + last_cam_view_[5] * y + last_cam_view_[6] * z +
                     last_cam_view_[7];
    const float vz = last_cam_view_[8] * x + last_cam_view_[9] * y + last_cam_view_[10] * z +
                     last_cam_view_[11];
    if (vz <= 0.35f || vz >= 14.0f) {
        return false;
    }
    const float abs_px = std::max(std::abs(last_cam_proj_[0]), 0.1f);
    const float abs_py = std::max(std::abs(last_cam_proj_[1]), 0.1f);
    const float ndc_x = std::abs(vx) * abs_px / vz;
    const float ndc_y = std::abs(vy) * abs_py / vz;
    // Inner 86% frustum margin: Bloodborne's CPU VFX culler drops small candle quads near 90-100%.
    return (ndc_x < 0.86f && ndc_y < 0.86f);
}

float FireHeatHazeTracker::DistSqToCamLocked(float x, float y, float z) const noexcept {
    if (!has_cam_frustum_) {
        return 0.0f;
    }
    const float dx = x - last_cam_eye_[0];
    const float dy = y - last_cam_eye_[1];
    const float dz = z - last_cam_eye_[2];
    return dx * dx + dy * dy + dz * dz;
}

void FireHeatHazeTracker::UpdateWarmFireLights(std::span<const WarmFireLight> lights) noexcept {
    std::scoped_lock lk{lights_mu_};
    const size_t n = std::min<size_t>(lights.size(), 256u);
    warm_lights_.assign(lights.begin(), lights.begin() + n);
    has_warm_lights_snapshot_ = true;
}

void FireHeatHazeTracker::UpdateScenePointLights(std::span<const ScenePointLight> lights) noexcept {
    std::scoped_lock lk{lights_mu_};
    const size_t n = std::min<size_t>(lights.size(), 256u);
    scene_point_lights_.assign(lights.begin(), lights.begin() + n);
}

u32 FireHeatHazeTracker::SnapshotScenePointLights(const float (&cam_eye)[3], float max_dist_m,
                                                  std::vector<ScenePointLight>& out,
                                                  u32 max_count) noexcept {
    out.clear();
    if (max_count == 0u || !(max_dist_m > 0.0f)) {
        return 0u;
    }
    std::vector<ScenePointLight> copy;
    {
        std::scoped_lock lk{lights_mu_};
        copy = scene_point_lights_;
    }
    if (copy.empty()) {
        return 0u;
    }
    struct Ranked {
        float d2;
        ScenePointLight l;
    };
    std::vector<Ranked> ranked;
    ranked.reserve(copy.size());
    const float max_d2 = max_dist_m * max_dist_m;
    for (const auto& l : copy) {
        const float dx = l.x - cam_eye[0];
        const float dy = l.y - cam_eye[1];
        const float dz = l.z - cam_eye[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 <= max_d2) {
            ranked.push_back(Ranked{d2, l});
        }
    }
    if (ranked.size() > max_count) {
        std::nth_element(ranked.begin(), ranked.begin() + max_count, ranked.end(),
                         [](const Ranked& a, const Ranked& b) { return a.d2 < b.d2; });
        ranked.resize(max_count);
    }
    out.reserve(ranked.size());
    for (const auto& r : ranked) {
        out.push_back(r.l);
    }
    return static_cast<u32>(out.size());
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
    const bool rt_em_on = s_rt_emissive_active_.load(std::memory_order_relaxed);
    const bool is_vfx_quad = !is_vanilla && !is_flame && rt_em_on && IsEmissiveVfxQuadDraw(vs_hash, ps_hash);
    const bool is_vfx_tess = !is_vanilla && !is_flame && !is_vfx_quad && rt_em_on && IsEmissiveVfxTessDraw(vs_hash, ps_hash);
    if (!is_vanilla && !is_flame && !is_vfx_quad && !is_vfx_tess) {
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
    if (is_vanilla || is_vfx_quad) {
        a_pos = find_attr(0u);
        if (!a_pos || a_pos->binding >= n_vbs) return;
        needed_vb_mask = 1u << a_pos->binding;
        if (is_vfx_quad) {
            a_col = find_attr(1u);
            if (a_col && a_col->binding < n_vbs) {
                needed_vb_mask |= (1u << a_col->binding);
            }
        }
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
        (is_vanilla || is_vfx_quad) ? slices[a_pos->binding].is_instance
                                    : slices[a_m0->binding].is_instance;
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

    // Case 1B: 2-MRT bloom-emitting quad soft particles (`VS=0x41ae600f / PS=0x898dabb3` etc.):
    // captures small candle flames (altar, gravestones), headstone warp glows, Bath Messenger
    // sparkles, lantern cores, and magic particles cleanly without catching 1-MRT fog/mist.
    if (is_vfx_quad) {
        const u32 elem_count = primary_is_inst ? std::max(1u, num_instances) : num_indices;
        if (elem_count < 3u) {
            return;
        }
        const bool swizzle_col_zyxw =
            a_col != nullptr && a_col->format != vk::Format::eB8G8R8A8Unorm;
        // Group consecutive quad vertices (6 indices = 1 indexed quad; 4 verts = non-indexed strip/quad).
        const u32 quad_stride = (is_indexed && (elem_count % 6u) == 0u) ? 6u : 4u;
        const u32 num_quads = std::max(1u, elem_count / quad_stride);
        const u32 q_step = (num_quads > 96u) ? (num_quads / 64u) : 1u;

        std::vector<RawVfxGlow> local;
        local.reserve(std::min<u32>(num_quads / q_step + 1u, 64u));

        for (u32 q = 0u; q < num_quads; q += q_step) {
            const u32 base_i = q * quad_stride;
            float min_x = 1e9f, max_x = -1e9f;
            float min_y = 1e9f, max_y = -1e9f;
            float min_z = 1e9f, max_z = -1e9f;
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;
            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
            u32 v_cnt = 0u, c_cnt = 0u;
            const u32 end_i = std::min(base_i + quad_stride, elem_count);
            for (u32 i = base_i; i < end_i; ++i) {
                u32 vi = 0u;
                if (!resolve_vertex_idx(i, primary_is_inst, vi)) continue;
                float p[4];
                if (!read_attr(a_pos, vi, p)) continue;
                if (!IsFiniteVec3(p[0], p[1], p[2])) continue;
                if (std::abs(p[0]) < 1e-4f && std::abs(p[1]) < 1e-4f && std::abs(p[2]) < 1e-4f) {
                    continue;
                }
                sx += p[0]; sy += p[1]; sz += p[2];
                min_x = std::min(min_x, p[0]); max_x = std::max(max_x, p[0]);
                min_y = std::min(min_y, p[1]); max_y = std::max(max_y, p[1]);
                min_z = std::min(min_z, p[2]); max_z = std::max(max_z, p[2]);
                ++v_cnt;
                if (a_col) {
                    float col[4];
                    if (read_attr(a_col, vi, col)) {
                        if (swizzle_col_zyxw) std::swap(col[0], col[2]);
                        sr += std::max(0.0f, col[0]);
                        sg += std::max(0.0f, col[1]);
                        sb += std::max(0.0f, col[2]);
                        sa += std::max(0.0f, col[3]);
                        ++c_cnt;
                    }
                }
            }
            if (v_cnt < 3u) continue;
            const float dx = max_x - min_x;
            const float dy = max_y - min_y;
            const float dz = max_z - min_z;
            const float ext = std::max({dx, dy, dz});
            // Reject degenerate point quads & giant full-area ambient mist/sky sheets (> 2.4 m).
            if (!(ext >= 0.015f) || ext > 2.40f) continue;

            float cr = 1.0f, cg = 0.72f, cb = 0.32f, energy = 1.0f;
            if (c_cnt > 0u) {
                const float inv_c = 1.0f / static_cast<float>(c_cnt);
                const float ar = sr * inv_c;
                const float ag = sg * inv_c;
                const float ab = sb * inv_c;
                const float aa = sa * inv_c;
                const float max_c = std::max({ar, ag, ab});
                if (max_c < 0.05f || aa < 0.025f) continue;
                cr = std::clamp(ar / max_c, 0.02f, 1.0f);
                cg = std::clamp(ag / max_c, 0.02f, 1.0f);
                cb = std::clamp(ab / max_c, 0.02f, 1.0f);
                energy = std::clamp(max_c * aa, 0.08f, 3.5f);
            }
            const float inv_v = 1.0f / static_cast<float>(v_cnt);
            local.push_back(RawVfxGlow{
                sx * inv_v, sy * inv_v, sz * inv_v,
                std::clamp(ext * 0.45f, 0.03f, 0.40f),
                cr, cg, cb, energy,
            });
        }
        if (!local.empty()) {
            std::scoped_lock lk{stage_mu_};
            if (stage_vfx_glow_.size() < 2048u) {
                const size_t take = std::min(2048u - stage_vfx_glow_.size(), local.size());
                stage_vfx_glow_.insert(stage_vfx_glow_.end(), local.begin(), local.begin() + take);
            }
        }
        return;
    }

    // Case 1C: 2-MRT bloom-emitting tessellated VFX (`VS=0x4cd21a0f/0x4dde1a10`, `PS=0x44a82ffb`):
    // captures glowing headstone wisps, altar glows, Bath Messenger particles & magic effects.
    if (is_vfx_tess) {
        const u32 elem_count = primary_is_inst ? std::max(1u, num_instances) : num_indices;
        if (elem_count == 0u) return;
        const u32 step = (elem_count > 128u) ? (elem_count / 64u) : 1u;
        const bool swizzle_col_zyxw =
            a_col != nullptr && a_col->format != vk::Format::eB8G8R8A8Unorm;
        std::vector<RawVfxGlow> local;
        local.reserve(std::min<u32>(elem_count / step + 1u, 64u));
        for (u32 i = 0u; i < elem_count; i += step) {
            u32 vi = 0u;
            if (!resolve_vertex_idx(i, primary_is_inst, vi)) continue;
            float m0[4], m1[4], m2[4];
            if (!read_attr(a_m0, vi, m0) || !read_attr(a_m1, vi, m1) || !read_attr(a_m2, vi, m2)) {
                continue;
            }
            const float wx = m0[3], wy = m1[3], wz = m2[3];
            if (!IsFiniteVec3(wx, wy, wz)) continue;
            if (std::abs(wx) < 1e-4f && std::abs(wy) < 1e-4f && std::abs(wz) < 1e-4f) continue;
            const float sx = std::sqrt(m0[0] * m0[0] + m1[0] * m1[0] + m2[0] * m2[0]);
            const float sy = std::sqrt(m0[1] * m0[1] + m1[1] * m1[1] + m2[1] * m2[1]);
            if (!std::isfinite(sx) || !std::isfinite(sy) || sx < 0.02f || sy < 0.02f ||
                sx > 2.4f || sy > 2.6f) {
                continue;
            }
            float cr = 1.0f, cg = 0.72f, cb = 0.35f, energy = 1.0f;
            if (a_col) {
                float col[4];
                if (read_attr(a_col, vi, col)) {
                    if (swizzle_col_zyxw) std::swap(col[0], col[2]);
                    const float max_c = std::max({col[0], col[1], col[2]});
                    if (max_c < 0.05f || col[3] < 0.025f) continue;
                    cr = std::clamp(col[0] / max_c, 0.02f, 1.0f);
                    cg = std::clamp(col[1] / max_c, 0.02f, 1.0f);
                    cb = std::clamp(col[2] / max_c, 0.02f, 1.0f);
                    energy = std::clamp(max_c * col[3], 0.08f, 3.5f);
                }
            }
            local.push_back(RawVfxGlow{
                wx, wy, wz,
                std::clamp(std::max(sx, sy) * 0.45f, 0.03f, 0.38f),
                cr, cg, cb, energy,
            });
        }
        if (!local.empty()) {
            std::scoped_lock lk{stage_mu_};
            if (stage_vfx_glow_.size() < 2048u) {
                const size_t take = std::min(2048u - stage_vfx_glow_.size(), local.size());
                stage_vfx_glow_.insert(stage_vfx_glow_.end(), local.begin(), local.begin() + take);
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
        float col_r = 1.0f, col_g = 0.38f, col_b = 0.07f;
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
                if (strongly_warm && max_c > 1e-4f) {
                    col_r = std::clamp(col[0] / max_c, 0.2f, 1.0f);
                    col_g = std::clamp(col[1] / max_c, 0.04f, 0.85f);
                    col_b = std::clamp(col[2] / max_c, 0.01f, 0.45f);
                }
            }
        }

        const float half_w = std::clamp(sx * 0.5f, 0.04f, 2.4f);
        const float half_h = std::clamp(sy * 0.5f, 0.04f, 3.4f);
        const bool is_large_core = (std::max(sx, sy) >= 0.48f);
        local.push_back(RawParticle{wx, wy, wz, half_w, half_h, energy, col_r, col_g, col_b,
                                    is_large_core, strongly_warm});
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

void FireHeatHazeTracker::UpdateTrackingLocked() noexcept {
    constexpr u64 kScanIntervalNs = 16'000'000ULL; // ~60 Hz vertex-buffer scan cadence
    const u64 now_ns = SteadyNowNs();
    const bool did_scan = scan_this_frame_.exchange(false, std::memory_order_relaxed);
    std::vector<RawParticle> raw;
    std::vector<VanillaHazeCenter> vanilla;
    std::vector<RawVfxGlow> raw_vfx;
    std::vector<WarmFireLight> warm_lights;
    bool has_warm_lights = false;
    if (did_scan) {
        {
            std::scoped_lock lk{stage_mu_};
            raw.swap(stage_particles_);
            vanilla.swap(stage_vanilla_);
            raw_vfx.swap(stage_vfx_glow_);
        }
        {
            std::scoped_lock lk{lights_mu_};
            warm_lights = warm_lights_;
            has_warm_lights = has_warm_lights_snapshot_;
        }
    }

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

        // Track live vanilla GXFfxdistortionBump torches (e.g., Hunter's Torch) cleanly across frames.
        for (auto& tt : tracked_torches_) {
            tt.matched_this_frame = false;
        }
        const float smooth_torch = 1.0f - std::exp(-dt_sec / 0.06f);
        for (const auto& vh : vanilla) {
            int best_tt = -1;
            float best_d2 = 0.85f * 0.85f;
            for (int i = 0; i < static_cast<int>(tracked_torches_.size()); ++i) {
                if (tracked_torches_[i].matched_this_frame) continue;
                const float dx = vh.x - tracked_torches_[i].pos[0];
                const float dy = vh.y - tracked_torches_[i].pos[1];
                const float dz = vh.z - tracked_torches_[i].pos[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < best_d2) {
                    best_d2 = d2;
                    best_tt = i;
                }
            }
            if (best_tt >= 0) {
                auto& tt = tracked_torches_[best_tt];
                tt.matched_this_frame = true;
                tt.missing_sec = 0.0f;
                tt.fade = std::min(1.0f, tt.fade + dt_sec / 0.06f);
                tt.pos[0] += (vh.x - tt.pos[0]) * smooth_torch;
                tt.pos[1] += (vh.y - tt.pos[1]) * smooth_torch;
                tt.pos[2] += (vh.z - tt.pos[2]) * smooth_torch;
            } else if (tracked_torches_.size() < 16u) {
                TrackedTorch nt{};
                nt.pos = {vh.x, vh.y, vh.z};
                nt.fade = 1.0f;
                nt.missing_sec = 0.0f;
                nt.matched_this_frame = true;
                tracked_torches_.push_back(nt);
            }
        }
        for (auto& tt : tracked_torches_) {
            if (!tt.matched_this_frame) {
                tt.missing_sec += dt_sec;
                tt.fade = std::max(0.0f, tt.fade - dt_sec / 0.16f);
            }
        }
        tracked_torches_.erase(
            std::remove_if(tracked_torches_.begin(), tracked_torches_.end(),
                           [](const TrackedTorch& tt) {
                               return !tt.matched_this_frame && tt.missing_sec > 0.20f;
                           }),
            tracked_torches_.end());

        if (!raw.empty() || !tracked_.empty()) {
            // 1. Cluster raw flame particles into coherent 3D world fire columns.
            struct Cluster {
                float sum_x = 0.0f, sum_y = 0.0f, sum_z = 0.0f;
                float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f;
                float sum_energy = 0.0f;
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
                c.sum_r += p.col_r;
                c.sum_g += p.col_g;
                c.sum_b += p.col_b;
                c.sum_energy += p.energy;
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
                const float avg_r = c.sum_r * inv;
                const float avg_g = c.sum_g * inv;
                const float avg_b = c.sum_b * inv;
                const float avg_energy = std::clamp(c.sum_energy * inv, 0.25f, 3.0f);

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
                    t.color_rgb[0] += (avg_r - t.color_rgb[0]) * smooth_dim;
                    t.color_rgb[1] += (avg_g - t.color_rgb[1]) * smooth_dim;
                    t.color_rgb[2] += (avg_b - t.color_rgb[2]) * smooth_dim;
                    t.energy += (avg_energy - t.energy) * smooth_dim;
                    t.max_size = std::max(
                        t.max_size * (1.0f - smooth_dim) + c.max_size * smooth_dim,
                        c.max_size * 0.7f);
                    t.is_large_core = t.is_large_core || c.is_large_core;
                    const float adx = t.base_pos[0] - t.anchor_pos[0];
                    const float ady = t.base_pos[1] - t.anchor_pos[1];
                    const float adz = t.base_pos[2] - t.anchor_pos[2];
                    if (adx * adx + ady * ady + adz * adz <= 0.35f * 0.35f) {
                        t.stationary_sec += dt_sec;
                        if (t.stationary_sec >= 0.20f || t.seen_frames >= 5u) {
                            t.is_stationary = true;
                        }
                    } else {
                        t.anchor_pos = t.base_pos;
                        t.stationary_sec = 0.0f;
                        t.is_stationary = false;
                    }
                    if (t.seen_frames >= 2u) {
                        t.fade = std::min(1.0f, t.fade + dt_sec / 0.16f);
                    }
                } else if (tracked_.size() < 128u) {
                    TrackedPlume nt{};
                    nt.id = next_id_++;
                    nt.base_pos = {cx, base_y, cz};
                    nt.anchor_pos = {cx, base_y, cz};
                    nt.radius_xz = rad_xz;
                    nt.height_y = raw_h;
                    nt.max_size = c.max_size;
                    nt.fade = 0.0f;
                    nt.vanilla_suppress = 1.0f;
                    nt.missing_sec = 0.0f;
                    nt.color_rgb[0] = avg_r;
                    nt.color_rgb[1] = avg_g;
                    nt.color_rgb[2] = avg_b;
                    nt.energy = avg_energy;
                    nt.seen_frames = 1u;
                    nt.is_large_core = c.is_large_core;
                    nt.matched_this_frame = true;
                    tracked_.push_back(nt);
                }
            }

            // 3. Frustum-aware off-screen persistence for confirmed stationary bonfires/braziers
            //    (keeps 360-degree lighting alive when Bloodborne's CPU frustum culler drops
            //    off-screen VFX draws; moving Molotovs/Fire Paper still fade immediately!).
            const bool rt_em_persist = s_rt_emissive_active_.load(std::memory_order_relaxed);
            for (auto& t : tracked_) {
                const float cy = t.base_pos[1] + 0.5f * t.height_y;
                if (!t.matched_this_frame) {
                    t.missing_sec += dt_sec;
                    const float d2_cam = DistSqToCamLocked(t.base_pos[0], cy, t.base_pos[2]);
                    if (d2_cam > 72.0f * 72.0f) {
                        t.fade = 0.0f;
                        t.missing_sec = 999.0f;
                    } else if (rt_em_persist && t.is_stationary && has_cam_frustum_) {
                        const bool in_front = IsClearlyInFrontAndCloseLocked(t.base_pos[0], cy, t.base_pos[2]);
                        const float hold_sec = in_front ? 1.50f : 120.0f;
                        if (t.missing_sec > hold_sec) {
                            t.fade = std::max(0.0f, t.fade - dt_sec / 0.55f);
                        }
                    } else if (t.missing_sec > 0.12f) {
                        t.fade = std::max(0.0f, t.fade - dt_sec / 0.35f);
                    }
                }
                bool near_vanilla = false;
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
                                          (!t.is_stationary && t.missing_sec > 1.2f) ||
                                          t.missing_sec > 125.0f;
                               }),
                tracked_.end());
        }

        // Track 2-MRT bloom-emitting VFX (candle flames, headstone warp auras, Bath Messenger
        // sparkles, lantern cores, spells) into tight 3D clusters when RT Emissive Pool is active.
        if (!raw_vfx.empty() || !tracked_vfx_glows_.empty()) {
            struct VfxCluster {
                float sx = 0.0f, sy = 0.0f, sz = 0.0f;
                float sr = 0.0f, sg = 0.0f, sb = 0.0f, se = 0.0f;
                float min_x = 1e9f, max_x = -1e9f;
                float min_y = 1e9f, max_y = -1e9f;
                float min_z = 1e9f, max_z = -1e9f;
                u32 count = 0u;
            };
            std::vector<VfxCluster> vclusters;
            vclusters.reserve(48u);
            for (const auto& p : raw_vfx) {
                int best = -1;
                float best_d2 = 1e9f;
                for (int i = 0; i < static_cast<int>(vclusters.size()); ++i) {
                    const auto& c = vclusters[i];
                    const float inv = 1.0f / static_cast<float>(c.count);
                    const float dx = p.x - c.sx * inv;
                    const float dy = p.y - c.sy * inv;
                    const float dz = p.z - c.sz * inv;
                    const float d2_xz = dx * dx + dz * dz;
                    // Stable candle clustering (<= 0.22 m XZ, <= 0.28 m Y): prevents twin sprites
                    // on the same candle/candelabra from splitting & merging across frames.
                    if (d2_xz <= 0.22f * 0.22f && std::abs(dy) <= 0.28f) {
                        const float score = d2_xz + 0.5f * dy * dy;
                        if (score < best_d2) {
                            best_d2 = score;
                            best = i;
                        }
                    }
                }
                if (best < 0) {
                    if (vclusters.size() >= 128u) continue;
                    best = static_cast<int>(vclusters.size());
                    vclusters.emplace_back();
                }
                auto& c = vclusters[best];
                c.sx += p.x; c.sy += p.y; c.sz += p.z;
                c.sr += p.r; c.sg += p.g; c.sb += p.b; c.se += p.energy;
                c.min_x = std::min(c.min_x, p.x - p.radius);
                c.max_x = std::max(c.max_x, p.x + p.radius);
                c.min_y = std::min(c.min_y, p.y - p.radius);
                c.max_y = std::max(c.max_y, p.y + p.radius);
                c.min_z = std::min(c.min_z, p.z - p.radius);
                c.max_z = std::max(c.max_z, p.z + p.radius);
                ++c.count;
            }

            for (auto& tv : tracked_vfx_glows_) {
                tv.matched_this_frame = false;
            }
            const float sm_pos = 1.0f - std::exp(-dt_sec / 0.18f);
            const float sm_dim = 1.0f - std::exp(-dt_sec / 0.24f);
            // Stationary candles: damp flipbook jitter, but stay responsive enough that gently
            // swinging chained lanterns (< 18 cm sway) never visibly lag behind their glass.
            const float sm_pos_locked = 1.0f - std::exp(-dt_sec / 1.5f);
            const float sm_dim_locked = 1.0f - std::exp(-dt_sec / 1.0f);
            for (const auto& c : vclusters) {
                const float inv = 1.0f / static_cast<float>(c.count);
                const float cx = c.sx * inv;
                const float cy = c.sy * inv;
                const float cz = c.sz * inv;
                const float rad = std::clamp(
                    0.24f * std::max(c.max_x - c.min_x, c.max_z - c.min_z), 0.025f, 0.075f);
                const float hh = std::clamp(0.18f * (c.max_y - c.min_y), 0.012f, 0.065f);
                const float cr = c.sr * inv;
                const float cg = c.sg * inv;
                const float cb = c.sb * inv;
                const float en = std::clamp(c.se * inv * std::min(2.2f, 0.85f + 0.12f * c.count),
                                            0.25f, 3.5f);

                int best_tv = -1;
                float best_d2 = 0.28f * 0.28f;
                for (int i = 0; i < static_cast<int>(tracked_vfx_glows_.size()); ++i) {
                    if (tracked_vfx_glows_[i].matched_this_frame) continue;
                    const float dx = cx - tracked_vfx_glows_[i].pos[0];
                    const float dy = cy - tracked_vfx_glows_[i].pos[1];
                    const float dz = cz - tracked_vfx_glows_[i].pos[2];
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < best_d2) {
                        best_d2 = d2;
                        best_tv = i;
                    }
                }
                if (best_tv >= 0) {
                    auto& tv = tracked_vfx_glows_[best_tv];
                    tv.matched_this_frame = true;
                    tv.missing_sec = 0.0f;
                    ++tv.seen_frames;
                    // Once confirmed stationary (urn candles / candelabras), heavily damp flipbook
                    // centroid & energy jitter so candle shadows never shimmer or crawl at 3-5 Hz!
                    const float sp = tv.is_stationary ? sm_pos_locked : sm_pos;
                    const float sd = tv.is_stationary ? sm_dim_locked : sm_dim;
                    tv.pos[0] += (cx - tv.pos[0]) * sp;
                    tv.pos[1] += (cy - tv.pos[1]) * sp;
                    tv.pos[2] += (cz - tv.pos[2]) * sp;
                    tv.radius += (rad - tv.radius) * sd;
                    tv.half_h += (hh - tv.half_h) * sd;
                    tv.color_rgb[0] += (cr - tv.color_rgb[0]) * sd;
                    tv.color_rgb[1] += (cg - tv.color_rgb[1]) * sd;
                    tv.color_rgb[2] += (cb - tv.color_rgb[2]) * sd;
                    tv.energy += (en - tv.energy) * sd;
                    const float adx = tv.pos[0] - tv.anchor_pos[0];
                    const float ady = tv.pos[1] - tv.anchor_pos[1];
                    const float adz = tv.pos[2] - tv.anchor_pos[2];
                    if (adx * adx + ady * ady + adz * adz <= 0.18f * 0.18f) {
                        tv.stationary_sec += dt_sec;
                        if (tv.stationary_sec >= 0.20f || tv.seen_frames >= 5u) {
                            tv.is_stationary = true;
                        }
                    } else {
                        tv.anchor_pos = tv.pos;
                        tv.stationary_sec = 0.0f;
                        tv.is_stationary = false;
                    }
                    if (tv.seen_frames >= 2u) {
                        tv.fade = std::min(1.0f, tv.fade + dt_sec / 0.12f);
                    }
                } else {
                    TrackedVfxGlow nt{};
                    nt.pos = {cx, cy, cz};
                    nt.anchor_pos = {cx, cy, cz};
                    nt.radius = rad;
                    nt.half_h = hh;
                    nt.color_rgb[0] = cr;
                    nt.color_rgb[1] = cg;
                    nt.color_rgb[2] = cb;
                    nt.energy = en;
                    nt.fade = 0.5f;
                    nt.seen_frames = 1u;
                    nt.matched_this_frame = true;
                    if (tracked_vfx_glows_.size() < 256u) {
                        tracked_vfx_glows_.push_back(nt);
                    } else if (has_cam_frustum_) {
                        // Evict the farthest unmatched off-screen entry so new nearby candles
                        // always enter the cache during long continuous walks.
                        int evict_i = -1;
                        float evict_d2 = DistSqToCamLocked(cx, cy, cz);
                        for (int i = 0; i < static_cast<int>(tracked_vfx_glows_.size()); ++i) {
                            const auto& old = tracked_vfx_glows_[i];
                            if (old.matched_this_frame) continue;
                            const float od2 = DistSqToCamLocked(old.pos[0], old.pos[1], old.pos[2]);
                            if (od2 > evict_d2) {
                                evict_d2 = od2;
                                evict_i = i;
                            }
                        }
                        if (evict_i >= 0) {
                            tracked_vfx_glows_[evict_i] = nt;
                        }
                    }
                }
            }
            for (auto& tv : tracked_vfx_glows_) {
                if (!tv.matched_this_frame) {
                    tv.missing_sec += dt_sec;
                    const float d2_cam = DistSqToCamLocked(tv.pos[0], tv.pos[1], tv.pos[2]);
                    if (d2_cam > 72.0f * 72.0f) {
                        tv.fade = 0.0f;
                        tv.missing_sec = 999.0f;
                    } else if (tv.is_stationary && has_cam_frustum_) {
                        // Confirmed stationary candle/candelabra: stay 100% lit off-screen or
                        // behind the camera (`120 s`), and only expire if squarely in front of
                        // camera (< 14 m) and missing for > 1.5 s (e.g. loot pickup / smashed prop).
                        const bool in_front =
                            IsClearlyInFrontAndCloseLocked(tv.pos[0], tv.pos[1], tv.pos[2]);
                        const float hold_sec = in_front ? 1.50f : 120.0f;
                        if (tv.missing_sec > hold_sec) {
                            tv.fade = std::max(0.0f, tv.fade - dt_sec / 0.45f);
                        }
                    } else if (tv.missing_sec > 0.10f) {
                        tv.fade = std::max(0.0f, tv.fade - dt_sec / 0.25f);
                    }
                }
            }
            tracked_vfx_glows_.erase(
                std::remove_if(tracked_vfx_glows_.begin(), tracked_vfx_glows_.end(),
                               [](const TrackedVfxGlow& tv) {
                                   return (!tv.matched_this_frame && tv.fade <= 0.001f &&
                                           tv.missing_sec > 0.12f) ||
                                          (!tv.is_stationary && tv.missing_sec > 0.8f) ||
                                          tv.missing_sec > 125.0f;
                               }),
                tracked_vfx_glows_.end());
        }
    }

    bool any_unconfirmed = false;
    for (const auto& t : tracked_) {
        if (t.seen_frames < 2u) {
            any_unconfirmed = true;
            break;
        }
    }
    const u64 since_scan_ns =
        (last_ns_ != 0u && now_ns >= last_ns_) ? (now_ns - last_ns_) : kScanIntervalNs;
    const bool scan_next = (tracked_.empty() && tracked_vfx_glows_.empty()) || any_unconfirmed ||
                           (since_scan_ns + frame_dt_ns >= kScanIntervalNs);
    scan_this_frame_.store(scan_next, std::memory_order_relaxed);
}

u32 FireHeatHazeTracker::BuildRenderPlumes(
    const std::array<float, 12>& view_row, const std::array<float, 4>& proj,
    std::array<GpuFireHeatPlume, kMaxPlumes>& out_plumes) noexcept {
    std::scoped_lock tlk{track_mu_};
    UpdateTrackingLocked();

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

u32 FireHeatHazeTracker::SnapshotEmissiveLights(const float (&cam_eye)[3], float max_dist_m,
                                                std::vector<EmissiveFireEmitter>& out,
                                                u32 max_count) noexcept {
    out.clear();
    if (max_count == 0u || !(max_dist_m > 0.0f)) {
        return 0u;
    }

    std::scoped_lock tlk{track_mu_};
    UpdateTrackingLocked();

    struct RankedEmitter {
        float dist_sq;
        EmissiveFireEmitter em;
    };
    std::vector<RankedEmitter> ranked;
    ranked.reserve(tracked_.size() + tracked_torches_.size());
    const float max_dist_sq = max_dist_m * max_dist_m;

    // 1. Live tracked 3D fire plumes (bonfires, Hunter's Dream burning workshop, braziers,
    //    Molotovs, Fire Paper) — note: DO NOT apply `vanilla_suppress` here (unlike heat-haze
    //    distortion, emissive fire lighting stays active even near torches; torches themselves
    //    are emitted cleanly below and deduplicated against overlapping plumes).
    for (const auto& t : tracked_) {
        if (t.fade <= 0.02f) {
            continue;
        }
        const float cx = t.base_pos[0];
        const float cy = t.base_pos[1] + 0.40f * std::max(t.height_y, 0.25f);
        const float cz = t.base_pos[2];
        const float dx = cx - cam_eye[0];
        const float dy = cy - cam_eye[1];
        const float dz = cz - cam_eye[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > max_dist_sq) {
            continue;
        }
        const bool big = t.is_large_core || t.height_y >= 0.85f || t.radius_xz >= 0.55f;
        // Keep fire emitter core compact (`<= 0.32 m`) so exterior burning-wall flames (e.g.
        // Hunter's Dream workshop) stay inside the real flame core and minimize thin-wall bleed.
        const float rad = std::clamp(t.radius_xz * 0.28f, 0.08f, 0.32f);
        const float half_h = std::clamp(t.height_y * 0.30f, 0.07f, 1.05f);
        const float intensity = (big ? 9.5f : 6.0f) * t.fade * std::clamp(t.energy, 0.4f, 1.8f);
        EmissiveFireEmitter em{};
        em.center[0] = cx;
        em.center[1] = cy;
        em.center[2] = cz;
        em.radius = rad;
        em.half_height = half_h;
        em.radiance[0] = t.color_rgb[0] * intensity;
        em.radiance[1] = t.color_rgb[1] * intensity;
        em.radiance[2] = t.color_rgb[2] * intensity;
        em.kind = 1u; // kRtEmissiveSourceFirePlume
        ranked.push_back(RankedEmitter{d2, em});
    }

    // 2. Live vanilla distortion torches (e.g., Hunter's Torch held in hand).
    for (const auto& tt : tracked_torches_) {
        if (tt.fade <= 0.02f) {
            continue;
        }
        const float dx = tt.pos[0] - cam_eye[0];
        const float dy = tt.pos[1] - cam_eye[1];
        const float dz = tt.pos[2] - cam_eye[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > max_dist_sq) {
            continue;
        }
        EmissiveFireEmitter em{};
        em.center[0] = tt.pos[0];
        em.center[1] = tt.pos[1];
        em.center[2] = tt.pos[2];
        em.radius = 0.14f;
        em.half_height = 0.12f;
        const float intensity = 8.5f * tt.fade;
        em.radiance[0] = 1.0f * intensity;
        em.radiance[1] = 0.44f * intensity;
        em.radiance[2] = 0.10f * intensity;
        em.kind = 2u; // kRtEmissiveSourceTorch
        ranked.push_back(RankedEmitter{d2, em});
    }

    // 3. 2-MRT bloom-emitting VFX (altar/gravestone candle flames, headstone warp auras,
    //    Bath Messenger glow, lantern cores, spells).
    for (const auto& tv : tracked_vfx_glows_) {
        if (tv.fade <= 0.02f) {
            continue;
        }
        const float dx = tv.pos[0] - cam_eye[0];
        const float dy = tv.pos[1] - cam_eye[1];
        const float dz = tv.pos[2] - cam_eye[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > max_dist_sq) {
            continue;
        }
        // Skip tiny duplicate embers sitting directly inside an already-tracked bonfire plume core.
        bool inside_fire = false;
        for (const auto& t : tracked_) {
            if (t.fade <= 0.05f) continue;
            const float fdx = tv.pos[0] - t.base_pos[0];
            const float fdy = tv.pos[1] - (t.base_pos[1] + 0.40f * std::max(t.height_y, 0.25f));
            const float fdz = tv.pos[2] - t.base_pos[2];
            if (fdx * fdx + fdz * fdz <= 0.55f * 0.55f && std::abs(fdy) <= 0.90f) {
                inside_fire = true;
                break;
            }
        }
        if (inside_fire) {
            continue;
        }
        const float intensity = 4.2f * tv.fade * std::clamp(tv.energy, 0.35f, 2.5f);
        EmissiveFireEmitter em{};
        em.center[0] = tv.pos[0];
        em.center[1] = tv.pos[1];
        em.center[2] = tv.pos[2];
        em.radius = std::clamp(tv.radius, 0.03f, 0.11f);
        em.half_height = std::clamp(tv.half_h, 0.015f, 0.09f);
        em.radiance[0] = tv.color_rgb[0] * intensity;
        em.radiance[1] = tv.color_rgb[1] * intensity;
        em.radiance[2] = tv.color_rgb[2] * intensity;
        em.kind = 3u; // kRtEmissiveSourceVfxGlow
        ranked.push_back(RankedEmitter{d2, em});
    }

    if (ranked.empty()) {
        return 0u;
    }
    if (ranked.size() > max_count) {
        std::nth_element(ranked.begin(), ranked.begin() + max_count, ranked.end(),
                         [](const RankedEmitter& a, const RankedEmitter& b) {
                             return a.dist_sq < b.dist_sq;
                         });
        ranked.resize(max_count);
    }
    out.reserve(ranked.size());
    for (const auto& r : ranked) {
        out.push_back(r.em);
    }
    return static_cast<u32>(out.size());
}

} // namespace Vulkan
