set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake/modules)

# Vulkan renderer module: the shared vk_context plus one concrete renderer class per system
# (dc_renderer, pc_glide_renderer). No abstraction layer -- consumers construct the renderer
# they need with the shared vk_context. emusyne-lib stays Vulkan-free; only this module (and the
# GUI/headless executables that link it) see Vulkan.

# Vulkan (MoltenVK on macOS). Prefer find_package; fall back to Homebrew paths.
find_package(Vulkan QUIET)
if(NOT Vulkan_FOUND)
    find_path(Vulkan_INCLUDE_DIRS NAMES vulkan/vulkan.h PATHS /opt/homebrew/include /usr/local/include)
    find_library(Vulkan_LIBRARIES NAMES vulkan vulkan.1 PATHS /opt/homebrew/lib /usr/local/lib)
endif()
message(STATUS "Vulkan include: ${Vulkan_INCLUDE_DIRS}  lib: ${Vulkan_LIBRARIES}")

# ---- Renderer shaders: GLSL -> SPIR-V, emitted as comma-separated uint32 lists (.spv.inc)
# that the renderers #include into `static const uint32_t name_spv[] = { ... };`. Offline via glslc.
find_program(GLSLC_EXECUTABLE NAMES glslc PATHS /opt/homebrew/bin /usr/local/bin)
if(NOT GLSLC_EXECUTABLE)
    message(FATAL_ERROR "glslc not found (needed to compile the Vulkan renderer shaders)")
endif()
set(DC_SHADER_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${DC_SHADER_GEN_DIR}")
set(DC_SHADER_SRCS
        src/render/shaders/dc_snap.vert
        src/render/shaders/dc_snap.frag
        src/render/shaders/dc_modvol.frag
        src/render/shaders/dc_modshadow.frag
        src/render/shaders/dc_resolve.vert
        src/render/shaders/dc_resolve.frag
        src/render/shaders/dc_snap_oit.frag
        src/render/shaders/dc_snap_oit_nolock.frag
        src/render/shaders/dc_oit_resolve.frag
        src/render/shaders/dc_rtt_view.comp
        src/render/shaders/pc_glide.vert
        src/render/shaders/pc_glide.frag
        src/render/shaders/pc_glide_display.vert
        src/render/shaders/pc_glide_display.frag
        src/render/shaders/nvxx.vert
        src/render/shaders/nvxx.frag
        src/render/shaders/nvxx_transform.comp
        src/render/shaders/nvxx_overlay.comp
        src/render/shaders/nvxx_texture.comp
        src/render/shaders/nvxx_indices.comp
        src/render/shaders/nvxx_raw.comp
        src/render/shaders/nvxx_kept_gather.comp
        src/render/shaders/nvxx_copy_box.comp
        src/render/shaders/nvxx_copy_bounds.comp
        src/render/shaders/nvxx_scratch_reads.comp
        src/render/shaders/xenos_resolve.comp
        src/render/shaders/xenos_untile.comp
        src/render/shaders/xenos_words.comp
        src/render/shaders/xenos_depth_sample.comp
        src/render/shaders/xenos_colour_sample.comp
        src/render/shaders/xenos_edram_copy.vert
        src/render/shaders/xenos_display.vert
        src/render/shaders/xenos_display.frag
        src/render/shaders/xenos_floor.frag
        src/render/shaders/nvxx_display.vert
        src/render/shaders/nvxx_display.frag
        src/render/shaders/nvxx_clear.vert
        src/render/shaders/nvxx_clear.frag
        src/render/shaders/nvxx_blit.frag
        src/render/shaders/nvxx_zeta_colour.frag
        src/render/shaders/nvxx_zeta_y16.frag
        src/render/shaders/nvxx_colour_zeta.frag
        src/render/shaders/nvxx_zeta_form.frag
        src/render/shaders/nvxx_probe.vert
        src/render/shaders/nvxx_probe.frag)
# The NVxx fragment ubershader unoptimized: glslc's -O inlines every function and unrolls its loops, 34,000
# lines of MSL for each variant against 3,000 and 5.5 MB more in the executable, which Metal's own compiler
# does as well where it pays (no GPU time lost).
set(NVXX_FRAG_OPT -O0)
set(DC_SHADER_OUTS "")
foreach(_sh ${DC_SHADER_SRCS})
    get_filename_component(_name "${_sh}" NAME)
    set(_out "${DC_SHADER_GEN_DIR}/${_name}.spv.inc")
    set(_opt -O)
    if(_name STREQUAL "nvxx.frag")
        set(_opt ${NVXX_FRAG_OPT})
    endif()
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} ${_opt} --target-env=vulkan1.2 -mfmt=num
                    "${CMAKE_CURRENT_SOURCE_DIR}/${_sh}" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${_sh}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/dc_shading.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/dc_fragment_state.inc"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_vertex.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_texel.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_texel.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_tiled.glsl"
            COMMENT "glslc ${_name} -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The Xenos renderer's EDRAM copies by drawing: colour, depth and stencil, a depth source's bits into
