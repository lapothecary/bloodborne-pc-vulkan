// SPDX-License-Identifier: GPL-2.0-or-later
// bbport shader translator: the fetch shader a vertex shader calls (S_SWAPPC_B64) to load its
// vertex attributes. Its loads are parsed back into the attribute list (V# location, destination
// VGPRs, instancing, typed format), which become vertex input attributes on the host.
#pragma once

#include <cstdlib>
#include <optional>
#include <boost/container/static_vector.hpp>

#include "common/types.h"
#include "shader/info.h"

namespace Serialization {
struct Archive;
}

namespace Shader::Gcn {

struct VertexAttribute {
    /// The index VGPR the load uses: v0 is the vertex index, v1/v2 the instance index over step
    /// rate 0/1, v3 the plain instance index.
    enum InstanceIdType : u8 {
        None = 0,
        OverStepRate0 = 1,
        OverStepRate1 = 2,
        Plain = 3,
    };

    u8 semantic;      ///< input attribute index (in load order)
    u8 dest_vgpr;     ///< first VGPR loaded
    u8 num_elements;  ///< components loaded
    u8 sgpr_base;     ///< the user data SGPR pair holding the V# table pointer
    u8 dword_offset;  ///< the V#'s dword offset in that table
    u8 instance_data; ///< InstanceIdType
    u8 inst_offset;   ///< the load's byte offset
    u8 data_format{}; ///< typed loads (TBUFFER): the instruction's format
    u8 num_format{};

    InstanceIdType GetStepRate() const {
        return static_cast<InstanceIdType>(instance_data);
    }

    /// The attribute's V#, with the load's offset and typed format applied.
    constexpr ::Gcn::Buffer GetSharpDirect(std::span<const u32> ud) const noexcept {
        auto buffer = Shader::Info::ReadUdRegDirect<::Gcn::Buffer>(ud, sgpr_base, dword_offset);
        buffer.base_address += inst_offset;
        if (data_format) {
            buffer.data_format = data_format;
            buffer.num_format = num_format;
        }
        return buffer;
    }

    constexpr ::Gcn::Buffer GetSharp(const Shader::Info& info) const noexcept {
        return GetSharpDirect(info.UserData());
    }

    bool operator==(const VertexAttribute& other) const {
        return semantic == other.semantic && dest_vgpr == other.dest_vgpr &&
               num_elements == other.num_elements && sgpr_base == other.sgpr_base &&
               dword_offset == other.dword_offset && instance_data == other.instance_data;
    }
};

struct FetchShaderData {
    static constexpr size_t MaxAttributes = 32;
    u32 size = 0; ///< code bytes up to and including S_SETPC_B64
    boost::container::static_vector<VertexAttribute, MaxAttributes> attributes;
    s8 vertex_offset_sgpr = -1;   ///< SGPR the fetch shader adds to v0 (base vertex), or -1
    s8 instance_offset_sgpr = -1; ///< SGPR added to v3 (base instance), or -1

    bool operator==(const FetchShaderData& other) const {
        return attributes == other.attributes && vertex_offset_sgpr == other.vertex_offset_sgpr &&
               instance_offset_sgpr == other.instance_offset_sgpr;
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& buffer);
};

/// Offline recipe pre-bake replay: if set, ParseFetchShader returns this exact FetchShaderData
/// without dereferencing a guest fetch-shader address.
inline thread_local const FetchShaderData* fetch_shader_replay = nullptr;

/// The fetch shader's code (its address is in the user data SGPR pair at `sgpr_base`).
const u32* GetFetchShaderCode(const Info& info, u32 sgpr_base);

/// Zero-copy thread-local cached fetch shader parse (valid until next call on same thread).
const FetchShaderData* ParseFetchShaderCached(const Shader::Info& info);

std::optional<FetchShaderData> ParseFetchShader(const Shader::Info& info);

/// A V# without records (zeroed or empty) reads as zero through a valid float4 input instead of
/// sending VK_FORMAT_UNDEFINED to Vulkan (which triggers NVIDIA WriteInvalid at 0x0 device loss).
/// Set BB_NULL_VERTEX_INPUT=0 to keep the raw descriptor fields.
inline bool IsNullVertexInput(const ::Gcn::Buffer& sharp, bool enabled) noexcept {
    return enabled && !sharp;
}

inline bool IsNullVertexInput(const ::Gcn::Buffer& sharp) noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_NULL_VERTEX_INPUT");
        return !value || value[0] != '0';
    }();
    return IsNullVertexInput(sharp, enabled);
}

struct VertexInputFormat {
    ::Gcn::DataFormat data_format;
    ::Gcn::NumberFormat num_format;
    u32 stride;
};

/// Host vertex input format of an attribute: a null V# fetches float4 zeros from no buffer.
inline VertexInputFormat GetVertexInputFormat(const ::Gcn::Buffer& sharp, bool is_null) noexcept {
    if (is_null) {
        return {::Gcn::DataFormat::Format32_32_32_32, ::Gcn::NumberFormat::Float, 0};
    }
    return {sharp.GetDataFmt(), sharp.GetNumberFmt(), sharp.GetStride()};
}

inline VertexInputFormat GetVertexInputFormat(const ::Gcn::Buffer& sharp) noexcept {
    return GetVertexInputFormat(sharp, IsNullVertexInput(sharp));
}

} // namespace Shader::Gcn
