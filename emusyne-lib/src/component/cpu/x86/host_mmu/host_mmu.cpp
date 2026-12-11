#include "host_mmu.h"
#include "helpers/console_diagnostics.h"

#include "helpers/host_memory/runs.h"
#include "helpers/host_memory/protection.h"
#include "backend.h"

#include "client.h"
#if defined(EMUSYNE_X64_PARA)
#include "component/cpu/x86/native/common/recovery_exception.h"
#endif

#if (defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))) || \
    (defined(__x86_64__) && (defined(__linux__) || defined(_WIN32)))

#if defined(_WIN32)
#include "helpers/host_memory/win32.h"
#else
#include <sys/mman.h>
#if defined(__x86_64__) && defined(__linux__) // TEMP: say_fault_context
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#endif
#include <algorithm>
#include <atomic>
#include <bitset>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#include <sys/syscall.h>
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

namespace X86::host_mmu {
#if defined(_WIN32)
namespace win32 = host_memory::win32;
#endif

#if defined(PC_CI_SUPERVISOR_WINDOWS)
static constexpr u32 WINDOW_VIEWS = 5;
static constexpr u8 WRITE_VIEWS = 2 | 8 | 16;
#else
static constexpr u32 WINDOW_VIEWS = 2;
static constexpr u8 WRITE_VIEWS = 2;
#endif
static constexpr u8 ALL_VIEWS = (1u << WINDOW_VIEWS) - 1;
#if defined(PC_PARA_VIEWS)
static constexpr u32 PARA_VIEWS = X86::host_mmu_para_views;
static constexpr u8 para_read_bit[PARA_VIEWS]{1, 4, 4}, para_write_bit[PARA_VIEWS]{2, 8, 16};
#else
static constexpr u32 PARA_VIEWS = 0;
#endif
static constexpr u8 write_probe_alias = 0x20u;
static_assert(WINDOW_VIEWS <= 5, "write_probe_alias sits above the window-view bits");

static constexpr u32 LINEAR_BITS = 32;
static constexpr u32 LINEAR_PAGES = 1u << (LINEAR_BITS - 12);
static constexpr u32 KEY_BANK_SHIFT = LINEAR_BITS - 12;
static constexpr u32 SLOT_SHIFT = 3;
static constexpr u32 VCPUS = 1;
using publication_offset = u16;
static constexpr u32 HOST_DISPATCH_JIT_BANKS = X86::NATIVE_HOST_DISPATCH_BANKS;

static constexpr u8 HOST_DISPATCH_SLOW_BANK = X86::NATIVE_HOST_DISPATCH_SLOW_BANK;
static constexpr u8 CODE_WRITE_BEGIN = X86::HOST_DISPATCH_CODE_WRITE_BEGIN;
static constexpr u8 CODE_WRITE_CANCEL = X86::HOST_DISPATCH_CODE_WRITE_CANCEL;
static constexpr u8 CODE_WRITE_REARM = X86::HOST_DISPATCH_CODE_WRITE_REARM;
static constexpr u64 CONTEXT_SPACE_MASK = ~client::permission_view_mask;
#if defined(EMUSYNE_X64_PARA)
static constexpr bool WINDOW_LEADING_GUARD = true;
static constexpr bool DISPATCH_PROOF_ENTRY = true;
#else
static constexpr bool WINDOW_LEADING_GUARD = false;
static constexpr bool DISPATCH_PROOF_ENTRY = false;
#endif
using validation_state = X86::host_dispatch_validation_state;
using validation_chain = X86::host_dispatch_validation_chain;
#if !defined(_WIN32)
static constexpr std::atomic<u64> &fault_handler_thread = X86::host_fault_handler_thread;
#endif

struct policy_context_set {
    u32 *pte_address{};
    u8 *translation_permissions{};
};

struct policy_counters {
    u64 flushes{}, bails{};
    u64 page_table_write_faults{}, internal_ad_releases{};
    u64 fetch_a_watches{}, fetch_a_write_faults{};
    u64 bail_kinds[7]{};
    u32 device_bails[2][0x10000]{};
    u64 fault_outcomes[static_cast<u8>(fault_outcome::count)]{};
    u64 code_stores[6]{};
    u64 code_store_undescribed_op[0x200]{};
    u64 code_store_undescribed_origin[4]{};
    u64 dispatch_fetch_a_retires{};
    u64 context_switches{}, context_hits{}, context_misses{};
    u64 context_directory_invalidations{}, context_table_invalidations{};
    u64 context_mutation_invalidations{}, context_mutation_pages{};
    u64 context_suffix_invalidations{};
};

struct policy_geometry {
#if defined(PC_PARA_VIEWS)
    bool zero_view{};
    u32 zero_para{~0u};
#endif
};

struct policy_context {
    u32 *pte_address{};
    u8 *translation_permissions{};
    u32 pde[1024]{};
    bool pde_valid{};
    u8 *table_page{};
    u32 *table_list{};
    u32 table_pages{};
    struct region_structures {
        u32 page[2]{};
        u8 count{};
    };
    std::array<region_structures, 1024> regions{};
    bool page_tables_mutated{};
    std::vector<u32> mutated_tables;
    std::unordered_map<u32, u32> dispatch_fetch_table;
    bool unknown_fetch_tables{};
    std::array<region_structures, 1024> fetch_regions{};
};

#include "helpers/host_memory/backing.h"
#include "helpers/host_memory/counters.h"
#include "helpers/host_memory/aperture.h"
#include "helpers/host_memory/window_set.h"

// A code page fetched through one entry of a paging structure (a PDE, or the PTE under it), and what that entry
// held when the fetch was watched.
struct fetch_a_dependent {
    u32 code_page{};
    u16 slot{};
    u32 entry{};
};
struct fetch_a_watch {
    // fetch_a_watched: write-protected, every dependent's entry as recorded. fetch_a_open: written since; the page is
    // writable and its entries are compared before the next TLB flush, INVLPG or watch counts on them.
    u8 *page{};
    std::vector<std::vector<fetch_a_dependent>> dependents;
    std::vector<u32> open;
};
enum : u8 { fetch_a_watched = 1, fetch_a_open = 2 };
static void check_open_fetch_a_pages();
static fetch_a_watch g_fetch_a;

struct string_store_run {
    u32 page, stores;
    bool released;
    u8 quiet;
};
static std::array<string_store_run, 64> g_string_runs{};
static string_store_run &string_run_slot(u32 page) {
    return g_string_runs[(page ^ (page >> 6)) & 63];
}

struct table_tracking {
    u16 *cached_table_refs{};
};
static table_tracking g_tables;

#if defined(PC_CODE_WRITE_PROFILE)
struct code_fault_frame_sample {
    u64 faults{}, unique_pages{}, decoded_span{}, offspan{};
};
static code_fault_frame_sample g_code_fault_frame_current{};
static std::vector<code_fault_frame_sample> g_code_fault_frames;
static std::vector<u32> g_code_fault_frame_stamp;
static u32 g_code_fault_frame_epoch{1};
#endif

static constexpr u32 PHYSICAL_PAGE_BIAS = 1;
static constexpr u8 MAPPING_FLAG_READ_VIEW = 1;
static constexpr u8 MAPPING_FLAG_WRITE_VIEW = 2;
static_assert(std::is_same_v<decltype(window_context::physical_page), u32 *> && PHYSICAL_PAGE_BIAS == 1,
              "the AArch64 validator loads physical_page[] with ldar w and subtracts 1");
static_assert(std::is_same_v<decltype(window_context::mapping_flags), u8 *>,
              "the MIR miss path loads mapping_flags[] as a byte");
static_assert((ALL_VIEWS & ~WRITE_VIEWS & MAPPING_FLAG_READ_VIEW) != 0 &&
                  (WRITE_VIEWS & MAPPING_FLAG_WRITE_VIEW) != 0 &&
                  (write_probe_alias & (MAPPING_FLAG_READ_VIEW | MAPPING_FLAG_WRITE_VIEW)) == 0,
              "the MIR miss path tests mapping_flags bit 1 for a load and bit 2 for a store");
#if defined(PC_PARA_VIEWS)
static_assert(para_read_bit[0] == MAPPING_FLAG_READ_VIEW && para_write_bit[0] == MAPPING_FLAG_WRITE_VIEW,
              "the first para view's flags are the read and write view's");
#endif
static_assert(HOST_DISPATCH_APERTURE_BYTES == X86::NATIVE_HOST_DISPATCH_BANK_BYTES,
              "the CPU selects a bank at context aperture + bank * NATIVE_HOST_DISPATCH_BANK_BYTES");
static_assert(sizeof(void *) == 8 && HOST_DISPATCH_GUEST_PAGE_BYTES == 4096 * 8 &&
                  HOST_DISPATCH_APERTURE_BYTES == (1ull << 32) * 8,
              "emitted dispatch loads the slot at aperture + linear * 8 for every 32-bit linear address");
static_assert(HOST_DISPATCH_BANKS <= 8 * sizeof(decltype(g_dispatch.live_banks)::value_type),
              "the live-bank mask holds a bit per bank");
static_assert(X86::NATIVE_HOST_DISPATCH_SLOW_BANK < HOST_DISPATCH_BANKS,
              "the slow aperture has a fallback slot");
static_assert(offsetof(X86::host_dispatch_validation_state, next) == 0 &&
                  offsetof(X86::host_dispatch_validation_state, chain) == 8 &&
                  offsetof(X86::host_dispatch_validation_state, slot) == 16 &&
                  offsetof(X86::host_dispatch_validation_state, entry) == 24 &&
                  offsetof(X86::host_dispatch_validation_state, context) == 32 &&
                  offsetof(X86::host_dispatch_validation_state, linear) == 40 &&
                  offsetof(X86::host_dispatch_validation_state, bank) == 44 &&
                  offsetof(X86::host_dispatch_validation_state, primary_invalid) == 45 &&
                  offsetof(X86::host_dispatch_validation_state, suffix_invalid) == 46 &&
                  offsetof(X86::host_dispatch_validation_state, rearm) == 47 &&
                  sizeof(X86::host_dispatch_validation_state) == 48,
              "the AArch64 validator walks validation records at these offsets");

static void untrack_context_tables(window_context *context);

static bool policy_allocate_arrays(policy_context &context);
static void policy_free_arrays(policy_context &context);
static void policy_page_cleared(window_context *context, u32 linear_page);
static void policy_dispatch_page_dropped(window_context *context, u32 linear_page);
static void policy_dispatch_dropped(window_context *context);
static void policy_mappings_dropped(window_context *context);
static void policy_context_dropped(window_context *context);
static void policy_page_mapped(u32 linear_page);
static void policy_code_page_protecting(u32 physical_page);
static void policy_windows_published();
static void policy_lfb_attached(u8 *lfb);
static bool policy_fault(u32 linear, bool write, const u64 *gprs, u64 pc, const u64 *simd_low, u64 *resume_pc,
                         bool outside, const u64 *host_flags, const void *host_fxsave);
static i32 policy_view_for(bool write);
static u8 policy_view_alias(u32 view, bool write);
static bool policy_map_views(u32 view, u32 linear, u64 offset, u32 count);
static i32 policy_classify_resident(u8 *address, u32 &linear, bool &write, u64 error, bool resident, u64 pc,
                                    const u64 *gprs);
static i32 policy_classify_view(u8 *address, u32 &linear, bool &write, u64 error);
static u64 policy_pool_bytes(u64 window_span);
static u64 policy_first_view(u64 window_span);
static void policy_context_activated(window_context *context);
static bool policy_setup_arrays(policy_context &initial);
static void policy_setup_failed(policy_context &initial);
static void policy_setup_done(policy_context &initial);
static void policy_teardown_begin();
static void policy_teardown_end();
static bool policy_ram_write_fault(u32 page);
static void policy_publication_noted(u32 linear_page);
static bool policy_write_alias_requires_fault(u32 physical);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
static void policy_context_dropping(window_context *context);
static void policy_page_published(u32 linear_page, u32 mapped_physical_page, u8 alias);
#endif

static void policy_context_published(u32 token, u64 key, u8 *dispatch, u8 *slow);
static bool policy_revoke_views(u8 *pool, u64 offset, size_t length, u8 flags);
static void *policy_dispatch_fallback(u8 bank);

#include "helpers/host_memory/backing.inc"
#include "helpers/host_memory/aperture.inc"
#include "helpers/host_memory/window_set.inc"
#include "helpers/host_memory/fault.inc"
#include "helpers/host_memory/lifecycle.inc"

static void note_region_structure(window_context::region_structures &region, u32 structure_page) {
    if (region.count > 2) return;
    for (u8 n = 0; n < region.count; ++n)
        if (region.page[n] == structure_page) return;
    if (region.count < 2) region.page[region.count] = structure_page;
    ++region.count;
}

static bool region_names(const window_context::region_structures &region, u32 structure_page) {
    if (region.count > 2) return true;
    for (u8 n = 0; n < region.count; ++n)
        if (region.page[n] == structure_page) return true;
    return false;
}

static bool policy_allocate_arrays(policy_context &context) {
    context.pte_address = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    context.translation_permissions = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    context.table_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    context.table_list = static_cast<u32 *>(malloc(ram_page_count() * sizeof(u32)));
    return context.pte_address && context.translation_permissions && context.table_page && context.table_list;
}

static void policy_free_arrays(policy_context &context) {
    free(context.table_list);
    free(context.table_page);
    free(context.translation_permissions);
    free(context.pte_address);
}

static void policy_page_cleared(window_context *context, u32 linear_page) {
    if (context->translation_permissions) context->translation_permissions[linear_page] = 0;
}

static void policy_dispatch_page_dropped(window_context *context, u32 linear_page) {
    context->dispatch_fetch_table.erase(linear_page);
}

static void policy_dispatch_dropped(window_context *context) {
    context->dispatch_fetch_table.clear();
    context->unknown_fetch_tables = false;
    context->fetch_regions.fill({});
}

static void policy_mappings_dropped(window_context *context) {
    context->regions.fill({});
}

static void policy_context_dropped(window_context *context) {
    untrack_context_tables(context);
    context->mutated_tables.clear();
}

static void policy_page_mapped(u32 linear_page) {
    if (vcpu().current && g_context_set.translation_permissions && (g_context_set.translation_permissions[linear_page] & 0x80u))
        note_region_structure(vcpu().current->regions[linear_page >> 10], g_context_set.pte_address[linear_page] >> 12);
}

static void policy_code_page_protecting(u32 physical_page) {
    if (auto &slot = string_run_slot(physical_page);
        slot.page == physical_page + 1 && slot.released && ++slot.quiet >= 4)
        slot = {};
}
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG

static void policy_context_dropping(window_context *context) {
    const u32 watched_page = X86::mmu_watch::config().page;
    if (watched_page < (1u << 20) && context->mapping_flags[watched_page])
        X86::mmu_watch::note("context-revoke", watched_page << 12,
            (context->physical_page[watched_page] - 1) << 12, 0,
            context->pte_address ? context->pte_address[watched_page] : 0,
            context->translation_permissions ? context->translation_permissions[watched_page] : 0,
            context->mapping_flags[watched_page], g_backing.machine->ticks(g_backing.machine->cpu),
            g_backing.machine->eip(g_backing.machine->cpu), false);
}

static void policy_page_published(u32 linear_page, u32 mapped_physical_page, u8 alias) {
    X86::mmu_watch::note(alias == write_probe_alias ? "map-write-probe" :
                         (alias & WRITE_VIEWS) ? "map-write" : "map-read",
        linear_page << 12, mapped_physical_page << 12, 0,
        g_context_set.pte_address ? g_context_set.pte_address[linear_page] : 0,
        g_context_set.translation_permissions ? g_context_set.translation_permissions[linear_page] : 0,
        vcpu().mapping_flags[linear_page], g_backing.machine->ticks(g_backing.machine->cpu),
        g_backing.machine->eip(g_backing.machine->cpu), false);
}
#endif

#if defined(PC_PARA_VIEWS)
// the host's shared user and hypervisor pages: 0x7FFE0000, 0x7FFE8000
static constexpr u64 zero_view_bytes = 1ull << 32;
static bool zero_excluded(u64 page) { return page == 0x7ffe0 || page == 0x7ffe8; }
static bool zero_active() { return g_geometry.zero_view && g_backing.backend.map; }

template<class F> static void zero_ranges(u64 offset, u64 length, F &&fn) {
    const u64 end = std::min(offset + length, zero_view_bytes);
    for (u64 at = offset; at < end;) {
        if (zero_excluded(at >> 12)) { at = (at & ~u64{0xfff}) + 4096; continue; }
        u64 stop = end;
        for (const u64 page : {u64{0x7ffe0}, u64{0x7ffe8}})
            if ((page << 12) > at && (page << 12) < stop) stop = page << 12;
        fn(at, stop - at);
        at = stop;
    }
}

static u32 current_para_view() {
    const u32 write = g_backing.machine->projection(g_backing.machine->cpu, true);
    return write == 3 ? 1 : write == 4 ? 2 : 0;
}

static void zero_flush() {
    zero_ranges(0, zero_view_bytes, [](u64 at, u64 bytes) { revoke(reinterpret_cast<void *>(at), bytes); });
}

void zero_reproject() {
    if (!zero_active()) return;
    const u32 current = current_para_view();
    if (current == g_geometry.zero_para) return;
    zero_flush();
    g_geometry.zero_para = current;
}
#endif

static bool policy_revoke_views([[maybe_unused]] u8 *pool, [[maybe_unused]] u64 offset,
                               [[maybe_unused]] size_t length, [[maybe_unused]] u8 flags) {
#if defined(PC_PARA_VIEWS)
    for (u32 view = 0; !zero_active() && view < PARA_VIEWS; ++view) {
        u8 *const para = pool + X86::host_mmu_para_view_offset(g_geometry.window_span, view) + offset;
        if (flags & para_read_bit[view]) revoke(para, length);
        else if ((flags & para_write_bit[view]) && protect_memory(para, length, PROT_READ)) std::abort();
    }
    if (zero_active() && pool == vcpu().window_pool && g_geometry.zero_para < PARA_VIEWS) {
        if (flags & para_read_bit[g_geometry.zero_para])
            zero_ranges(offset, length, [](u64 at, u64 bytes) { revoke(reinterpret_cast<void *>(at), bytes); });
        else if (flags & para_write_bit[g_geometry.zero_para])
            zero_ranges(offset, length, [](u64 at, u64 bytes) {
                if (protect_memory(reinterpret_cast<void *>(at), bytes, PROT_READ)) std::abort();
            });
    }
    return true;
#else
    return false;
#endif
}

#if defined(PC_PARA_VIEWS)
static bool map_para_views(u32 view, u32 linear, u64 offset, u32 count) {
    const u32 supervisor = g_backing.machine->projection(g_backing.machine->cpu, true) == 3 ? 1 : 2;
    zero_reproject();
    for (u32 para = 0; para < PARA_VIEWS; ++para) {
        const u8 read = para_read_bit[para], write = para_write_bit[para];
        if (!(((1u << view) & (read | write)))) continue;
        if (para && view == 2 && para != supervisor) continue;
        const bool zero = zero_active();
        if (zero && para != g_geometry.zero_para) continue;
        u8 *const base = vcpu().window_pool + X86::host_mmu_para_view_offset(g_geometry.window_span, para);
        for (u32 n = 0; n < count;) {
            const bool rw = vcpu().mapping_flags[(linear >> 12) + n] & write;
            u32 run = 1;
            while (n + run < count && static_cast<bool>(vcpu().mapping_flags[(linear >> 12) + n + run] & write) == rw)
                ++run;
            const u64 at = static_cast<u64>(n) << 12;
            const i32 protection = PROT_READ | (rw ? PROT_WRITE : 0);
            if (!zero && map_memory(base + linear + at, static_cast<size_t>(run) << 12, protection,
                                    MAP_FIXED | MAP_SHARED, g_backing.ram_fd, offset + at) == MAP_FAILED) return false;
            bool zero_failed = false;
            if (zero)
                zero_ranges(linear + at, static_cast<u64>(run) << 12, [&](u64 to, u64 bytes) {
                    zero_failed |= map_memory(reinterpret_cast<void *>(to), bytes, protection, MAP_FIXED | MAP_SHARED,
                                              g_backing.ram_fd, offset + at + (to - (linear + at))) == MAP_FAILED;
                });
            if (zero_failed) return false;
            n += run;
        }
    }
    return true;
}
#endif

static void policy_context_published(u32 token, u64 key, u8 *dispatch, u8 *slow) {
    g_backing.machine->context(g_backing.machine->cpu, token, key, dispatch, slow);
}

static void policy_windows_published() {
#if defined(PC_PARA_VIEWS)
    if (zero_active()) {
        zero_flush();
        g_geometry.zero_para = current_para_view();
    }
#endif
    if (g_backing.machine->board_windows)
        g_backing.machine->board_windows(g_backing.machine->board, vcpu().read_window, vcpu().write_window, vcpu().physical_page);
    g_backing.machine->windows(g_backing.machine->cpu, vcpu().read_window, vcpu().write_window, vcpu().physical_page,
                       vcpu().mapping_flags, g_context_set.pte_address, g_context_set.translation_permissions,
                       WINDOW_VIEWS > 2 ? g_geometry.window_span : 0);
}

static void *policy_dispatch_fallback(u8 bank) {
    return g_backing.machine->fallback(g_backing.machine->cpu, bank);
}

static void policy_lfb_attached(u8 *lfb) {
    if (g_backing.machine->attach_lfb) g_backing.machine->attach_lfb(g_backing.machine->board, lfb);
}

static bool policy_fault(u32 linear, bool write, const u64 *gprs, u64 pc, const u64 *simd_low, u64 *resume_pc,
                         bool outside, const u64 *host_flags, const void *host_fxsave) {
    return g_backing.machine->fault(g_backing.machine->board, linear, write, gprs, pc, simd_low, resume_pc, outside,
                                    host_flags, host_fxsave);
}

static i32 policy_view_for([[maybe_unused]] bool write) {
#if defined(PC_PARA_VIEWS)
    return static_cast<i32>(g_backing.machine->projection(g_backing.machine->cpu, write));
#else
    return -1;
#endif
}

static u8 policy_view_alias([[maybe_unused]] u32 view, [[maybe_unused]] bool write) {
#if defined(PC_PARA_VIEWS)
    return static_cast<u8>((1u << view) | (write ? 1u << g_backing.machine->projection(g_backing.machine->cpu, false) : 0u));
#else
    return 0;
#endif
}

static bool policy_map_views([[maybe_unused]] u32 view, [[maybe_unused]] u32 linear, [[maybe_unused]] u64 offset,
                             [[maybe_unused]] u32 count) {
#if defined(PC_PARA_VIEWS)
    return map_para_views(view, linear, offset, count);
#else
    return true;
#endif
}

static i32 policy_classify_resident([[maybe_unused]] u8 *address, [[maybe_unused]] u32 &linear,
                                    [[maybe_unused]] bool &write, [[maybe_unused]] u64 error,
                                    [[maybe_unused]] bool resident, [[maybe_unused]] u64 pc,
                                    [[maybe_unused]] const u64 *gprs) {
#if defined(PC_PARA_VIEWS)
    if (g_backing.machine && zero_active() && resident) {
        const u64 at = reinterpret_cast<u64>(address);
        const bool guest = at >= 4096 || (g_backing.machine->native && g_backing.machine->native(g_backing.machine->cpu)) ||
                           (g_backing.machine->ci_site && g_backing.machine->ci_site(g_backing.machine->cpu, pc, gprs));
        if (guest && (at < (64ull << 30) || at >= (0xffffull << 48))) {
            if (error == ~0ull) return false;
            write = (error & 2) != 0;
            if (at >= zero_view_bytes || zero_excluded(at >> 12)) {
                if (at < zero_view_bytes) {
                    static bool said{};
                    if (!said)
                        std::fprintf(stderr, "[pc-hostmmu] the guest uses page %08llx, at a host shared page's "
                                     "address: the CI serves its accesses\n", (unsigned long long)(at & ~u64{0xfff}));
                    said = true;
                }
                linear = UINT32_MAX;
                return 3;
            }
            linear = static_cast<u32>(at);
            return 2;
        }
    }
#endif
    return -1;
}

static i32 policy_classify_view([[maybe_unused]] u8 *address, [[maybe_unused]] u32 &linear,
                                [[maybe_unused]] bool &write, [[maybe_unused]] u64 error) {
#if defined(PC_PARA_VIEWS)
    // In a view the error code tells a read from a write (W, bit 1).
    if (const u64 first = X86::host_mmu_para_view_offset(g_geometry.window_span, 0);
        static_cast<u64>(address - vcpu().window_pool) >= first - X86::host_mmu_para_guard) {
        if (error == ~0ull) return false;
        write = (error & 2) != 0;
        const u64 slot = (1ull << 32) + X86::host_mmu_para_guard;
        const u64 at = static_cast<u64>(address - vcpu().window_pool) - (first - X86::host_mmu_para_guard);
        if (at % slot < X86::host_mmu_para_guard) {
            linear = UINT32_MAX;
            return 3;
        }
        linear = static_cast<u32>(at % slot - X86::host_mmu_para_guard);
        return 2;
    }
#endif
    return -1;
}

static u64 policy_pool_bytes(u64 window_span) {
#if defined(PC_PARA_VIEWS)
    return X86::host_mmu_pool_bytes(window_span);
#else
    return window_span;
#endif
}

static u64 policy_first_view([[maybe_unused]] u64 window_span) {
#if defined(PC_PARA_VIEWS)
    return X86::host_mmu_para_view_offset(window_span, 0);
#else
    return 0;
#endif
}

static void policy_context_activated(window_context *context) {
    g_context_set.pte_address = context->pte_address;
    g_context_set.translation_permissions = context->translation_permissions;
}

static bool policy_setup_arrays(policy_context &initial) {
    const bool arrays = policy_allocate_arrays(initial);
    g_tables.cached_table_refs = static_cast<u16 *>(calloc(ram_page_count(), sizeof(u16)));
    g_fetch_a.page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    return arrays && g_tables.cached_table_refs && g_fetch_a.page;
}

static void policy_setup_failed(policy_context &initial) {
    free(g_fetch_a.page);
    free(g_tables.cached_table_refs);
    g_fetch_a.page = nullptr;
    g_tables.cached_table_refs = nullptr;
    policy_free_arrays(initial);
}

static void policy_setup_done(policy_context &initial) {
#if defined(PC_PARA_VIEWS)
    g_geometry.zero_view = X86::host_zero_base;
    g_geometry.zero_para = ~0u;
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    g_code_fault_frame_current = {};
    g_code_fault_frames.clear();
    g_code_fault_frame_stamp.assign(ram_page_count(), 0);
    g_code_fault_frame_epoch = 1;
#endif
    g_context_set.pte_address = initial.pte_address;
    g_context_set.translation_permissions = initial.translation_permissions;
    g_fetch_a.dependents.clear();
    g_fetch_a.dependents.resize(ram_page_count());
    g_fetch_a.open.clear();
    g_counters.flushes = g_counters.bails = 0;
    g_counters.page_table_write_faults = g_counters.internal_ad_releases = 0;
    g_counters.fetch_a_watches = g_counters.fetch_a_write_faults = 0;
    g_counters.dispatch_fetch_a_retires = 0;
    g_counters.context_switches = g_counters.context_hits = g_counters.context_misses = 0;
    g_counters.context_directory_invalidations = g_counters.context_table_invalidations = 0;
    g_counters.context_mutation_invalidations = g_counters.context_mutation_pages = 0;
    g_counters.context_suffix_invalidations = 0;
    memset(g_counters.bail_kinds, 0, sizeof g_counters.bail_kinds);
    memset(g_counters.fault_outcomes, 0, sizeof g_counters.fault_outcomes);
    memset(g_counters.code_stores, 0, sizeof g_counters.code_stores);
    memset(g_counters.code_store_undescribed_op, 0, sizeof g_counters.code_store_undescribed_op);
    memset(g_counters.code_store_undescribed_origin, 0, sizeof g_counters.code_store_undescribed_origin);
    g_string_runs = {};
}

static void policy_teardown_begin() {
    print_counters();
#if defined(PC_PARA_VIEWS)
    if (zero_active()) zero_flush();
    g_geometry.zero_view = false;
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    if (!g_code_fault_frames.empty()) {
        fprintf(stderr, "[pc-hostmmu-code-fault-frame] samples=%zu\n",
                g_code_fault_frames.size());
        const auto report = [&](const char *name, auto member) {
            std::vector<u64> sorted;
            sorted.reserve(g_code_fault_frames.size());
            u64 total = 0, maximum = 0, zero = 0;
            size_t max_frame = 0;
            for (size_t n = 0; n < g_code_fault_frames.size(); n++) {
                const u64 value = g_code_fault_frames[n].*member;
                sorted.push_back(value);
                total += value;
                zero += value == 0;
                if (value > maximum) { maximum = value; max_frame = n + 1; }
            }
            std::sort(sorted.begin(), sorted.end());
            const auto pct = [&](u32 p) { return sorted[((sorted.size() - 1) * p) / 100]; };
            fprintf(stderr,
                    "[pc-hostmmu-code-fault-frame] %-12s total=%llu mean=%.3f p50=%llu "
                    "p95=%llu p99=%llu max=%llu@frame%zu zero=%llu\n",
                    name, static_cast<unsigned long long>(total),
                    static_cast<f64>(total) / sorted.size(),
                    static_cast<unsigned long long>(pct(50)),
                    static_cast<unsigned long long>(pct(95)),
                    static_cast<unsigned long long>(pct(99)),
                    static_cast<unsigned long long>(maximum), max_frame,
                    static_cast<unsigned long long>(zero));
        };
        report("faults", &code_fault_frame_sample::faults);
        report("unique-pages", &code_fault_frame_sample::unique_pages);
        report("decoded-span", &code_fault_frame_sample::decoded_span);
        report("offspan", &code_fault_frame_sample::offspan);
    }
#endif
}

static void policy_teardown_end() {
    free(g_tables.cached_table_refs);
    free(g_fetch_a.page);
    g_fetch_a.dependents.clear();
    g_fetch_a.open.clear();
    g_context_set.pte_address = nullptr;
    g_context_set.translation_permissions = nullptr;
    g_tables.cached_table_refs = nullptr;
    g_fetch_a.page = nullptr;
}

static void untrack_context_tables(window_context *context) {
    if (!context || !g_tables.cached_table_refs) return;
    for (u32 n = 0; n < context->table_pages; n++) {
        const u32 page = context->table_list[n];
        context->table_page[page] = 0;
        if (g_tables.cached_table_refs[page] && --g_tables.cached_table_refs[page] == 0 &&
            g_backing.protection.release(page, host_memory::ram_protection::table))
            (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                           static_cast<size_t>(1) << 12,
                           PROT_READ | PROT_WRITE);
    }
    context->table_pages = 0;
}

static void untrack_context_table(window_context *context, u32 page) {
    if (!context || !g_tables.cached_table_refs || page >= ram_page_count() ||
        !context->table_page[page])
        return;
    context->table_page[page] = 0;
    for (u32 n = 0; n < context->table_pages; n++) {
        if (context->table_list[n] != page) continue;
        context->table_list[n] = context->table_list[--context->table_pages];
        break;
    }
    if (g_tables.cached_table_refs[page]) --g_tables.cached_table_refs[page];
    if (!g_tables.cached_table_refs[page] && g_backing.protection.release(page, host_memory::ram_protection::table))
        (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                       static_cast<size_t>(1) << 12,
                       PROT_READ | PROT_WRITE);
}

// CR3 after page-table writes: a real TLB drops every entry, but only translations walked through a
// written table can differ on the next walk. Win9x writes PTEs between nearly every CR3 load.
static void retire_mutated_tables(window_context *context) {
    static std::vector<u8> written;
    const u32 pages = ram_page_count();
    if (written.size() < pages) written.assign(pages, 0);
    if (context->mutated_tables.empty()) {
        invalidate_context(context);
        return;
    }
    for (const u32 table : context->mutated_tables)
        if (table < pages) written[table] = 1;
    u32 kept = 0;
    for (u32 n = 0; n < context->mapped_linear_pages; n++) {
        const u32 linear_page = context->mapped_linear_page[n];
        const u32 table = context->pte_address[linear_page] >> 12;
        if (!(context->translation_permissions[linear_page] & 0x80u) || table >= pages ||
            !written[table]) {
            context->mapped_linear_page[kept++] = linear_page;
            continue;
        }
        const u8 flags = context->mapping_flags[linear_page];
        if (flags)
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                         static_cast<size_t>(1) << 12, flags);
        __atomic_store_n(&context->physical_page[linear_page], 0, __ATOMIC_RELEASE);
        context->mapping_flags[linear_page] = 0;
        context->translation_permissions[linear_page] = 0;
        context->listed_page[linear_page] = 0;
    }
    if (context->dispatch) {
        const auto stale = [&](u32 linear_page) {
            if (context->translation_permissions[linear_page] & 0x80u) {
                const u32 table = context->pte_address[linear_page] >> 12;
                return table >= pages || written[table];
            }
            const auto found = context->dispatch_fetch_table.find(linear_page);
            if (found == context->dispatch_fetch_table.end()) return true;
            if (found->second < pages && !written[found->second]) return false;
            context->dispatch_fetch_table.erase(found);
            return true;
        };
        for (auto it = context->dispatch_pages.begin(); it != context->dispatch_pages.end();) {
            const u32 linear_page = dispatch_key_linear(it->first);
            if (!stale(linear_page)) { ++it; continue; }
            revoke(context->dispatch + static_cast<u64>(dispatch_key_bank(it->first)) *
                       HOST_DISPATCH_APERTURE_BYTES +
                       static_cast<u64>(linear_page) * HOST_DISPATCH_GUEST_PAGE_BYTES,
                   HOST_DISPATCH_GUEST_PAGE_BYTES);
            erase_dispatch_alias_page(context, it->first);
            it = context->dispatch_pages.erase(it);
        }
        for (auto it = context->dispatch_alias_pages.begin(); it != context->dispatch_alias_pages.end();) {
            if (!stale(dispatch_key_linear(it->first))) { ++it; continue; }
            clear_dispatch_alias_publications(it->second);
            it = context->dispatch_alias_pages.erase(it);
        }
        for (auto &[linear, dependencies] : g_dispatch.suffix_linear) {
            i32 linear_stale = -1;
            for (auto *dependency : dependencies) {
                if (dependency->context != context || !dependency->proof ||
                    dependency->proof->context != context->dispatch)
                    continue;
                if (linear_stale < 0) linear_stale = stale(linear);
                if (!linear_stale) break;
                dependency->invalidate();
                g_counters.context_suffix_invalidations++;
            }
        }
    }
    for (const u32 table : context->mutated_tables)
        if (table < pages) written[table] = 0;
    context->mutated_tables.clear();
    context->mapped_linear_pages = kept;
    if (context == vcpu().current) mapped_linear_count() = kept;
    context->token = next_context_token();
    if (context == vcpu().current) publish_context_token(context);
}

