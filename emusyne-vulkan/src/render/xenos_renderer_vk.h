#pragma once

#ifdef JSM_VULKAN
#include <array>
#include <bitset>
#include <bit>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <cstdlib>
#include <map>
#include <mutex>
#include <tuple>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <vulkan/vulkan.h>

#include "helpers/int.h"
#include "helpers/test_env.h"
#include "render/fence_watch.h"
#include "render/render_worker.h"
#include "render/xenos_recorder_vk.h"
#include "render/xenos_shader_interp.h"
#include "render/xenos_shader_spirv.h"
#include "system/xbox360/gpu/xenos_shader_scan.h"
#include "system/xbox360/gpu/xenos_draw.h"
#include "system/xbox360/gpu/xenos_dump.h"

struct zpd_reused;    // (xenos_zpd_reuse.h: a test's)
class zpd_reuse_test;

struct vk_context;
namespace XBOX360::XENOS {
struct cp_port;
}
struct VmaAllocation_T;
using VmaAllocation = VmaAllocation_T *;
struct VmaPool_T;
using VmaPool = VmaPool_T *;
struct VmaVirtualBlock_T;
using VmaVirtualBlock = VmaVirtualBlock_T *;
VK_DEFINE_NON_DISPATCHABLE_HANDLE(VmaVirtualAllocation) // as vk_mem_alloc.h defines it

// A game's saved shaders as it starts: first the driver's caches read (bytes), then its pipelines built (a count), the shader
// interpreter's in front of them (`general`: some are left, and the machine is not to start without). `disc`: the game's disc
// is being read for its programs (bytes); what it holds is built with the others.
struct xenos_shader_progress {
    bool reading{};
    u64 done{}, total{};
    bool general{};
    bool disc{};
    u64 found{}; // while the disc is read (disc): the programs found on it so far, for the bar to say
};

// Xenos's renderer (XENOS_GPU_PLAN.md, "The renderer"): draws the command processor's recorded
// draws into the EDRAM's render targets and resolves them into guest memory's layout. A render
// target is a Vulkan image per (EDRAM base, pitch), kept between batches as the EDRAM keeps its
// contents. Each batch is one submission (several where the shader interpreter's draws would hold
// the GPU too long: INTERP_BOUND), not waited for: up to in_flight_most run at once, and each
// retires once its fence passes, its resolves' bytes written into RAM then (`memory`). The worker
// counts a job finished only when its batch has retired, so a wait for a job is a wait for its
// bytes in RAM.
struct xenos_renderer {
    bool setup(vk_context *context);
    void teardown();
    // The game's shader pack folder, before setup (xenos_shader_pack_vk.cpp): none, no pack.
    std::atomic<u64> gpu_busy_ns{0}; // the batches' GPU time (XBOX360_RENDER_TIMES=4 or 5)
    void set_shader_pack(std::string folder) { shader_pack_folder = std::move(folder); }
    // How far the game's saved shaders are, and whether they are built on the faster cores (a frontend holding the machine
    // until they are). Any thread, between setup and the end.
    [[nodiscard]] xenos_shader_progress shader_progress() const;
    void hurry_pack(bool on);
    // Until the saved driver caches are in (read by threads of their own): before the first draw.
    void wait_pack();
    // A batch drawn; its resolves' bytes for RAM, in order. False with `error` where it failed.
    bool draw(XBOX360::XENOS::command_list &commands, std::vector<XBOX360::XENOS::ram_store> &stores,
              std::string &error);

    // render_worker's interface: batches in flight; those whose fences passed retired (all of
    // them, waiting, with `wait`); complete_within waits up to that long for the oldest.
    [[nodiscard]] bool busy() const { return completed < submissions; }
    void complete(bool wait);
    void complete_within(u64 timeout_ns);
    // The worker's, round each of its jobs: one of 100 ms and more says what it waited in (XBOX360_JOB_MS=n: of n ms and
    // more; 0: none does).
    void job_begins() { job_now = {}; }
    void job_ended(u64 ns);
    // The oldest batch not yet retired waited for on `fences`' thread, where it is with the GPU (else `fences.passed` is called
    // once the submissions' thread has handed it over). False where none is out.
    bool watch_oldest();
    std::unique_ptr<fence_watch> fences = std::make_unique<fence_watch>();
    [[nodiscard]] u64 submissions_made() const { return submissions; }
    [[nodiscard]] u64 submissions_completed() const { return completed; }
    size_t queued_behind{};
    // The batches handed over whose jobs have not begun, oldest first (their hand-over puts them in, their job takes them out):
    // what look_further goes through. Nobody writes to a batch between the two.
    struct {
        struct one {
            std::shared_ptr<const XBOX360::XENOS::command_list> commands;
            bool looked{};
        };
        std::mutex lock;
        std::deque<one> batches;
    } coming;
    // Where a retired batch's resolves are written: the CP's view of RAM (set before each batch).
    const XBOX360::XENOS::cp_port *memory{};
    // A word for RAM (as RAM holds it) once every batch submitted so far has retired: at once
    // where none is in flight.
    void write_after(u32 at, u32 stored);
    // Where retire publishes the last resolve (render_command::serial) whose bytes are in RAM.
    std::atomic<u64> *retired_out{};
    // A resolve kept on the GPU (render_command::keep) is not read back into RAM when its batch
    // retires; its copy (memories, kept) stays the newest bytes of its range, which draws and the
    // display read, until release_kept puts the copies overlapping a range into RAM and lets them go
    // (the command processor's release_kept: a CPU's or device's access).
    bool release_kept(u32 begin, u32 end, u32 &out_begin, u32 &out_end, std::string &error);
    // From any thread: the pages of kept copies whose newest resolve (`serials`, by page) is there and finished, put into
    // RAM, and RAM's from then on (renderer_port::take_back). `done` says which.
    void take_back(u8 *ram, const u32 *pages, const u64 *serials, u32 count, bool *done, u64 &wait_for);
    // From any thread: waits for submission `number` to be retired, `most_us` at most.
    bool wait_finished(u64 number, u32 most_us) const;
    [[nodiscard]] bool finished_to(u64 number) const { return finished_submission.load(std::memory_order_acquire) >= number; }
    // Retires the batches up to submission `number` (waited for), none after it.
    void complete_to(u64 number);
    u64 kept_released{}, kept_bytes_released{};

private:
    struct buffer {
        VkBuffer handle{};
        VmaAllocation allocation{};
        void *mapped{};
        VkDeviceSize size{};
        VkBufferUsageFlags usage{};
        u64 pooled_at{}, pooled_in{}; // by pool_clock, and the batch
    };
    struct image {
        VkImage handle{};
        VmaAllocation allocation{};
        VkImageView view{};
        u32 width{}, height{};
        VkFormat format{};
        VkSampleCountFlagBits samples{};
        VkImageUsageFlags usage{};
        u64 pooled_at{}, pooled_in{}; // by pool_clock, and the batch
        u32 levels{1}; // mip levels
        // Its bytes, about, for the pools' bound.
        size_t bytes() const {
            const u32 texel = format == VK_FORMAT_R8_UNORM || format == VK_FORMAT_R8_SNORM ? 1 : format == VK_FORMAT_R8G8_UNORM || format == VK_FORMAT_R8G8_SNORM ? 2 : format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16
                              : format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R16G16B16A16_UNORM || format == VK_FORMAT_R32G32_SFLOAT ? 8 : 4;
            const bool half = format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || format == VK_FORMAT_BC4_UNORM_BLOCK || format == VK_FORMAT_BC4_SNORM_BLOCK;
            const bool one = format == VK_FORMAT_BC2_UNORM_BLOCK || format == VK_FORMAT_BC3_UNORM_BLOCK || format == VK_FORMAT_BC5_UNORM_BLOCK || format == VK_FORMAT_BC5_SNORM_BLOCK;
            return (size_t{width} * height * texel * samples * (levels > 1 ? 4 : 3) / 3) >> (half ? 3 : one ? 2 : 0);
        }
    };
    // Freed buffers and images kept for later jobs, by usage and size class, and by size, format,
    // samples and usage: allocating afresh in every job made each submission make new memory
    // resident (Metal's submit thread in the kernel most of the time). Everything is freed only
    // once its job's fence has passed, so a pooled one is idle. Bounded in bytes.
    std::map<std::pair<VkBufferUsageFlags, VkDeviceSize>, std::vector<buffer>> buffer_pool;
    // (Textures with mip levels among them: a game that streams its world makes and drops a dozen a picture, and the memory of
    // each was the kernel's to find and to take back: 14% of the render thread in Rise of the Tomb Raider.)
    std::map<std::tuple<u32, u32, VkFormat, VkSampleCountFlagBits, VkImageUsageFlags, u32>, std::vector<image>> image_pool;
    u64 images_reused{}, images_made{};
    u64 targets_made{}; // targets made or grown (draw's memo of the last command's)
    struct texel_helpers;
    std::shared_ptr<texel_helpers> helpers;
    size_t pooled_bytes{};
    bool make_room(const char *what, VkResult r);
    // What the renderer holds, by kind (XBOX360_RENDER_MEMORY=seconds: said that often).
    void say_memory(const char *when) const;
    std::chrono::steady_clock::time_point memory_said{};
    u64 rooms_made{};
    // XBOX360_POOL_MB=n: the bound (1 GB by default; 256 MB before 2026-12-08, when the helper and
    // this together took BioShock Infinite's title screen from 12.2 to 17.7 resolves a second).
    const size_t pool_limit = [] {
        const char *mb = test_env("XBOX360_POOL_MB");
        return size_t{mb ? std::max<unsigned long>(16, std::strtoul(mb, nullptr, 10)) : 1024} << 20;
    }();
    // Where images that are only sampled or stored to go (none: anywhere). An integrated GPU's device-local heap
    // can be small (AMD's on Windows: 256 MB) beside one of gigabytes in the same RAM. Past the first's budget VMA gives each image
    // memory of its own: a call into the kernel for each, and maxMemoryAllocationCount (4,096) of them at most. This is
    // blocks of 32 MB in the large one. XBOX360_IMAGES_LARGE_HEAP=0: anywhere.
    VmaPool sampled_memory{};
    // Query results not written, their blocks changed since the event: by the CPU path (the GPU's count is in zpd_running).
    std::shared_ptr<zpd_reuse_test> zpd_reuse; // (a test's: xenos_zpd_reuse.h)
    u64 zpd_left_out{}, zpd_left_zero{}, zpd_overtaken{}, zpd_early_again{}, zpd_early_changed{};
    void drain_pools();
    // What no job has asked for in POOL_IDLE batches given back, POOL_TRIM_MOST at a time, every POOL_TRIM_EVERY batches: a
    // streaming game's textures leave images of sizes nobody asks for again. XBOX360_POOL_IDLE=batches (0: kept to the bound).
    static constexpr u64 POOL_IDLE = 512, POOL_TRIM_EVERY = 16;
    static constexpr u32 POOL_TRIM_MOST = 32;
    const u64 pool_idle = [] {
        const char *n = test_env("XBOX360_POOL_IDLE");
        return n ? u64{std::strtoull(n, nullptr, 10)} : POOL_IDLE;
    }();
    u64 pool_idled{};
    void trim_pools();
    // The thread that destroys what the pools give back (VMA and the driver take that from any thread): a call can take Windows
    // tens of milliseconds while a game loads.
    std::shared_ptr<texel_helpers> releaser;
    void release(std::vector<image> &&images, std::vector<buffer> &&buffers);
    bool releasing() const;
    // Past the bound the longest pooled go first (they had filled it with sizes no job asked for
    // again, and every buffer freed after was destroyed: ~13% of this thread at a menu).
    u64 pool_clock{};
    bool pool_room(size_t bytes);
    // XBOX360_POOL_LOG=1: reuses, makes and destroys, now and then.
    bool pool_log{};
    u64 pool_counts[5]{}; // buffers reused, made, freed into the pool, destroyed, evicted
    // A render target in EDRAM: colour or depth and stencil, by base, pitch and samples.
    struct target {
        image img;
        u32 width{}, height{};
        VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
        bool depth{};
        // A colour target's format (RB_COLOR_INFO bits 16-19; 0 for depth).
        u32 format{};
        // A 7e3 target: where draws since the last floor_target may have left less than 0 (empty: nowhere).
        i32 below_x0{}, below_y0{}, below_x1{}, below_y1{};
        bool drawn{}; // a depth target: a draw that was no clear (render_command::flat) has used it
        // A depth target's format as its last draw had it (RB_DEPTH_INFO bit 16: 1 the 20e4 float).
        u32 depth_format{};
        // A depth target that took its depth from EDRAM's words (a colour target's bits, edram_sync): 24-bit depths, where the
        // host's own draws leave 32-bit floats. The EDRAM tiles that did, for as long as they are this target's and nothing else is
        // written there whole: a clear, or a tile that comes back from elsewhere without words. (depth_rounds. One rectangle, ended
        // only by a clear of all of it through this very target, had stood for whole scenes: Rise of the Tomb Raider's two views of
        // one depth handed it to each other, and its menu's depth was rounded with none of it from words.)
        std::bitset<2048> words_tile;
        u32 words_tiles{};
        bool words() const { return words_tiles != 0; }
        void word_tile(u32 tile, bool is) {
            if (words_tile[tile] != is) words_tile[tile] = is, words_tiles += is ? 1u : ~0u;
        }
        // The batch in which a draw last tested for equality among such depths here (0: none has): what writes depth among them is
        // rounded too, for as many batches after it as some fifty pictures take. (By batches, not by how often words come: Rise of
        // the Tomb Raider's save menu brings them more than eight times a picture, which had forgotten each picture's test before
        // the next one's first pass wrote.) The writes before a target's very first such test are not rounded.
        static constexpr u64 WORDS_EQUAL_LASTS = 1000;
        u64 words_equal_at{};
        // The draw before which such depths last came here, and the last draw that left one of its own among them not rounded
        // (words_clock). A test for equality is rounded where no such draw has come since: else as those were written, so that a
        // surface meets itself in a scene's first picture too.
        u64 words_at{}, unrounded_at{};
        bool words_equal(u64 batch) const { return words_equal_at && batch - words_equal_at <= WORDS_EQUAL_LASTS; }
        // Where it sits in EDRAM: its key in `targets`, its base (in tiles), pitch and MSAA mode.
        u64 key{};
        u32 base{}, pitch{}, msaa{};
        // Its last edram_sync's rectangle, every tile of it its own then, and edram_generation at
        // that time (0 once another target takes one of its tiles): while it stands, a rectangle
        // within it is its own still.
        u64 synced_at{};
        i32 synced_x0{}, synced_y0{}, synced_x1{}, synced_y1{};
        // The renderer's count of readyings (`readies`) when edram_sync last readied it (before each draw, clear or resolve
        // of it): no two alike, so one made again under its key (grown) never repeats a number it had.
        u64 readied{};
        // A resolve through a view left this surface holding a rectangle of another target's tiles, which stayed that
        // target's: the owner's key (0: none), its `readied` and edram_generation then. While all three stand the surface
        // still holds what the owner does there, and a resolve of it again carries nothing over.
        u64 mirror_of{}, mirror_at{}, mirror_generation{};
        i32 mirror_x0{}, mirror_y0{}, mirror_x1{}, mirror_y1{};
    };
    // What a batch made for itself, released once it is done.
    struct batch_resources {
        std::vector<buffer> buffers;
        // Kept vertex buffers' slices of the vertex arenas, let go with the batch (as `buffers` are): (arena, slice).
        std::vector<std::pair<u32, VmaVirtualAllocation>> slices;
        std::vector<image> images;
        std::vector<VkImageView> views;
        // A grown target's old framebuffers (target_for), which the batch being recorded may use.
        std::vector<VkFramebuffer> framebuffers;
    };

    bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out);
    bool make_buffer_as_it_is(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out);
    void free_buffer(buffer &b);
    bool make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage, image &out,
                    u32 levels = 1);
    void free_image(image &i);
    void poison(const image &i, u32 levels); // (XBOX360_POISON)
    // An image's view with a fetch constant's swizzle over it (fetch_order's 12 bits), made once and kept with it: the
    // sampler gives the components in their order, which the shaders had chosen them into at every fetch. Every view that
    // may be sampled is noted as it is made (viewed_images) and goes by destroy_view, its ordered ones with it.
    struct viewed {
        VkImageViewCreateInfo create{};
        std::vector<std::pair<u32, VkImageView>> ordered;
    };
    std::unordered_map<VkImageView, viewed> viewed_images;
    struct ordered_entry {
        VkImageView of{}, view{};
        u32 order{};
    };
    std::array<ordered_entry, 1024> ordered_recent{};
    VkImageView ordered_view(VkImageView view, u32 order);
    void destroy_view(VkImageView view);
    // The render target for an EDRAM base, pitch and MSAA mode, at least `rows` tall (grown,
    // contents kept).
    target *target_for(bool depth, u32 base, u32 pitch, u32 msaa, u32 format, u32 rows, std::string &error);
    // A command's colour targets (by index, null where unused) and its depth target.
    using colors = std::array<target *, 4>;
    // The framebuffer of those colour targets and the depth target, its extent the least of theirs.
    VkFramebuffer framebuffer_for(const colors &color, const target &depth, VkExtent2D &extent, std::string &error);
    // A shader's module: interpolators and the generated parameters' register (a pixel shader's), and
    // whether its depth export is on (recipe::depth_export).
    VkShaderModule shader_module(const XBOX360::XENOS::shader &s, u32 interpolators, u32 param_gen, u32 depth_export, const std::array<u16, 16> &fetches, u64 guards,
                                 std::string &error);
    // A vertex shader's `depth_export`: for a rectangle list (the recipe's prim 8), whose skeleton also works out corners.
    static constexpr u32 VERTEX_RECTANGLES = 8;
    static constexpr u32 CONSTANTS_BOUNDED = 16; // in a pixel shader's (recipe::depth_export)
    // In a pixel shader's: a constant past that bound among those it reads, or one not known; taken as they are. Neither of the two,
    // in a general variant's (general_of): kept within it.
    static constexpr u32 CONSTANTS_ANY = 512;
    // In a draw's recipe and its general variant's: a slot whose conversion is none of the common ones (xenos_result_common).
    static constexpr u32 SLOTS_ANY = 1024;
    // In a general variant's pixel module where every pipeline is built whole (inputs_kept): every interpolator read
    // (xenos_inputs_kept), so that the driver's code for the vertex program beside it is the same with every pixel program.
    static constexpr u32 INPUTS_KEPT = 2048;
    static xenos_shader_generator::sizes constant_sizes(u32 depth_export) {
        using enum xenos_shader_generator::sizes;
        return depth_export & CONSTANTS_BOUNDED ? BOUNDED : depth_export & CONSTANTS_ANY ? ANY : KEPT;
    }
    static constexpr u32 GUARDS_KNOWN = 32;      // in either's: made for the guards its recipe names
    // In a pixel shader's: the depth and stencil tests run before it (the module's EarlyFragmentTests), for a draw in which
    // nothing drops a pixel or moves its depth after them (recipe_of). The skeleton's alpha test is a `discard`, with which a
    // host that writes depth or stencil tests after the shader, each pixel shaded whether or not it passes.
    static constexpr u32 EARLY_TESTS = 64;
    static constexpr u32 NAMED = CONSTANTS_BOUNDED | CONSTANTS_ANY | GUARDS_KNOWN | EARLY_TESTS; // what a general variant names none of
    // In a pixel shader's: its depth, its own or the rasterised one, rounded to the 24 bits EDRAM holds (depth_rounds).
    static constexpr u32 ROUNDS_DEPTH = 128;
    // In a half's recipe: its drawing state set while drawing, not built in (open_of). Never in a module's.
    static constexpr u32 OPEN_STATE = 256;
    static void early_tests(std::vector<u32> &code); // a fragment module's words given that mode
    // What of that a recipe says by itself: no depth of the shader's own, no kill that discards, no alpha to mask (its
    // mode's bit 3). The alpha test (RB_COLORCONTROL bit 3) is the draw's to add.
    static bool early_possible(u32 depth_export, u32 mode, bool kills) { return !(depth_export & (1 | ROUNDS_DEPTH)) && (!kills || (depth_export & 2)) && !(mode & 8); }
    // The conversion each texture slot a pixel shader samples needs, by their order (xenos_ops.glsl xenos_fetch_result's `known`:
    // bit 15 set, bits 0-12 fetch_code's); 0 past the last, or for a slot past the sixteenth: taken from the draw at each fetch.
    using fetch_codes = std::array<u16, 16>;
    static std::array<u16, 32> slot_codes(const XBOX360::XENOS::shader &s, const fetch_codes &fetches, u32 depth_export); // the same by slot
    static u64 module_key(u64 shader_hash, u32 interpolators, u32 param_gen, u32 depth_export, const fetch_codes &fetches, u64 guards) {
        u64 key = (shader_hash ^ (interpolators | param_gen << 8 | u64{depth_export} << 16)) * 0x100000001b3ull;
        key = (key ^ guards ^ guards >> 32) * 0x100000001b3ull;
        for (u32 i = 0; i < fetches.size(); i += 4)
            key = (key ^ (u64{fetches[i]} | u64{fetches[i + 1]} << 16 | u64{fetches[i + 2]} << 32 | u64{fetches[i + 3]} << 48)) * 0x100000001b3ull;
        return key;
    }
    // What makes a draw's pipeline, on any device: its shaders by their hashes (load_shader's), the
    // pixel shader's module's parameters, and the state the pipeline bakes in. A shader pack keeps
    // these (xenos_shader_pack_vk.cpp); 136 bytes, no padding, written as they are.
    struct recipe {
        u64 vs{}, ps{};
        u32 interpolators{}, param_gen{};
        u32 prim{}, mode{}, mask{}, depth{}, msaa{}, restart{}, wire{};
        // The pixel shader writes the depth it exports: it has a depth export and the draw's
        // SQ_PROGRAM_CNTL PS_EXPORT_MODE (bits 27-30) has bit 0 set (recipe_of). 0 in packs made before
        // 2026-12-09 (the field was unused): their depth-exporting draws are made again. Bit 1: a
        // depth-only draw (RB_MODECONTROL 5) without that export, its pixel shader's kills not
        // discarding (recipe_of). CONSTANTS_BOUNDED: the pixel shader's constants are of an ordinary size.
        u32 depth_export{};
        std::array<u32, 4> blend{}, color{}; // RB_BLENDCONTROL0-3; each colour attachment's VkFormat
        fetch_codes fetches{};
        // The guards each shader's boolean constants meet at the draw (render_command::vs_met, ps_met), where depth_export has
        // GUARDS_KNOWN: its modules are made for just those.
        u64 vs_guards{}, ps_guards{};
        [[nodiscard]] u64 key() const;
    };
    // A long pixel program's general variant: the one module that is right for all of its draws, its guards, its slots'
    // conversions and its constants' sizes taken from the draw. Each new set of those is another module to build (Rise of the
    // Tomb Raider's lighting, 642 steps: a new one for nearly every set of lights, 46% of all its pipelines), too long for the
    // interpreter to draw meanwhile, so the draw stood waiting 40-200 ms; it draws with the general one until its own is built.
    // Built behind the program's first and kept in the pack. XBOX360_GENERAL=0: none; tests': 2 nothing else drawn with,
    // 3 every program's and nothing else, 4 that for half of all recipes.
    static constexpr size_t GENERAL_STEPS = 200;
    static int general_mode();
    static bool is_long(const XBOX360::XENOS::shader &ps) { return ps.program.steps.size() >= GENERAL_STEPS; }
    bool has_general(const XBOX360::XENOS::shader &ps) const { return general_mode() && (general_first || is_long(ps)); }
    // Where every pipeline is built whole, with the interpreter to draw meanwhile: every pair of programs has a general variant,
    // which draws for all its others while those are built. Of 320 s of compiling that Rise of the Tomb Raider's opening film
    // asked for within its 50 s, 75 were for the first variant of each of its 418 pairs, the rest for others of the same. It is
    // compiled in front for every pair (general_always), the draw's own behind it, before all that no draw asked for (pack_ahead):
    // one compile draws for every state the pair is drawn in. XBOX360_GENERAL_ALWAYS=0 (a test's): in front only where its pixel
    // program is compiled already, else the draw's own. (A 15 W laptop, that game's first start with nothing found on its disc,
    // pictures in its menu's 20 s, its film's 40 s and its ridge's 35 s, and pauses of 250 ms and more: the general one in front
    // 490, 794, 835 and 6.9 s; the draw's own 485, 745, 743 and 8.4 s; both with three threads for such work.)
    // XBOX360_GENERAL_FIRST=0: the long ones alone.
    bool general_first{}, general_always{};
    // Where every pipeline is built whole a general variant keeps its draw's early tests (general_keeps), so a program drawn
    // both with the alpha test and without has two. XBOX360_GENERAL_EARLY=0 (a test's): one, without them.
    static inline u32 general_keeps{};
    // (Whether a recipe writes any colour: with the early tests and none written its pipeline has no pixel stage, draws_pixels.)
    static bool writes_colour(const recipe &r) {
        u32 written = 0;
        for (u32 i = 0; i < 4; ++i)
            if (r.color[i]) written |= r.mask >> (4 * i) & 0xf;
        return written != 0;
    }
    static recipe general_of(recipe r) {
        r.depth_export &= ~(NAMED & ~general_keeps);
        r.fetches = {};
        r.vs_guards = r.ps_guards = 0;
        return r;
    }
    // A draw that shows nothing of its pixel program: it writes no colour (fixed_state_of's masks), drops no pixel and has no depth
    // of its own (early_possible, and the alpha test off: what EARLY_TESTS stands for, also where no draw is given it). The shader
    // interpreter runs none of the program's steps for it. (Far Cry 3 marks its lights' pixels in the stencil buffer with the
    // lights' programs still bound, 170 to 290 steps: run for every pixel of the screen, four such draws took 0.4 to 0.9 s of a
    // picture on a Radeon Vega 6 until their pipelines were built.)
    static bool pixels_idle(const recipe &r, const XBOX360::XENOS::render_command &c);
    // Its own pipeline has no pixel stage where the device takes one without (no_pixel_stage): no general variant for it, whose
    // pixel stage is the whole program, compiled for nothing (0.3 to 0.5 s each on AMD's Windows driver).
    bool general_for(const recipe &own, const XBOX360::XENOS::render_command &c) const {
        return has_general(*c.ps) && !(no_pixel_stage && pixels_idle(own, c));
    }
    u64 interp_idle{}; // interpreted draws of pixels_idle
    // Such a draw's own pipeline with its vertex program's form (open_layouts) stands in for it instead: one the driver has
    // compiled behind the progress bar, each form once with no stage behind it (warm_ahead), so some ms at the draw. Its own, with
    // the program as bound, is built behind as a general variant's is. (The opening film of Rise of the Tomb Raider begins with
    // its shadows' draws, some 25 vertex programs bound for the first time with a pixel program that shows nothing: 200 to 530 ms
    // each on every compile thread at once, and the pipelines of the pictures' draws behind them.) Not a rectangle list's: its
    // vertex module is another.
    [[nodiscard]] bool stageless_for(const recipe &own, const XBOX360::XENOS::render_command &c) const {
        return inputs_kept && open_layouts && !open_states && no_pixel_stage && own.vs && own.prim != 8 && (own.depth_export & EARLY_TESTS) &&
               pixels_idle(own, c) && forms.contains(own.vs);
    }
    [[nodiscard]] recipe stageless_at(const recipe &r) const {
        recipe any = r;
        any.vs = forms.at(r.vs);
        any.depth_export &= ~GUARDS_KNOWN;
        any.vs_guards = {};
        return any;
    }
    std::unordered_set<u64> stageless_warmed; // the forms compiled so, or queued to be
    u64 bare_queued{};
    u64 general_asked{}, general_draws{}, general_waits{}, general_waits_ns{};
    // That variant where the compile threads have built it; asked for, behind what draws wait for, where they do not know it.
    VkPipeline pack_general(const recipe &general, const XBOX360::XENOS::shader &vs, const XBOX360::XENOS::shader &ps, bool soon = false, u64 cost = 0,
                            bool spare = false);
    // Whether the driver has compiled a general variant's vertex program, beside any pixel program (the pack's `compiled`).
    [[nodiscard]] bool pack_vertex_compiled(const recipe &general) const;
    // With fast_linking its halves alone, the pipeline linked of them at the draw.
    void general_halves(const recipe &general, const XBOX360::XENOS::shader &vs, const XBOX360::XENOS::shader &ps);
    // With fast_linking a general variant costs two halves, so every program may have one, not the long ones alone: its next
    // variant then draws with it at once, where the draw stood waiting for its own halves (Rise of the Tomb Raider's first
    // scene of play on a Steam Deck: 79 pipelines waited for, 1.3 s, not one of a shader the pack did not know). As the
    // pack opens every pair of shaders it knows in a state gets one, and in play a pair at its second variant. By eleven games'
    // lists, the last tenth met after the rest: 799 of 1,197 new recipes with nothing at hand, 1,068 where only the pairs with
    // two variants have one. Its halves are not kept in the pack's file: they follow from its recipes.
    bool stands_in() const { return fast_linking && general_mode() == 1; }
    static u64 stand_in_key(const recipe &general) { return part_key(general, VERTEX_HALF) ^ std::rotl(part_key(general, PIXEL_HALF), 1); }
    std::unordered_map<u64, u64> stand_ins; // the pairs met, by stand_in_key: the one variant known, 0 once there were two (the worker's)
    void stand_in_met(const recipe &r, u64 key, const recipe &general);
    u64 stand_in_opening{}, stand_in_asked{}, stand_in_draws{};
    // Where the device can leave a pipeline's drawing state to the draw (interp_dynamic's states) a program's general variant is
    // more general yet: its tests, blending, culling, masks and primitives' class are the draw's, so one stands in for the
    // program in every state it is drawn with; what is left in it are the inputs it takes, the sample count and the targets'
    // formats (each its own recipe: a pipeline names its render pass. Where the device leaves the samples and the coverage to the
    // draw too, vk_context::dynamic_samples, all of a program's are one piece of code to the driver, on RADV: the first pixel half
    // of Rise of the Tomb Raider's programs takes 55 ms at the mean, each other one 0.03). By Rise of the Tomb Raider's list of 8,432 recipes: 592 pixel and 289 vertex halves, where the general ones of
    // each state are 1,312 and 1,070 and every recipe's own 4,350 and 1,490. Of the last 628 recipes met, 461 found no half of
    // their own there, 154 none of the general ones, 99 none of these, each a program's first draw. A draw that finds neither its
    // own nor this asks for this alone, its own whole one built behind the game. XBOX360_OPEN=0 (tests'): none; 2: nothing but these.
    // Its pictures are not its program's own to the last bit: 51 of 921,600 pixels by 1 or 2 of 255 in a recording of that game on
    // RADV (at most 116 in another picture of it), where its own halves linked are the same as its own whole pipeline to the pixel.
    // Its own takes the draws over as it is built: some minutes after a first visit no draw was left on an open one.
    u8 open_states{};
    // An open variant's vertex half with its vertices' layout open as well (UCODE::open_layout): one for all that a program is bound
    // with, taking the layout from the draw's constants (OPEN_LAYOUT_AT), so that it can be built from the program as the game loaded
    // it, before its draw. Its recipe's vertex program is the form's hash. The first ridge of Rise of the Tomb Raider brings 108 vertex
    // programs in one picture: a half for each, on all four compile threads at once, were three pauses of 0.2 s on a Steam Deck.
    // XBOX360_OPEN_LAYOUT=0 (tests'): none.
    bool open_layouts{}, open_layouts_whole{};
    std::unordered_map<u64, u64> forms; // by a bound program's hash. The worker's.
    void note_form(const XBOX360::XENOS::shader &vs);
    // Where every pipeline is built whole (general_first), a general variant's pixel module reads every interpolator
    // (INPUTS_KEPT). AMD's Windows driver compiles a pipeline's vertex program again for each set of interpolators the pixel
    // program beside it reads: one vertex program with eight pixel programs it had compiled, 135 to 242 ms each; 214 ms once and
    // 1 to 2 ms after with pixel programs that read them all. A pair's general variant is then of two programs the driver has
    // compiled wherever each was drawn, or compiled behind the progress bar, with any other. (Of the 131 pipelines of 50 ms and
    // more that the opening film of Rise of the Tomb Raider's draws had nothing for, with every program of its disc compiled
    // before its start: 86 had a pixel program compiled so, beside a vertex program compiled with another.)
    // XBOX360_INPUTS_KEPT=0 (a test's): as the program reads them.
    bool inputs_kept{};
    // Such a general variant leaves its state to the draw as well (general_open; set_state, as an open pipeline's of open_of):
    // one pipeline for every state its pair of programs is drawn in. Of the 958 that a first start of Rise of the Tomb Raider
    // asked for with both programs compiled before, 464 differed from another in their depth test and culling alone: some 4 ms
    // of a compile thread each while the batch waited for them (pack_settle), 0.86 s of the 1.1 s that the first picture of its
    // opening film took. Its write mask with them: AMD's Windows driver compiles the pixel program again for a mask that is
    // part of the pipeline, not for one the draw sets. XBOX360_GENERAL_OPEN=0 (a test's): a pipeline for each state.
    bool general_open{};
    u32 general_mode_kept{8}; // what of a recipe's mode such a pipeline keeps: alpha to coverage; depth clamping where the draw cannot set it
    void general_opened(recipe &any) const { // (as open_of's)
        if (!general_open) return;
        any.prim = any.prim == 8 ? 8 : any.prim == 1 ? 1 : any.prim == 2 || any.prim == 3 ? 2 : 4;
        any.mode &= general_mode_kept;
        any.depth = any.restart = 0;
        any.mask = 0xffff;
        any.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
    }
    [[nodiscard]] recipe general_whole(const recipe &r) const {
        recipe any = general_of(r);
        if (inputs_kept) any.depth_export |= INPUTS_KEPT;
        general_opened(any);
        return any;
    }
    // (with open_given) the open one given is a whole pipeline: such a general variant, of the draws' own layout; or, with
    // mixed_given, of the interpreter's
    bool whole_given{};
    // Where the general variant's vertex program is not compiled yet (a rectangle list's, which no form stands for; one found
    // on no disc): its pixel program, compiled, beside the interpreter's vertex stage, as open_mixed's linked halves. The
    // interpreter runs the vertices, a few of a rectangle; every pixel is compiled code's. (The first picture of Rise of the
    // Tomb Raider's first scene: twelve rectangle lists' vertex programs new to the driver, 0.3 s each for a thread, their passes
    // over the whole picture the interpreter's meanwhile: 1.2 s of the GPU.) The recipe's vertex program is 0 (mixed_of).
    // XBOX360_GENERAL_MIXED=0 (a test's): none. Every general variant is then a pipeline of the interpreter's layout, as the
    // open halves are (open_layout): AMD's Windows driver compiles a pixel program again for another layout (50 to 70 ms for
    // each beside the interpreter's vertex stage, compiled before in the draws' own layout; 4 ms in one layout).
    bool general_mixed{};
    std::array<bool, 2> mixed_warmed{}; // the interpreter's vertex stage compiled ahead beside such a pixel program: plain, rectangles'
    // The general variant a draw asks for. Where every pipeline is built whole and layouts are open (open_layouts without
    // open_states), its vertex program is the form's: the module that takes the layout from the draw's constants, the same for
    // every layout the game binds the program with, and so one the driver can have compiled before the first draw, from the
    // program as it is on the game's disc. The draw's own pipeline, built behind, has the program as bound. (A game binds a
    // vertex program to a layout at its first draw with it: of the 191 Rise of the Tomb Raider drew up to its film, 5 were in
    // its memory before their draws, and none as drawn on its disc.)
    [[nodiscard]] recipe general_at(const recipe &r) const {
        recipe any = general_whole(r);
        if (open_layouts && !open_states && any.vs && (any.prim != 8 || open_rectangles))
            if (const auto form = forms.find(any.vs); form != forms.end()) any.vs = form->second;
        return any;
    }
    // A rectangle list's as well (XBOX360_OPEN_RECTANGLES=1, a test's): its vertex module is another (three corners' programs
    // and the fourth from them), compiled for each form behind the progress bar too (warm_ahead). Off: with the layout open
    // AMD's Windows driver took 3.4 s at the median for one such module, 6.3 s for one in ten (713 of them 2,600 s of the
    // threads), against 0.3 s with the program as bound. (The first picture of Rise of the Tomb Raider's first scene asked for
    // 15 pipelines of rectangle lists whose vertex programs nothing had compiled.)
    bool open_rectangles{};
    std::unordered_set<u64> rectangles_warmed; // the forms compiled so, or queued to be
    [[nodiscard]] recipe open_of(const recipe &from) const {
        recipe r = general_of(from);
        r.depth_export &= ~NAMED;
        r.prim = r.prim == 8 ? 8 : r.prim == 1 ? 1 : r.prim == 2 || r.prim == 3 ? 2 : 4;
        r.mode &= 8;
        r.depth = r.mask = r.restart = r.wire = 0;
        r.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
        r.depth_export |= OPEN_STATE;
        // A draw that writes no colour and drops no pixel has no pixel stage (draws_pixels), whatever its program: one variant for
        // all of them. (Rise of the Tomb Raider's first visit: 40 of the 456 pixel halves its draws asked for, each compiled for
        // nothing.)
        if (open_layouts && r.vs && r.prim != 8)
            if (const auto form = forms.find(r.vs); form != forms.end()) r.vs = form->second;
        u32 written = 0;
        for (u32 i = 0; i < 4; ++i)
            if (from.color[i]) written |= from.mask >> (4 * i) & 0xf;
        if (no_pixel_stage && (from.depth_export & EARLY_TESTS) && !written)
            r.ps = 0, r.interpolators = 0, r.param_gen = xenos_shader_generator::NO_PARAM_GEN,
            r.depth_export = OPEN_STATE | EARLY_TESTS;
        return r;
    }
    // The last pipeline that pipeline() or linked_waited() gave is an open one: the state to set with it (set_state).
    bool open_given{};
    recipe open_state;
    u64 open_draws{}, stageless_draws{}; // (the second: those of them with no pixel stage, open_of)
    // An open pixel half linked with the interpreter's vertex half (open_mixed): a vertex program not built yet, of a pixel program
    // that is, runs its few vertices from its steps while every pixel is compiled code's. Direct3D writes the vertices' layout into
    // a vertex program as it binds it, so none of them can be built from the game's memory before its draw as the pixel programs
    // are (build_open_ahead). The recipe's vertex program is 0. XBOX360_MIXED=0 (tests'): none.
    bool open_mixed{};
    bool mixed_given{}; // beside open_given
    u64 mixed_draws{};
    [[nodiscard]] static recipe mixed_of(recipe open) {
        open.vs = 0;
        return open;
    }
    // The open halves' layout is the interpreter's: the draw's own sets, its steps' and the longer push constants.
    [[nodiscard]] VkPipelineLayout open_layout() const { return interp_layout ? interp_layout : layout; }
    // For a draw past the interpreter's bound, which has to wait: its own or the general one, whichever is there first. Null
    // where the general one is no sooner to be had than its own. Metal keeps what it compiled of a shader: the general one in one
    // more state is a few ms there, its own with a new module 100-200.
    VkPipeline general_waited(const XBOX360::XENOS::render_command &c, u32 interpolators, u32 param_gen, bool rounds = false);
    recipe recipe_of(const XBOX360::XENOS::render_command &c, u32 interpolators, u32 param_gen,
                     const std::array<VkFormat, 4> *in_pass, bool rounds = false) const;
    // A draw's pipeline, its shaders' modules made with it; `in_pass`: for the pass open with those
    // colour formats, where the draw writes no colour to the targets it differs in (those attachments
    // masked off).
    VkPipeline pipeline(const XBOX360::XENOS::render_command &c, u32 interpolators, u32 param_gen, std::string &error,
                        const std::array<VkFormat, 4> *in_pass = nullptr, bool rounds = false);
    // A recipe's state beside its shaders and formats, as Vulkan takes it: baked into its pipeline (make_pipeline), or set while
    // drawing where the pipeline is the interpreter's and leaves it dynamic (interp_dynamic).
    struct fixed_state {
        VkPrimitiveTopology topology{};
        bool restart{};
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        std::array<VkPipelineColorBlendAttachmentState, 4> attachments{};
        u32 attachment_count{};
        u32 msaa{};      // recipe::msaa and mode's bit 3: set while drawing with an open variant alone (vk_context::dynamic_samples)
        bool coverage{};
    };
    static fixed_state fixed_state_of(const recipe &r, u32 unblended);
    [[nodiscard]] std::vector<VkDynamicState> dynamic_states(bool open, bool colour, bool samples) const;
    void set_state(VkCommandBuffer cb, const recipe &r, bool samples);
    static void make_state(const vk_context *vk, VkCommandBuffer cb, const fixed_state &s, bool samples);
    // A recipe's pipeline from its modules and render pass, the targets in `unblended` (a bit each)
    // drawn unblended as the device cannot blend their formats. Any thread; into `cache`.
    // A pipeline in parts, where the driver links them fast (vk_context::fast_link): its vertex half (the vertex shader and the
    // rasterizer) and its pixel half (the pixel shader and the depth state) are built by the pack's threads, each once for all the
    // pipelines that hold it; the vertex input and the outputs hold no shader. A draw whose whole pipeline is not built links the four
    // (0.01 ms on RADV, where the whole takes 40 at the median) and goes on with that until the whole one is in. XBOX360_FAST_LINK=0:
    // none of this; =only: the linked ones for good, no whole one built (what the missing optimization across them costs).
    // (EXPORT: no part of one but a memory export's compute pipeline, export_pipeline, among the pack's jobs.)
    enum part : u8 { WHOLE, VERTEX_INPUT, VERTEX_HALF, PIXEL_HALF, OUTPUTS, EXPORT };
    u8 fast_linking{}; // 0 off, 1 on, 2 only
    [[nodiscard]] static u64 part_key(const recipe &r, part which);
    [[nodiscard]] bool draws_pixels(const recipe &r, u32 unblended) const; // false: no pixel shader in its pipeline (no_pixel_stage)
    // (`with`: the interpreter's layout, for a part of its pipelines, as make_pipeline's.)
    VkPipeline make_part(const recipe &r, part which, VkShaderModule module, VkRenderPass pass, u32 unblended, VkPipelineCache cache,
                         VkPipelineLayout with = VK_NULL_HANDLE) const;
    // The interpreter's pipeline for a state (interp_recipe's): where the device links parts fast, of its parts, so that its code is
    // compiled once for each size, kind and rectangles (some 1.5 s each), whatever targets and samples a state has; else whole. Any
    // thread's.
    VkPipeline make_interp(const recipe &r, VkRenderPass pass, u32 unblended, VkPipelineCache cache) const;
    mutable std::array<std::mutex, 13> interp_code; // held while a part's code is compiled: the next state with it finds it in the cache
    // The recipe's pipeline linked from its halves, or nothing where one is not built (`ask`: queued then, in front of everything).
    VkPipeline linked_pipeline(const recipe &r, u64 key, bool ask);
    VkPipeline link_halves(const recipe &r, VkRenderPass pass, u32 unblended, VkPipeline vertex, VkPipeline pixel);
    // How a whole pipeline not built yet is missed: the last batch that drew with its open variant instead, and what that likely cost
    // (interp_estimate's units, that batch's so far and the one's before). The worker's to write, the compile threads' to read
    // (shader_pack::most_needed).
    struct needed_mark {
        std::atomic<u64> batch{}, cost{}, before{};
        void drawn(u64 now, u64 c) {
            constexpr auto any = std::memory_order_relaxed;
            const u64 so_far = cost.load(any);
            if (batch.load(any) == now) return cost.store(so_far + c, any);
            before.store(so_far, any), cost.store(c, any), batch.store(now, any);
        }
    };
    struct linked_one {
        VkPipeline p{};
        u64 seen{};   // batch_builds when its whole pipeline was last looked for
        bool open{};  // its program's open one (open_of), under that one's key too; without fast_linking: its general variant
        bool stageless{}; // that one without a pixel stage
        needed_mark *mark{}; // its whole one's, not built yet
        u64 cost{};          // of one draw with it, for that
        bool states{};       // without fast_linking: it leaves its state to the draw (general_open)
        u64 early{};         // p is the general variant without the early tests: the key of the one with them, not built yet (general_keeps)
    };
    void open_drawn(linked_one &l, u64 key, const XBOX360::XENOS::render_command &c);
    std::unordered_map<u64, linked_one> linked;
    std::unordered_map<u64, VkPipeline> small_parts;
    std::vector<VkPipeline> own_halves; // =only in a replay: each draw's own two, kept as long as the pipelines linked of them
    u64 batch_builds{}; // pack_builds() as the batch began: a whole pipeline takes a linked one's place at a batch's first draw with it, not later
    u64 links_made{}, link_ns{}, link_draws{}, link_plain_draws{}, links_without{};
    // A line a minute while draws use linked pipelines: how many did, of how many commands (the batches' sizes: no count at a draw).
    u64 link_commands{}, link_said_draws{}, open_said_draws{}, link_said_commands{};
    std::chrono::steady_clock::time_point link_said{};
    void say_links();
    void dump_found(); // (XBOX360_FOUND_DUMP, a test's)
    VkPipeline make_pipeline(const recipe &r, VkShaderModule vs, VkShaderModule ps, VkRenderPass pass, u32 unblended,
                             VkPipelineCache cache, VkPipelineLayout with = VK_NULL_HANDLE, bool only_held = false) const;
    // The targets of a recipe the device cannot blend into while it asks to blend (reported).
    u32 unblended_of(const recipe &r);
    // The game's shader pack (shader_pack_folder, set before setup): the pipelines the game drew with
    // in earlier runs built by compile threads from the start, the new ones kept. With it, the
    // driver's pipeline caches, saved per game and device. xenos_shader_pack_vk.cpp.
    std::string shader_pack_folder;
    struct shader_pack;
    std::shared_ptr<shader_pack> pack;
    // Where a job draws wait for goes among its queue's: in front of all, or behind those they wait for already (a later batch's).
    enum class place : u8 { FRONT, BEHIND };
    VkPipelineCache pipeline_cache{}; // the worker's
    u64 translator_stamp{};           // the skeletons and the translator's build: a cache made by another is dropped
    void open_pack();
    void close_pack();
    // A pipeline the pack's compile threads built or are building: theirs, waited for; null where
    // the worker is to build it (they then will not).
    // `async` (a draw's own pipeline, async_pipelines): one not begun goes to the front of its
    // thread's queue, one being built is waited for `wait_ms` at most, and `not_ready` says the draw
    // is to go without it. `interp`: an interpreter's state (its own lane), one not begun waited for
    // too, as with `wait_pending`.
    VkPipeline pack_take(u64 key, bool async, bool &not_ready, bool interp = false, u32 wait_ms = 2, bool wait_pending = false);
    void pack_note(const recipe &r, const XBOX360::XENOS::shader &vs, const XBOX360::XENOS::shader &ps);
    void pack_note_export(const XBOX360::XENOS::shader &vs);
    // A pipeline the pack's threads have built, taken; nothing else asked (no job moved, no wait).
    VkPipeline pack_built(u64 key);
    [[nodiscard]] u64 pack_builds() const; // how many those threads have built (no lock)
    // A half from the pack's threads, or nothing; `ask`: queued in front where it is not known.
    VkPipeline pack_half(const recipe &r, part which, VkRenderPass pass, u32 unblended, bool ask, place where = place::FRONT);
    // A batch's draws whose pipelines are new, before it is recorded: each to the front of the pack's
    // compile threads' queues, so a level's first pipelines build side by side rather than one at a
    // time at their draws (Deus Ex: Human Revolution's first load, 70 s). Its draws' pipelines are
    // taken from the threads as the pack's (pack_take).
    VkPipeline pack_ahead(const XBOX360::XENOS::render_command &c, const std::array<VkFormat, 4> *in_pass = nullptr, bool rounds = false,
                          place where = place::FRONT);
    // The general variants asked for whose two programs the driver has compiled (quick_asked: there are some): each some ms on
    // a compile thread, and waited for before the batch's draws, which would be the interpreter's for it. The first picture of
    // Rise of the Tomb Raider's first scene: 697 of its 724 draws were, most of them of programs compiled behind the progress
    // bar, a pause of 1.6 to 3.1 s. While they come (threads are kept for them, shader_pack::quick_threads): until none came for
    // SETTLE_STALL_US, and SETTLE_MOST_US in all: one the
    // driver compiles after all is the interpreter's as before. XBOX360_SETTLE=0 (a test's): not waited for.
    void pack_settle();
    bool quick_asked{};
    static constexpr u64 SETTLE_STALL_US = 40'000, SETTLE_MOST_US = 500'000;
    u64 settles{}, settled{}, settle_left{}, settle_ns{}, settle_most_ns{};
    // The pipelines of the batches still to come (coming) asked for, each batch once: on the worker, where a batch asked for new
    // ones itself and while a draw waits for one. A new scene's batches each met a state of the interpreter's not built yet, and
    // waited for theirs one after the other (three times 200 ms in a pause of 870, Dragon's Dogma's opening on Metal). Where their state is dynamic: not, until it is timed
    // there (XBOX360_LOOK_FURTHER=1 or 0: on or off).
    void look_further();
    // Waits `ms` at most, the pack's lock `held`, until `there`: let go every 4 ms to look further, for what was handed over since.
    template<typename There>
    bool pack_wait(std::unique_lock<std::mutex> &held, u32 ms, const There &there);
    u64 looked_further{}; // batches
    // A draw's own pipeline where it is made already; nothing is changed or asked for (another thread may ask while the worker
    // makes no pipeline).
    // Whether a draw's depth has to be rounded as EDRAM holds it: it tests for equality with depths that came back from
    // EDRAM's words (target::words), or leaves its own among them for such a draw to meet. The latter only in a target where
    // one has (target::words_equal), for a draw that exports its depth has no early test; the former only where no draw has left
    // its own unrounded since those came (target::unrounded_at).
    bool depth_rounds(const XBOX360::XENOS::render_command &c, const target *zt) const;
    u64 rounded_draws{};
    void words_cleared(target &t, i32 x0, i32 y0, i32 x1, i32 y1); // its tiles in there, whole, hold no words now
    u64 words_clock{1}; // draws among such depths, and their comings
    VkPipeline pipeline_there(const XBOX360::XENOS::render_command &c) const;
    u64 ahead_queued{};
    // A draw's interpolator count and generated-parameter register (its pipeline's inputs).
    static void draw_inputs(const XBOX360::XENOS::render_command &c, u32 &interpolators, u32 &param_gen);
    // Pipelines the worker built at a draw (each a stall) and their time; those the pack's threads
    // built, and the waits for them (XBOX360_PIPELINE_REPORT=1 prints them at teardown).
    u64 draw_builds{}, draw_build_ns{}, draw_build_max_ns{}, pack_hits{}, pack_waits{}, pack_wait_ns{};
    u64 stall_lines{}; // draws' pipeline stalls logged, stamped (the first 2000)
    void helpers_finish(); // helpers->finish(), its time the job's
    // What the worker's job has waited in so far, and what it drew by the interpreter.
    struct job_account {
        // Earlier batches' fences (and, of those, the batches that hold interpreted draws: their cost and parts), this
        // batch's own parts' fence, the retired batches' results taken into RAM.
        u64 fence_ns{}, fence_cost{}, parts_ns{}, results_ns{};
        // Pipelines built on this thread, waited for whole, waited for a moment while a compile thread built them
        // (and how many of those moments ended without it), the interpreter's states built or waited for.
        u64 built_ns{}, waited_ns{}, moment_ns{}, state_ns{};
        // The textures' helpers finishing.
        u64 helpers_ns{};
        u32 fences{}, fence_parts{}, built{}, waited{}, moments{}, moments_without{}, states{};
        u32 commands{}, interpreted{}, parts{}, costly{}, left_out{};
        u64 cost{};
        // Its phases (they hold the waits above): before recording, the textures, looking ahead for the batch's pipelines, the
        // wait for those a thread has in some ms (pack_settle), recording its passes and draws, the copies' pipelines made at
        // a copy (copy_pipeline).
        u64 before_ns{}, textures_ns{}, ahead_ns{}, settle_ns{}, draws_ns{}, copies_ns{};
        u32 settled{}, copies{};
    } job_now;
    u64 job_lines{};
    static u64 ns_between(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
    }
    static u64 ns_since(std::chrono::steady_clock::time_point from) { return ns_between(from, std::chrono::steady_clock::now()); }
    // Draws never wait for their pipeline (XBOX360_ASYNC_PIPELINES=0: they do): one not built yet
    // is queued for the pack's compile threads and the draw left out until it is (a moment's missing
    // effect, where waiting had stood the game still: Deus Ex's walks, 0.8-1.3 s a pipeline on the
    // efficiency cores, gaps of up to 5 s). pipeline() sets pipeline_not_ready for such a draw.
    bool async_pipelines = [] {
        const char *v = test_env("XBOX360_ASYNC_PIPELINES");
        return !(v && v[0] == '0');
    }();
    bool pipeline_async{}, pipeline_not_ready{};
    u64 draws_left_out{}, left_out_lines{};
    // A draw that would be left out (its own pipeline not built, and not the interpreter's to draw) first waits for a
    // compile thread to build that pipeline: left_out_wait_ms at most over one batch's draws (XBOX360_LEFT_OUT_WAIT=ms;
    // 0: left out at once), and past it is left out. A game takes a GPU that stands still for about 5 s for hung, and
    // one pipeline has taken longer than that to build. pipeline_waited: that wait, `wait_ms` less what it took.
    u32 left_out_wait_ms{};
    u64 draws_waited_for{}, draws_waited_ns{};
    // The player's choice ("xbox360_unready_draws"; the host renderer sets it before a batch): a draw whose pipeline is not
    // built yet holds nothing up. No draw waits for a pipeline, its own or the interpreter's, and the interpreter draws only
    // what INTERP_BOUND_UNREADY allows in a submission (about 20 ms of a Radeon Vega 6); the rest are left out until theirs
    // are built. Not for the first batches: with the boot animation's first draws left out the console took its GPU for
    // hung, one boot in 8 to 16. And only draws into what is made again all the time (unready_plan): what is missing from
    // a map made once would be missing for good. `leaving_out`: so for this draw.
    bool leaving_out{};
    struct early_programs {
        std::mutex lock;
        std::unordered_map<u64, std::chrono::steady_clock::time_point> known; // by shader::hash
        std::unordered_set<u64> asked;                                       // those a draw's pipeline was made with here
        std::vector<float> ahead_s;                                          // of the pixel programs among them, found before
        // Those a draw had before a pass found them: when, how long, and how much later one did (none: never), named in the report.
        struct missed_program {
            u64 hash{};
            u32 steps{};
            std::chrono::steady_clock::time_point at{};
            float found_after{-1};
        };
        std::vector<missed_program> misses;
        std::vector<std::pair<u64, std::vector<u32>>> to_explain; // (XBOX360_SCAN_MISSES=1)
        u64 looks{}, looks_ns{}, looks_most{}, looks_found{}, looks_pages{}; // programs_looked_for
        u64 passes{}, busy_ns{}, most_ns{}, pixel{}, asked_pixel{}, asked_vertex{}, known_vertex{};
        // Its long pixel programs (has_general) to be built before a draw asks for them (build_ahead).
        struct program {
            std::shared_ptr<XBOX360::XENOS::shader> ps;
            u32 interpolators{}, param_gen{};
            u32 outputs{}; // outputs_of
            u64 pass{};    // the pass that found it
            // Read from the game's disc or an executable, not found in its memory: the game has not loaded it, so the states
            // drawn so far are not its own (the console's start-up pictures, the scene before).
            bool disc{};
            [[nodiscard]] bool several() const { return outputs > 1; }
        };
        std::vector<program> to_build;
        // Vertex programs of the disc: one stands beside a found pixel program where no state it may be drawn in is known yet
        // (warm_ahead), and is compiled with it.
        std::vector<u64> beside;
        size_t beside_next{}, beside_warmed{}; // (the first so many of them stood beside one at least)
        program beside_ps{};                   // the pixel program last queued so: beside those no other is left for
        bool beside_has{};
        // The vertex programs found that write memory, not queued yet: nothing stands in for a memory export (export_pipeline).
        std::vector<std::shared_ptr<XBOX360::XENOS::shader>> exports;
        // With open_layouts the vertex programs found, each form once, to be built open (build_forms_ahead), the newest last.
        std::vector<std::shared_ptr<XBOX360::XENOS::shader>> forms_new;
        std::unordered_set<u64> forms_known;
        u64 forms_queued{}, forms_asked{}, forms_asked_known{}; // (of those a draw had: with a form, and it found before)
        struct laid_late {
            u64 hash{}, form{};
            const char *why{}; // it has no form, or no table; null: not found before its draw
        };
        std::vector<laid_late> forms_missed;
        // The programs a form's module can be made of, by their coarse form (UCODE::open_layout::coarse): each one's form and words.
        // A bound program with interpolators taken out has no stored one's form; it takes the module of one it fits (note_form).
        std::unordered_map<u64, std::vector<std::pair<u64, std::vector<u32>>>> coarse;
        u64 forms_fitted{};
        std::vector<std::pair<bool, std::vector<u32>>> found_words; // (XBOX360_FOUND_DUMP, a test's: every program found, pixel or not)
        u64 exports_queued{};
        // With open_states every pixel program found, by its outputs: looked at again when the likeliest targets change.
        std::array<std::vector<program>, 5> all;
        std::array<bool, 5> again{};
        std::atomic<bool> fresh{}, missed{};
        u64 queued{}, taken{};
        std::array<u64, 3> queued_in{}; // of those, by their turn (open_wish)
        std::unordered_set<u64> keys; // their pipelines'
    } early;
    // The states long pixel programs were drawn in, by one colour target or several: the likeliest for one not drawn yet.
    struct long_states {
        std::unordered_map<u64, std::pair<u32, recipe>> seen;
        u64 best{};
    } long_states_of[2];
    // The same by the number of targets a program writes: AMD's Windows driver compiles one again for another number of them.
    std::array<long_states, 4> states_writing;
    u32 targets_most{}; // the most colour targets a state noted so had
    // Of the states noted for programs that write so many, the one with several targets used most.
    static const recipe *several_of(const long_states &of) {
        const recipe *best = nullptr;
        u32 times = 0;
        u64 at = 0;
        for (const auto &[key, state] : of.seen)
            if (state.second.color[1] && (state.first > times || (state.first == times && key > at))) best = &state.second, times = state.first, at = key;
        return best;
    }
    void note_long_state(const recipe &r, u32 outputs);
    // What targets the game draws into, by the number of colours its programs write: their formats and samples, and whether the
    // pixels' alpha goes to their coverage (recipe::mode's bit 3: 77 of the 254 pixel halves Red Dead Redemption's first town asked
    // for), the likeliest first. (Not by the number of targets: Far Cry 3's materials write four colours and it binds three.) A
    // program found in memory is built as its open variant (open_of), which needs no more of a draw than that, for the first
    // SETS_AHEAD of them. Of what the draws of a first visit asked for, that much was known a second and more before, with three
    // sets by the number of targets and with six so: Rise of the Tomb Raider 69 and 92 in a hundred, Far Cry 3 48 and 90, Red Dead
    // Redemption 33 and 60.
    struct target_set {
        u32 msaa{}, coverage{};
        std::array<u32, 4> color{};
        u32 times{};
    };
    std::array<std::vector<target_set>, 5> target_sets;
    static constexpr size_t SETS_AHEAD = 6;
    // The open pixel halves of found programs that are still to be queued, the first to be built on top (a heap): every program's
    // for its likeliest targets before any program's second, of those what the last pass over the memory found (a game draws with
    // what it loaded last: of 1,500 Rise of the Tomb Raider brings in the 7 s before its first menu a Steam Deck builds 450, and the
    // menu draws with 166), and of those the longest program, whose build is the longest wait for a draw (19 ms at the median there,
    // 800 the longest; the shortest first left twice as long a pause). Then, where the samples and the
    // coverage are part of a half's code (without vk_context::dynamic_samples), the likely sets that differ in those; those that
    // differ in formats alone last, as the driver has their code by then (0.03 ms each on RADV). Handed to the compile threads
    // FOUND_WAITING at a time, so what is found or learned of the targets meanwhile still takes its place. The worker's.
    enum turn : u8 { LIKELIEST, OTHER_SAMPLES, OTHER_FORMATS };
    static constexpr u32 LONG_STEPS = 256;
    struct open_wish {
        turn when{};
        u32 steps{};
        early_programs::program program;
        target_set into;
        // Too long for the interpreter to draw with in passing: a draw waits for its half, so it goes before every shorter one, whatever
        // pass found it (Rise of the Tomb Raider's first start on a Steam Deck stood 0.9 and 0.8 s for programs of 641 and 602 steps
        // found 7 and 13 s before, behind the short ones of later passes).
        [[nodiscard]] bool is_long() const { return steps >= LONG_STEPS; }
        [[nodiscard]] bool operator<(const open_wish &o) const {
            return when != o.when ? when > o.when : is_long() != o.is_long() ? o.is_long() : program.pass != o.program.pass ? program.pass < o.program.pass : steps < o.steps;
        }
    };
    std::vector<open_wish> open_wishes;
    static constexpr size_t FOUND_WAITING = 64;
    void wish_open(const early_programs::program &program);
    // The colours a pixel program writes, up to its last; one at least (what an unwritten target takes).
    static u32 outputs_of(const XBOX360::XENOS::shader &ps) {
        return std::clamp(static_cast<u32>(std::bit_width(ps.program.colors)), 1u, 4u);
    }
    // Those met at all, and of them the ones build_open_ahead has yet to see: what a draw into one needs of no program is built as
    // the first recipe that names it is noted (the interpreter's vertex half, for a vertex program not built yet, and the pixel
    // half without a stage).
    std::unordered_set<u64> targets_met;
    std::vector<recipe> targets_new;
    void note_targets(const recipe &r, u32 outputs);
    void build_open_ahead();
    // Before the pixel programs' halves: a found vertex program is far likelier to be drawn with (198 of 434 of Far Cry 3's first start,
    // of its pixel programs 363 of 2,625), and none of them was known before its draw until now.
    // Each once, for the likeliest target: the driver has its code then, and the same for a draw's own target is a moment.
    bool build_forms_ahead(); // whether some are left
    static constexpr size_t FORMS_WAITING = 24; // at a time, so that the newest found still go first
    void build_exports_ahead();
    void warm_ahead();
    // Whether the game draws a scene or loads one (shader_pack::spare_full): so many commands in a quarter of a second are a scene's,
    // 130 a picture at 30 a second (a loading screen's are 10 to 60). And some of its draws are tested against depth: Far Cry 3's
    // loading screen draws its words letter by letter, 1,200 commands in that time, and half of them ask for a depth test that always
    // passes. One command in SCENE_STRIDE is looked at, and only while programs wait to be compiled ahead.
    static constexpr u64 SCENE_COMMANDS = 1000, SCENE_STRIDE = 8, SCENE_TESTED = 8;
    u64 scene_commands{}, scene_tested{};
    std::chrono::steady_clock::time_point scene_from{};
    void note_scene(const XBOX360::XENOS::command_list &commands);
    // On the worker, before a batch: the general variants of long programs found in the game's memory (programs_found) queued behind
    // everything a draw asked for, each in the likeliest state (a pixel half alone with fast_linking). A draw with one takes it, or
    // has the driver's own cache of its code. Not in the pack: they are found again.
    // XBOX360_SHADERS_AHEAD=1: so. Off until it gains somewhere: beside the loading of Far Cry 3 on Metal it cost more than it gave.
    void build_ahead();
    // A pipeline asked for the first time: its programs, where they are new.
    void program_asked(const XBOX360::XENOS::shader &s);
    void print_early();
    u64 batches_drawn{};
    static constexpr u64 LEAVE_OUT_AFTER = 300, INTERP_BOUND_UNREADY = 8'000'000;
    // The surfaces resolved to: how often, and in which batch last. One is made again all the time once it was written
    // REMADE_TIMES, the last time within REMADE_WITHIN batches. And whether the last resolve of an EDRAM target (its base;
    // depth's | 0x10000) went into such a one: for draws whose resolve comes in a later batch.
    struct remade {
        u32 times{};
        u64 batch{};
    };
    std::unordered_map<u32, remade> resolved_to;
    std::unordered_map<u32, bool> target_remade;
    static constexpr u32 REMADE_TIMES = 8;
    static constexpr u64 REMADE_WITHIN = 200;
    // Which of a batch's draws may be left out.
    void unready_plan(const XBOX360::XENOS::command_list &commands, std::vector<u8> &may_leave);
    // With fast_linking: a draw's pipeline linked of its halves, once the compile threads are through with both (pipeline() has
    // asked for them, in front of all others). Null where they could not be built, are not the pack's to build, or took longer
    // than `most_ns` (0: waited for to the end).
    void say_waited(const XBOX360::XENOS::render_command &c, const recipe &r, u64 ns, const char *const (&were)[2], bool came);
    VkPipeline linked_waited(const XBOX360::XENOS::render_command &c, u32 interpolators, u32 param_gen, const std::array<VkFormat, 4> *in_pass = nullptr,
                             bool rounds = false, u64 most_ns = 0);
    u64 linked_waits{}, linked_waits_ns{}, linked_late{}, linked_late_ns{};
    VkPipeline pipeline_waited(const XBOX360::XENOS::render_command &c, u32 interpolators, u32 param_gen, const std::array<VkFormat, 4> *in_pass, u32 &wait_ms, bool rounds = false);
    // The shader interpreter (xenos_shader_interp.h, shaders/xenos_interp.glsl; the owner's idea,
    // 2026-12-11): a draw whose own pipeline is not built yet drawn by the interpreter's instead of
    // left out, its shaders run from their steps (interp_steps, each shader's written once), the
    // interpreter's pipeline built once for the draw's state. XBOX360_SHADER_INTERP=0: off (left out,
    // as before); =all: every draw through it (to compare with the translated shaders).
    int interp_mode = [] {
        const char *v = test_env("XBOX360_SHADER_INTERP");
        return !v ? 1 : v[0] == '0' ? 0 : std::strcmp(v, "all") == 0 ? 2 : 1;
    }();
    // Its modules, each built in three sizes (xenos_interpreter::size): the vertex shader's, the pixel shader's by what it does with
    // the depth. A rectangle list's vertex shader, of a few vertices, is of the size that runs every program.
    std::array<VkShaderModule, xenos_interpreter::SIZE_COUNT> interp_vs{};
    std::array<std::array<VkShaderModule, 3>, xenos_interpreter::SIZE_COUNT> interp_fs{};
    VkShaderModule interp_vs_rectangles{};
    // An interpreter's recipe holds its sizes in the two fields it has no other use for (interp_recipe).
    VkShaderModule interp_vertex(const recipe &r) const { return r.prim == 8 ? interp_vs_rectangles : interp_vs[r.interpolators]; }
    VkShaderModule interp_vertex_any(const recipe &r) const { return r.prim == 8 ? interp_vs_rectangles : interp_vs[xenos_interpreter::ANY]; }
    VkShaderModule interp_pixel(const recipe &r) const { return interp_fs[r.param_gen][r.depth_export & ROUNDS_DEPTH ? 2 : r.depth_export & 3 ? 1 : 0]; }
    VkDescriptorSetLayout interp_set_layout{};
    VkPipelineLayout interp_layout{};
    VkDescriptorPool interp_pool{};
    VkDescriptorSet interp_set{};
    static constexpr VkDeviceSize INTERP_STEP_BYTES = 16ull << 20;
    buffer interp_steps;
    u32 interp_used{}; // steps written
    struct interp_entry {
        u32 first{}, count{}, weight{};
        bool ok{}, counted_loops{}; // (counted_loops: its weight depends on the draw's loop constants)
        xenos_interpreter::shape shape{};
    };
    std::unordered_map<u64, interp_entry> interp_programs; // by shader hash
    std::unordered_map<u64, VkPipeline> interp_pipelines;  // by recipe, its shaders left out
    u64 interp_draws{}, interp_builds{}, interp_build_ns{}, interp_refused{}, interp_lines{};
    // The most the interpreter's draws of one submission may cost, a draw's cost being its pixel
    // shader's steps for each pixel of its window scissor and its vertex shader's for each vertex
    // (XBOX360_INTERP_BOUND: another; 0: none). Windows resets a GPU that is not through with what
    // one submission hands it in 2 s (Linux's amdgpu after 10 s, the desktop's own work waiting
    // behind it), and the device is lost; an interpreted draw takes the GPU some
    // 25 times its own pipeline's time. Far Cry 3's cage, loading with its pack cold, handed over
    // ~500 such draws a batch (the batches grow while the renderer is behind): 1.8 s for one on a
    // Radeon Vega 6, and the next lost the device. Over the bound, the batch's commands so far are
    // submitted and the rest recorded as a further part (in_flight::more), every draw drawn. A draw
    // that alone costs four times the bound is not the interpreter's: it waits for its own pipeline
    // (half a second for a pixel shader of 355 steps there, where the interpreter would hold the GPU
    // a second). (That GPU at ~1.3 GHz: up to 2.4 ns a unit of cost where the draws fill their
    // scissors, so a part of up to a quarter of a second; a hundredth of that where they are small
    // in them.)
    static constexpr u64 INTERP_BOUND = 100'000'000;
    // With fast_linking the most for a whole batch: a draw past it waits for the two halves of its own pipeline (linked_waited).
    // The parts keep a submission short, not the batch: 17 draws of 4.4 billion in 17 parts held Far Cry 3 for 3.4 s on a Steam
    // Deck, three of 1 billion for 2.9 s (up to 3.2 ns a unit there), where a half takes a compile thread 50-200 ms and all
    // threads build the batch's at once. This much: about 50 ms.
    // Nor does a draw wait longer than the interpreter would take over it (its cost at INTERP_UNIT_NS a unit): it is interpreted
    // then. With the driver's cache empty a half takes up to 1.3 s there, and waiting for every one lost 6.5 s of a first start.
    static constexpr u64 INTERP_BATCH_LINKED = 16'000'000, INTERP_UNIT_NS = 3;
    // That is a rule for what fills its scissor, a quad or two, as the cost supposes. An object of a scene (more vertices) covers a
    // small part of it and never waits: a slow draw is better than none (the owner). Counted in full, single objects waited 100-300 ms
    // for their halves, most to be interpreted after all: a first visit to Rise of the Tomb Raider's ridge on a Steam Deck lost
    // 7.6 s of pictures with a sixteenth of the cost counted, 3.2 s with no object waiting, and the GPU was never behind. Its full
    // cost still divides a batch into parts, and past INTERP_OBJECT_PART times the bound of one draw alone it waits as before, a
    // whole screen's worth of the longest shaders: the driver resets a GPU that is held for 10 s.
    // Two things fill the picture with more vertices than that. A pass over it as a grid of quads: no depth test, so it takes
    // INTERP_PASS_VERTICES to be an object. And a light's box, tested and not written: more than its 36. Three of those (24 vertices,
    // 55 steps) held a Steam Deck's GPU for 0.7 to 1 s in Rise of the Tomb Raider's first menu, where their half was built in 85 ms.
    static constexpr u32 INTERP_OBJECT_VERTICES = 12, INTERP_VOLUME_VERTICES = 36, INTERP_PASS_VERTICES = 1024, INTERP_OBJECT_PART = 4;
    u64 interp_parts{}, interp_costly{}; // further parts submitted; draws alone too costly
    u64 interp_encodes{}, interp_encode_ns{}; // shaders turned into steps, and the time it took (on the worker)
    bool interp_setup();
    void interp_teardown();
    // A shader's steps in interp_steps: false where the interpreter cannot run it (reported).
    bool interp_program(const XBOX360::XENOS::shader &s, u32 &first, u32 &count, u32 &weight, const u32 *loops = nullptr);
    // What a unit of cost (a step of one vertex or pixel) takes in each size, in 32nds of what INTERP_UNIT_NS and the bounds stand
    // for: over Far Cry 3's programs on a Radeon Vega 6, where that was 3.1 ns, 1.9, 0.76 and 0.81 ns a vertex and 1.43, 0.37 and
    // 0.54 ns a pixel.
    static constexpr std::array<std::array<u32, xenos_interpreter::SIZE_COUNT>, 2> INTERP_SHARE{{{20, 8, 9}, {16, 4, 6}}};
    // The sizes a draw's two programs fit (as an interpreter's recipe holds them): both of the size that runs every program where
    // either is not known yet.
    std::array<u32, 2> interp_sizes(const XBOX360::XENOS::render_command &c);
    // What the interpreter will likely take over a draw, in those units: one that fills its scissor (a quad, a pass without depth
    // test) its every pixel, an object of a scene, as they go, a sixty-fourth of them.
    u64 interp_estimate(const XBOX360::XENOS::render_command &c, bool pixels = true); // (pixels false: pixels_idle)
    std::unordered_map<u64, u64> batch_interpreted; // this batch's, by the key of the pipeline the draws wait for (pack_weigh)
    void pack_weigh();
    std::vector<u8> was_interpreted; // each command of the batch (XBOX360_RENDER_TIMES=3)
    // The interpreter's pipeline for a draw's state (as pipeline()'s, `in_pass` alike); `kills`: its
    // pixel shader's kills discard (the translator's). `not_ready` (given: a draw's own pass): one the
    // pack's compile threads have not built yet is left to them (queued first where new), null
    // returned and the draw left out, never waited for; without it (a pass of other targets, or
    // XBOX360_SHADER_INTERP=all) built here.
    VkPipeline interp_pipeline(const XBOX360::XENOS::render_command &c, bool &kills, std::string &error,
                               const std::array<VkFormat, 4> *in_pass = nullptr, bool *not_ready = nullptr, bool rounds = false);
    // The interpreter's pipelines leave all the state they can dynamic (built ahead where the device can): one for the
    // primitives' class, the targets' formats, the sample count, alpha to coverage and the depth export, whatever a game
    // draws with, so few that nearly every one a game asks for was built before the machine started. interp_state: the
    // recipe of the last pipeline interp_pipeline gave, set_state's.
    bool interp_dynamic{};
    std::unordered_set<u64> interp_waited; // those a draw has waited for once, not built then
    recipe interp_state;
    std::array<u32, 2> interp_state_sizes{}; // and its sizes (interp_sizes)
    // A recipe as the interpreter's pipeline is keyed: its state alone (the shaders, their inputs and
    // the kills left to the steps and push constants), what is dynamic left out.
    // `sizes`: the vertex's and the pixel shader's build.
    // What a driver compiles a pixel shader anew for: how many targets there are and, by AMD's on Windows, which of these groups
    // each one's format is of; not blending, samples or masks (left to the draw). 0.8 to 1.7 s each time for the interpreter's.
    [[nodiscard]] static u32 export_group(u32 format) {
        return format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? u32{VK_FORMAT_R16G16B16A16_SFLOAT} : format;
    }
    // The targets the interpreter's small pixel shaders are built for: six in seven of the states games were seen to draw with. For
    // the others the one that runs every program, two to four times slower: three sizes for each of 21 kinds of targets were most of
    // the 27 s a first start stood before the machine.
    [[nodiscard]] static bool sized_targets(const recipe &r) {
        u32 targets = 0, common = 0, wide = 0;
        for (const u32 format : r.color) targets += format != 0, common += export_group(format) == VK_FORMAT_R16G16B16A16_SFLOAT, wide += format == VK_FORMAT_R16G16B16A16_UNORM || format == VK_FORMAT_R32G32B32A32_SFLOAT;
        if (r.depth_export & 1) return false;
        return (targets == 1 && (common || (wide && !r.depth_export))) || (targets == 2 && common == 2 && !r.depth_export);
    }
    [[nodiscard]] recipe interp_recipe(recipe r, std::array<u32, 2> sizes = {}) const {
        r.vs = r.ps = 0;
        r.depth_export = r.depth_export & ROUNDS_DEPTH ? ROUNDS_DEPTH : r.depth_export & 1; // (the rounding one takes a depth of the shader's own too)
        r.interpolators = r.prim == 8 ? u32{xenos_interpreter::ANY} : sizes[0], r.param_gen = sized_targets(r) ? sizes[1] : u32{xenos_interpreter::ANY};
        r.fetches = {};
        r.vs_guards = r.ps_guards = 0;
        if (interp_dynamic) {
            r.prim = r.prim == 1 ? 1 : r.prim == 2 || r.prim == 3 ? 2 : r.prim == 8 ? 8 : 4; // (rectangles: a vertex shader of their own)
            r.mode &= 8;
            r.depth = r.mask = r.restart = r.wire = 0;
            r.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
        }
        // (A target nothing is written to has no blend: a game's depth-only passes keep whatever it was, and Metal compiled one
        // for each, 170 ms at a draw. Just Cause 2: eight in its opening.)
        for (u32 i = 0; i < 4; ++i)
            if (!(r.mask >> (4 * i) & 0xf)) r.blend[i] = 0x00010001;
        return r;
    }
    // The interpreter's pipeline for a recipe's state (interp_recipe's) queued on the pack's threads
    // (`ahead`: at the front, a draw waiting on it soon); false where they have it already or it cannot
    // be made. On the worker (it makes the state's render pass).
    bool interp_queue(const recipe &state, bool ahead, place where = place::FRONT);
    u64 interp_prebuilt{}, interp_seeded{}, interp_left_out{};
    // The interpreter's pipelines are the same for every game: one cache of theirs, saved beside the games' (interp_cache_path),
    // and the states many games draw with built before the machine starts (wait_interp), behind the shader pop-up's progress bar,
    // on every host. The first of them alone had held the GPU for 4 to 20 s in the middle of a run on AMD's Windows driver, and the
    // guest declared it hung. Metal's own cache spares them only until the interpreter's shaders change: after a translator change
    // each was a cold compile in the draw path, 100 ms to 1 s, and Mirror's Edge's intro stood 1.7 s (2026-12-23; the owner: they
    // are built before the game starts, with a progress bar).
    static constexpr bool INTERP_BUILT_AHEAD = true;
    VkPipelineCache interp_cache{};
    std::string interp_cache_path;
    mutable size_t interp_cache_bytes{};
    u64 interp_stamp{}; // the interpreter's shaders
    u64 interp_kinds{}; // the seed list and those shaders, where the list is built once and noted
    bool interp_kinds_built{};
    void open_interp_cache();
    void save_interp_cache() const;
