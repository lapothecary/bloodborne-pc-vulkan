// SPDX-License-Identifier: GPL-2.0-or-later
// True 3D depth-guarded rising thermal convection heat haze above bonfires and world fires.
// Instanced camera-aligned cylindrical billboard rising along true world +Y.
#version 460

struct HeatPlume {
    vec4 base_radius;    // xyz = world base center, w = horizontal half-width (meters)
    vec4 height_params;  // x = height (meters), y = strength, z = speed_mult, w = seed
};

layout(set = 0, binding = 0, std140) uniform FireHeatHazeUbo {
    vec4 view_row[3];     // 3x4 row-major world->view (864B scene CB +8)
    vec4 inv_view_row[3]; // 3x4 row-major view->world (864B scene CB +180)
    vec4 proj;            // (x_scale, y_scale (+y down), z_scale, z_offset)
    vec4 screen_time;     // xy = hdr extent (px), z = monotonic time (s), w = global strength
    HeatPlume plumes[32];
} ubo;

layout(location = 0) out vec2 out_local_uv;   // x in [-1, 1], y in [0, 1]
layout(location = 1) out float out_plume_z;   // linear view-space depth (meters)
layout(location = 2) flat out vec4 out_meta;  // x=strength, y=speed_mult, z=seed, w=plume_radius
layout(location = 3) flat out float out_height;

const vec2 kQuadCorner[6] = vec2[6](
    vec2(-1.0, 0.0), vec2( 1.0, 0.0), vec2( 1.0, 1.0),
    vec2(-1.0, 0.0), vec2( 1.0, 1.0), vec2(-1.0, 1.0)
);

void main() {
    const HeatPlume p = ubo.plumes[gl_InstanceIndex];
    const vec3 base_pos = p.base_radius.xyz;
    const float radius = p.base_radius.w;
    const float height = p.height_params.x;

    const vec3 cam_pos = vec3(ubo.inv_view_row[0].w, ubo.inv_view_row[1].w, ubo.inv_view_row[2].w);
    const vec3 cam_right = normalize(vec3(ubo.inv_view_row[0].x, ubo.inv_view_row[1].x, ubo.inv_view_row[2].x));
    const vec3 cam_up    = normalize(vec3(ubo.inv_view_row[0].y, ubo.inv_view_row[1].y, ubo.inv_view_row[2].y));

    const vec3 center = base_pos + vec3(0.0, 0.48 * height, 0.0);
    const float center_vz = dot(ubo.view_row[2], vec4(center, 1.0));
    if (center_vz < 0.25) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        out_local_uv = vec2(0.0);
        out_plume_z = 0.0;
        out_meta = vec4(0.0);
        out_height = 1.0;
        return;
    }

    const vec3 to_cam = normalize(cam_pos - center);
    const vec3 world_up = vec3(0.0, 1.0, 0.0);
    const vec3 horiz_to_cam = vec3(to_cam.x, 0.0, to_cam.z);
    const float horiz_len = length(horiz_to_cam);

    // Cylindrical around world +Y normally; smoothly tilt toward camera plane when looking steeply
    // straight down from a bridge/balcony so the thermal shimmer never collapses to a flat line.
    const float steep = smoothstep(0.68, 0.96, abs(to_cam.y));
    const vec3 cyl_right = (horiz_len > 0.04) ? normalize(cross(world_up, horiz_to_cam)) : cam_right;
    const vec3 right_dir = normalize(mix(cyl_right, cam_right, steep));
    const vec3 up_dir = normalize(mix(world_up, (dot(cam_up, world_up) >= 0.0) ? cam_up : -cam_up, steep * 0.75));

    const vec2 corner = kQuadCorner[gl_VertexIndex];
    // Anchor slightly inside the upper flame body (-0.08 * height) and rise continuously along +Y.
    const float y_m = (corner.y * 1.08 - 0.08) * height;
    const vec3 world_pos = base_pos + right_dir * (corner.x * radius) + up_dir * y_m;

    const vec3 v = vec3(
        dot(ubo.view_row[0], vec4(world_pos, 1.0)),
        dot(ubo.view_row[1], vec4(world_pos, 1.0)),
        max(dot(ubo.view_row[2], vec4(world_pos, 1.0)), 0.12)
    );

    // Exact Bloodborne clip space (matches camera_motion.comp: clip.w = v.z, clip.z = proj.z*v.z + proj.w).
    gl_Position = vec4(
        v.x * ubo.proj.x,
        v.y * ubo.proj.y,
        v.z * ubo.proj.z + ubo.proj.w,
        v.z
    );

    out_local_uv = corner;
    out_plume_z = v.z;
    out_meta = vec4(p.height_params.y * ubo.screen_time.w, p.height_params.z, p.height_params.w, radius);
    out_height = height;
}