static bool invalidate_table_dependents(u32 page) {
    if (!g_tables.cached_table_refs || page >= ram_page_count() ||
        !g_tables.cached_table_refs[page]) return false;
    for (window_context *context : g_context_set.all) {
        if (!context->table_page[page]) continue;
        if (context == vcpu().current) {
            // A guest PTE/PDE store does not evict real Pentium TLB entries.
            for (u32 region = 0; region < 1024; ++region) {
              if (!region_names(context->regions[region], page)) continue;
              for (u32 linear_page = region << 10; linear_page < (region + 1) << 10; ++linear_page) {
                const u8 flags = context->mapping_flags[linear_page];
                if (!flags || !(context->translation_permissions[linear_page] & 0x80u) ||
                    (context->pte_address[linear_page] >> 12) != page)
                    continue;
                const bool live = g_backing.machine->translation_live(g_backing.machine->cpu, linear_page << 12, page << 12);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                X86::mmu_watch::note(live ? "pte-keep" : "pte-prune",
                    linear_page << 12, (context->physical_page[linear_page] - 1) << 12,
                    0, context->pte_address[linear_page],
                    context->translation_permissions[linear_page], flags,
                    g_backing.machine->ticks(g_backing.machine->cpu), g_backing.machine->eip(g_backing.machine->cpu), false);
#endif
                if (live) continue;
                const u64 offset = static_cast<u64>(linear_page) << 12;
                revoke_views(context->pool, offset, static_cast<size_t>(1) << 12, flags);
                context->mapping_flags[linear_page] = 0;
                context->translation_permissions[linear_page] = 0;
                __atomic_store_n(&context->physical_page[linear_page], 0,
                                 __ATOMIC_RELEASE);
              }
            }
        } else {
            g_counters.context_table_invalidations++;
        }
        untrack_context_table(context, page);
        context->page_tables_mutated = true;
        if (std::find(context->mutated_tables.begin(), context->mutated_tables.end(), page) ==
            context->mutated_tables.end())
            context->mutated_tables.push_back(page);
    }
    return true;
}