public:
    void wait_interp(); // until the interpreter's states queued as the pack opened are built
private:
    VkSampler sampler(const u32 *fetch, bool nearest_only = false);
    bool float_filterable();
    // The host format of the "as 16:16:16:16" textures: 16-bit unsigned normalised where the device
    // filters it, else 16-bit float (reported).
    VkFormat as16_format();
    int as16_filter{-1};
    // Whether the host filters the format linearly (asked once a format).
    bool filterable(VkFormat format);
    // The host's format a normalised 16:16:16:16 texture stays in (X::texture_sixteen_words); none: decoded to floats.
    VkFormat sixteen_words(const u32 *fetch);
    std::map<VkFormat, bool> filterable_formats;
    int float_filter{-1};
    static u64 target_key(bool depth, u32 base, u32 pitch, u32 msaa, u32 format) {
        return u64{depth} << 63 | u64{msaa} << 60 | u64{format & 0xf} << 52 | u64{base} << 32 | pitch;
    }
    // A colour target format's image format (the capture refused the rest).
    static VkFormat color_format(u32 format);
    // 16:16 and 16:16:16:16 fixed-point targets (-32 to 32 in 16 bits) as 32-bit floats, which hold
    // each of their values exactly, where the device blends and multisamples those (setup); else as
    // half floats (reported), whose steps near 32 are 1/32.
    static inline bool fixed_as_float32 = false;
    // 8:8:8:8 gamma targets (format 1) as 16-bit normalised linear values where the device blends and
    // multisamples those (setup; XBOX360_GAMMA_AS_BYTES=1 keeps EDRAM's bytes): the chip blends such a
    // target in linear space (Xenia's notes: gamma_render_target_as_unorm16), the piecewise-linear
    // encoding applied on the way into EDRAM's bytes (xenos_edram_copy.frag, kind 6). Held as the
    // encoded bytes, blending added encoded values: Rise of the Tomb Raider adds its bloom so (ONE,
    // ONE) and its frames came out a stop too bright and washed white (to 2026-12-15).
    static inline bool gamma_as_linear = false;
    // edram_sync: a colour target's bits into another of the other 2:10:10:10 encoding (xenos_edram_copy.frag's code; 0 none).
    // A colour target's kind of EDRAM word, where its host format holds that word's values exactly
    // (xenos_edram_copy.frag word_of): 1 2:10:10:10, 2 7e3, 3 8:8:8:8 (and 8:8:8:8 gamma held as its
    // bytes), 4 16:16 float, 5 32-bit float, 6 8:8:8:8 gamma held linear (gamma_as_linear); 0 none
    // modelled (a depth target, a 64-bit one, 16:16 fixed).
    u32 word_kind(const target &t);
    // Two colour targets of other kinds of word: the source's kind, the destination's above it (0: none).
    u32 colour_recode(const target &from, const target &to);
    // XBOX360_RESOLVE_DUMP: a traced resolve's picture written to that folder (the count numbers them).
    struct readback;
    void dump_resolve(const readback &r, const u32 *pixels);
    void dump_wide_resolve(const readback &r, const u16 *halves, float scale);
    u32 dumped_resolves{};
    // Resolves stored into RAM from the GPU's encoding of their destinations where it made one
    // (XBOX360_RESOLVE_ON_CPU=1: converted from their pixels here, as before); XBOX360_VERIFY_ENCODE=1
    // does both and compares them (resolves checked, those that differed).
    bool encoded_readback{true}, verify_encode{};
    u64 encode_checks[2]{};
    u32 store_encoded(const readback &r, u8 *out, const u8 *check);
    // Textures decoded once: by their layout (format, endian, pitch, tiling, size, faces) and a hash
    // of their bytes as the draw captured them. Dropped once unused for TEXTURE_IDLE batches, and
    // the least recently used first past TEXTURE_CACHE_LIMIT bytes (trim_textures, between batches,
    // when nothing in flight reads them).
    struct cached_texture {
        image img;
        u64 used{};
        size_t bytes{};
    };
    std::unordered_map<u64, cached_texture> texture_cache;
    // Textures decoded from a resolve's GPU copy, kept across batches (Red Dead's town decodes the same textures again
    // batch after batch: 62% of its decodes, ~15 ms of a picture's 95): by the copy's base and write serial, the
    // texture's address and its layout, as a batch's own (decoded). Dropped once the copy is written again or gone,
    // and past the budget the least recently used, each freed with the batch then recording (after every batch that
    // read it). XBOX360_DECODE_CACHE_MB (256; 0 none).
    struct cached_decode {
        image img;
        VkFormat host{};
        u64 bytes{}, used{};
        u32 begin{}, end{}; // the texture's bytes
        u64 looked{};       // range_writes_ever when last compared with the writes
        bool stale{};       // written over since: decoded again in part (parts_written) when next read
        // How it is decoded (untile_push), and whether it is a tiled 2D texture of one face whose image a compute pass may write:
        // a resolve of the same surface may then write it itself (by_resolve).
        struct {
            u32 width{}, height{}, pitch{}, endian{}, kind{}, texel_log2{}, signs{}, image_format{};
            float scale{1.0f};
            bool flat{};
        } form;
        // The image as whole numbers of its texels' size, where they are the bytes' words as they are (floats): a resolve writes it and an
        // encode put off reads it through this, exact whatever the bits. Made when a resolve first does.
        VkImageView words{};
        bool read{}; // by a draw, since a resolve last wrote it so
        // Being written by resolves of one strip each (a depth surface too large for EDRAM, read as 8:8:8:8): the rectangle they have
        // written of it from its origin, the range_version after the last of them (0: none), and how often that was begun and not
        // finished since a draw's decode.
        VkRect2D filled{};
        u64 filled_at{};
        u32 begun{};
    };
    // The GPU copies' writes as the batches' walks meet them (a resolve's destination range, or a whole copy made or
    // joined), newest last, with their write serials: a texture's bytes are as they were while no write since overlaps
    // them, so a decode is keyed by the newest write over its own bytes (range_version), not the copy's (a joined
    // copy's serial changes with every resolve into any part of it: Far Cry 3's depth, read five times a frame, was
    // decoded each time). The oldest go past 4,096, raising the floor every version is at least.
    struct range_write {
        u32 begin{}, end{};
        u64 serial{};
        // The write alone of a rectangle of a tiled surface at `begin` (a resolve into a copy as it was): the surface's pitch
        // (a multiple of 32; 0: not one, every byte of the range may be new) and texel size.
        u32 pitch{}, texel_log2{};
        u32 x{}, y{}, w{}, h{};
    };
    std::deque<range_write> range_writes;
    u64 range_floor{}, range_writes_ever{};
    u64 range_version(u32 begin, u32 end) const {
        for (auto it = range_writes.rbegin(); it != range_writes.rend(); ++it)
            if (it->begin < end && it->end > begin) return std::max(it->serial, range_floor);
        return range_floor;
    }
    // What the writes since `serial` over a tiled 2D texture's bytes changed of it, as rectangles of its texels; false where
    // that is not known (a whole copy made anew, another pitch or texel size).
    bool parts_written(u64 serial, u32 begin, u32 end, u32 pitch, u32 texel_log2, u32 width, u32 height, std::vector<VkRect2D> &parts) const;
    void note_range_write(const range_write &w) {
        range_writes.push_back(w);
        ++range_writes_ever;
        if (range_writes.size() > 4096) range_floor = std::max(range_floor, range_writes.front().serial), range_writes.pop_front();
    }
    std::map<std::tuple<u32, u64, u32, u64>, cached_decode> decode_cache;
    u64 decode_cache_bytes{}, decode_cache_budget{256ull << 20}, decode_cache_hits{}, decode_cache_made{}, decode_cache_parts{};
    // Vertex buffers kept by their key (render_command::vertex_keys, the command processor's
    // texture_index held_buffers): made once from the command that brings their bytes, bound as
    // they are by draws whose streams are all in one, let go with the batch that drops them
    // (drop_buffers). Never written once made.
    struct kept_buffer {
        buffer b;
        u32 bytes{};
        // A vertex buffer's slice of a vertex arena: `b` is the arena's buffer seen from `offset` (its handle the arena's,
        // its mapped pointer the slice's; never freed as a buffer). arena -1: a buffer of its own (index buffers, and
        // vertex buffers too large for an arena), offset 0.
        i32 arena = -1;
        u32 offset{};
        VmaVirtualAllocation slice{};
        // The same bytes in other arenas, put there for a draw that read them with a buffer of that one.
        struct place {
            u32 arena, offset;
            VmaVirtualAllocation slice;
        };
        std::vector<place> also;
    };
    // The vertex arenas: kept vertex buffers as slices of a few large buffers, so a draw binds its arena with the slice's
    // place folded into its vertex bases, and the draws of a batch share a set (vertices, constants) instead of each
    // writing its own (a batch's draws seldom share a kept buffer: a third of them did). MoltenVK holds a few buffers
    // for them, not tens of thousands. A slice's space from a VMA virtual block over the arena.
    struct vertex_arena {
        buffer b;
        VmaVirtualBlock block{};
    };
    std::vector<vertex_arena> vertex_arenas;
    static constexpr VkDeviceSize ARENA_BYTES = VkDeviceSize{64} << 20, ARENA_LARGEST = VkDeviceSize{4} << 20;
    // A slice of `bytes` for a kept vertex buffer (false where it is too large for one, or no arena can be made).
    bool make_slice(u32 bytes, kept_buffer &k);
    // `bytes` in this arena, or false where it has no room.
    bool slice_in(u32 arena, u32 bytes, u32 &offset, VmaVirtualAllocation &slice);
    u64 kept_spread{}, kept_again{}; // draws bound to an arena with several buffers of it; kept buffers put into one more arena
    // A batch's slices let go (with its buffers).
    void free_slices(batch_resources &r);
    void free_made(batch_resources &made); // all a batch made or was left to free
    u64 slices_made{};
    // Kept buffers by key, open addressing in one array of 16 bytes a slot: looked up twice a draw, a node map's two or three
    // waits for memory each time (~9% of the render worker's thread in Red Dead Redemption's town). Pointers stand until the
    // next put. No key is 0.
    class kept_table {
    public:
        [[nodiscard]] kept_buffer *find(u64 key) {
            if (slots.empty()) return nullptr;
            for (size_t i = home(key);; i = (i + 1) & mask) {
                if (slots[i].key == key) return &items[slots[i].at];
                if (!slots[i].key) return nullptr;
            }
        }
        void ahead(u64 key) const {
            if (!slots.empty()) __builtin_prefetch(&slots[home(key)]);
        }
        void put(u64 key, kept_buffer &&k) {
            if (2 * (count + 1) > slots.size()) grow();
            u32 at = static_cast<u32>(items.size());
            if (spare.empty()) items.push_back(std::move(k));
            else at = spare.back(), spare.pop_back(), items[at] = std::move(k);
            place(key, at), ++count;
        }
        void erase(u64 key) {
            if (slots.empty()) return;
            size_t i = home(key);
            while (slots[i].key != key) {
                if (!slots[i].key) return;
                i = (i + 1) & mask;
            }
            items[slots[i].at] = {}, spare.push_back(slots[i].at), --count;
            // Those after it that would no longer be reached move back.
            for (size_t j = (i + 1) & mask; slots[j].key; j = (j + 1) & mask)
                if (((j - home(slots[j].key)) & mask) >= ((j - i) & mask)) slots[i] = slots[j], i = j;
            slots[i] = {};
        }
        [[nodiscard]] size_t size() const { return count; }
        void clear() { slots.clear(), items.clear(), spare.clear(), count = mask = 0; }
        template <typename F> void each(F &&f) {
            for (const slot &s : slots)
                if (s.key) f(items[s.at]);
        }
        template <typename F> void each(F &&f) const {
            for (const slot &s : slots)
                if (s.key) f(items[s.at]);
        }

    private:
        struct slot {
            u64 key{};
            u32 at{};
        };
        [[nodiscard]] size_t home(u64 key) const { return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 20) & mask; }
        void place(u64 key, u32 at) {
            size_t i = home(key);
            while (slots[i].key) i = (i + 1) & mask;
            slots[i] = {key, at};
        }
        void grow() {
            std::vector<slot> old(std::max<size_t>(1024, 2 * slots.size()));
            old.swap(slots), mask = slots.size() - 1;
            for (const slot &s : old)
                if (s.key) place(s.key, s.at);
        }
        std::vector<slot> slots;
        std::vector<kept_buffer> items;
        std::vector<u32> spare;
        size_t count{}, mask{};
    };
    kept_table kept_buffers;
    // Index buffers kept the same way (render_command::index_key): the draw's indices as the host draws them (32 bits each,
    // swapped, the reset index made Vulkan's), made once from the command that brings their bytes and bound by every draw
    // that names them. Those made, draws bound to one, and draws that named one it lacked.
    kept_table kept_index_buffers;
    u64 index_made{}, index_binds{}, index_missing{};
    // Draws bound to a kept buffer as it is, and those whose streams were put in a buffer of their own
    // (several buffers, or none kept); kept buffers made, and draws that named one it lacked.
    u64 kept_binds{}, kept_gathered{}, kept_made{}, kept_missing{};
    // Resolves whose destination's old bytes the command processor left to the copy they carry on (render_command::
    // dest_left): written in place as it expected, and those that made a new copy after all, its bytes read from RAM.
    u64 dest_left_in_place{}, dest_left_read{};
    // Draws' sets (vertices, constants) made, and draws that bound one an earlier draw of the batch had made.
    u64 draw_sets_made{}, draw_sets_reused{};
    // Whether a batch's writes the host reads get a barrier to the host stage (setup: not where the driver's only work for
    // it is a walk of every resource that changes nothing), and how many were left out.
    bool host_barriers{true};
    // EARLY_TESTS given to the draws that can have it (XBOX360_EARLY_TESTS=1 or 0), and with it no_pixel_stage
    // (XBOX360_NO_PIXEL=1 or 0): a draw that writes no colour and drops no pixel (every attachment's write mask 0: a stencil
    // mark, a depth pass) has no pixel shader in its pipeline. The chip runs none for it. Neither on MoltenVK by default.
    bool tests_early{}, no_pixel_stage{};
    // A fill of a whole target cleared by a rectangle inside a pass of its own, not by a clear of the image
    // (XBOX360_FILL_PASS=1 or 0). AMD's Windows driver takes 0.45 to 0.65 ms for an image clear of a 1280x720 target
    // (depth and stencil, or 64-bit colour) and 0.1 ms for the rectangle; only there by default. A GPU that clears an
    // image by marking it, or a tiler (the pass would load and store the target), is better off with the image clear.
    bool fill_in_pass{};
    bool fetch_pieces{}, helper_copies{}; // the translator's, by driver (setup)
    bool nudged_reads{};                  // pixel shaders' point-sampled reads moved a hair (fetch_nudge), the same
    // A draw's textures bound at once: the console's 32 fetch constants, or fewer where the device's shaders read fewer
    // (Metal's 16 samplers, bound directly); a draw with more has each texture bound once.
    u32 texture_bindings{32};
    std::vector<std::vector<u32>> fitted; // the shaders with their texture array's length written in (with_textures)
    [[nodiscard]] std::span<const u32> with_textures(std::span<const u32> code);
    u64 host_barriers_left{};
    size_t texture_cache_bytes{};
    u64 batch_number{};
    static constexpr u64 TEXTURE_IDLE = 4096;
    static constexpr size_t TEXTURE_CACHE_LIMIT = size_t{1} << 30;
    void trim_textures();
    // DXT1, 2/3, 4/5, DXT5A and DXN uploaded as BC1 to BC5 (X::texture_bc), a quarter or an eighth of their RGBA8, where the device
    // samples and filters them. XBOX360_BC_TEXTURES=0: decoded by the CPU.
    bool block_textures{};
