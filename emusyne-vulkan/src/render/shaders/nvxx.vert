#version 450
#extension GL_EXT_spirv_intrinsics : require
#ifdef NVXX_STEREO
#extension GL_EXT_multiview : require
#endif

// IEEE arithmetic, not Metal's fast math: a pass drawn over another at LEQUAL, depth not written,
// must land on the depth the first left. With fast math the pipelines placed some of the same
// triangles' depth apart.

spirv_execution_mode(capabilities = [4466], 4461, 32); // SignedZeroInfNanPreserve, 32-bit floats

// The card rasterises the transform's positions as they are, x and y in pixels and z in depth units,
// and takes w only to make what it interpolates perspective-correct. So the position goes to the host
// as it is, w 1, or -1 behind the eye for the host to clip as before (a corner's scale moves no clip,
// its sign does), and the values go divided by w with 1/w, across the screen, for the fragment stage
// to divide back (nvxx.frag). Through w the host's divide put one depth an ulp apart at different w:
// Battlefront II's water lost its reflection in blotches, Shenmue II's clouds triangles.
layout(location=0) noperspective out vec4 v_diffuse;
layout(location=1) noperspective out vec4 v_specular;
layout(location=2) noperspective out vec4 v_fog;
layout(location=3) noperspective out vec4 v_tex0;
layout(location=4) noperspective out vec4 v_tex1;
layout(location=5) noperspective out vec4 v_tex2;
layout(location=6) noperspective out vec4 v_tex3;
layout(location=7) noperspective out float v_q;
// The colours a flat face takes, from its provoking vertex.
layout(location=8) flat out vec4 v_diffuse_flat;
layout(location=9) flat out vec4 v_specular_flat;
layout(location=10) noperspective out float v_line;
// How far a scaled target's corner on the first pixel's centre was moved to the edge (below), for the fragment
// stage's check of a draw that reads the pixel it draws.
layout(location=12) noperspective out vec2 v_snap;
#ifdef NVXX_W_PLANE
// The vertex's place on the screen (NDC) times w, and w, for the fragment stage's w-buffer depth (nvxx.frag pixel_w).
layout(location=11) out vec3 v_plane;
#endif

layout(push_constant) uniform Push {
    vec2 surface_size;
    uint state_index;
    float depth_scale;
    uint vertex_base;
    float depth_bias, clip_min, clip_max, depth_factor;
    uint flags;
    float point_size, line_width;
#ifdef NVXX_STEREO
    uint target_key;
    float eye_shift, convergence;
#endif
    layout(offset = 60) float depth_rcp; // 1 / depth_scale, rounded once
#ifdef NVXX_CYLINDER_WRAP
    // The draw's cylinder-wrapped coordinates, 4 bits a stage (s, t, r, q), and its first index.
    layout(offset = 72) uint wrap;
    uint wrap_first;
#endif
} pc;

layout(set=1,binding=6) readonly buffer Transformed { vec4 transformed[]; };
layout(set=1,binding=7) readonly buffer LineSegments { uvec2 segments[]; };
#ifdef NVXX_CYLINDER_WRAP
layout(set=1,binding=12) readonly buffer Indices { uint indices[]; };
#endif