#if defined(EMUSYNE_X64_PARA)
bool handle_resident_alignment_error(u64 pc, const u64 *gprs, const u64 *simd_low,
                                     const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->alignment_error) return false;
    return g_backing.machine->alignment_error(g_backing.machine->cpu, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_divide_error(u64 pc, const u64 *gprs, const u64 *simd_low,
                                  const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->divide_error) return false;
    return g_backing.machine->divide_error(g_backing.machine->cpu, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_device_unavailable(u64 pc, const u64 *gprs, const u64 *simd_low,
                                        const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->device_unavailable) return false;
    return g_backing.machine->device_unavailable(g_backing.machine->cpu, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_fp_error(u8 vector, u64 pc, const u64 *gprs, const u64 *simd_low,
                              const u64 *flags, const void *fxsave) {
    if (!g_backing.machine || !g_backing.machine->fp_error) return false;
    return g_backing.machine->fp_error(g_backing.machine->cpu, vector, pc, gprs, simd_low, flags, fxsave);
}

bool handle_resident_debug_trap(u64 pc, u64 *gprs, u64 *resume_pc) {
    if (!g_backing.machine || !g_backing.machine->debug_trap) return false;
    return g_backing.machine->debug_trap(g_backing.machine->cpu, pc, gprs, resume_pc);
}
#endif

void print_counters() {
    if (!g_backing.machine || !console_diagnostics) return;
    fprintf(stderr,
            "[pc-hostmmu] read-maps=%llu write-maps=%llu flushes=%llu ranges=%llu "
            "code-revokes=%llu mprotect-fallbacks=%llu software-block bails=%llu\n",
            static_cast<unsigned long long>(g_counters.read_maps),
            static_cast<unsigned long long>(g_counters.write_maps),
            static_cast<unsigned long long>(g_counters.flushes),
            static_cast<unsigned long long>(g_counters.flush_ranges),
            static_cast<unsigned long long>(g_counters.code_revokes),
            static_cast<unsigned long long>(g_counters.mprotect_fallbacks),
            static_cast<unsigned long long>(g_counters.bails));
    fprintf(stderr,
            "[pc-hostmmu] faults=%llu map-syscalls=%llu prefetched-pages=%llu max-batch=%u invlpg=%llu\n",
            static_cast<unsigned long long>(g_counters.faults),
            static_cast<unsigned long long>(g_counters.map_calls),
            static_cast<unsigned long long>(g_counters.batched_pages), g_counters.largest_batch,
            static_cast<unsigned long long>(g_counters.invlpgs));
    fprintf(stderr,
            "[pc-hostmmu-tables] pt-write-releases=%llu internal-ad-releases=%llu "
            "fetch-A-watches=%llu fetch-A-write-faults=%llu\n",
            static_cast<unsigned long long>(g_counters.page_table_write_faults),
            static_cast<unsigned long long>(g_counters.internal_ad_releases),
            static_cast<unsigned long long>(g_counters.fetch_a_watches),
            static_cast<unsigned long long>(g_counters.fetch_a_write_faults));
    if (g_counters.write_log_protections)
        fprintf(stderr, "[pc-hostmmu-write-log] arms=%llu first-stores=%llu\n",
                static_cast<unsigned long long>(g_counters.write_log_protections),
                static_cast<unsigned long long>(g_counters.write_log_stores));
    fprintf(stderr,
            "[pc-hostmmu-context] contexts=%zu switches=%llu hits=%llu misses=%llu "
            "directory-invalidations=%llu idle-table-writes=%llu mutation-invalidations=%llu "
            "mutation-pages=%llu suffix-invalidations=%llu\n",
            g_context_set.all.size(), static_cast<unsigned long long>(g_counters.context_switches),
            static_cast<unsigned long long>(g_counters.context_hits),
            static_cast<unsigned long long>(g_counters.context_misses),
            static_cast<unsigned long long>(g_counters.context_directory_invalidations),
            static_cast<unsigned long long>(g_counters.context_table_invalidations),
            static_cast<unsigned long long>(g_counters.context_mutation_invalidations),
            static_cast<unsigned long long>(g_counters.context_mutation_pages),
            static_cast<unsigned long long>(g_counters.context_suffix_invalidations));
    if (g_dispatch.enabled)
        fprintf(stderr,
                "[pc-host-dispatch] requests=%llu "
                "completions=%llu slot-updates=%llu "
                "same-target=%llu page-maps=%llu fault-page-maps=%llu "
                "invalidates=%llu global-invalidates=%llu hard-resets=%llu "
                "bank-invalidates=%llu bank-pages=%llu bank-slots=%llu "
                "alias-page-maps=%llu explicit-invalidates=%llu "
                "code-invalidates=%llu/%llu/%llu/%llu fetch-a-retires=%llu fetch-a-parks=%llu fetch-a-unparks=%llu\n",
                static_cast<unsigned long long>(
                    g_counters.dispatch_publish_requests),
                static_cast<unsigned long long>(
                    g_counters.dispatch_publish_completions),
                static_cast<unsigned long long>(
                    g_counters.dispatch_slot_updates),
                static_cast<unsigned long long>(
                    g_counters.dispatch_same_target),
                static_cast<unsigned long long>(g_counters.dispatch_page_maps),
                static_cast<unsigned long long>(g_counters.dispatch_fault_maps),
                static_cast<unsigned long long>(g_counters.dispatch_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_global_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_hard_resets),
                static_cast<unsigned long long>(g_counters.dispatch_bank_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_bank_pages),
                static_cast<unsigned long long>(g_counters.dispatch_bank_slots),
                static_cast<unsigned long long>(g_counters.dispatch_alias_page_maps),
                static_cast<unsigned long long>(g_counters.dispatch_explicit_invalidates),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[0]),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[1]),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[2]),
                static_cast<unsigned long long>(g_counters.dispatch_code_invalidates[3]),
                static_cast<unsigned long long>(g_counters.dispatch_fetch_a_retires),
                static_cast<unsigned long long>(g_counters.dispatch_fetch_a_parks),
                static_cast<unsigned long long>(g_counters.dispatch_fetch_a_unparks));
    fprintf(stderr,
            "[pc-hostmmu] bail-kind: translation=%llu physical-range=%llu legacy-hole=%llu "
            "code-page=%llu host-map=%llu segment-tail=%llu pending-ram=%llu\n",
            static_cast<unsigned long long>(g_counters.bail_kinds[0]),
            static_cast<unsigned long long>(g_counters.bail_kinds[1]),
            static_cast<unsigned long long>(g_counters.bail_kinds[2]),
            static_cast<unsigned long long>(g_counters.bail_kinds[3]),
            static_cast<unsigned long long>(g_counters.bail_kinds[4]),
            static_cast<unsigned long long>(g_counters.bail_kinds[5]),
            static_cast<unsigned long long>(g_counters.bail_kinds[6]));
    {
        u32 top[12]{};
        u8 top_write[12]{};
        u32 found{};
        for (u8 write = 0; write < 2; ++write)
            for (u32 granule = 0; granule < 0x10000; ++granule) {
                const u32 count = g_counters.device_bails[write][granule];
                if (!count) continue;
                u32 at = found < 12 ? found++ : 12;
                while (at && g_counters.device_bails[top_write[at - 1]][top[at - 1]] < count) {
                    if (at < 12) top[at] = top[at - 1], top_write[at] = top_write[at - 1];
                    --at;
                }
                if (at < 12) top[at] = granule, top_write[at] = write;
            }
        if (found) {
            fprintf(stderr, "[pc-hostmmu] device-bails:");
            for (u32 n = 0; n < found; ++n)
                fprintf(stderr, " %c%08x=%u", top_write[n] ? 'W' : 'R', top[n] << 16,
                        g_counters.device_bails[top_write[n]][top[n]]);
            fprintf(stderr, "\n");
        }
    }
    fprintf(stderr, "[pc-hostmmu] pending-ram: alias-revokes=%llu write-revokes=%llu fault-settles=%llu\n",
            static_cast<unsigned long long>(g_counters.pending_revokes),
            static_cast<unsigned long long>(g_counters.pending_write_revokes),
            static_cast<unsigned long long>(g_counters.pending_settles));
    fprintf(stderr,
            "[pc-hostmmu] fault-outcome: validation-redirect=%llu write-probe=%llu "
            "code-unchanged=%llu code-offsource-commit=%llu code-source=%llu "
            "map-read=%llu map-write=%llu code-string-release=%llu code-string-early=%llu\n",
            static_cast<unsigned long long>(g_counters.fault_outcomes[0]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[1]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[2]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[3]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[4]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[5]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[6]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[7]),
            static_cast<unsigned long long>(g_counters.fault_outcomes[8]));
    fprintf(stderr,
            "[pc-hostmmu] code-store: unchanged=%llu released=%llu offsource=%llu source=%llu "
            "load=%llu undescribed=%llu",
            static_cast<unsigned long long>(g_counters.code_stores[0]),
            static_cast<unsigned long long>(g_counters.code_stores[1]),
            static_cast<unsigned long long>(g_counters.code_stores[2]),
            static_cast<unsigned long long>(g_counters.code_stores[3]),
            static_cast<unsigned long long>(g_counters.code_stores[5]),
            static_cast<unsigned long long>(g_counters.code_stores[4]));
    fprintf(stderr, " origin gen=%llu helper=%llu ci=%llu other=%llu",
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[0]),
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[1]),
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[2]),
            static_cast<unsigned long long>(g_counters.code_store_undescribed_origin[3]));
    for (u32 op = 0; op < 0x200; op++)
        if (g_counters.code_store_undescribed_op[op])
            fprintf(stderr, " %s%02x=%llu", op >= 0x100 ? "0f" : "", op & 0xffu,
                    static_cast<unsigned long long>(g_counters.code_store_undescribed_op[op]));
    fprintf(stderr, "\n");
}