public:
    [[nodiscard]] bool keeps_blocks() const { return block_textures; }
private:
    // Each resolve destination's last 8:8:8:8 picture (keep_picture), by its address: a draw's
    // texture linked to a resolve not yet in RAM (texture_links) reads it.
    // A picture: its image, and a view of it with red and blue swapped, bound where its resolve
    // swaps them (RB_COPY_DEST_INFO bit 24).
    struct picture {
        image img;
        VkImageView swapped{};
        // Views with the components reversed (a texture reading its bytes in the other order of 32), unswapped and
        // swapped, made when first bound.
        std::array<VkImageView, 2> reversed{};
        bool swap{};
        // Written by a resolve yet (its layout shader-readable); a new one is undefined.
        bool written{};
        // What a view's resolve last made its pixels from (view_pictures): the owner's key (0: none, or copied into since),
        // the owner's `readied` then, the surface's key, the rectangle and resolve_push::source. All the same again: the
        // picture holds those pixels already.
        u64 filled_owner{}, filled_at{}, filled_surface{};
        u32 filled_x{}, filled_y{}, filled_w{}, filled_h{}, filled_source{};
        // A depth resolve's (one float a texel, written by the resolve's conversion: a storage image).
        bool storage{};
        // One a view's resolve writes itself (view_pictures): a storage image too.
        bool by_view{};
    };
    // A picture for `dest` of this size and format, made (or remade) where it has none such; false
    // where it could not be made. What it replaces goes with the batch (`made`).
    // The picture is the destination surface's whole size (each resolve's rectangle copied to its place: composed
    // links), remade where its size, format or red and blue swap change.
    // `storage`: a depth resolve's, written by its conversion (xenos_resolve.comp's DEPTH_PICTURE).
    bool picture_for(u32 dest, u32 width, u32 height, VkFormat format, bool swap, batch_resources &made, bool storage = false, bool by_view = false);
    void let_go_picture(const picture &gone, batch_resources &made);
    // The same of a decoded texture's image (decode_cache): an encode put off may read it (by_resolve).
    void let_go_decoded(const cached_decode &gone, batch_resources &made) {
        picture p;
        p.img = gone.img, p.swapped = gone.words;
        let_go_picture(p, made);
    }
    // A view of `img` with its components as a linked texture reads them: red and blue swapped (`swap`), then reversed
    // (`reverse`); null where it could not be made.
    VkImageView picture_view(VkImage img, VkFormat format, bool swap, bool reverse);
    u64 links_cropped{}, links_reversed{};
    std::unordered_map<u32, picture> pictures;
    // Pictures a destination no longer has (another surface was resolved there) that an encode put off still reads: kept
    // until it has run or been dropped.
    std::vector<picture> parked_pictures;
    // The renderer's copies of GPU-kept resolve destinations' memory (render_command::gpu_memory),
    // by base: the captured bytes, each resolve's rectangle encoded into them as retire writes it
    // into RAM (xenos_resolve.comp), so a texture read from them before it is in RAM
    // (render_command::texture_pending) is decoded on the GPU (xenos_untile.comp), not waited for.
    // A resolve over others' destinations (chain) joins their copies into one region over the
    // union. `written` numbers each resolve into it (the newest copy holding an address is the
    // pending one); `serial` is its newest resolve's (render_command::serial): the copy goes once
    // the command processor counts that one retired (render_command::retired_seen).
    // A kept resolve's encode into its copy, put off until something reads the copy's bytes (XBOX360_LAZY_ENCODE;
    // =0 each at once, as before): the resolve's pixels (its readback buffer, a depth resolve's stencil), owned here
    // until the encode is recorded or dropped; the encode's push constants and workgroups; and its destination and
    // rectangle, by which a later resolve that writes every texel it wrote drops it unrun.
    struct deferred_encode {
        buffer pixels, stencil;
        // Or its pixels the destination's picture's (pictures: the same pixels at the same place, until the next resolve
        // into it): read by the direct pass, no buffer held.
        VkImageView picture{}; VkImageView words{};
        std::array<u8, 52> push{};
        u32 groups_x{}, groups_y{};
        u32 dest{}, pitch{}, info{}, rect_x{}, rect_y{}, rect_w{}, rect_h{};
        u32 picture_x{}, picture_y{}; // where the destination's origin lies in the picture (a strip's, in its surface's)
        u32 extent{}; // the bytes it writes: [dest, dest + extent)
        bool general{};    // by general_resolves
        bool as_is{}, swapped{}; // its picture's 8:8:8:8 texels are its words as they are (but for the endian swap), or with red and blue exchanged
    };
    struct gpu_memory {
        buffer bytes;
        u32 size{};
        u64 written{}, serial{};
        // XBOX360_STORE_CHECK: the earliest tick a resolve in it was recorded (render_command::recorded_tick).
        u64 recorded{};
        // Holding a kept resolve's bytes (render_command::keep): let go only by release_kept.
        bool kept{};
        // Its encodes put off, oldest first: its bytes are these applied over `bytes` in order.
        std::vector<deferred_encode> pending;
        // The newest submission that writes its bytes (an encode, a copy it was joined from): once that has completed
        // they can be read, whatever is in flight after it.
        u64 writer{};
    };
    bool lazy_encodes = true;
    u64 encodes_deferred{}, encodes_dropped{}, encodes_flushed{}, resolves_dead{};
    // Of those put off, and of those run at once: from the destination's picture.
    u64 encodes_pictured{}, encodes_pictured_now{};
    // Depth resolves whose conversion wrote their picture too.
    u64 depth_pictures_written{};
    // Draws' textures bound to a resolve's picture: all, those of a 32-bit float picture, those of a depth resolve's,
    // those read at 16 bits a component.
    u64 links_bound{}, links_bound_float{}, links_bound_depth{}, links_bound_as16{};
    // Resolves read through another target's view: straight from the owner, by a picture written from it, by a copy into the
    // surface with the tiles left the owner's, and those whose surface held the rectangle already.
    u64 views_through{}, views_pictured{}, views_copied{}, views_mirrored{};
    // A copy's put-off encodes recorded into `cb` (outside a render pass; descriptor sets from `pool`, their pixels freed
    // with `made`), its bytes then readable by compute, transfers and shaders. `timed`: inside XBOX360_RENDER_TIMES=5's
    // timed batch (marked as encodes).
    // Given a range of addresses: those that write within it and every older one such a one writes over (they run oldest
    // first); the rest stay put off.
    // One put off that may be cut by pages: its pixels a picture's, its destination a surface of 32-bit texels from a page's start,
    // whose 32x32 tiles are pages one after another. (A game takes the memory of a large surface for a small one: the large one's
    // conversion, which nobody reads, was run whole for the small one's few pages.)
    static bool cut_by_pages(const deferred_encode &e);
    // Whether it writes any of the pages from `first` to before `last`.
    static bool writes_pages(const deferred_encode &e, u64 first, u64 last);
    // Its parts in those pages into `in` (null: dropped), the others into `out`.
    static void cut_encode(const deferred_encode &e, u64 first, u64 last, std::vector<deferred_encode> *in, std::vector<deferred_encode> &out);
    // Those cut so out of a copy's: what they write in those pages (each range's first to before its last) is written over.
    using page_ranges = std::vector<std::pair<u64, u64>>;
    void drop_pages(gpu_memory &m, const page_ranges &over);
    void mark_ready(gpu_memory &m);
    u64 encodes_cut{};
    bool flush_encodes(VkCommandBuffer cb, VkDescriptorPool pool, batch_resources &made, gpu_memory &m, bool timed, u64 lo = 0, u64 hi = ~0ull);
    // Every copy with a put-off encode reading this picture: its put-off encodes run (before the picture is remade, or
    // written by a resolve whose bytes are not kept).
    bool flush_picture_readers(VkCommandBuffer cb, VkDescriptorPool pool, batch_resources &made, VkImageView picture, u32 x, u32 y, u32 w, u32 h);
    // Whether an encode put off reads that picture's image.
    [[nodiscard]] bool picture_read(VkImageView picture) const;
    // XBOX360_PICTURE_ENCODES (test switches): 0 a pictured resolve's bytes made at once from the target; 2 made at once
    // from the picture (for replays, which keep nothing on the GPU).
    int picture_encodes = test_env("XBOX360_PICTURE_ENCODES") ? std::atoi(test_env("XBOX360_PICTURE_ENCODES")) : 1;
    // A copy's put-off encodes dropped unrun (the copy itself let go, or its bytes replaced without being read).
    void drop_encodes(batch_resources &made, gpu_memory &m);
    std::map<u32, gpu_memory> memories;
    u64 memory_writes{};
    // XBOX360_RENDER_TIMES=5: a timestamp wherever the batch's work changes kind with no render pass
    // open (one inside a pass splits it on a tiling GPU): what each interval did, and its note (a
    // pass's target and draws, an EDRAM copy's regions).
    enum phase_kind : u8 { PHASE_OTHER, PHASE_PASS, PHASE_CLEAR, PHASE_EDRAM, PHASE_READBACK, PHASE_ENCODE, PHASE_DECODE, PHASE_UPLOAD, PHASE_KINDS };
    struct phase_note {
        u8 kind{};
        u8 samples{};
        u16 width{}, height{};
        u32 count{}; // a pass's draws, an EDRAM copy's regions
        u32 formats{}; // a pass's: its attachments' Vulkan formats, folded
    };
    static constexpr u32 PHASE_QUERIES = 2046; // the pool 2048 (MoltenVK times nothing in one of 4098)
    VkCommandBuffer phase_cb{};
    VkQueryPool phase_pool{};
    std::vector<phase_note> phase_notes;
    phase_note phase_now{};
    // Why the next edram_sync runs, for its note: 1 a resolve's copy of colour, 2 a colour clear
    // alone, 3 a depth resolve, 4 a depth clear alone, 5 a draw's colour, 6 a draw's depth.
    u8 sync_cause{};
    const XBOX360::XENOS::render_command *sync_command{}; // XBOX360_SYNC_LOG's
    // Stamps the end of the interval now running and starts one of `next` (no pass may be open).
    void phase(phase_note next);
    void phase(phase_kind next) { phase(phase_note{next}); }
    VkDescriptorSetLayout resolve_set_layout{}, untile_set_layout{};
    VkPipelineLayout resolve_layout{}, untile_layout{};
    VkPipeline resolve_pipeline{}, untile_pipeline{};
    // A resolve's between any two formats (kind 15): made at the first such, which few games have.
    VkPipeline resolve_general_pipeline{};
    VkPipeline general_resolves();
    // Occlusion query blocks written by the GPU (shaders/xenos_zpd.comp, at a batch's end): guest
    // RAM imported as a buffer (VK_EXT_external_memory_host), the running Z pass count kept in a
    // buffer of its own. Only with XBOX360_ZPD_ON_GPU=1 since 2026-12-27: what the CPU stores between the GPU's look at a
    // block and its write is lost, and Far Cry 3 frees such blocks early (settle_samples writes them, exactly).
    VkDescriptorSetLayout zpd_set_layout{};
    VkPipelineLayout zpd_layout{};
    VkPipeline zpd_pipeline{};
    struct imported_ram {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        const u8 *base{};
        u64 size{};
        bool failed{};
    } ram_import;
    bool import_ram();
    void release_ram_import();
    bool counts_on_gpu{};
    // A draw marked for a target dump recorded (XBOX360_SYNC_AFTER_DUMP's start).
    bool dump_recorded{};
    // Memory exports (render_command::kind::memory_export): the vertex shader translated into the
    // export skeleton (shaders/xenos_export.comp) by its hash; its set: the vertex words, constants,
    // indices, the destination's copy.
    VkDescriptorSetLayout export_set_layout{};
    VkDescriptorSetLayout export_texture_set_layout{}; // its textures, as a draw's set 1
    VkPipelineLayout export_layout{};
    std::unordered_map<u64, VkPipeline> export_pipelines;
    // A memory export's: built ahead by the pack's threads where an earlier run met its shader, else here, the batch waiting.
    VkPipeline export_pipeline(const XBOX360::XENOS::shader &vs, std::string &error);
    VkPipeline make_export(const XBOX360::XENOS::shader &vs, VkPipelineCache cache, std::string &error) const; // any thread
    [[nodiscard]] static u64 export_key(u64 hash); // its job's, of the vertex shader's
    // Each export's destination as it left it, in order, for the later draws and exports that read it before it is in RAM
    // (render_command::export_reads): kept until the command processor has seen it retired, no later command naming it then.
    struct export_output {
        u64 serial{};
        u32 begin{}, bytes{};
        buffer data;
    };
    std::vector<export_output> export_outputs;
    u64 export_copies{}, export_copies_lacking{}, export_constants{}, kept_dropped{};
    VkDescriptorSetLayout lay_set_layout{}; // xenos_lay.comp: their results as constants
    VkPipelineLayout lay_layout{};
    VkPipeline lay_pipeline{};
    // XBOX360_EXPORT_VERIFY: exports compared with the CPU's (in RAM) at retirement; bytes that differed.
    u64 export_checks[3]{};
    // A multisampled depth target's resolve: one sample's depth and stencil read out
    // (xenos_depth_sample.comp): the target's depth and stencil views, the two readback buffers.
    VkDescriptorSetLayout depth_sample_set_layout{};
    VkPipelineLayout depth_sample_layout{};
    VkPipeline depth_sample_pipeline{};
    // A kept resolve's conversion reading its target itself (xenos_resolve.comp's SOURCE 1-4: colour, multisampled colour,
    // depth, multisampled depth), and a texture's writing its image itself (xenos_untile.comp's TO_IMAGE): one compute pass
    // where a copy out of the image, or into one, stood beside it. XBOX360_DIRECT_RESOLVES=0, XBOX360_DIRECT_DECODES=0: the
    // copies, as before 2026-12-16.
    VkDescriptorSetLayout resolve_direct_set_layout{}, untile_direct_set_layout{};
    VkPipelineLayout resolve_direct_layout{}, untile_direct_layout{};
    std::array<VkPipeline, 4> resolve_direct_pipelines{};
    // A depth resolve's conversion writing its picture too (xenos_resolve.comp's SOURCE 6 and 7: a depth target, a
    // multisampled one; SOURCE 5: from the readback buffers): the same bindings and the picture, a storage image.
    VkDescriptorSetLayout resolve_picture_set_layout{}, resolve_buffers_picture_set_layout{};
    VkPipelineLayout resolve_picture_layout{}, resolve_buffers_picture_layout{};
    // A resolve that writes the image of the texture its destination was last decoded for (cached_decode), from the target,
    // no copy's bytes between (xenos_resolve.comp SOURCE 10, 11: a target, a multisampled one; 12, 13: a depth target, a multisampled
    // one, its words as an 8:8:8:8 texture has them, and its picture). XBOX360_DECODED_RESOLVES=0: none.
    VkDescriptorSetLayout resolve_texture_set_layout{};
    VkPipelineLayout resolve_texture_layout{};
    std::array<VkPipeline, 4> resolve_texture_pipelines{}; // 2 and 3: the texture's words as they are (SOURCE 14, 15)
    VkPipeline words_pipeline{};                           // such a texture's words into the bytes (xenos_words.comp), resolve_direct_layout's
    VkDescriptorSetLayout depth_texture_set_layout{};
    VkPipelineLayout depth_texture_layout{};
    std::array<VkPipeline, 2> depth_texture_pipelines{};
    bool decoded_resolves{};
    // XBOX360_DECODED_RESOLVES=2, a test's: each such resolve's bytes made from the target at once, then again from the texture where
    // they would be put off, and the texture decoded again from those bytes: the words and the texels that differ, counted.
    bool decoded_check{};
    u64 checked_words{}, checked_words_wrong{}, checked_texels{}, checked_texels_wrong{};
    u64 textures_by_resolve{}, textures_by_resolve_put_off{}, textures_by_resolve_left{}, textures_twice{};
    std::array<VkPipeline, 2> resolve_picture_pipelines{};
    VkPipeline resolve_buffers_picture_pipeline{};
    VkPipeline untile_direct_pipeline{};
    // A resolve through a view (a surface over another target's EDRAM: Rise of the Tomb Raider's 640x360 4x reads of its
    // 1280x720 buffers, and its gamma and 7e3 buffers read as 8:8:8:8 and 2:10:10:10) whose destination keeps a picture:
    // the picture's pixels made from the owner in one compute pass (xenos_resolve.comp's SOURCE 8 and 9: the surface's
    // samples as the owner's EDRAM holds them, one or their average), and the copy's bytes from the picture. Before, the
    // owner was drawn into the surface (0.4 ms for 0.9 megapixels on a Vega 6), the surface copied into the picture (0.1
    // to 0.45 ms) and, where samples were averaged, the bytes made from the surface at once.
    // XBOX360_VIEW_PICTURES=0: as before. Only with resolve_views.
    VkDescriptorSetLayout view_picture_set_layout{};
    // A resolve of a surface that only views another target's EDRAM reads that target (draw()'s `view_of`).
    // XBOX360_RESOLVE_VIEWS=0: the surface takes the tiles, and the owner takes them back when it is drawn into again.
    bool resolve_views{};
    // A view's picture of averaged samples is written as the host's resolve averages them: only where that is known.
    bool view_averages{};
    // XBOX360_AVERAGED_FROM_PICTURE=1, a test: an averaged resolve's bytes made at once are its picture's too.
    bool averaged_from_picture{};
    VkPipelineLayout view_picture_layout{};
    std::array<VkPipeline, 2> view_picture_pipelines{};
    bool view_pictures{};
    u64 view_pictures_made{}, view_pictures_same{};
    u64 strips_joined{}, strips_alone{}, strips_unplaced{}; // copied on into their surface's picture; into that alone; with none there
    u32 unpack_family{VK_QUEUE_FAMILY_IGNORED}; // the queue family 2x depth is handed to before it is read (target_barrier)
    bool direct_resolves{}, direct_decodes{};
    // Whether a texture's image of this format can be written so, and xenos_untile.comp's image_format for it.
    bool storable(VkFormat format, u32 &image_format);
    // A multisampled colour target's one-sample resolve (shaders/xenos_colour_sample.comp).
    VkDescriptorSetLayout colour_sample_set_layout{};
    VkPipelineLayout colour_sample_layout{};
    VkPipeline colour_sample_pipeline{};

    vk_context *vk{};
    VkDevice device{};
    // A draw's two sets: its vertices and constants (set 0), its textures (set 1: one a batch for
    // each set of images and samplers its draws bind, written once).
    VkDescriptorSetLayout set_layout{}, texture_set_layout{};
    VkPipelineLayout layout{};
    // A render pass per colour targets' formats (VK_FORMAT_UNDEFINED where unused) and MSAA mode (1,
    // 2, 4 samples): colours and depth-stencil, all loaded and kept; colour attachment i at fragment
    // output i (unused ones VK_ATTACHMENT_UNUSED), up to the last used. Made when first needed.
    using formats = std::array<VkFormat, 4>;
    std::map<std::pair<formats, u32>, VkRenderPass> passes;
    VkRenderPass pass_for(const formats &color, u32 msaa);
    VkRenderPass pass_for(VkFormat color, u32 msaa) { return pass_for(formats{color}, msaa); }
    static formats formats_of(const colors &color) {
        formats f{};
        for (u32 i = 0; i < 4; ++i) f[i] = color[i] ? color[i]->img.format : VK_FORMAT_UNDEFINED;
        return f;
    }
    // Colour formats the device cannot blend into (a draw that blends is drawn unblended, reported).
    bool blendable(VkFormat color);
    std::map<VkFormat, bool> blend_support;
    VkFormat depth_format{};
    // By their colour images (null where unused) and the depth image.
    std::map<std::array<VkImage, 5>, VkFramebuffer> framebuffers;
    // A submission and what it holds until it retires: its command buffer, fence, descriptor
    // pool and timestamps, the buffers and images it made, and its resolves' readbacks (each with
    // its destination as captured, the rectangle written into it at retirement).
    struct readback {
        buffer data;
        u32 extent{}; // the destination's extent from address (render_command::dest_extent)
        u64 recorded{}; // XBOX360_STORE_CHECK's tick (render_command::recorded_tick)
        std::vector<u8> ram_then; // and the destination's bytes in RAM then (render_command::ram_then)
        u32 address{}, info{}, pitch{}, rect_x{}, rect_y{}, rect_w{}, rect_h{};
        bool traced{}, is_float{};
        bool float32{}; // a wide target's pixels four 32-bit floats, not halves
        bool pair32{};  // a 32:32 float target's: two 32-bit floats a pixel
        bool general{}; // its pair of formats goes by xenos_resolve_texel.h, with these two:
        u32 control{}, source_format{}; // RB_COPY_CONTROL, the target's format
        // A depth resolve: `data` the depth aspect (the host's depth format), `stencil` a byte a
        // pixel; made into the guest's words (depth bits 8-31, 20e4 where float_depth) at retirement.
        bool depth{}, float_depth{};
        buffer stencil;
        // A 64-bit target's: four half floats a pixel, converted into the destination's format.
        bool wide{};
        // Kept on the GPU (render_command::keep): nothing for RAM at retirement.
        bool kept{};
        // A memory export's destination copy (render_command::kind::memory_export): its bytes into
        // RAM as they are at retirement, or (export_verify) compared with RAM's.
        bool exported{}, export_verify{};
        std::vector<u8> export_expected;
        // The destination's bytes as captured (the copy's start): only the bytes the export changed
        // go into RAM, so the CPU's writes there since the capture stand.
        std::vector<u8> export_base;
        // ... and where it began from earlier exports' bytes (export_reads, slot -1): theirs, over the captured ones.
        struct export_started {
            const u8 *from{};
            u32 to{}, bytes{};
        };
        std::vector<export_started> export_starts;
        u64 export_vs{};
        // ... from a 2:10:10:10 unsigned normalised target: its pixels the host's 10:10:10:2 words, 4 bytes, not halves.
        bool packed10{};
        // The GPU's encoding of the destination over the rectangle's macro tiles (from byte
        // encoded_from), where it made one: copied into RAM as it is, the pixels not converted.
        buffer encoded;
        u32 encoded_from{};
        // Its number from the command processor (render_command::serial).
        u64 serial{};
    };
    struct in_flight {
        VkCommandBuffer cb{};
        // Its further parts' (INTERP_BOUND), used again in turn once the GPU is done with them all: the last
        // part's submission has the fence.
        static constexpr u32 MORE = 15;
        std::array<VkCommandBuffer, MORE> more{};
        VkFence fence{};
        VkDescriptorPool pool{};
        VkQueryPool queries{};
        bool used{};
        u64 number{};
        u64 handed{}; // `handed` as it was submitted
        batch_resources made;
        std::vector<readback> readbacks;
        // XBOX360_TARGET_DUMP: a draw's depth (floats), stencil and first colour target (8:8:8:8),
        // copied out before it draws and written as files once the batch is done.
        struct target_dump {
            buffer depth, stencil, colour;
            u32 width{}, height{}, colour_width{}, colour_height{}, draw{};
            bool colour_half{}; // 16:16:16:16 float (else 8:8:8:8)
            bool colour_packed10{}; // 10:10:10:2 words
            bool colour_f32{};      // four 32-bit floats (16:16 and 16:16:16:16 fixed point held so)
            bool colour_gamma16{};  // four 16-bit normalised linear values (8:8:8:8 gamma, gamma_as_linear)
        };
        std::vector<target_dump> dumps;
        // For XBOX360_RENDER_TIMES: each command's kind (0 draw, 1 resolve with a copy, 2 clear).
        std::vector<u8> kinds;
        // XBOX360_RENDER_TIMES=3: each draw's shaders (pixel, vertex) and its pixel shader's words.
        struct draw_key { u64 ps{}, vs{}; u32 ps_words{}; };
        std::vector<draw_key> draw_keys;
        bool traced{};
        // XBOX360_BATCH_LOG: what the batch's command buffer holds (draws, resolves, render passes
        // begun, EDRAM copy regions and copies, texture decodes, resolve encodes, texture uploads),
        // the further parts it was submitted in and its interpreted draws' cost (INTERP_BOUND).
        std::array<u32, 8> makeup{};
        u32 parts{};
        u64 interp_cost{};
        // XBOX360_RENDER_TIMES=5: the intervals between the batch's timestamps, each's kind and note.
        std::vector<phase_note> phases;
        // Run once it is done, at its retirement (a composed picture's publication).
        std::vector<std::function<void()>> on_retire;
        // Occlusion queries (render_command::count, query_write): the batch's pool and its size, and
        // in order each counted draw's query and each query block to write (settle_samples).
        VkQueryPool samples{};
        u32 samples_capacity{};
        struct zpd_step {
            bool write{}; // a query block written (else a draw's samples added)
            u32 query{}, at{}, endian{}, extra{}, frame{}; // (extra: samples added with it; of a draw, those its query should give, or 0, and in endian its kind)
            bool compare{}, earlier{}; // (query_write::compare, earlier)
            std::array<u32, 8> was{};
            std::vector<std::pair<u32, u32>> marks; // the CP's own words still to be written there first (later_writes): word, value
            std::shared_ptr<zpd_reused> reused{}; // XBOX360_ZPD_REUSE's (a test's)
        };
        std::vector<zpd_step> zpd;
        // Its blocks written by the GPU at the batch's end (draw's count pass): nothing left for
        // settle_samples but, with XBOX360_ZPD_VERIFY=1, the CPU's sums compared with the GPU's
        // (zpd_results: the draws' results, then from zpd_queries each block's count).
        bool zpd_on_gpu{};
        buffer zpd_results{};
        u32 zpd_queries{};
    };
    // A batch's occlusion queries into the running count, and its query blocks written with it, in
    // the order the CP gave them, as the GPU's counter and its EVENT_WRITE_ZPD (at retirement).
    void settle_samples(in_flight &slot);
    // The samples counted in every batch so far (the GPU's running Z pass count).
    u64 zpass_count{};
    // The GPU's (counts_on_gpu): the running count, eight bytes. XBOX360_ZPD_VERIFY=1: the CPU's
    // own sums alongside (zpass_count), each block's compared.
    buffer zpd_running;
    bool zpd_verify{};
    u64 zpd_checked{}, zpd_mismatched{};
    void target_barrier(VkCommandBuffer cb, const target &t, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                        VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) const;
    template <typename F>
    void dump_targets(VkCommandBuffer cb, in_flight &slot, u32 draw, target *colour, target *zt, F &&end_pass);
    void write_dumps(in_flight &slot);