# colour, or a colour source's bits into depth and stencil; the destination multisampled or not, the
# source multisampled or not. 5 and 7: 1 and 3 for a device without VK_EXT_shader_stencil_export, the stencil bit by bit.
foreach(_depth 0 1 2 3 5 7)
    foreach(_ms 0 1)
        foreach(_src 0 1)
            set(_out "${DC_SHADER_GEN_DIR}/xenos_edram_copy_d${_depth}m${_ms}s${_src}.frag.spv.inc")
            add_custom_command(OUTPUT "${_out}"
                    COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DDEPTH=${_depth} -DMS=${_ms} -DSOURCE_MS=${_src}
                            "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_edram_copy.frag" -o "${_out}"
                    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_edram_copy.frag"
                    COMMENT "glslc xenos_edram_copy.frag (depth ${_depth}, MSAA ${_ms}, source MSAA ${_src}) -> SPIR-V" VERBATIM)
            list(APPEND DC_SHADER_OUTS "${_out}")
        endforeach()
    endforeach()
endforeach()
# The Xenos resolves' conversion reading the render target itself (colour, multisampled colour, depth, multisampled
# depth), a depth resolve's writing its picture too (from buffers, a depth target, a multisampled one), and a texture's
# writing its image itself; a resolve's writing its texture's image itself (10 to 15).
foreach(_variant "xenos_resolve;1;-DSOURCE=1" "xenos_resolve;2;-DSOURCE=2" "xenos_resolve;3;-DSOURCE=3" "xenos_resolve;4;-DSOURCE=4"
                 "xenos_resolve;5;-DSOURCE=5" "xenos_resolve;6;-DSOURCE=6" "xenos_resolve;7;-DSOURCE=7"
                 "xenos_resolve;8;-DSOURCE=8" "xenos_resolve;9;-DSOURCE=9"
                 "xenos_resolve;10;-DSOURCE=10" "xenos_resolve;11;-DSOURCE=11" "xenos_resolve;12;-DSOURCE=12" "xenos_resolve;13;-DSOURCE=13"
                 "xenos_resolve;14;-DSOURCE=14" "xenos_resolve;15;-DSOURCE=15" "xenos_resolve;16;-DGENERAL=1"
                 "xenos_untile;1;-DTO_IMAGE=1")
    list(GET _variant 0 _name)
    list(GET _variant 1 _number)
    list(GET _variant 2 _define)
    set(_out "${DC_SHADER_GEN_DIR}/${_name}_${_number}.comp.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num -fshader-stage=comp ${_define}
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/${_name}.comp" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/${_name}.comp" "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_texel.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_tiled.glsl"
            COMMENT "glslc ${_name}.comp (${_define}) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The NVxx vertex stage for stereo (NVxx_renderer::set_stereo): multiview's second view, the right eye's,
# moved across.
set(_out "${DC_SHADER_GEN_DIR}/nvxx_stereo.vert.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num -fshader-stage=vert -DNVXX_STEREO=1
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.vert" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_vertex.glsl"
        COMMENT "glslc nvxx.vert (stereo) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# Both again giving each vertex's place and 1/w to the fragment stage, for a w-buffer's depth from the
# triangle's plane (nvxx.frag pixel_w). And each for the triangle draws with cylinder-wrapped texture coordinates
# (NVxx_renderer::make_state), the only ones that read a triangle's other corners. And those without the plane, which
# is AMD's, again with NVIDIA's cut before the eye (nvxx.vert NVXX_EYE_CUT).
foreach(_variant "plane;-DNVXX_W_PLANE=1" "stereo_plane;-DNVXX_STEREO=1;-DNVXX_W_PLANE=1"
                 "wrap;-DNVXX_CYLINDER_WRAP=1" "stereo_wrap;-DNVXX_STEREO=1;-DNVXX_CYLINDER_WRAP=1"
                 "plane_wrap;-DNVXX_W_PLANE=1;-DNVXX_CYLINDER_WRAP=1"
                 "stereo_plane_wrap;-DNVXX_STEREO=1;-DNVXX_W_PLANE=1;-DNVXX_CYLINDER_WRAP=1"
                 "cut;-DNVXX_EYE_CUT=1" "stereo_cut;-DNVXX_STEREO=1;-DNVXX_EYE_CUT=1"
                 "wrap_cut;-DNVXX_CYLINDER_WRAP=1;-DNVXX_EYE_CUT=1"
                 "stereo_wrap_cut;-DNVXX_STEREO=1;-DNVXX_CYLINDER_WRAP=1;-DNVXX_EYE_CUT=1")
    list(GET _variant 0 _name)
    list(SUBLIST _variant 1 -1 _defines)
    set(_out "${DC_SHADER_GEN_DIR}/nvxx_${_name}.vert.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num -fshader-stage=vert ${_defines}
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.vert" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.vert"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_vertex.glsl"
            COMMENT "glslc nvxx.vert (${_name}) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The NVxx fragment ubershader again for the draws that write their own depth (a w-buffer, CONTROL0
# Z_PERSPECTIVE, or a clip range that clamps): a variant of its own, so the rest keep early depth tests.
set(_out "${DC_SHADER_GEN_DIR}/nvxx_depth.frag.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_WRITES_DEPTH=1
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
        COMMENT "glslc nvxx.frag (writes depth) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# Each variant writing its own depth again with a w-buffer's 1/w from the plane of the triangle's own
# vertices (fragment barycentrics' per-vertex inputs), for the devices that have them.
set(_out "${DC_SHADER_GEN_DIR}/nvxx_depth_plane.frag.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_WRITES_DEPTH=1
                -DNVXX_W_PLANE=1 "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
        COMMENT "glslc nvxx.frag (writes depth, w plane) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# And for the draws that blend into the target the pixel they read from it (NVxx::target_blend_of): a
# dual-source blend's two outputs, without and with its own depth.
set(_out "${DC_SHADER_GEN_DIR}/nvxx_blend.frag.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_TARGET_BLEND=1
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
        COMMENT "glslc nvxx.frag (target blend) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
set(_out "${DC_SHADER_GEN_DIR}/nvxx_blend_depth.frag.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_TARGET_BLEND=1
                -DNVXX_WRITES_DEPTH=1 "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
        COMMENT "glslc nvxx.frag (target blend, writes depth) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
set(_out "${DC_SHADER_GEN_DIR}/nvxx_blend_depth_plane.frag.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_TARGET_BLEND=1
                -DNVXX_WRITES_DEPTH=1 -DNVXX_W_PLANE=1 "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
        COMMENT "glslc nvxx.frag (target blend, writes depth, w plane) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# And for the draws whose pixel the blender or the colour mask takes from the target (dynamic rendering
# local read): plain and writing its own depth.
foreach(_variant "reads;" "reads_depth;-DNVXX_WRITES_DEPTH=1" "reads_depth_plane;-DNVXX_WRITES_DEPTH=1;-DNVXX_W_PLANE=1")
    list(GET _variant 0 _name)
    list(SUBLIST _variant 1 -1 _defines)
    set(_out "${DC_SHADER_GEN_DIR}/nvxx_${_name}.frag.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_READS_TARGET=1
                    ${_defines} "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
            COMMENT "glslc nvxx.frag (${_name}) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The generic pipelines' fragment shaders, built as the machine starts (NVxx_renderer::prebuild_generic): each variant taking from
# the draw's state what its own pipelines have as constants, and those that blend by a blender with one setting (nvxx.frag
# blend_dual), for a GPU that sets no blend while drawing.
foreach(_variant "uber_plain;" "uber_depth;-DNVXX_WRITES_DEPTH=1" "uber_depth_plane;-DNVXX_WRITES_DEPTH=1;-DNVXX_W_PLANE=1"
                 "uber_blend;-DNVXX_TARGET_BLEND=1" "uber_blend_depth;-DNVXX_TARGET_BLEND=1;-DNVXX_WRITES_DEPTH=1"
                 "uber_blend_depth_plane;-DNVXX_TARGET_BLEND=1;-DNVXX_WRITES_DEPTH=1;-DNVXX_W_PLANE=1"
                 "dual_plain;-DNVXX_DUAL=1" "dual_depth;-DNVXX_DUAL=1;-DNVXX_WRITES_DEPTH=1")
    list(GET _variant 0 _name)
    list(SUBLIST _variant 1 -1 _defines)
    set(_out "${DC_SHADER_GEN_DIR}/nvxx_${_name}.frag.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} ${NVXX_FRAG_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag -DNVXX_UBER=1
                    ${_defines} "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
            COMMENT "glslc nvxx.frag (${_name}) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The NVxx transform pass again for the fixed function's back faces and rarer specular states.
set(_out "${DC_SHADER_GEN_DIR}/nvxx_transform_general.comp.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num -fshader-stage=comp -DNVXX_FIXED_GENERAL=1
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_transform.comp" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_transform.comp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_vertex.glsl"
        COMMENT "glslc nvxx_transform.comp (fixed function, general) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# The NVxx transform pass again specialized for one vertex program (its instructions as constants,
# unrolled): modules of their own, so the interpreter's pipeline stays quick to build, one for each
# size of program (16, 32, 64 or 96 instructions: NVxx_renderer::transform_slots). For Metal they are
# unoptimized: -O inlines the whole instruction into every slot, 185,000 lines of MSL for 96 of them, and
# macOS 27's compiler aborts at about that size; as functions they are 3,300, which it inlines itself.
set(NVXX_SPECIALIZED_OPT -O)
if(APPLE)
    set(NVXX_SPECIALIZED_OPT -O0)
endif()
foreach(_slots 16 32 64 96)
    set(_out "${DC_SHADER_GEN_DIR}/nvxx_transform_specialized_${_slots}.comp.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} ${NVXX_SPECIALIZED_OPT} --target-env=vulkan1.2 -mfmt=num -fshader-stage=comp -DNVXX_TRANSFORM_SPECIALIZED=1
                    -DNVXX_SPEC_SLOTS=${_slots} "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_transform.comp" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_transform.comp"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_vertex.glsl"
            COMMENT "glslc nvxx_transform.comp (specialized, ${_slots} slots) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The NVxx fragment shader for spirv_trim(): each texture and combiner stage a function of its own, decided by constants.
foreach(_variant plain depth blend blend_depth depth_plane blend_depth_plane)
    set(_defines -DNVXX_TRIMMED=1)
    if(_variant MATCHES "depth")
        list(APPEND _defines -DNVXX_WRITES_DEPTH=1)
    endif()
    if(_variant MATCHES "plane")
        list(APPEND _defines -DNVXX_W_PLANE=1)
    endif()
    if(_variant MATCHES "blend")
        list(APPEND _defines -DNVXX_TARGET_BLEND=1)
    endif()
    set(_out "${DC_SHADER_GEN_DIR}/nvxx_trimmed_${_variant}.frag.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num -fshader-stage=frag ${_defines}
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx.frag"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_stage.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_combiner.glsl"
            COMMENT "glslc nvxx.frag (trimmed, ${_variant}) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The NVxx transform pass for nvxx_program_spirv.cpp: unoptimized, its functions kept and named.
set(_out "${DC_SHADER_GEN_DIR}/nvxx_transform_generated.comp.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num -fshader-stage=comp -DNVXX_TRANSFORM_GENERATED=1
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_transform.comp" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_transform.comp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/nvxx_vertex.glsl"
        COMMENT "glslc nvxx_transform.comp (generated programs) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# Xenos's shader skeletons, unoptimised: the translator (xenos_shader_spirv.cpp) replaces
# xenos_generated()'s body with calls to their named operations, which -O would inline away.
# The vertex skeleton twice: rectangle lists' own (xenos_vertex_main.glsl).
foreach(_variant "vert;xenos.vert;-DXENOS_NO_RECTANGLES" "vert;xenos_rectangles.vert;-DXENOS_RECTANGLES" "frag;xenos.frag;-DXENOS_PIXEL" "frag;xenos_pieces.frag;-DXENOS_PIECES" "frag;xenos_nudged.frag;-DXENOS_NUDGED")
    list(GET _variant 0 _stage)
    list(GET _variant 1 _name)
    list(GET _variant 2 _define)
    set(_out "${DC_SHADER_GEN_DIR}/${_name}.spv.inc")
    add_custom_command(OUTPUT "${_out}"
            COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num ${_define}
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos.${_stage}" -o "${_out}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos.${_stage}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_ops.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_fetch.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_main.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_head.glsl"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_main.glsl"
            COMMENT "glslc ${_name} (skeleton) -> SPIR-V" VERBATIM)
    list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The memory export skeleton (a vertex shader's exports to memory, run as a compute shader).
set(_out "${DC_SHADER_GEN_DIR}/xenos_export.comp.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_export.comp" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_export.comp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_ops.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_fetch.glsl"
        COMMENT "glslc xenos_export.comp (skeleton) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# Occlusion query blocks written by the GPU (EVENT_WRITE_ZPD's, at a batch's end).
set(_out "${DC_SHADER_GEN_DIR}/xenos_zpd.comp.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_zpd.comp" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_zpd.comp"
        COMMENT "glslc xenos_zpd.comp -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# Constants a memory export wrote, laid into the draws that loaded them.
set(_out "${DC_SHADER_GEN_DIR}/xenos_lay.comp.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O --target-env=vulkan1.2 -mfmt=num
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_lay.comp" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_lay.comp"
        COMMENT "glslc xenos_lay.comp -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
# The pixel skeleton for shaders that export their depth (gl_FragDepth).
foreach(_pieces "" "_pieces" "_nudged")
set(_out "${DC_SHADER_GEN_DIR}/xenos_depth${_pieces}.frag.spv.inc")
set(_def "")
if(_pieces STREQUAL "_pieces")
    set(_def "-DXENOS_PIECES")
elseif(_pieces STREQUAL "_nudged")
    set(_def "-DXENOS_NUDGED")
endif()
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num -DXENOS_DEPTH ${_def}
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_ops.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_head.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_main.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_fetch.glsl"
        COMMENT "glslc xenos.frag (depth-exporting skeleton${_pieces}) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# The pixel skeleton that rounds its depth to EDRAM's 24 bits.
foreach(_nudged "" "_nudged")
set(_def "")
if(_nudged)
    set(_def "-DXENOS_NUDGED")
endif()
set(_out "${DC_SHADER_GEN_DIR}/xenos_rounded${_nudged}.frag.spv.inc")
add_custom_command(OUTPUT "${_out}"
        COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num -DXENOS_DEPTH -DXENOS_ROUNDED ${_def}
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos.frag" -o "${_out}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_ops.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_head.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_main.glsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_fetch.glsl"
        COMMENT "glslc xenos.frag (depth-rounding skeleton${_nudged}) -> SPIR-V" VERBATIM)
list(APPEND DC_SHADER_OUTS "${_out}")
endforeach()
# Xenos's shader interpreter (xenos_interp.glsl): a draw's shaders run from their steps while its own pipeline is built. Each in
# three sizes (xenos_interpreter::size): `any` runs every program, `small` and `middle` those of up to 10 and 20 registers that do
# nothing rare. Unoptimised, as the skeletons: -O inlines every pick of a register (up to 390 KB of SPIR-V each); the driver
# optimises them, to the same code.
foreach(_variant vert frag frag_depth frag_rounded)
    foreach(_size any small middle rectangles)
        if(_size STREQUAL "rectangles" AND NOT _variant STREQUAL "vert")
            continue()
        endif()
        string(REGEX REPLACE "_.*" "" _stage "${_variant}")
        set(_src "xenos_interp.${_stage}")
        set(_def "")
        if(_variant STREQUAL "frag_depth")
            list(APPEND _def "-DXENOS_DEPTH")
        elseif(_variant STREQUAL "frag_rounded")
            list(APPEND _def "-DXENOS_DEPTH" "-DXENOS_ROUNDED")
        endif()
        if(_size STREQUAL "small")
            list(APPEND _def "-DXI_REGS=10")
        elseif(_size STREQUAL "middle")
            list(APPEND _def "-DXI_REGS=20")
        else()
            list(APPEND _def "-DXI_REGS=64" "-DXI_RARE")
        endif()
        if(_size STREQUAL "rectangles")
            list(APPEND _def "-DXENOS_RECTANGLES")
        endif()
        set(_out "${DC_SHADER_GEN_DIR}/xenos_interp_${_variant}_${_size}.spv.inc")
        add_custom_command(OUTPUT "${_out}"
                COMMAND ${GLSLC_EXECUTABLE} -O0 --target-env=vulkan1.2 -mfmt=num ${_def}
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/${_src}" -o "${_out}"
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/${_src}"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_interp.glsl"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_ops.glsl"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_fetch.glsl"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_vertex_main.glsl"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_head.glsl"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/xenos_pixel_main.glsl"
                COMMENT "glslc ${_src} (the shader interpreter, ${_variant}, ${_size}) -> SPIR-V" VERBATIM)
        list(APPEND DC_SHADER_OUTS "${_out}")
    endforeach()
endforeach()
add_custom_target(dc_vk_shaders DEPENDS ${DC_SHADER_OUTS})

include_directories("${EMUSYNE_LOCAL_LIBS_DIR}/include")

# Each machine's renderer builds with its core (cmake/EmusyneCores.cmake).
set(EMUSYNE_VULKAN_SOURCES
        src/render/vk_context.cpp
        src/render/vk_external_memory.cpp
        src/render/vk_context.h
        src/render/vk_vma_impl.cpp
        src/render/vk_memory_ahead.cpp
        src/render/fence_watch.h
        src/render/render_worker.h
        src/render/host_display.h)
emusyne_core_selected(_dreamcast_renderer dreamcast)
if(_dreamcast_renderer)
    list(APPEND EMUSYNE_VULKAN_SOURCES
        src/render/dc_renderer_vk.cpp
        src/render/dc_renderer_textures_vk.cpp
        src/render/dc_renderer_draw_vk.cpp
        src/render/dc_renderer_framebuffer_vk.cpp
        src/render/dc_renderer_display_vk.cpp
        src/render/dc_renderer_vk.h
        src/render/dc_host_renderer_vk.cpp
        src/render/dc_render_worker_vk.cpp
        src/render/dc_render_worker_vk.h
        src/render/dc_host_renderer_vk.h)
endif()
emusyne_core_selected(_glide_renderer pc)
if(_glide_renderer)
    list(APPEND EMUSYNE_VULKAN_SOURCES
        src/render/pc_glide_renderer_vk.cpp
        src/render/pc_glide_display_vk.cpp
        src/render/pc_glide_renderer_vk.h)
endif()
emusyne_core_selected(_nvxx_renderer pc xbox)
if(_nvxx_renderer)
    list(APPEND EMUSYNE_VULKAN_SOURCES
        src/render/nvxx_renderer_vk.cpp
        src/render/nvxx_shader_pack_vk.cpp
        src/render/nvxx_vertices_vk.cpp
        src/render/nvxx_program_spirv.cpp
        src/render/nvxx_program_spirv.h
        src/render/spirv_trim.cpp
        src/render/spirv_trim.h
        src/render/nvxx_textures_vk.cpp
        src/render/nvxx_surfaces_vk.cpp
        src/render/nvxx_scratch_vk.cpp
        src/render/nvxx_display_vk.cpp
        src/render/nvxx_memory_vk.cpp
        src/render/nvxx_renderer_vk.h
        src/render/nvxx_host_renderer_vk.cpp
        src/render/nvxx_host_renderer_vk.h
        src/render/nvxx_inspect_vk.cpp
        src/render/nvxx_inspect_vk.h
        src/render/nvxx_render_worker_vk.cpp
        src/render/nvxx_render_worker_vk.h)
endif()
emusyne_core_selected(_xenos_renderer xbox360)
if(_xenos_renderer)
    list(APPEND EMUSYNE_VULKAN_SOURCES
        src/render/xenos_shader_spirv.cpp
        src/render/xenos_shader_spirv.h
        src/render/xenos_shader_interp.cpp
        src/render/xenos_shader_interp.h
        src/render/xenos_renderer_vk.cpp
        src/render/xenos_shader_modules_vk.cpp
        src/render/xenos_dumps_vk.cpp
        src/render/xenos_renderer_vk.h
        src/render/xenos_renderer_internal.h
        src/render/xenos_host_renderer_vk.cpp
        src/render/xenos_host_renderer_vk.h
        src/render/xenos_replay_vk.cpp
        src/render/xenos_shader_pack_vk.cpp
        src/render/xenos_shader_pack_vk.h
        src/render/xenos_compile_threads_vk.cpp
        src/render/xenos_pack_draws_vk.cpp
        src/render/xenos_found_ahead_vk.cpp
        src/render/xenos_display_vk.cpp
        src/render/xenos_replay_vk.h)
endif()
if(ANDROID)
    list(APPEND EMUSYNE_VULKAN_SOURCES src/render/vk_dispatch.cpp src/render/vk_dispatch.h src/render/vk_dispatch_list.inc
         src/render/vk_bridge_present.cpp src/render/vk_bridge_present.h)
endif()
add_library(emusyne-vulkan STATIC ${EMUSYNE_VULKAN_SOURCES})
add_dependencies(emusyne-vulkan dc_vk_shaders)
target_include_directories(emusyne-vulkan PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor     # vma (vk_mem_alloc.h), self-contained copy
        "${EMUSYNE_LOCAL_LIBS_DIR}/include"    # SDL3 etc.
        ${Vulkan_INCLUDE_DIRS}
        ${DC_SHADER_GEN_DIR})
target_compile_definitions(emusyne-vulkan PUBLIC JSM_VULKAN)
# Every allocator is created for Vulkan 1.2, and Android's libvulkan for API level 32 exports no 1.3
# functions: VMA is built without its 1.3 paths there, in every file that includes it alike.
if(ANDROID)
    target_compile_definitions(emusyne-vulkan PUBLIC VMA_VULKAN_VERSION=1002000)
    # Android runs the driver it chooses (the system's or the Turnip it carries): every command through
    # vk_dispatch.h's pointers, in every C++ file that sees Vulkan.
    target_compile_definitions(emusyne-vulkan PUBLIC VK_NO_PROTOTYPES)
    target_compile_options(emusyne-vulkan PUBLIC
        "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/src/render/vk_dispatch.h>")
endif()
# The MoltenVK the Vulkan loader is pointed at first (vk_select_moltenvk): ours, built from the fork whose
# fragment shaders read colour input attachments through framebuffer fetch, until MoltenVK's own does.
set(EMUSYNE_MOLTENVK_ICD "${EMUSYNE_LOCAL_LIBS_DIR}/MoltenVK/MoltenVK_icd.json" CACHE FILEPATH
    "MoltenVK ICD manifest preferred over the system's (empty for the system's alone)")
if(APPLE AND EMUSYNE_MOLTENVK_ICD)
    target_compile_definitions(emusyne-vulkan PRIVATE EMUSYNE_MOLTENVK_ICD="${EMUSYNE_MOLTENVK_ICD}")
endif()
target_link_directories(emusyne-vulkan PUBLIC
        "${EMUSYNE_LOCAL_LIBS_DIR}/bin" "${EMUSYNE_LOCAL_LIBS_DIR}/lib")
if(ANDROID)
    target_link_libraries(emusyne-vulkan PUBLIC emusyne-lib ${EMUSYNE_SDL3_LIBRARY} dl nativewindow)
else()
    target_link_libraries(emusyne-vulkan PUBLIC emusyne-lib ${EMUSYNE_SDL3_LIBRARY} ${Vulkan_LIBRARIES})
endif()
# miniz (the root's one copy), where the build has it: the Xbox 360's pass over a game's disc inflates the zlib streams of its
# archives (xenos_host_renderer_vk.cpp).
if(TARGET miniz)
    target_link_libraries(emusyne-vulkan PRIVATE miniz)
    target_compile_definitions(emusyne-vulkan PRIVATE EMUSYNE_VULKAN_INFLATES=1)
endif()

if(EMUSYNE_PC_GLIDE_TEXTURE_PROFILE)
    set_property(SOURCE src/render/pc_glide_renderer_vk.cpp APPEND PROPERTY
                 COMPILE_DEFINITIONS PC_GLIDE_TEXTURE_PROFILE=1)
endif()

# The pipeline compiler threads use pthread_create with an explicit stack size; on llvm-mingw
# that is winpthreads, which the executables must link (libc++ alone resolves std::thread only).
if(WIN32)
    target_link_libraries(emusyne-vulkan PUBLIC pthread)
endif()