void flush() {
    if (!vcpu().window_pool) return;
    check_open_fetch_a_pages();
    g_counters.flushes++;
    u64 key{};
    u32 directory[1024]{};
    const bool has_context = g_backing.machine->snapshot(g_backing.machine->cpu, key, directory);
    if (has_context) {
        g_counters.context_switches++;
        const auto retire_written = [](window_context *context) {
            if (!context || !context->page_tables_mutated) return;
            g_counters.context_mutation_invalidations++;
            const u32 before = context->mapped_linear_pages;
            retire_mutated_tables(context);
            g_counters.context_mutation_pages += before - context->mapped_linear_pages;
            context->page_tables_mutated = false;
        };
        retire_written(vcpu().current);
        window_context *target = nullptr;
        for (window_context *candidate : g_context_set.all) {
            if (candidate->key == key) {
                target = candidate;
                g_counters.context_hits++;
                break;
            }
        }
        if (!target && vcpu().current->key == ~0ull &&
            !vcpu().current->mapped_linear_pages) {
            target = vcpu().current;
            target->key = key;
            g_counters.context_misses++;
        } else if (!target) {
            target = allocate_context(key);
            g_counters.context_misses++;
        }
        if (!target) {
            target = vcpu().current;
            invalidate_context(target);
            target->key = key;
            target->pde_valid = false;
        }
        retire_written(target);
        bool directory_changed = false;
        const bool directory_identical = target->pde_valid &&
            memcmp(target->pde, directory, sizeof directory) == 0;
        if (target->pde_valid && !directory_identical) {
            for (u32 n = 0; n < 1024; n++) {
                // PS changes the walk; large-page A/D live in this leaf PDE.
                const u32 mapping_bits = 0xFFFFF087u |
                    (((target->pde[n] | directory[n]) & 0x80) ? 0x60u : 0u);
                if ((target->pde[n] & mapping_bits) ==
                    (directory[n] & mapping_bits)) continue;
                directory_changed = true;
                break;
            }
        }
        if (directory_changed) {
            invalidate_context(target);
            g_counters.context_directory_invalidations++;
        }
        if (!directory_identical)
            memcpy(target->pde, directory, sizeof directory);
        target->pde_valid = true;
        activate_context(target);
        target->last_use = ++g_context_set.clock;
        return;
    }
    publish_context_token(nullptr);
    return;
}