public:
    // The 360 Render Inspector's: EDRAM as it stands written to `path` as a dump's seeds (edram_seeds,
    // xenos_dump.h) once every batch before is done; and a replay's EDRAM set from such seeds before
    // its first batch. On the render worker.
    bool snapshot_edram(const std::string &path, std::string &error);
    bool seed_edram(const XBOX360::XENOS::edram_seeds &seeds, std::string &error);
    // The inspector's wireframe: a draw of triangles over more than six vertices (not a screen's
    // quad: post-processing and the like stay whole) drawn as their edges. Set before any draw.
    bool wireframe{};

    // The scan-out's picture composed on the GPU (xenos_display_vk.cpp): display slot `slot` drawn as
    // a batch of its own after every batch before it, from the GPU's copy of the front buffer's memory
    // where the renderer holds one, else from RAM's bytes; `ready` runs on this thread once it is done
    // (at its retirement). `share`: the slot's image one the frontend imports (a Metal texture on
    // Apple, an exported memory handle elsewhere), as the OG Xbox's display slots are.
    static constexpr u32 display_slots = 6;
    // `pixels`: they are copied into display_image::pixels too; else read_display makes that copy where it is asked for.
    bool present(const XBOX360::XENOS::present_request &r, u32 slot, bool share, bool pixels, std::function<void()> ready, std::string &error);
    // A composed slot's pixels (0xAARRGGBB), copied out now: waits for the GPU.
    bool read_display(u32 slot, std::vector<u32> &pixels);
    struct display_image {
        u32 width{}, height{};
        u64 generation{};
        void *texture{};
        i32 memory_fd{-1};
        u64 memory_size{};
        u32 memory_type{};
        std::array<u8, 32> device_uuid{};
        const u32 *pixels{}; // width x height, 0xAARRGGBB
    };
    [[nodiscard]] display_image display_info(u32 slot) const;
    // Composed pictures, and those whose source was the GPU's copy (not RAM).
    u64 presents{}, presents_from_gpu{}, presents_from_picture{};
    // XBOX360_ENCODE_CENSUS: of the resolves kept on the GPU, how many encodes into their copies are read (by a
    // texture's decode, the display, a release into RAM) before the next resolve into the same destination with the
    // same rectangle replaces them: those not read are work a lazy encode would skip. By destination address.
    struct encode_mark {
        u32 end{}, pitch{}, info{}, rx{}, ry{}, rw{}, rh{};
        bool read{};
    };
    bool encode_census = test_env("XBOX360_ENCODE_CENSUS") != nullptr;
    std::map<u32, encode_mark> encode_marks;
    u64 census_encodes{}, census_kept{}, census_dead{}, census_reads_decode{}, census_reads_display{}, census_reads_release{};
    void census_read(u32 begin, u32 end, u64 &counter) {
        if (!encode_census || end <= begin) return;
        ++counter;
        for (auto it = encode_marks.begin(); it != encode_marks.end() && it->first < end; ++it)
            if (it->second.end > begin) it->second.read = true;
    }

