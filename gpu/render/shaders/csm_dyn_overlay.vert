#version 460
// Zero-Copy Dual-Atlas CSM Dynamic Shadow Overlay — Fullscreen Triangle VS.
// Uses the exact same push_constant layout as vs_061fbbf6 / ps_f55643de so the
// companion overlay pipeline shares ps_f55643de's VkPipelineLayout with zero layout changes.
// buf_offsets2.x bit 8 encodes viewport y_flip (1 when viewport.height < 0).

layout(push_constant) uniform AuxData {
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 ud_regs0;
    uvec4 ud_regs1;
    uvec4 ud_regs2;
    uvec4 ud_regs3;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    uint motion_param;
    uint scene_size;
} push_data;

layout(location = 0) out vec4 out_attr0;
layout(location = 1) out vec4 out_attr1;

void main() {
    vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    uint y_flip = (push_data.buf_offsets2.x >> 8u) & 1u;
    float ny = (y_flip != 0u) ? (1.0 - uv.y * 2.0) : (uv.y * 2.0 - 1.0);
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, ny);
    // Un-jitter screen NDC for world/CSM reconstruction from jittered G-Buffer depth
    // (`push_data.xoffset/yoffset` carry `(-2*jx/W, ±2*jy/H)` while `uv` & `gl_Position` stay exact).
    out_attr0 = vec4(ndc + vec2(push_data.xoffset, push_data.yoffset), 0.0, 1.0);
    out_attr1 = vec4(uv, 0.0, 1.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
}