void flush_all() {
    if (!vcpu().window_pool) return;
    sync_current_context();
    for (window_context *context : g_context_set.all) {
        invalidate_context(context);
        context->page_tables_mutated = false;
        context->mutated_tables.clear();
        context->pde_valid = false;
    }
    flush();
}

bool invalidate_page(u32 linear, u32 directory) {
    if (!vcpu().window_pool || !vcpu().current) return false;
    check_open_fetch_a_pages();
    const u32 region = linear >> 22, first = region << 10, directory_page = directory >> 12;
    const u64 space = vcpu().current->key & ~client::permission_view_mask;
    for (window_context *context : g_context_set.all) {
        if (context != vcpu().current && (context->key & ~client::permission_view_mask) != space)
            continue;
        if (!context->pte_address || !context->translation_permissions) return false;
        if (region_names(context->regions[region], directory_page))
            for (u32 page = first; page < first + 1024; ++page)
                if (context->mapping_flags[page] && (context->translation_permissions[page] & 0x80u) &&
                    (context->pte_address[page] >> 12) == directory_page)
                    return false;
        if (context->unknown_fetch_tables) return false;
        if (region_names(context->fetch_regions[region], directory_page))
            for (const auto &[page, table] : context->dispatch_fetch_table)
                if ((page >> 10) == region && table == directory_page) return false;
    }
    invalidate(linear);
    return true;
}