private:
    // The batches handed to the GPU and not done yet, at most: the recording thread waits for the oldest past them. On Linux 32: a
    // picture of many small batches (Saints Row: Gat out of Hell, 36) had it stand a fifth of the time at 8 with work it could do.
    // Elsewhere 8: a Windows driver takes a device whose queue goes 2 s without an end from it. XBOX360_IN_FLIGHT=n (a test's).
    static constexpr u32 IN_FLIGHT = 32;
#if defined(__linux__) && !defined(__ANDROID__)
    static constexpr u32 IN_FLIGHT_DEFAULT = 32;
#else
    static constexpr u32 IN_FLIGHT_DEFAULT = 8;
#endif
    const u32 in_flight_most =
        test_env("XBOX360_IN_FLIGHT") ? std::clamp(static_cast<u32>(std::strtoul(test_env("XBOX360_IN_FLIGHT"), nullptr, 10)), 2u, IN_FLIGHT) : IN_FLIGHT_DEFAULT;
    // The display slots (present): each an image the size of the picture, its framebuffer, and a
    // host-visible copy of its pixels.
    struct display_slot {
        VkImage image{};
        VmaAllocation allocation{};
        VkDeviceMemory shared_memory{};
        i32 memory_fd{-1};
        u64 shared_size{};
        u32 shared_type{};
        VkImageView view{};
        VkFramebuffer framebuffer{};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        void *texture{};
        buffer pixels;
        u32 width{}, height{};
        u64 generation{};
        bool shared{}, copied{};
    };
    std::array<display_slot, display_slots> displays;
    u64 display_generation{};
    VkShaderModule display_modules[2]{};
    VkDescriptorSetLayout display_set_layout{};
    VkPipelineLayout display_layout{};
    VkPipeline display_pipeline{};
    bool make_display_pipeline();
    bool make_display_image(display_slot &d, u32 width, u32 height, bool share);
    void release_display_image(display_slot &d);
    void destroy_displays();
    // write_after's words, each with the submission it follows, in order.
    struct later_write {
        u64 after{};
        u32 at{}, stored{};
    };
    std::vector<later_write> later_writes;
    // later_writes made early, into a query block the GPU was about to write (the count pass).
    u64 zpd_marks_early{};
    void write_now(u32 at, u32 stored);
    // A query's eight-word count block, its pass counts last and whole (xenos_renderer_vk.cpp).
    bool write_count_block(u32 at, const u32 (&w)[8], const std::array<u32, 8> *seen, zpd_reused *reused = nullptr);
    // By block, the result last written there by the CPU (zpd_step::earlier).
    // (The last KEPT of all: no more than the command processor holds waiting when it says that an earlier one is to come.)
    class written_results {
    public:
        void put(u32 at, const u32 (&words)[8]) {
            if (all_.empty()) all_.resize(KEPT);
            result &to = all_[next_ % KEPT];
            to.at = at, std::copy_n(words, 8, to.words.begin());
            last_[slot(at)] = next_++;
        }
        [[nodiscard]] const std::array<u32, 8> *find(u32 at) const {
            if (all_.empty()) return nullptr;
            if (const result &r = all_[last_[slot(at)] % KEPT]; r.at == at) return &r.words;
            for (u32 n = 1; n <= std::min(next_, KEPT); ++n)
                if (const result &r = all_[(next_ - n) % KEPT]; r.at == at) return &r.words;
            return nullptr;
        }

    private:
        static constexpr u32 KEPT = 8192, SLOTS = 4096;
        static u32 slot(u32 at) { return (at * 0x9E3779B1u) >> 20; }
        struct result {
            u32 at{~0u};
            std::array<u32, 8> words{};
        };
        std::vector<result> all_;
        std::array<u32, SLOTS> last_{};
        u32 next_{};
    } zpd_results_written;
    std::array<in_flight, IN_FLIGHT> slots{};
    // The kept copies (memories) by 4 KB page, for take_back: changed by the render worker under the lock. A page's
    // newest resolve, the submission after which its bytes are in the copy (NOT_READY: an encode put off), and whether the
    // CPU has it back.
    struct kept_copy {
        static constexpr u64 NOT_READY = ~0ull;
        struct page_state {
            u64 serial{}, ready{};
            bool taken{};
        };
        u32 size{};
        buffer bytes{};
        std::vector<page_state> pages;
    };
    std::mutex kept_lock;
    std::map<u32, kept_copy> kept_copies;
    // The pages in the range that an encode put off still writes marked so, in the copy's record (under the lock).
    static void mark_put_off(const gpu_memory &m, kept_copy &k, u32 base, u64 first, u64 last);
    std::atomic<u64> finished_submission{0};
    // take_back's pages: taken, and not (none holds its newest resolve yet, an encode put off, still in flight).
    std::array<std::atomic<u64>, 4> take_counts{};
    u32 next_slot{};
    u64 completed{};
    // A retirement's failure (a store outside RAM), returned by the next batch.
    std::string deferred_error;
    // The submissions' thread (XBOX360_SUBMIT_THREAD, on unless 0): MoltenVK encodes a command
    // buffer's Metal commands in vkQueueSubmit (~a quarter of the render worker's time at BioShock
    // Infinite's title screen), so each batch goes to a thread of its own to submit, in order,
    // while the next is recorded. Whatever else submits to the queue drains it first.
    struct submitter {
        std::thread thread;
        std::mutex lock;
        std::condition_variable wake, idle;
        // A chunk of a batch's commands to make (command_recorder), or, with none, its command buffer to submit and the chunks
        // to give back.
        struct item {
            VkCommandBuffer cb{};
            VkFence fence{};
            const command_recorder::chunk *run{};
            command_recorder::chunk_list done;
            std::vector<std::shared_ptr<void>> kept; // what the chunks read, let go once they are run (let_go)
        };
        std::deque<item> queue;
        bool busy{}, stop{};
        std::string error;
    };
    std::unique_ptr<submitter> submits;
    // Batches handed to that thread, and those of them submitted.
    u64 handed{};
    std::atomic<u64> submitted{};
    // The batch's commands kept for that thread to make (XBOX360_RECORD_THREAD, on unless 0; none without the thread). The
    // batches' command buffers are of a pool of their own, which that thread alone uses.
    std::unique_ptr<command_recorder> recorder;
    VkCommandPool batch_pool{};
    // The batch's commands, where they may outlive its draw(): what is put down for the thread may then read them, with
    // anything else in `kept`; whoever takes what is let go does so on a thread of its own (let_go; none: here).