void main() {
    v_snap = vec2(0.0);
    const bool widened = (pc.flags & 64u) != 0u;
    const uint corner = uint(gl_VertexIndex) % 6u;
    const uvec2 segment = widened ? segments[uint(gl_VertexIndex) / 6u] : uvec2(0u);
    const bool far_end = corner == 2u || corner == 4u || corner == 5u;
#ifdef NVXX_CYLINDER_WRAP
    // A triangle draw with cylinder-wrapped coordinates goes unindexed, each corner of each triangle its own vertex,
    // its record from the indices.
    const uint record = indices[gl_VertexIndex];
#else
    const uint record = widened ? (far_end ? segment.y : segment.x) : uint(gl_VertexIndex);
#endif
    const uint at = (pc.vertex_base + record) * 9u;
    // Kelvin positions are in surface pixels (x, y) and depth units (z), divided; w restores the
    // clip-space position so the interpolation stays perspective-correct.
    const vec4 p = transformed[at];
    // A w past the reciprocal's range keeps its sign at the range's end, where the hardware's
    // clamped reciprocal stops; an RHW of 0 makes it infinite.
    float w = abs(p.w) > 1e-20 ? sign(p.w) * min(abs(p.w), uintBitsToFloat(0x5f800000u)) : 1e-20;
    // The rasteriser takes positions on a 1/16-pixel grid, dropping the rest, toward 0 either side of
    // it; pixel centres sit at the half. Xbox Direct3D's viewport offset is its integer pixel + 0.53125
    // (half a step over the centre) so the drop rounds: an edge at 0.53125 lands on pixel 0's centre
    // and covers it.
    vec2 xy = trunc(p.xy * 16.0) / 16.0;
    // A four-sample view, SQUARE_OFFSET_4, takes each pixel's samples at its corner and half a
    // pixel on, where Xbox Direct3D puts them: its viewport offset there is the integer
    // pixel + 0.03125, not + 0.53125, so a sample lands where a one-sample view of the same memory
    // has that sample's pixel centre.
    if ((pc.flags & 16384u) != 0u) xy += 0.25;
    // An edge through the surface's first pixel centres, Direct3D's 0 there, covers that row or
    // column whole at the card's size, the centre being on it.
    if (widened) {
        // A line is as wide as SET_LINE_WIDTH across its minor axis, as Kelvin's aliased lines are:
        // its ends cut square, not capped.
        const vec2 other = transformed[(pc.vertex_base + (far_end ? segment.x : segment.y)) * 9u].xy;
        const bool x_major = abs(other.x - p.x) >= abs(other.y - p.y);
        if ((pc.flags & 32u) != 0u) {
            if (x_major && xy.x == 0.5) xy.x = 0.0;
            if (!x_major && xy.y == 0.5) xy.y = 0.0;
        }
        const float toward = corner == 0u || corner == 3u || corner == 5u ? -1.0 : 1.0;
        if ((pc.flags & 256u) != 0u) {
            // A smoothed line, SET_LINE_SMOOTH_ENABLE, covers a rectangle as wide as SET_LINE_WIDTH
            // about it, and each pixel by how much of it lies inside.
            const vec2 along = (far_end ? xy - other : other - xy);
            const vec2 across = dot(along, along) > 1e-12 ? normalize(vec2(-along.y, along.x)) : vec2(0.0, 1.0);
            const float reach = 0.5 * pc.line_width + 1.0;
            xy += across * (toward * reach);
            v_line = toward * reach;
        } else {
            const float side = toward * 0.5 * pc.line_width;
            xy += x_major ? vec2(0.0, side) : vec2(side, 0.0);
            v_line = 0.0;
        }
    } else if ((pc.flags & 32u) != 0u) {
        const vec2 before = xy;
        xy = mix(xy, vec2(0.0), equal(xy, vec2(0.5)));
        v_snap = xy - before;
    }
    if (!widened) v_line = 0.0;
    vec2 ndc = vec2(2.0 * xy.x / pc.surface_size.x - 1.0,
                    2.0 * xy.y / pc.surface_size.y - 1.0);
    // The rasteriser clips what lies in front of z = 0 or beyond the depth buffer's range, or, with
    // the clip range clamped, clamps it. A w-buffer's too: its depth is w, but z is still the near
    // and far planes.
    // The depth in the buffer's units over its whole range, rounded once: Vulkan lets a driver divide
    // to 2.5 ulps (a reciprocal times p.z), and in the top half of a 24-bit buffer one ulp is a whole
    // unit. The product's remainder, exact with a fused fma, corrects the quotient to the rounded one.
    precise float quotient = p.z * pc.depth_rcp;
    precise float remainder = fma(-quotient, pc.depth_scale, p.z);
    quotient = fma(remainder, pc.depth_rcp, quotient);
    float z = quotient + pc.depth_bias;
    // The clip range culls give or take a unit, and over the buffer's whole range the rasteriser's
    // clip stands for it: a depth within a unit past either end of the buffer lies on that end,
    // counted in the buffer's units.
    const float units = p.z + pc.depth_bias * pc.depth_scale;
    if (units > pc.depth_scale && units <= pc.depth_scale + 1.0) z = 1.0;
    else if (units < 0.0 && units >= -1.0) z = 0.0;
    float side = w < 0.0 ? -1.0 : 1.0;
    // A strip vertex behind the eye on the place of a corner in front of it, whose every triangle has no area in
    // the surface (two of its corners on one place: Counter-Terrorist Special Forces joins its text and HUD
    // strips so, w -2^127 beside +inf) shows nothing either way. Clipped with its own sign, its edge to that
    // corner would cross w = 0 at the clip-space origin, a point some GPUs draw out to the screen's edge: it is
    // drawn with w's sign positive, as that corner is. A join wholly behind the eye keeps its sign, as its twin
    // does. Only such a vertex reads its neighbours.
    if (side < 0.0 && (pc.flags & 131072u) != 0u) {
        const uint here = pc.vertex_base + record, end = uint(transformed.length()) / 9u;
        if (here >= 2u && here + 2u < end) {
            vec2 g[5];
            float gw[5];
            for (uint k = 0u; k < 5u; ++k) {
                const vec4 q = transformed[(here - 2u + k) * 9u];
                g[k] = trunc(q.xy * 16.0);
                gw[k] = q.w;
            }
            const bool first = g[0] == g[1] || g[0] == g[2] || g[1] == g[2];
            const bool middle = g[1] == g[2] || g[1] == g[3] || g[2] == g[3];
            const bool last = g[2] == g[3] || g[2] == g[4] || g[3] == g[4];
            bool ahead = false;
            for (uint k = 0u; k < 5u; ++k)
                ahead = ahead || (k != 2u && g[k] == g[2] && !(gw[k] < -1e-20));
            if (first && middle && last && ahead) side = 1.0;
        }
    }
    gl_Position = vec4(ndc, z, 1.0) * side;
#ifdef NVXX_STEREO
    if (gl_ViewIndex == 1 && pc.eye_shift != 0.0)
        gl_Position.x += side * pc.eye_shift * (w > 0.0 ? max(w - pc.convergence, -w) : w - pc.convergence) / w;
#endif
    const float q = 1.0 / w;
    v_q = q;
#ifdef NVXX_W_PLANE
    v_plane = vec3(gl_Position.xy / gl_Position.w * w, w);
#endif
    // Points take SET_POINT_SIZE, a POINT polygon mode's too, or with SET_POINT_PARAMS_ENABLE the
    // transform's size for the vertex.
    gl_PointSize = (pc.flags & 128u) != 0u ? max(1.0, transformed[at + 8u].x * pc.point_size) : pc.point_size;
    v_diffuse_flat = transformed[at + 1u];
    v_specular_flat = transformed[at + 2u];
    v_diffuse = transformed[at + 1u] * q;
    v_specular = transformed[at + 2u] * q;
    v_fog = transformed[at + 3u] * q;
    v_tex0 = transformed[at + 4u] * q;
    v_tex1 = transformed[at + 5u] * q;
    v_tex2 = transformed[at + 6u] * q;
    v_tex3 = transformed[at + 7u] * q;
#ifdef NVXX_CYLINDER_WRAP
    {
        // SET_TEXTURE_ADDRESS's cylinder wrap: each wrapped coordinate within a half of the triangle's first corner's,
        // whole turns of the texture added or taken, so the triangle spans the short way round.
        const uint first = pc.wrap_first + (uint(gl_VertexIndex) - pc.wrap_first) / 3u * 3u;
        const uint from = (pc.vertex_base + indices[first]) * 9u;
        vec4 turns[4];
        for (uint s = 0u; s < 4u; ++s) {
            const uint axes = (pc.wrap >> (s * 4u)) & 15u;
            turns[s] = mix(vec4(0.0), round(transformed[from + 4u + s] - transformed[at + 4u + s]),
                           notEqual(uvec4(axes) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));
        }
        v_tex0 += turns[0] * q;
        v_tex1 += turns[1] * q;
        v_tex2 += turns[2] * q;
        v_tex3 += turns[3] * q;
    }
#endif
}