static u32 fetch_a_entry(u32 page, u16 slot) {
    u32 entry;
    std::memcpy(&entry, g_backing.ram + (static_cast<u64>(page) << 12) + slot, sizeof entry);
    return entry;
}

static void revoke_fetch_a_write_aliases(u32 page) {
    if (!write_alias_possible(page)) return;
    for (window_context *context : g_context_set.all) {
        for (u32 n = 0; n < context->mapped_linear_pages; n++) {
            const u32 linear_page = context->mapped_linear_page[n];
            if (!(context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias))) continue;
            const u32 mapped = __atomic_load_n(&context->physical_page[linear_page], __ATOMIC_ACQUIRE);
            if (mapped != page + 1) continue;
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                         static_cast<size_t>(1) << 12, context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias));
            context->mapping_flags[linear_page] &= static_cast<u8>(~(WRITE_VIEWS | write_probe_alias));
            if (!context->mapping_flags[linear_page]) {
                __atomic_store_n(&context->physical_page[linear_page], 0, __ATOMIC_RELEASE);
                if (context->translation_permissions) context->translation_permissions[linear_page] = 0;
            }
        }
    }
    write_aliases_revoked(page);
}

// Compares a written page's watched entries with what they held: a code page whose entry now maps something else (the
// accessed and dirty bits aside) is retired, the rest stay published. The page is protected again while any remain.
// A store between the write that opened the page and this check is the window a TLB leaves open too: an entry changed
// without INVLPG or a CR3 load may still be used.
static void check_fetch_a_page(u32 page, bool device) {
    auto &dependents = g_fetch_a.dependents[page];
    bool retired = false;
    for (size_t n = 0; n < dependents.size();) {
        const fetch_a_dependent &d = dependents[n];
        if (((fetch_a_entry(page, d.slot) ^ d.entry) & ~0x60u) == 0) { ++n; continue; }
        if (device) host_dispatch_invalidate(d.code_page);
        else host_dispatch_park_fetch_a(d.code_page, page);
        g_counters.dispatch_fetch_a_retires++;
        retired = true;
        dependents[n] = dependents.back();
        dependents.pop_back();
    }
    if (retired && g_backing.machine) g_backing.machine->fetch_table_written(g_backing.machine->cpu);
    const bool was_open = g_fetch_a.page[page] == fetch_a_open;
    if (!dependents.empty()) {
        if (was_open) {
            const bool already_protected = g_tables.cached_table_refs && g_tables.cached_table_refs[page];
            if (!already_protected &&
                protect_memory(g_backing.ram + (static_cast<u64>(page) << 12), static_cast<size_t>(1) << 12, PROT_READ) != 0) {
                for (const fetch_a_dependent &d : dependents) host_dispatch_park_fetch_a(d.code_page, page);
                dependents.clear();
                g_fetch_a.page[page] = 0;
                if (g_backing.machine) g_backing.machine->fetch_table_written(g_backing.machine->cpu);
                return;
            }
            g_fetch_a.page[page] = fetch_a_watched;
            g_backing.protection.hold(page, host_memory::ram_protection::fetch_a);
            revoke_fetch_a_write_aliases(page);
        }
        return;
    }
    g_fetch_a.page[page] = 0;
    if (!was_open) {
        g_backing.protection.drop(page, host_memory::ram_protection::fetch_a);
        if (!g_backing.protection.held(page, host_memory::ram_protection::table | host_memory::ram_protection::write_log))
            (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12), static_cast<size_t>(1) << 12,
                                 PROT_READ | PROT_WRITE);
    }
}

