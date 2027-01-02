namespace {
const u32 xenos_vs_spv[] = {
#include "xenos.vert.spv.inc"
};

const u32 xenos_vs_rectangles_spv[] = {
#include "xenos_rectangles.vert.spv.inc"
};

const u32 xenos_fs_spv[] = {
#include "xenos.frag.spv.inc"
};

const u32 xenos_fs_depth_spv[] = {
#include "xenos_depth.frag.spv.inc"
};

// The same two with a fetch's pieces (xenos_ops.glsl, XENOS_PIECES).
const u32 xenos_fs_pieces_spv[] = {
#include "xenos_pieces.frag.spv.inc"
};

const u32 xenos_fs_depth_pieces_spv[] = {
#include "xenos_depth_pieces.frag.spv.inc"
};

const u32 xenos_fs_rounded_spv[] = {
#include "xenos_rounded.frag.spv.inc"
};

// The three without pieces with point-sampled reads moved (xenos_ops.glsl, XENOS_NUDGED; fetch_nudge).
const u32 xenos_fs_nudged_spv[] = {
#include "xenos_nudged.frag.spv.inc"
};

const u32 xenos_fs_depth_nudged_spv[] = {
#include "xenos_depth_nudged.frag.spv.inc"
};

const u32 xenos_fs_rounded_nudged_spv[] = {
#include "xenos_rounded_nudged.frag.spv.inc"
};

// The shader interpreter's skeletons (xenos_interp.vert, .frag; the depth-exporting one; the one that rounds its depth), each in its
// three sizes (xenos_interpreter::size), and a rectangle list's vertex shader.
const u32 xenos_interp_vs_any_spv[] = {
#include "xenos_interp_vert_any.spv.inc"
};

const u32 xenos_interp_fs_any_spv[] = {
#include "xenos_interp_frag_any.spv.inc"
};

const u32 xenos_interp_fs_depth_any_spv[] = {
#include "xenos_interp_frag_depth_any.spv.inc"
};

const u32 xenos_interp_fs_rounded_any_spv[] = {
#include "xenos_interp_frag_rounded_any.spv.inc"
};

const u32 xenos_interp_vs_small_spv[] = {
#include "xenos_interp_vert_small.spv.inc"
};

const u32 xenos_interp_fs_small_spv[] = {
#include "xenos_interp_frag_small.spv.inc"
};

const u32 xenos_interp_fs_depth_small_spv[] = {
#include "xenos_interp_frag_depth_small.spv.inc"
};

const u32 xenos_interp_fs_rounded_small_spv[] = {
#include "xenos_interp_frag_rounded_small.spv.inc"
};

const u32 xenos_interp_vs_middle_spv[] = {
#include "xenos_interp_vert_middle.spv.inc"
};

const u32 xenos_interp_fs_middle_spv[] = {
#include "xenos_interp_frag_middle.spv.inc"
};

const u32 xenos_interp_fs_depth_middle_spv[] = {
#include "xenos_interp_frag_depth_middle.spv.inc"
};

const u32 xenos_interp_fs_rounded_middle_spv[] = {
#include "xenos_interp_frag_rounded_middle.spv.inc"
};

const u32 xenos_interp_vs_rectangles_spv[] = {
#include "xenos_interp_vert_rectangles.spv.inc"
};

const u32 xenos_resolve_spv[] = {
#include "xenos_resolve.comp.spv.inc"
};

const u32 xenos_export_spv[] = {
#include "xenos_export.comp.spv.inc"
};

const u32 xenos_lay_spv[] = {
#include "xenos_lay.comp.spv.inc"
};

const u32 xenos_zpd_spv[] = {
#include "xenos_zpd.comp.spv.inc"
};

const u32 xenos_untile_spv[] = {
#include "xenos_untile.comp.spv.inc"
};

const u32 xenos_resolve_1_spv[] = {
#include "xenos_resolve_1.comp.spv.inc"
};

const u32 xenos_resolve_2_spv[] = {
#include "xenos_resolve_2.comp.spv.inc"
};

const u32 xenos_resolve_3_spv[] = {
#include "xenos_resolve_3.comp.spv.inc"
};

const u32 xenos_resolve_4_spv[] = {
#include "xenos_resolve_4.comp.spv.inc"
};

const u32 xenos_resolve_5_spv[] = {
#include "xenos_resolve_5.comp.spv.inc"
};

const u32 xenos_resolve_6_spv[] = {
#include "xenos_resolve_6.comp.spv.inc"
};

const u32 xenos_resolve_7_spv[] = {
#include "xenos_resolve_7.comp.spv.inc"
};

const u32 xenos_resolve_8_spv[] = {
#include "xenos_resolve_8.comp.spv.inc"
};

const u32 xenos_resolve_9_spv[] = {
#include "xenos_resolve_9.comp.spv.inc"
};

const u32 xenos_resolve_16_spv[] = {
#include "xenos_resolve_16.comp.spv.inc"
};

const u32 xenos_resolve_10_spv[] = {
#include "xenos_resolve_10.comp.spv.inc"
};

const u32 xenos_resolve_11_spv[] = {
#include "xenos_resolve_11.comp.spv.inc"
};

const u32 xenos_resolve_12_spv[] = {
#include "xenos_resolve_12.comp.spv.inc"
};

const u32 xenos_resolve_13_spv[] = {
#include "xenos_resolve_13.comp.spv.inc"
};

const u32 xenos_resolve_14_spv[] = {
#include "xenos_resolve_14.comp.spv.inc"
};

const u32 xenos_resolve_15_spv[] = {
#include "xenos_resolve_15.comp.spv.inc"
};

const u32 xenos_words_spv[] = {
#include "xenos_words.comp.spv.inc"
};

const u32 xenos_untile_1_spv[] = {
#include "xenos_untile_1.comp.spv.inc"
};

const u32 xenos_depth_sample_spv[] = {
#include "xenos_depth_sample.comp.spv.inc"
};

const u32 xenos_colour_sample_spv[] = {
#include "xenos_colour_sample.comp.spv.inc"
};

const u32 xenos_edram_copy_vs_spv[] = {
#include "xenos_edram_copy.vert.spv.inc"
};

const u32 xenos_edram_copy_d0m0s0_spv[] = {
#include "xenos_edram_copy_d0m0s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d0m0s1_spv[] = {
#include "xenos_edram_copy_d0m0s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d0m1s0_spv[] = {
#include "xenos_edram_copy_d0m1s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d0m1s1_spv[] = {
#include "xenos_edram_copy_d0m1s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d1m0s0_spv[] = {
#include "xenos_edram_copy_d1m0s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d1m0s1_spv[] = {
#include "xenos_edram_copy_d1m0s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d1m1s0_spv[] = {
#include "xenos_edram_copy_d1m1s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d1m1s1_spv[] = {
#include "xenos_edram_copy_d1m1s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d2m0s0_spv[] = {
#include "xenos_edram_copy_d2m0s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d2m0s1_spv[] = {
#include "xenos_edram_copy_d2m0s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d2m1s0_spv[] = {
#include "xenos_edram_copy_d2m1s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d2m1s1_spv[] = {
#include "xenos_edram_copy_d2m1s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d3m0s0_spv[] = {
#include "xenos_edram_copy_d3m0s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d3m0s1_spv[] = {
#include "xenos_edram_copy_d3m0s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d3m1s0_spv[] = {
#include "xenos_edram_copy_d3m1s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d3m1s1_spv[] = {
#include "xenos_edram_copy_d3m1s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d5m0s0_spv[] = {
#include "xenos_edram_copy_d5m0s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d5m0s1_spv[] = {
#include "xenos_edram_copy_d5m0s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d5m1s0_spv[] = {
#include "xenos_edram_copy_d5m1s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d5m1s1_spv[] = {
#include "xenos_edram_copy_d5m1s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d7m0s0_spv[] = {
#include "xenos_edram_copy_d7m0s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d7m0s1_spv[] = {
#include "xenos_edram_copy_d7m0s1.frag.spv.inc"
};

const u32 xenos_edram_copy_d7m1s0_spv[] = {
#include "xenos_edram_copy_d7m1s0.frag.spv.inc"
};

const u32 xenos_edram_copy_d7m1s1_spv[] = {
#include "xenos_edram_copy_d7m1s1.frag.spv.inc"
};

const u32 xenos_floor_vs_spv[] = { // (one triangle over the whole viewport)
#include "xenos_display.vert.spv.inc"
};

const u32 xenos_floor_fs_spv[] = {
#include "xenos_floor.frag.spv.inc"
};
} // namespace