public:
    std::shared_ptr<void> batch_owner;
    // Programs of the game's found in its memory before it draws with them (the host renderer's program_watch), from its thread:
    // some of a pass's, or its last (`pass_done`), the pass's own time with it. For the report: how many of the programs whose
    // pipelines a draw asked for first were found before it, and how long before.
    void programs_found(std::vector<XBOX360::XENOS::found_program> &&found, bool pass_done, u64 pass_ns, bool disc = false);
    // The console's own (core::own_programs), before the machine starts: built for the targets its boot animation draws into.
    void console_programs(std::vector<XBOX360::XENOS::found_program> &&found);
    // The programs on the game's disc, read before the machine starts (xenos_host_renderer::program_watch::look_at_disc), on the
    // worker: as those found in memory, and their jobs queued at once, all of them while the machine waits. disc_read: how far
    // the reading is (shader_progress). wait_disc (XBOX360_DISC_WAIT=1, a headless run's): until all of it is built.
    // (`flash`: the console's own, from its flash, which come first and are the same for every game: not in what the bar says
    // the disc has given.)
    void programs_on_disc(std::vector<XBOX360::XENOS::found_program> &&found, bool last, bool flash = false);
    void disc_read(u64 done, u64 total, bool ended) {
        disc_bytes.store(done, std::memory_order_relaxed), disc_size.store(total, std::memory_order_relaxed), disc_reading.store(!ended, std::memory_order_release);
    }
    void wait_disc();
    // The pipelines that copy between targets (copy_pipeline), all of them before the machine starts: one is made at the first
    // copy into a target of its kind, on the render thread, and a scene's first picture has several such targets.
    // XBOX360_COPIES_AHEAD=0 (a test's): each at its first use.
    void copies_ahead();
    // What the renderer itself converts and copies with: listed by the setup (own_compute), built by threads of their own from its end on
    // (build_own), waited for before the machine's first job (wait_own). Built on the caller's thread one after another they had held the
    // application's window for five seconds at the first start after an update, when the driver keeps none of them yet.
    void own_compute(std::span<const u32> code, VkPipelineLayout with, VkPipeline &out);
    void build_own();
    void wait_own();
    std::vector<std::function<bool()>> own_builds;
    std::vector<std::thread> own_threads;
    std::atomic<u32> own_next{}, own_built{}, own_total{};
    std::atomic<bool> own_refused{}; // one could not be made: the first job says so, and the machine stops
    std::chrono::steady_clock::time_point own_from;
    [[nodiscard]] bool takes_disc_programs() const { return pack && wants_programs(); }
    // A disc of as many bytes was read through at an earlier start, and what it held is in the driver's saved caches.
    [[nodiscard]] bool disc_was_read(u64 bytes) const;
    // The machine's first commands are in: what is found from here on is built a few at a time (warm_ahead), behind the game.
    bool machine_draws{};
    std::atomic<u64> disc_bytes{}, disc_size{}, disc_programs{}; // (disc_programs: those the disc itself gave, for the bar)
    std::atomic<bool> disc_reading{};
    u64 disc_found{}, disc_queued{};
    [[nodiscard]] bool takes_console_programs() const { return pack && open_states; }
    // The same between two passes, from the places they come at alone (shader_scan::look_again).
    void programs_looked_for(std::vector<XBOX360::XENOS::found_program> &&found, u32 pages, u64 ns) {
        {
            const std::lock_guard guard(early.lock);
            ++early.looks, early.looks_ns += ns, early.looks_most = std::max(early.looks_most, ns), early.looks_found += found.size(), early.looks_pages = pages;
        }
        if (!found.empty()) programs_found(std::move(found), false, 0);
    }
    // Whether a draw has asked for a pixel program that had not been found, since this was last asked.
    bool program_missed() { return early.missed.exchange(false, std::memory_order_relaxed); }
    std::vector<std::pair<u64, std::vector<u32>>> missed_to_explain() {
        const std::lock_guard guard(early.lock);
        return std::exchange(early.to_explain, {});
    }
    // Whether it builds any of them: their open halves with open_states (XBOX360_SHADERS_AHEAD=0: not), the long ones' general
    // variants without (=1 alone). Looking for them reads all of RAM again and again while a game loads.
    [[nodiscard]] bool wants_programs() const {
        const char *e = test_env("XBOX360_SHADERS_AHEAD");
        return e ? *e != '0' : open_states != 0 || general_first;
    }
    // The player's choice for draws whose pipelines are not built yet (unready_plan): left out until they are. Set before a batch.
    bool leave_out_unready{};
    std::function<void(std::shared_ptr<void> &&)> let_go;