static void check_open_fetch_a_pages() {
    if (g_fetch_a.open.empty()) return;
    std::vector<u32> pages;
    pages.swap(g_fetch_a.open);
    for (const u32 page : pages)
        if (g_fetch_a.page[page] == fetch_a_open) check_fetch_a_page(page, false);
}

// A store to a watched page opens it: the store lands as the guest made it, and the page's entries are compared later
// (check_fetch_a_page). Writing a PTE that maps a buffer next to the PTEs that map code then costs no code.
static bool policy_ram_write_fault(u32 page) {
    bool handled = invalidate_table_dependents(page);
    if (g_fetch_a.page && page < ram_page_count() && g_fetch_a.page[page] == fetch_a_watched) {
        g_fetch_a.page[page] = fetch_a_open;
        g_fetch_a.open.push_back(page);
        g_backing.protection.drop(page, host_memory::ram_protection::fetch_a);
        if (!g_backing.protection.held(page, host_memory::ram_protection::table | host_memory::ram_protection::write_log))
            (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                           static_cast<size_t>(1) << 12,
                           PROT_READ | PROT_WRITE);
        g_counters.fetch_a_write_faults++;
        handled = true;
    } else if (g_fetch_a.page && page < ram_page_count() && g_fetch_a.page[page] == fetch_a_open)
        handled = true;
    if (handled) g_counters.page_table_write_faults++;
    return handled;
}

void prepare_internal_write(u32 physical, bool before) {
    const u32 page = physical >> 12;
    if (page >= ram_page_count()) return;
    // An open page is settled first, so the write below meets a page that is watched (and protected) or not at all.
    if (before && g_fetch_a.page && g_fetch_a.page[page] == fetch_a_open) check_fetch_a_page(page, false);
    const bool context_protected =
        g_tables.cached_table_refs && g_tables.cached_table_refs[page];
    const bool fetch_protected = g_fetch_a.page && g_fetch_a.page[page] == fetch_a_watched;
    if (!(context_protected || fetch_protected)) return;

    if (before) g_counters.internal_ad_releases++;
    if (before && write_log_protected_page(page)) write_log_store(page, false);
    const i32 protection = before ? (PROT_READ | PROT_WRITE) : PROT_READ;
    if (protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                 static_cast<size_t>(1) << 12, protection) == 0) {
        // What the device wrote is in place: the entries it changed retire their code, as a CPU store's do.
        if (!before && fetch_protected) check_fetch_a_page(page, true);
        return;
    }
    if (context_protected) (void)invalidate_table_dependents(page);
    if (fetch_protected) {

        for (const fetch_a_dependent &d : g_fetch_a.dependents[page])
        {
            host_dispatch_invalidate(d.code_page);
            g_counters.dispatch_fetch_a_retires++;
        }
        g_fetch_a.dependents[page].clear();
        g_fetch_a.page[page] = 0;
        g_backing.protection.drop(page, host_memory::ram_protection::fetch_a);
        if (g_backing.machine)
            g_backing.machine->fetch_table_written(g_backing.machine->cpu);
    }
}

void reset_profile() {
#if defined(PC_MEMORY_TIMING)
    g_counters.pressure_new_live_maps = 0;
#endif
    g_counters.read_maps = g_counters.write_maps = g_counters.flushes = g_counters.flush_ranges = g_counters.bails = 0;
    g_counters.faults = g_counters.map_calls = g_counters.batched_pages = 0;
    g_counters.invlpgs = 0;
    g_counters.page_table_write_faults = g_counters.internal_ad_releases = 0;
    g_counters.fetch_a_watches = g_counters.fetch_a_write_faults = 0;
    g_counters.context_switches = g_counters.context_hits = g_counters.context_misses = 0;
    g_counters.context_directory_invalidations = g_counters.context_table_invalidations = 0;
    g_counters.context_mutation_invalidations = g_counters.context_mutation_pages = 0;
    g_counters.context_suffix_invalidations = 0;
    g_counters.largest_batch = 0;
    g_counters.mprotect_fallbacks = g_counters.code_revokes = 0;
    memset(g_counters.bail_kinds, 0, sizeof g_counters.bail_kinds);
    g_counters.pending_revokes = g_counters.pending_settles = g_counters.pending_write_revokes = 0;
    memset(g_counters.device_bails, 0, sizeof g_counters.device_bails);
    memset(g_counters.fault_outcomes, 0, sizeof g_counters.fault_outcomes);
    memset(g_counters.code_stores, 0, sizeof g_counters.code_stores);
    memset(g_counters.code_store_undescribed_op, 0, sizeof g_counters.code_store_undescribed_op);
    memset(g_counters.code_store_undescribed_origin, 0, sizeof g_counters.code_store_undescribed_origin);
    g_counters.dispatch_fault_maps = g_counters.dispatch_page_maps = 0;
    g_counters.dispatch_publish_requests = 0;
    g_counters.dispatch_publish_completions = 0;
    g_counters.dispatch_slot_updates = 0;
    g_counters.dispatch_same_target = 0;
    g_counters.dispatch_invalidates = g_counters.dispatch_alias_page_maps = 0;
    g_counters.dispatch_explicit_invalidates = 0;
    g_counters.dispatch_fetch_a_retires = 0;
    std::fill(std::begin(g_counters.dispatch_code_invalidates), std::end(g_counters.dispatch_code_invalidates), 0);
    g_counters.dispatch_global_invalidates = g_counters.dispatch_hard_resets = 0;
    g_counters.dispatch_bank_invalidates = g_counters.dispatch_bank_pages = g_counters.dispatch_bank_slots = 0;
}

#if defined(PC_CODE_WRITE_PROFILE)
void sample_frame() {
    g_code_fault_frames.push_back(g_code_fault_frame_current);
    g_code_fault_frame_current = {};
    if (++g_code_fault_frame_epoch == 0) {
        std::fill(g_code_fault_frame_stamp.begin(), g_code_fault_frame_stamp.end(), 0u);
        g_code_fault_frame_epoch = 1;
    }
}
#endif

#if defined(PC_MEMORY_TIMING)
void memory_timing_projection(X86::memory_timing::projection_pressure &s) {
    if (!vcpu().mapping_flags || !vcpu().mapped_linear_page) return;
    using clock = std::chrono::steady_clock;
    const auto begin = clock::now();
    s.available = 1; s.context_key = vcpu().current ? vcpu().current->key : 0;
    s.listed_pages = mapped_linear_count();
    for (u32 n = 0; n < mapped_linear_count(); ++n) {
        const auto flags = vcpu().mapping_flags[vcpu().mapped_linear_page[n]];
        s.live_pages += (flags & (ALL_VIEWS | write_probe_alias)) != 0;
        s.read_pages += (flags & ALL_VIEWS & ~WRITE_VIEWS) != 0;
        s.write_pages += (flags & WRITE_VIEWS) != 0;
    }
    s.read_maps = g_counters.read_maps; s.write_maps = g_counters.write_maps;
    s.new_live_map_events = g_counters.pressure_new_live_maps;
    s.inspect_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - begin).count();
}
#endif