private:
    std::vector<std::shared_ptr<void>> kept_for_batch;
    // One thing done beside the worker's own (a thread of its own, made at its first use): run it, then wait for it.
    class side_thread {
    public:
        ~side_thread();
        void run(std::function<void()> &&job);
        void wait();

    private:
        std::thread thread;
        std::mutex lock;
        std::condition_variable wake, done;
        std::function<void()> job;
        bool busy{}, stopping{};
    } beside;
    // XBOX360_PASS_CENSUS=1: render passes begun by kind (0 EDRAM copies drawn, 1 a resolve's clear,
    // 2 draws) and their attachments' bytes over the framebuffer (what a tiled GPU loads and stores
    // each), printed each 600 batches.
    void census_pass(u32 kind, VkExtent2D extent, const target *const *attachments, u32 count);
    void submit_start();
    bool await_submitted(u64 number, u64 timeout_ns);
    // A fence waited for without limit, on the render thread; false where the device is lost (vk_context::device_lost).
    // A lost device's fences need never signal, and on AMD's driver for Windows neither a wait for one nor its status
    // says that it is lost (VK_TIMEOUT, VK_NOT_READY): only a submission does. So a fence that has not passed in a quarter
    // of a second has the queue asked with an empty submission, each quarter of a second until it passes. fence_lost: that
    // question, from any thread (the fence watch's too).
    bool wait_fence(VkFence fence);
    bool fence_lost(VkFence fence);
    // The queue's: Vulkan has one thread at a time submit to it, and they are the submissions' thread, the render thread
    // (after submit_drain) and whichever thread asks fence_lost. Held for each submission, not for a wait.
    std::mutex queue_lock;
    // A one-shot command buffer of the context's submitted and waited for (vk_context::end_oneshot), the queue held.
    void end_oneshot(VkCommandBuffer cb);
    // The queue's work so far waited for, on the render thread. (Not vkQueueWaitIdle, which need not return where the
    // device is lost during it: a fence of an empty submission, which signals after everything submitted before it.)
    void queue_idle();
    VkFence idle_fence{};
    // A batch's further parts, every other one's (INTERP_BOUND): a part is recorded once the GPU has begun the one before it, not
    // seconds ahead of the GPU. The compile threads build the batch's own pipelines meanwhile, so the draws recorded later find
    // theirs. All recorded at once, 304 draws of Rise of the Tomb Raider's first menu went to the interpreter in half a second
    // and held a Steam Deck's GPU for 2.4 s more, its halves long built.
    std::array<VkFence, 2> part_fences{};
    std::array<bool, 2> part_fence_used{};
    std::array<u64, 2> part_handed{}; // `handed` as each was submitted
    void part_done(u32 which); // waited for and reset, where one is out
    void submit_stop();
    void submit_drain();
    // A slot's command buffer begun for its batch, kept by the recorder where there is one; and one not to be submitted after all:
    // what it was made of can go.
    VkCommandBuffer begin_batch(in_flight &slot, u32 part = 0);
    void drop_batch();
    bool submit(VkCommandBuffer cb, VkFence fence, std::string &error);
    void retire(in_flight &s);
    // The pixel shaders that export their depth from a skeleton of their own (gl_FragDepth).
    std::optional<xenos_shader_generator> vertex_generator, rectangle_generator, pixel_generator, depth_pixel_generator, rounded_pixel_generator, export_generator;
    std::unordered_map<u64, VkShaderModule> modules;
    std::unordered_map<u64, VkPipeline> pipelines;
    std::unordered_map<u32, VkSampler> samplers;
    std::array<std::pair<u32, VkSampler>, 256> samplers_recent{}; // (asked for several times a draw)
    // The indices of quads drawn in their vertices' order, two triangles each: one buffer for every such draw, for so many.
    buffer quads_in_order{};
    u32 quads_in_order_count{};
    std::map<u64, target> targets;
    // EDRAM is one memory of 2048 tiles (5120 bytes each: 80x16 samples of 32 bits), and every
    // target is a view of it from its base: targets at overlapping tiles alias. Here each target
    // is its own image, so each tile records which target holds its latest contents (its key; 0:
    // none yet). Before a target is drawn into, cleared or resolved, the tiles it covers there are
    // copied in from the targets that wrote them last (edram_sync), and become its.
    static constexpr u32 EDRAM_TILES = 2048;
    std::array<u64, EDRAM_TILES> edram_owner{};
    std::vector<u32> view_tiles; // a resolve's rectangle's tiles where one other target owns them all (draw()'s scratch)
    struct pixel_rect {
        i32 x0, y0, x1, y1;
    };
    // Tiles a view's resolve read from their owner in place where the owner's image holds more than EDRAM's words (7e3 as
    // half floats, 8:8:8:8 gamma as 16 bits linear) and the view is another kind of word: carried into the view's surface
    // and back, as such a resolve otherwise is, the owner would hold EDRAM's words there. The surface's key by tile (0:
    // none), and whether the surface holds the tile already (carried in, the tile handed back). The trip is owed: made
    // when a target next needs such a tile's pixels (edram_sync, settle_owed), and never where the tile is written whole
    // first. XBOX360_VIEWS_UNROUNDED=1: none owed, the owner keeps what its image holds.
    std::array<u64, EDRAM_TILES> edram_owed{};
    std::array<u8, EDRAM_TILES> edram_owed_held{};
    u32 edram_owed_tiles{};
    bool settling_owed{};
    // The rectangle (the surface's pixels) its owed tiles lie in, by surface.
    std::unordered_map<u64, pixel_rect> owed_rects;
    // edram_sync's calls so far (target::readied).
    u64 readies{};
    // Destinations a view's resolve would have written by a compute pass (view_pictures): their pictures are storage
    // images from the next one made. Not every picture: storage usage turns a driver's colour compression off for the
    // image (Apple's GPUs), and most pictures are only copied into and sampled. The resolve that finds its picture
    // without the usage is carried as one with no picture pass, once.
    std::unordered_set<u32> view_dests;
    u64 owed_marked{}, owed_settled{}, owed_carried{}, owed_written_over{}, owed_not_viewed{}, views_rounded{};
    bool finer_than_edram(const target &t) { return word_kind(t) == 2 || word_kind(t) == 6; }
    void forget_owed(u32 k) {
        if (edram_owed[k]) edram_owed[k] = 0, --edram_owed_tiles;
    }
    void owe_tiles(target &surface, target &owner, const pixel_rect &r, bool held);
    template <typename F> void settle_owed(VkCommandBuffer cb, u64 surface, F &&end_pass);
    // A tile whose owner is FILLED holds one value all over, written by no target yet (edram_fills): a draw that only clears
    // whole tiles (render_command::flat) leaves it so, and the next target that uses the tile is cleared to it (edram_sync).
    static constexpr u64 FILLED = ~u64{};
    struct edram_fill {
        bool depth{};
        u32 format{};              // a colour's (RB_COLOR_INFO bits 16-19)
        std::array<float, 4> v{};  // the colour as a target of that format holds it
        float z{};
        u32 stencil{};
        std::array<u32, 2> raw{};  // the bits of a sample: 64 of a wide format's, the same 32 twice of another's
        bool operator==(const edram_fill &) const = default;
    };
    std::array<edram_fill, EDRAM_TILES> edram_fills{};
    // The whole tiles of a target in `area`, or false where it holds part of one.
    static bool whole_tiles(const target &t, const pixel_rect &area);
    void fill_tiles(const target &t, const pixel_rect &area, const edram_fill &f);
    // The stencil of whole tiles of a depth target set to one value and their depth left, or the depth set and the stencil left
    // (`aspect`: which, its value in `f`): done in the targets that hold them, whatever their own sizes and samples, and nothing
    // carried over. False, and nothing done, where one is not a depth's.
    template <typename F> bool fill_half(VkCommandBuffer cb, const target &t, const pixel_rect &area, VkImageAspectFlags aspect, const edram_fill &f, F &&end_pass);
    VkFramebuffer own_framebuffer(const target &t, VkExtent2D &extent); // the target alone
    // What a target is cleared to for a tile so filled (false: no way known to hold it).
    bool fill_value(const target &t, const edram_fill &f, VkClearValue &value) const;
    bool colour_fill(u32 format, const std::array<float, 4> &v, edram_fill &f) const;
    bool clear_filled(VkCommandBuffer cb, const target &t, const std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> &fills);
    u64 flat_draws{}, fill_clears{}, fill_clears_whole{}, stencil_fills{}, depth_fills{}, fills_counted{};
    u64 nothing_draws{}; // rectangles left out that could change nothing
    std::array<u64, 8> fills_checked{}, fills_wrong{}; // by MSAA mode, and from 4 those a scissor cut
    // Bumped where every tile's owner is forgotten (target::synced_at).
    u64 edram_generation = 1;
    // EDRAM copies by drawing (edram_sync's with many regions): the destination's regions drawn in one
    // pass, each pixel (each sample) from the source's (xenos_edram_copy.vert/.frag), not a copy a
    // region (Metal's ~5 us a region, ~45 us a multisampled depth target's).
    VkDescriptorSetLayout copy_set_layout{};
    VkPipelineLayout copy_layout{};
    bool stencil_by_bits{}; // no shader of this device's writes the stencil: a copy into a depth target draws it bit by bit
    u64 stencil_bit_copies{};
    std::array<VkShaderModule, 25> copy_modules{}; // the vertex stage, then fragment by kind * 4 + MSAA * 2 + source MSAA (kind: colour, depth, depth into colour, colour into depth)
    std::map<std::tuple<bool, u32, VkFormat, bool, bool, bool, bool>, VkPipeline> copy_pipelines;
    std::map<std::pair<VkFormat, u32>, VkRenderPass> colour_passes;
    // A pass that clears its one target as it begins (VK_FORMAT_UNDEFINED: the depth target): a GPU that keeps a target's blocks
    // compressed marks them cleared and writes no pixel.
    std::map<std::pair<VkFormat, u32>, VkRenderPass> clearing_passes;
    VkRenderPass clearing_pass(const target &t);
    std::unordered_map<VkImage, VkImageView> stencil_views;
    // The pipeline drawing a copy into a depth target, or a colour target of `format`.
    // other_kind: the source's bits, it the other kind: a depth source's into a colour target, or an
    // 8:8:8:8 colour source's into a depth target (its depth and stencil).
    VkPipeline copy_pipeline(bool depth, u32 msaa, VkFormat format, bool source_ms, bool other_kind = false, bool stencil_bit = false);
    u64 copy_pipelines_late{}, copy_pipelines_late_ns{}; // made at a copy after all, and what that took
    bool copies_made_ahead{};
    // A render pass of one colour target alone (an EDRAM copy into it).
    VkRenderPass colour_pass(VkFormat format, u32 msaa);
    // What a 7e3 target holds after blending is at least 0 on the chip, on the host's half floats not: before it is read or carried
    // elsewhere, one triangle of 0 over the part that may hold less (target::below_x0), blended by MAX. Its alpha stays.
    void floor_target(VkCommandBuffer cb, target &t);
    VkPipeline floor_pipeline(u32 msaa);
    std::array<VkPipeline, 3> floor_pipelines{};
    std::array<VkShaderModule, 2> floor_modules{};
    u64 floored{};
    // A depth target's stencil, for sampling.
    VkImageView stencil_view(const target &t);
    // The batch being recorded's descriptor pool and resources (edram_sync's draws).
    VkDescriptorPool recording_pool{};
    batch_resources *recording_made{};
    // The rectangle [x0, x1) x [y0, y1) of t brought up to date. `end_pass` is called before the first
    // command it records (no render pass may be open across a copy). `over`: the pixels
    // about to be written over whole: the tiles wholly inside them become t's without their contents.
    template <typename F>
    void edram_sync(VkCommandBuffer cb, target &t, i32 x0, i32 y0, i32 x1, i32 y1, F &&end_pass, pixel_rect over);
    u64 tiles_written_over{}; // left uncopied so
    image dummy_texture;
    buffer dummy_vertices;
    u64 submissions{};
};

struct xenos_render_worker : render_worker<xenos_renderer> {
    // 256 jobs queued before a hand-over waits (XBOX360_RENDER_QUEUE=n): every fence the command
    // processor writes after the renderer is a job of its own, and with 4 a long batch with those
    // behind it stalled the command processor (2026-12-07). The command processor puts a posted ring
    // off once 32 are behind (xenos_cp.cpp run_posted), and one run of the ring may hand over many:
    // with 64 a run still met a full queue, and the device thread's wait stopped the machine's clock.
    // The guest stays a frame or two ahead at most (it waits on the fences the renderer writes).
    xenos_render_worker() : render_worker(queue_depth()) {}
    static size_t queue_depth() {
        const char *n = test_env("XBOX360_RENDER_QUEUE");
        return n ? std::max<size_t>(1, std::strtoull(n, nullptr, 10)) : 256;
    }
    // `shader_pack`: the game's shader pack folder (none: no pack, no saved pipeline cache).
    // `background`: it returns while the saved driver caches are still being read (xenos_renderer::shader_progress); no draw may
    // come before they are in.
    bool start(vk_context *context, const std::string &shader_pack = {}, bool background = false);
    ~xenos_render_worker() { stop(); }
};
extern template struct render_worker<xenos_renderer>;
#endif