static void record_dispatch_fetch_table(u32 linear_page) {
    u32 table{};
    auto &tables = vcpu().current->dispatch_fetch_table;
    if (g_backing.machine->fetch_table && g_backing.machine->fetch_table(g_backing.machine->cpu, linear_page << 12, table) &&
        track_page_table(table)) {
        tables[linear_page] = table >> 12;
        note_region_structure(vcpu().current->fetch_regions[linear_page >> 10], table >> 12);
    }
    else {
        tables.erase(linear_page);
        vcpu().current->unknown_fetch_tables = true;
    }
}

static void policy_publication_noted(u32 linear_page) { record_dispatch_fetch_table(linear_page); }

bool track_page_table(u32 physical_page) {
    if (!vcpu().current || !g_tables.cached_table_refs) return false;
    const u32 page = physical_page >> 12;
    if (page >= ram_page_count()) return false;
    if (vcpu().current->table_page[page]) return true;
    if (!g_tables.cached_table_refs[page] &&
        protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                 static_cast<size_t>(1) << 12, PROT_READ) != 0) {
        invalidate_context(vcpu().current);
        return false;
    }
    vcpu().current->table_page[page] = 1;
    vcpu().current->table_list[vcpu().current->table_pages++] = page;
    g_tables.cached_table_refs[page]++;
    g_backing.protection.hold(page, host_memory::ram_protection::table);

    revoke_write_aliases(page);
    return true;
}

bool watch_fetch_a_page(u32 structure_physical, u32 code_physical_page) {
    if (!g_backing.ram || !g_fetch_a.page) return false;
    const u32 page = structure_physical >> 12;
    if (page >= ram_page_count()) return false;
    const u16 slot = static_cast<u16>(structure_physical & 0xffcu);
    const fetch_a_dependent watched{code_physical_page, slot, fetch_a_entry(page, slot)};
    if (g_fetch_a.page[page] == fetch_a_open) check_fetch_a_page(page, false);
    if (g_fetch_a.page[page]) {
        auto &dependents = g_fetch_a.dependents[page];
        const auto same = std::find_if(dependents.begin(), dependents.end(), [&](const fetch_a_dependent &d) {
            return d.code_page == code_physical_page && d.slot == slot;
        });
        if (same == dependents.end()) dependents.push_back(watched);
        else same->entry = watched.entry;
        host_dispatch_unpark_fetch_a(code_physical_page, page);
        return true;
    }
    const bool already_protected =
        g_tables.cached_table_refs && g_tables.cached_table_refs[page];
    if (!already_protected &&
        protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                 static_cast<size_t>(1) << 12, PROT_READ) != 0)
        return false;
    g_fetch_a.page[page] = fetch_a_watched;
    g_backing.protection.hold(page, host_memory::ram_protection::fetch_a);
    auto &dependents = g_fetch_a.dependents[page];
    dependents.clear();
    dependents.push_back(watched);
    g_counters.fetch_a_watches++;
    revoke_fetch_a_write_aliases(page);
    host_dispatch_unpark_fetch_a(code_physical_page, page);
    return true;
}

bool write_alias_requires_fault(u32 physical) {
    if (!g_backing.ram) return false;
    const u32 page = physical >> 12;
    if (page >= ram_page_count()) return false;
    return (g_tables.cached_table_refs && g_tables.cached_table_refs[page]) ||
           (g_fetch_a.page && g_fetch_a.page[page] == fetch_a_watched);
}

static bool policy_write_alias_requires_fault(u32 physical) { return write_alias_requires_fault(physical); }

u32 *pte_addresses() { return g_context_set.pte_address; }
u8 *translation_permissions() { return g_context_set.translation_permissions; }
const u16 *page_table_refs() { return g_tables.cached_table_refs; }
const u8 *fetch_a_pages() { return g_fetch_a.page; }

void note_bail(bail_kind kind) {
    g_counters.bails++;
    g_counters.bail_kinds[static_cast<u8>(kind)]++;
}

void note_device_bail(u32 physical, bool write) {
    note_bail(bail_kind::physical_range);
    g_counters.device_bails[write][physical >> 16]++;
}

void note_fault_outcome(fault_outcome outcome) {
    g_counters.fault_outcomes[static_cast<u8>(outcome)]++;
}

u64 fault_outcome_count(fault_outcome outcome) {
    return g_counters.fault_outcomes[static_cast<u8>(outcome)];
}

string_code_store repeated_string_code_store(u32 page) {
    auto &slot = string_run_slot(page);
    if (slot.page != page + 1) slot = {page + 1, 0, false, 0};
    slot.quiet = 0;
    if (slot.released) return string_code_store::remembered;
    if (++slot.stores < 32) return string_code_store::keep;
    slot.stores = 0;
    slot.released = true;
    return string_code_store::run;
}

void note_code_store(code_store kind, const u8 *host_pc, u32 origin) {
    g_counters.code_stores[static_cast<u8>(kind)]++;
    if (kind != code_store::undescribed || !host_pc) return;
    g_counters.code_store_undescribed_origin[origin & 3]++;
    const u8 *p = host_pc;
    for (u32 n = 0; n < 4 && (*p == 0x66 || *p == 0xf2 || *p == 0xf3 || *p == 0xf0); n++) p++;
    if ((*p & 0xf0) == 0x40) p++;
    const u32 op = *p == 0x0f ? 0x100u + p[1] : *p;
    g_counters.code_store_undescribed_op[op]++;
}

#if defined(PC_CODE_WRITE_PROFILE)
void note_code_page_fault(u32 physical, bool hits_decoded_chunk) {
    g_code_fault_frame_current.faults++;
    if (hits_decoded_chunk) g_code_fault_frame_current.decoded_span++;
    else g_code_fault_frame_current.offspan++;
    const u32 page = physical >> 12;
    if (page < g_code_fault_frame_stamp.size() &&
        g_code_fault_frame_stamp[page] != g_code_fault_frame_epoch) {
        g_code_fault_frame_stamp[page] = g_code_fault_frame_epoch;
        g_code_fault_frame_current.unique_pages++;
    }
}
#endif

}

#else

namespace X86::host_mmu {

bool install_mapping_backend(const mapping_backend &) { return false; }
bool prepare_resident_layout(void *(*)(size_t)) { return false; }
void remove_mapping_backend() {}
bool handle_resident_fault(u64, const u64 *, u64, const u64 *, u64 *, const u64 *, const void *, u64) { return false; }
bool setup(const client &, const u8 *, u32, u8 **, u8 **, u8 **, u32 **) { return false; }
void teardown() {}
void flush() {}
void flush_all() {}
void invalidate(u32) {}
bool invalidate_page(u32, u32) { return false; }
void prepare_internal_write(u32, bool) {}
bool page_table_write_fault(u32) { return false; }
bool write_log_reprotect(const u64 *, size_t) { return false; }
bool write_log_fetch(u64 *, size_t) { return false; }
bool write_log_protected(u32) { return false; }
u8 *host_view() { return nullptr; }
bool write_log_take_foreign() { return false; }
void reset_profile() {}
#if defined(PC_CODE_WRITE_PROFILE)
void sample_frame() {}
#endif
#if defined(PC_MEMORY_TIMING)
void memory_timing_projection(X86::memory_timing::projection_pressure &) {}
#endif
bool context_cache_active() { return false; }
bool write_alias_requires_fault(u32) { return false; }
bool map_page(u32, u32, bool) { return false; }
bool map_pages(u32, u32, u32, bool) { return false; }
u8 *mapping_flags() { return nullptr; }
u32 *pte_addresses() { return nullptr; }
u8 *translation_permissions() { return nullptr; }
const u16 *page_table_refs() { return nullptr; }
const u8 *fetch_a_pages() { return nullptr; }
bool track_page_table(u32) { return false; }
bool watch_fetch_a_page(u32, u32) { return false; }
void protect_code_page(u32) {}
void *host_dispatch_publish(u8, u32, u32, void *, void *, void *, u32, u32 *, u8 *, u32,
                            X86::host_dispatch_validation_chain *) {
    return nullptr;
}

void host_dispatch_invalidate(u32) {}
void host_dispatch_code_write(u32, u32, u32, u8) {}
bool host_dispatch_invalidate_bank(u8) { return false; }
void host_dispatch_invalidate_all() {}
void host_dispatch_reset() {}
void note_bail(bail_kind) {}
void note_device_bail(u32, bool) {}
void note_pending_settle() {}
void revoke_pending_ram(u32, u32, const std::vector<u64> &, const std::vector<u64> *) {}
void note_fault_outcome(fault_outcome) {}
u64 fault_outcome_count(fault_outcome) { return 0; }
string_code_store repeated_string_code_store(u32) { return string_code_store::keep; }
void note_code_store(code_store, const u8 *, u32) {}
#if defined(PC_CODE_WRITE_PROFILE)
void note_code_page_fault(u32, bool) {}
#endif
void unblock_fault_signals() {}

}

#endif
