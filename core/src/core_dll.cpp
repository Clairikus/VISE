#include "plugin_binary.hpp"

#include <vise/call_hook.hpp>
#include <vise/core_config.hpp>
#include <vise/overlay_boot_gate.hpp>
#include <vise/dev_bridge.hpp>
#include <vise/compat/vicehook_host.hpp>
#include <vise/code_locator.hpp>
#include <vise/core_runtime.h>
#include <vise/fault_guard.hpp>
#include <vise/game_ui_runtime.hpp>
#include <vise/game_watchdog.hpp>
#include <vise/save_blob.hpp>
#include <vise/hud_hint.hpp>
#include <vise/interaction_text.hpp>
#include <vise/outfit_collections.hpp>
#include <vise/model_outfits.hpp>
#include <vise/mod_package.hpp>
#include <vise/outfit_items.hpp>
#include <vise/vehicle_create.hpp>
#include <vise/inline_hook.hpp>
#include <vise/jump_hook.hpp>
#include <vise/log_history.hpp>
#include <vise/log_writer.hpp>
#include <vise/native_registry.hpp>
#include <vise/native_stub.hpp>
#include <vise/native_tracer.hpp>
#include "hook_memory.hpp"
#include <vise/near_hook.hpp>
#include <vise/objective_text.hpp>
#include <vise/subtitle.hpp>
#include <vise/frag_breaking.hpp>
#include <vise/gps_route.hpp>
#include <vise/story_flow.hpp>
#include <vise/cash.hpp>
#include <vise/clothing_inventory.hpp>
#include <vise/story_save_hold.hpp>
#include <vise_natives.hpp>
#include <vise/item_give.hpp>
#include <vise/object_spawn.hpp>
#include <vise/offline_core.hpp>
#include <vise/ped_spawn.hpp>
#include <vise/process_scanner.hpp>
#include <vise/profile.hpp>
#include <vise/program_task_cache.hpp>
#include <vise/script_tick_scheduler.hpp>
#include <vise/anim_pose.hpp>
#include <vise/item_catalog.hpp>
#include <vise/shop_catalog.hpp>
#include <vise/native_items.hpp>
#include <vise/native_store.hpp>
#include <vise/native_counter.hpp>
#include <vise/spawn_intercept.hpp>
#include <vise/text_labels.hpp>
#include <vise/text_messages.hpp>
#include <vise/timecycle_vars.hpp>
#include <vise.hpp>
#include <vise_luau.h>
#include <vise_startup_vfs.h>
#include "../../plugins/vise-vfs/src/provider_session.hpp"

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
#  include <vise/dx12_hook_discovery.hpp>
#  include <vise/dx12_imgui_overlay.hpp>
#endif

#include <vise/plugin_worker.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#if defined(_MSC_VER)
#  include <intrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

static_assert(offsetof(vise_core_status_info_t, tick_count) == VISE_CORE_STATUS_INFO_V1_SIZE);
static_assert(sizeof(vise_core_status_info_t) == 40u);
static_assert(vise::core::NativeCallContext::max_native_args == VISE_NATIVE_MAX_ARGS);
static_assert(VISE_NATIVE_MAX_ARGS == 32u);

namespace {

HMODULE g_core_module = nullptr;
std::mutex g_image_hint_mutex;
const void* g_image_hint_base = nullptr;
uint64_t g_image_hint_size = 0;

std::atomic<int32_t> g_state{VISE_CORE_STOPPED};
std::atomic<uint32_t> g_loaded_plugins{0u};
std::atomic<uint32_t> g_failed_plugins{0u};
std::atomic<uint32_t> g_reloadable_plugins{0u};
std::atomic<uint64_t> g_matched_image_base{0u};
std::atomic<uint64_t> g_tick_count{0u};
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
// Steady-clock ms of the first published script tick. 0 means none yet.
// The DX12 probe waits on this so D3D12CreateDevice does not run while VODKA
// is still inside nvwgf2umx PipelineMake.
std::atomic<int64_t> g_overlay_boot_tick_ms{0};
std::atomic<bool> g_overlay_defer_until_ready{true};
std::atomic<uint32_t> g_overlay_init_delay_ms{vise::core::overlay_init_delay_default_ms};
#endif
std::atomic<uint32_t> g_luau_watch_active{0u};

void publish_runtime_tick_count(uint64_t ticks) noexcept
{
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
    if (ticks > 0u) {
        int64_t expected = 0;
        const int64_t now = vise::core::overlay_steady_ms_now();
        g_overlay_boot_tick_ms.compare_exchange_strong(
            expected, now, std::memory_order_release, std::memory_order_relaxed);
    }
#endif
    g_tick_count.store(ticks, std::memory_order_release);
}

void reset_runtime_tick_count() noexcept
{
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
    // Clear the stamp first so a tick that lands during reset cannot keep a
    // pre-session time and skip the settle window.
    g_overlay_boot_tick_ms.store(0, std::memory_order_relaxed);
#endif
    g_tick_count.store(0u, std::memory_order_release);
}

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
// Graphics readiness and the menu's own install are checked by
// wait_for_dx12_overlay_ready. This callback is only the boot gate.
bool overlay_boot_settled() noexcept
{
    vise::core::OverlayBootPolicy policy{};
    policy.defer_until_ready = g_overlay_defer_until_ready.load(std::memory_order_acquire);
    policy.init_delay_ms = g_overlay_init_delay_ms.load(std::memory_order_acquire);

    vise::core::OverlayBootObservation obs{};
    obs.image_attached = g_matched_image_base.load(std::memory_order_acquire) != 0u;
    obs.runtime_active = g_state.load(std::memory_order_acquire) == VISE_CORE_ACTIVE;
    obs.script_ticks = g_tick_count.load(std::memory_order_acquire);
    obs.graphics_runtime_ready = true;
    obs.peer_install_pending = false;
    const int64_t started = g_overlay_boot_tick_ms.load(std::memory_order_acquire);
    const int64_t now = vise::core::overlay_steady_ms_now();
    if (started > 0 && now >= started)
        obs.ms_since_first_script_tick = static_cast<uint64_t>(now - started);
    return vise::core::evaluate_overlay_probe(policy, obs) == vise::core::OverlayProbeAction::probe;
}
#endif

struct Gta6NativeCallCtx {
    uint64_t* args;
    uint64_t* result;
    int32_t arg_count;
    int32_t reserved;
};

using Gta6NativeHandlerFn = void (*)(Gta6NativeCallCtx*);

vise::core::StorySaveHold g_story_save_hold;
std::atomic<uintptr_t> g_autosave_job_slot{0};
std::atomic<uintptr_t> g_story_save_operation{0};
std::atomic<uintptr_t> g_story_autosave{0};
void replay_held_story_saves() noexcept;

vise::core::NativeTracer g_tracer;
using HandlerHashes = std::unordered_map<void*, uint64_t>;
std::atomic<std::shared_ptr<const HandlerHashes>> g_handler_hashes;

uint64_t traced_hash(void* handler) noexcept
{
    const auto hashes = g_handler_hashes.load(std::memory_order_acquire);
    if (!hashes)
        return 0;
    const auto it = hashes->find(handler);
    return it == hashes->end() ? 0 : it->second;
}
using Gta6ScriptInterpFn = void (*)(void*);

std::mutex g_core_dispatch_mutex{};
std::mutex g_active_core_mutex{};
vise::offline::Core* g_active_core = nullptr;
std::atomic<bool> g_external_menu_open{false};
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
std::mutex g_active_overlay_mutex{};
vise::core::Dx12ImGuiOverlay* g_active_dx12_overlay = nullptr;
// Set for the whole runtime session when vise.ini has enable_overlay=false.
// ViceHook draw calls read this before taking g_active_overlay_mutex.
std::atomic<bool> g_vicehook_overlay_blocked{false};
std::atomic<bool> g_vicehook_overlay_skip_logged{false};
#endif

struct ScriptReadableRegionEntry {
    uintptr_t base = 0u;
    uintptr_t end = 0u;
};

struct ProgramTaskScan {
    uintptr_t program = 0u;
    uint32_t range_count = 0u;
    uintptr_t table = 0u;
    uint32_t range_index = 0u;
    uint32_t next_record = 0u;
    uint8_t flags = 0u;
    bool readable = false;
};

struct LiveScriptBridge {
    std::atomic<bool> active{false};
    std::atomic<uint32_t> in_dispatch{0u};
    std::atomic_flag dispatch_lock = ATOMIC_FLAG_INIT;
    // A copy of scheduler.rich_pin that other script threads read without
    // dispatch_lock: while the pin is held, nothing in the dispatch block runs
    // for any other thread, so they skip it (and its shared atomics) outright.
    // Written under dispatch_lock by publish_pin_hint(); a stale read only
    // costs one visit taking the full path, or one skipped visit of a thread
    // that is not the pinned one.
    std::atomic<uintptr_t> pin_hint{0u};
    std::atomic<int64_t> pin_hint_until{std::numeric_limits<int64_t>::min()}; // steady_clock ticks
    std::atomic<void*> original_interp{nullptr};
    vise::offline::Core* core = nullptr;
    // VISE::_SET_TEXT_LABEL's state when it is offered: its words are put back
    // after each tick. Set and cleared with `core`, under g_core_dispatch_mutex.
    vise::core::TextLabelsNative* text_labels = nullptr;
    vise::core::PedSpawnNative* ped_spawn = nullptr;
    vise::core::ObjectSpawnNative* object_spawn = nullptr;
    vise::core::ItemGiveNative* item_give = nullptr;
    vise::core::StoryFlow* story = nullptr;
    uint64_t image_base = 0u;
    uint32_t image_size = 0u;
    vise::core::ScriptTickScheduler scheduler{};
    std::atomic<uint64_t> total_ticks{0u};
    std::atomic<bool> logged_rich_program{false};
    vise::core::ProgramTaskFlagsCache<256u> program_cache{};
    std::array<ProgramTaskScan, 32u> program_scans{};
    std::size_t next_program_scan_slot = 0u;
    std::chrono::steady_clock::time_point next_program_scan_at{};
    std::array<ScriptReadableRegionEntry, 8> region_cache{};
    std::size_t region_cache_cursor = 0u;
    uintptr_t cached_vtbl = 0u;
    uintptr_t cached_get_program_fn = 0u;

    // The game's "resource container of the running script" function, set when
    // the profile names one and its bytes matched. A due tick then waits for a
    // script context where it returns non-null, so natives that need the
    // container (itemsets) find one instead of faulting on null.
    std::atomic<void*> context_probe{nullptr};
    // The check itself faulted: no more ticks, rather than ticks that may fault.
    std::atomic<bool> context_probe_faulted{false};

    // Diagnostics for the check; touched only while dispatch_lock is held.
    uint64_t window_ticks = 0u;
    uint64_t window_passed = 0u; // script contexts passed over while a tick was due
    std::chrono::steady_clock::time_point window_start{};
    uint32_t reports = 0u;
    uint32_t low_rate_warnings = 0u;
    uint32_t configured_tick_hz = 60u;
    bool waiting = false;
    bool warned_waiting = false;
    std::chrono::steady_clock::time_point waiting_since{};
};

LiveScriptBridge g_script_bridge{};
vise::core::GameUiRuntime g_game_ui{};
vise::core::SpawnInterceptor g_spawn_interceptor{};

struct PedSpawnInterceptHook {
    vise::core::NearHook hook;
    std::atomic<void*> original{nullptr};
    std::atomic<bool> disabled{false};
    const char* label = "";
};

struct VehicleSpawnInterceptHook {
    vise::core::JumpHook hook;
    std::atomic<void*> original{nullptr};
    std::atomic<bool> disabled{false};
};

// Never freed after hook installation so any game thread exiting a detour stays valid.
std::atomic<VehicleSpawnInterceptHook*> g_vehicle_spawn_hook{nullptr};

struct PedInterceptEvalCtx {
    Gta6NativeCallCtx* call_ctx = nullptr;
    bool blocked = false;
};

void ped_intercept_eval_thunk(void* raw)
{
    auto& state = *static_cast<PedInterceptEvalCtx*>(raw);
    auto* ctx = state.call_ctx;
    if (!ctx || !ctx->args || !ctx->result || ctx->arg_count < 4)
        return;
    const uint64_t model = ctx->args[0];
    const uint64_t pos_lo = ctx->args[1];
    const uint64_t pos_hi = ctx->args[2];
    const float x = std::bit_cast<float>(static_cast<uint32_t>(pos_lo));
    const float y = std::bit_cast<float>(static_cast<uint32_t>(pos_lo >> 32u));
    const float z = std::bit_cast<float>(static_cast<uint32_t>(pos_hi));
    const float heading = std::bit_cast<float>(static_cast<uint32_t>(ctx->args[3]));
    if (model == 0u || !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(z) || !std::isfinite(heading)) {
        return;
    }
    vise::core::SpawnRequest req{};
    req.kind = vise::core::SpawnKind::ped;
    req.source = vise::core::SpawnSource::game_hook;
    req.model_hash = model;
    req.x = x;
    req.y = y;
    req.z = z;
    req.heading = heading;
    const vise::core::SpawnDecision decision = g_spawn_interceptor.evaluate(req);
    if (decision.action == vise::core::SpawnAction::block) {
        ctx->result[0] = 0u;
        state.blocked = true;
    } else if (decision.action == vise::core::SpawnAction::replace && decision.model_hash != 0u) {
        ctx->args[0] = decision.model_hash;
    }
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept;

void ped_spawn_intercept_detour(Gta6NativeCallCtx* ctx, PedSpawnInterceptHook* state)
{
    const auto original = state ? reinterpret_cast<Gta6NativeHandlerFn>(
                                      state->original.load(std::memory_order_acquire))
                                : nullptr;
    if (!original)
        return;
    if (!state->disabled.load(std::memory_order_acquire) && ctx &&
        g_spawn_interceptor.should_intercept_game_spawn()) {
        PedInterceptEvalCtx eval{ctx, false};
        const vise::core::FaultReport report =
            vise::core::invoke_guarded(&ped_intercept_eval_thunk, &eval);
        if (report.faulted) {
            state->disabled.store(true, std::memory_order_release);
            g_spawn_interceptor.set_ped_game_hook_active(false);
            try {
                log_runtime_fault(
                    std::string("spawn intercept (") + state->label +
                        ") faulted; hook auto-disabled until game restart",
                    reinterpret_cast<const void*>(original), report);
            } catch (...) {
            }
        } else if (eval.blocked) {
            return;
        }
    }
    original(ctx);
}

struct VehicleInterceptEvalCtx {
    vise::core::VehicleCreateRequest* req = nullptr;
    int32_t* status = nullptr;
    bool blocked = false;
};

void vehicle_intercept_eval_thunk(void* raw)
{
    auto& state = *static_cast<VehicleInterceptEvalCtx*>(raw);
    auto* req = state.req;
    if (!req)
        return;
    const uint64_t model = req->model;
    const float x = req->position.x;
    const float y = req->position.y;
    const float z = req->position.z;
    const float heading = req->heading;
    if (model == 0u || !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(z) || !std::isfinite(heading)) {
        return;
    }
    vise::core::SpawnRequest sreq{};
    sreq.kind = vise::core::SpawnKind::vehicle;
    sreq.source = vise::core::SpawnSource::game_hook;
    sreq.model_hash = model;
    sreq.x = x;
    sreq.y = y;
    sreq.z = z;
    sreq.heading = heading;
    const vise::core::SpawnDecision decision = g_spawn_interceptor.evaluate(sreq);
    if (decision.action == vise::core::SpawnAction::block) {
        if (state.status)
            *state.status = 0;
        state.blocked = true;
    } else if (decision.action == vise::core::SpawnAction::replace && decision.model_hash != 0u) {
        req->model = decision.model_hash;
    }
}

uint32_t vehicle_spawn_intercept_detour(vise::core::VehicleCreateRequest* req,
                                        const void* callbacks,
                                        int32_t* status)
{
    using SubmitFn = uint32_t (*)(vise::core::VehicleCreateRequest*, const void*, int32_t*);
    auto* const state = g_vehicle_spawn_hook.load(std::memory_order_acquire);
    const auto original = state ? reinterpret_cast<SubmitFn>(
                                      state->original.load(std::memory_order_acquire))
                                : nullptr;
    if (!original)
        return vise::core::vehicle_create_no_request;
    if (!state->disabled.load(std::memory_order_acquire) && req &&
        g_spawn_interceptor.should_intercept_game_spawn()) {
        VehicleInterceptEvalCtx eval{req, status, false};
        const vise::core::FaultReport report =
            vise::core::invoke_guarded(&vehicle_intercept_eval_thunk, &eval);
        if (report.faulted) {
            state->disabled.store(true, std::memory_order_release);
            g_spawn_interceptor.set_vehicle_game_hook_active(false);
            try {
                log_runtime_fault(
                    "spawn intercept (vehicle_create.submit) faulted; hook auto-disabled until game restart",
                    reinterpret_cast<const void*>(original), report);
            } catch (...) {
            }
        } else if (eval.blocked) {
            return vise::core::vehicle_create_no_request;
        }
    }
    return original(req, callbacks, status);
}

using Gta6ScriptContainerFn = void* (*)();

struct ScriptContextProbeCall {
    Gta6ScriptContainerFn fn = nullptr;
    void* container = nullptr;
};

void script_context_probe_thunk(void* user)
{
    auto& call = *static_cast<ScriptContextProbeCall*>(user);
    call.container = call.fn();
}

struct GuardedCompare {
    const void* address = nullptr;
    const uint8_t* expected = nullptr;
    std::size_t length = 0u;
    bool equal = false;
};

void guarded_compare_thunk(void* user)
{
    auto& cmp = *static_cast<GuardedCompare*>(user);
    cmp.equal = std::memcmp(cmp.address, cmp.expected, cmp.length) == 0;
}

// True when the code at `address` holds exactly `expected`; a fault reads as no match.
bool code_bytes_match(const void* address, std::span<const uint8_t> expected) noexcept
{
    if (!address || expected.empty())
        return false;
    GuardedCompare cmp{address, expected.data(), expected.size(), false};
    const auto report = vise::core::invoke_guarded(guarded_compare_thunk, &cmp);
    return !report.faulted && cmp.equal;
}

struct ReadTitleTlsContext {
    uint32_t thread_id = 0xFFFFFFFFu;
};

bool is_readable_addr(uintptr_t addr, std::size_t bytes) noexcept;
bool has_readable_script_frame_stack(uintptr_t thread) noexcept;

// The slot a host's rewrite of the title's TLS loads adds (see ped_spawn.hpp). -1 until a look
// actually reads that slot. A published slot sticks: a later offer must not wipe it.
std::atomic<int32_t> g_title_load_slot{-1};
// pin_task + 0xDC once a spawn native is offered; 0 before that.
std::atomic<uintptr_t> g_title_tls_load_at{0};
// True once a look finished: a redirect slot was published, or the load is not a redirect.
// An unreadable load or thunk leaves this false so the next look tries again. A zeroed PE
// index reopens a settled "not a redirect" on the next spawn.
std::atomic<bool> g_title_tls_load_settled{false};

// Scarlett 1.0.2.1's PE `_tls_index` (RVA 0x06E08B2C). larp-loader writes 0 here after it
// rewrites the title's TLS loads, so 0 is not proof the title still lives in slot 0.
int32_t title_pe_tls_index() noexcept
{
    constexpr uintptr_t index_rva = 0x06E08B2Cu;
    const auto& bridge = g_script_bridge;
    if (bridge.image_base == 0u || index_rva + sizeof(uint32_t) > bridge.image_size)
        return -1;
    static std::atomic<uintptr_t> s_verified_base{0u};
    if (s_verified_base.load(std::memory_order_acquire) != bridge.image_base) {
        if (!is_readable_addr(bridge.image_base + index_rva, sizeof(uint32_t)))
            return -1;
        s_verified_base.store(bridge.image_base, std::memory_order_release);
    }

    uint32_t slot = 0u;
    std::memcpy(&slot, reinterpret_cast<const void*>(bridge.image_base + index_rva), sizeof(slot));
    return slot < 128u ? static_cast<int32_t>(slot) : -1;
}

int32_t read_redirected_title_tls_slot() noexcept;
void remember_title_tls_slot(int32_t slot) noexcept;
void reconsider_zeroed_title_tls_index() noexcept;

// Callers run under the fault guard. Slot 0 is a valid stored redirect (the thunk's disp is 0).
int32_t title_tls_slot() noexcept
{
    if (const int32_t redirected = g_title_load_slot.load(std::memory_order_acquire); redirected >= 0)
        return redirected;
    if (!g_title_tls_load_settled.load(std::memory_order_acquire)) {
        const int32_t looked = read_redirected_title_tls_slot();
        if (looked >= 0) {
            remember_title_tls_slot(looked);
            return looked;
        }
        if (looked == vise::core::kTitleTlsNotRedirect)
            g_title_tls_load_settled.store(true, std::memory_order_release);
    }
    return title_pe_tls_index();
}
std::size_t readable_run_from(uint64_t address, std::size_t max) noexcept;

void read_title_tls_thunk(void* user)
{
    auto& ctx = *static_cast<ReadTitleTlsContext*>(user);
#if defined(_WIN64) && defined(_MSC_VER)
    const auto* tls_array = reinterpret_cast<const uintptr_t*>(__readgsqword(0x58u));
    if (!tls_array)
        return;
    const uintptr_t slot0 = tls_array[0];
    if (slot0 == 0u)
        return;
    // On some threads that run game scripts, TLS slot 0 holds a smaller block with no
    // readable memory at +0x1454. Check before reading instead of letting the guard
    // catch a fault: a fault costs far more than the check (a host may log a report for
    // each one), and this runs on every due script tick. A block that passed once is
    // remembered for its thread; the guard still covers a block freed after that.
    thread_local uintptr_t readable_slot0 = 0u;
    if (slot0 != readable_slot0) {
        if (!is_readable_addr(slot0 + 0x1454u, sizeof(uint32_t)))
            return;
        readable_slot0 = slot0;
    }
    uint32_t tid = 0xFFFFFFFFu;
    std::memcpy(&tid, reinterpret_cast<const void*>(slot0 + 0x1454u), sizeof(tid));
    ctx.thread_id = tid;
#else
    (void)ctx;
#endif
}

bool has_valid_title_thread_tls() noexcept
{
    ReadTitleTlsContext ctx{};
    const auto report = vise::core::invoke_guarded(read_title_tls_thunk, &ctx);
    return !report.faulted && ctx.thread_id != 0xFFFFFFFFu;
}

// Stricter than the TLS check: the thread must also have a running script
// record with a handler, which the title's prompt register native dereferences
// unchecked. Used only before prompt-manager calls.
void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept;

struct ScriptHandlerProbe {
    bool ready = false;
};

#if defined(_WIN64) && defined(_MSC_VER)
struct ScriptHandlerProbeCache {
    uintptr_t image_base = 0u;
    uintptr_t tls_array = 0u;
    int32_t cached_slot = -1;
    std::array<ScriptReadableRegionEntry, 8> regions{};
    std::size_t cursor = 0u;

    void reset(uintptr_t base, uintptr_t tls) noexcept
    {
        image_base = base;
        tls_array = tls;
        cached_slot = -1;
        regions.fill(ScriptReadableRegionEntry{});
        cursor = 0u;
    }

    bool readable(uintptr_t addr, std::size_t bytes) noexcept
    {
        if (addr < 0x10000u || addr > 0x00007FFFFFFEFFFFull || bytes == 0u ||
            addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
            (addr + bytes) > 0x00007FFFFFFF0000ull) {
            return false;
        }
        const uintptr_t end = addr + bytes;
        for (const auto& entry : regions) {
            if (addr >= entry.base && end <= entry.end)
                return true;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
            return false;
        constexpr DWORD kReadMask =
            PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
            (mbi.Protect & kReadMask) == 0u) {
            return false;
        }
        const uintptr_t region_base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = region_base + mbi.RegionSize;
        if (end > region_end)
            return false;
        regions[cursor] = ScriptReadableRegionEntry{region_base, region_end};
        cursor = (cursor + 1u) % regions.size();
        return true;
    }
};

thread_local ScriptHandlerProbeCache g_script_handler_probe_cache{};
#endif

void script_handler_probe_thunk(void* user)
{
    auto& probe = *static_cast<ScriptHandlerProbe*>(user);
#if defined(_WIN64) && defined(_MSC_VER)
    const auto* tls_array = reinterpret_cast<const uintptr_t*>(__readgsqword(0x58u));
    if (!tls_array)
        return;

    auto& cache = g_script_handler_probe_cache;
    const uintptr_t tls_addr = reinterpret_cast<uintptr_t>(tls_array);
    if (cache.image_base != g_script_bridge.image_base || cache.tls_array != tls_addr)
        cache.reset(g_script_bridge.image_base, tls_addr);

    const auto check_slot = [&](int32_t slot) -> bool {
        if (slot < 0 || slot >= 128)
            return false;
        const uintptr_t entry_addr =
            tls_addr + static_cast<uintptr_t>(slot) * sizeof(uintptr_t);
        if (!cache.readable(entry_addr, sizeof(uintptr_t)))
            return false;
        const uintptr_t block = tls_array[slot];
        if (block < 0x10000u || !cache.readable(block + 0x1478u, sizeof(uintptr_t)))
            return false;
        uintptr_t read_machine = 0u;
        std::memcpy(&read_machine, reinterpret_cast<const void*>(block + 0x1478u), sizeof(read_machine));
        if (read_machine < 0x10000u || !cache.readable(read_machine, 0x10u))
            return false;
        if (g_script_bridge.image_base != 0u && g_script_bridge.image_size != 0u) {
            uintptr_t vtbl = 0u;
            std::memcpy(&vtbl, reinterpret_cast<const void*>(read_machine), sizeof(vtbl));
            if (vtbl < g_script_bridge.image_base ||
                vtbl >= g_script_bridge.image_base + g_script_bridge.image_size)
                return false;
        }
        uintptr_t read_record = 0u;
        std::memcpy(&read_record, reinterpret_cast<const void*>(read_machine + 0x8u), sizeof(read_record));
        if (read_record < 0x10000u || !cache.readable(read_record + 0x344u, 0x3Cu))
            return false;
        uint32_t state = 0u;
        std::memcpy(&state, reinterpret_cast<const void*>(read_record + 0x344u), sizeof(state));
        if (state == 7u)
            return false;
        uintptr_t read_handler = 0u;
        std::memcpy(&read_handler, reinterpret_cast<const void*>(read_record + 0x378u), sizeof(read_handler));
        return read_handler != 0u;
    };

    if (cache.cached_slot >= 0 && check_slot(cache.cached_slot)) {
        probe.ready = true;
        return;
    }

    // Prefer the game's actual PE _tls_index (RVA 0x06E08B2C on 1.0.2.1), then scan all
    // Windows TLS slots since DLL-mapped Scarlett hosts do not place the game at slot 0.
    const int32_t preferred = title_tls_slot();
    if (check_slot(preferred)) {
        cache.cached_slot = preferred;
        probe.ready = true;
        return;
    }
    for (int32_t slot = 0; slot < 128; ++slot) {
        if (slot == preferred || slot == cache.cached_slot)
            continue;
        if (check_slot(slot)) {
            cache.cached_slot = slot;
            probe.ready = true;
            return;
        }
    }
#else
    (void)probe;
#endif
}

bool has_valid_title_script() noexcept
{
    ScriptHandlerProbe probe{};
    const auto report = vise::core::invoke_guarded(script_handler_probe_thunk, &probe);
#if defined(_WIN64) && defined(_MSC_VER)
    if (report.faulted)
        g_script_handler_probe_cache.reset(0u, 0u);
#endif
    return !report.faulted && probe.ready;
}

void log_game_ui_message(void*, const char* text) noexcept
{
    try {
        log_runtime_message(VISE_LOG_WARN, text ? std::string_view(text) : std::string_view{});
    } catch (...) {
    }
}

struct VerifyNativeHandlerContext {
    const uint8_t* image_begin = nullptr;
    uint32_t image_size = 0u;
    uint32_t rva = 0u;
    uint64_t expected_hash = 0u;
    const void* pdata = nullptr;
    std::size_t pdata_count = 0u;
    vise::core::NativeStubResult result{};
};

void verify_native_handler_thunk(void* user)
{
    auto& ctx = *static_cast<VerifyNativeHandlerContext*>(user);
    ctx.result = vise::core::read_catalog_native_stub(
        ctx.image_begin, ctx.image_size, ctx.rva, ctx.expected_hash, ctx.pdata, ctx.pdata_count);
}

struct NativeHandlerCheck {
    bool faulted = false;
    vise::core::NativeStubResult stub{};

    bool verified() const noexcept
    {
        return !faulted && stub.check == vise::core::NativeStubCheck::matched;
    }
};

// Checks that the catalog's RVA starts the handler for expected_hash. pdata is
// the image's .pdata table (nullptr when it could not be read), which bounds
// the read to the function at the RVA.
NativeHandlerCheck verify_gta6_native_handler(uint64_t image_base,
                                              uint32_t image_size,
                                              uint32_t rva,
                                              uint64_t expected_hash,
                                              const void* pdata,
                                              std::size_t pdata_count) noexcept
{
    NativeHandlerCheck check{};
    if (image_base == 0u || image_size == 0u || expected_hash == 0u)
        return check;
    VerifyNativeHandlerContext ctx{};
    ctx.image_begin = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(image_base));
    ctx.image_size = image_size;
    ctx.rva = rva;
    ctx.expected_hash = expected_hash;
    ctx.pdata = pdata;
    ctx.pdata_count = pdata_count;
    const auto report = vise::core::invoke_guarded(verify_native_handler_thunk, &ctx);
    check.faulted = report.faulted;
    check.stub = ctx.result;
    return check;
}

struct DiscoveredNativeHandler {
    uint64_t hash = 0u;
    void* handler_addr = nullptr;
};

struct PdataDirectoryContext {
    const uint8_t* image_begin = nullptr;
    uint32_t image_size = 0u;
    uint32_t exception_rva = 0u;
    uint32_t exception_size = 0u;
    bool valid = false;
};

static_assert(sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) == 12u);

void read_pdata_directory_thunk(void* user)
{
    auto& ctx = *static_cast<PdataDirectoryContext*>(user);
    if (!ctx.image_begin || ctx.image_size < sizeof(IMAGE_DOS_HEADER))
        return;

    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, ctx.image_begin, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0)
        return;

    const auto nt_off = static_cast<uint64_t>(dos.e_lfanew);
    if (nt_off > ctx.image_size || (ctx.image_size - nt_off) < sizeof(IMAGE_NT_HEADERS64))
        return;

    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, ctx.image_begin + nt_off, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }

    constexpr uint32_t min_opt_size =
        static_cast<uint32_t>(offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) +
                              (IMAGE_DIRECTORY_ENTRY_EXCEPTION + 1u) *
                                  sizeof(IMAGE_DATA_DIRECTORY));
    if (nt.FileHeader.SizeOfOptionalHeader < min_opt_size ||
        nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        return;
    }

    const IMAGE_DATA_DIRECTORY exc_dir =
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc_dir.VirtualAddress == 0u ||
        exc_dir.Size < sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) ||
        exc_dir.VirtualAddress >= ctx.image_size ||
        exc_dir.Size > (ctx.image_size - exc_dir.VirtualAddress)) {
        return;
    }

    ctx.exception_rva = exc_dir.VirtualAddress;
    ctx.exception_size = exc_dir.Size;
    ctx.valid = true;
}

struct PdataScanBatchContext {
    const uint8_t* image_begin = nullptr;
    const uint8_t* image_end = nullptr;
    const IMAGE_RUNTIME_FUNCTION_ENTRY* table = nullptr;
    std::size_t entry_count = 0u;
    std::atomic<std::size_t> cursor{0u};
    DiscoveredNativeHandler* out_buffer = nullptr;
    std::size_t out_capacity = 0u;
    std::atomic<std::size_t> out_count{0u};
};

static_assert(std::is_trivially_destructible_v<PdataScanBatchContext>);

void scan_pdata_batch_thunk(void* user)
{
    auto& ctx = *static_cast<PdataScanBatchContext*>(user);
    const auto image_size = static_cast<std::size_t>(ctx.image_end - ctx.image_begin);
    std::size_t cursor = ctx.cursor.load(std::memory_order_relaxed);
    std::size_t out_count = ctx.out_count.load(std::memory_order_relaxed);

    while (cursor < ctx.entry_count && out_count < ctx.out_capacity) {
        const std::size_t idx = cursor++;
        ctx.cursor.store(cursor, std::memory_order_relaxed);

        IMAGE_RUNTIME_FUNCTION_ENTRY rf{};
        std::memcpy(&rf, ctx.table + idx, sizeof(rf));
        if (rf.BeginAddress == 0u || rf.BeginAddress >= image_size)
            continue;

        if (rf.EndAddress <= rf.BeginAddress)
            continue;
        const uint8_t* entry_ptr = ctx.image_begin + rf.BeginAddress;
        const uint8_t* function_end =
            rf.EndAddress < image_size ? ctx.image_begin + rf.EndAddress : ctx.image_end;
        const vise::core::NativeStubResult stub = vise::core::read_native_stub_hash(
            entry_ptr, ctx.image_begin, ctx.image_end, 0u, function_end);
        if (stub.check == vise::core::NativeStubCheck::matched) {
            ctx.out_buffer[out_count++] = DiscoveredNativeHandler{
                stub.hash,
                const_cast<uint8_t*>(entry_ptr),
            };
            ctx.out_count.store(out_count, std::memory_order_relaxed);
        }
    }
}

std::vector<DiscoveredNativeHandler> discover_pdata_native_handlers(uint64_t image_base,
                                                                    uint32_t image_size)
{
    std::vector<DiscoveredNativeHandler> discovered;
    if (image_base == 0u || image_size < sizeof(IMAGE_DOS_HEADER))
        return discovered;

    const auto* image_begin =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(image_base));
    const uint8_t* image_end = image_begin + image_size;

    PdataDirectoryContext dir_ctx{};
    dir_ctx.image_begin = image_begin;
    dir_ctx.image_size = image_size;
    const auto dir_report = vise::core::invoke_guarded(read_pdata_directory_thunk, &dir_ctx);
    if (dir_report.faulted || !dir_ctx.valid)
        return discovered;

    const auto* table = reinterpret_cast<const IMAGE_RUNTIME_FUNCTION_ENTRY*>(
        image_begin + dir_ctx.exception_rva);
    const std::size_t entry_count =
        static_cast<std::size_t>(dir_ctx.exception_size) / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);

    constexpr std::size_t max_faults = 64u;
    std::size_t faults = 0u;
    std::size_t cursor = 0u;
    std::array<DiscoveredNativeHandler, 256> batch{};

    while (cursor < entry_count && faults < max_faults) {
        PdataScanBatchContext scan_ctx{};
        scan_ctx.image_begin = image_begin;
        scan_ctx.image_end = image_end;
        scan_ctx.table = table;
        scan_ctx.entry_count = entry_count;
        scan_ctx.cursor.store(cursor, std::memory_order_relaxed);
        scan_ctx.out_buffer = batch.data();
        scan_ctx.out_capacity = batch.size();
        scan_ctx.out_count.store(0u, std::memory_order_relaxed);

        const auto report = vise::core::invoke_guarded(scan_pdata_batch_thunk, &scan_ctx);
        const std::size_t produced =
            std::min<std::size_t>(scan_ctx.out_count.load(std::memory_order_relaxed),
                                  batch.size());
        for (std::size_t i = 0u; i < produced; ++i)
            discovered.push_back(batch[i]);

        const std::size_t next_cursor = scan_ctx.cursor.load(std::memory_order_relaxed);
        if (report.faulted) {
            ++faults;
            cursor = (next_cursor > cursor) ? next_cursor : (cursor + 1u);
        } else {
            cursor = next_cursor;
            if (produced == 0u && cursor < entry_count)
                break;
        }
    }

    return discovered;
}

struct LiveNativeInvokeContext {
    Gta6NativeHandlerFn handler = nullptr;
    Gta6NativeCallCtx* call_ctx = nullptr;
};

void invoke_gta6_native_thunk(void* user)
{
    const auto& ctx = *static_cast<const LiveNativeInvokeContext*>(user);
    ctx.handler(ctx.call_ctx);
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept;
void log_runtime_info(std::string_view message) noexcept;
void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept;

// Severe frame only (> one 60 Hz frame). At most one line per 10 s.
// Caller holds g_core_dispatch_mutex, which serializes the rate-limit clock.
void note_perf_hitch(const vise::offline::Core& core) noexcept
{
    try {
        const vise::PerfBudgetTracker::Snapshot snap = core.perf_budget();
        if (snap.last_frame_us <= vise::PerfBudgetTracker::severe_hitch_us)
            return;

        static std::chrono::steady_clock::time_point last_log{};
        const auto now = std::chrono::steady_clock::now();
        if (last_log.time_since_epoch().count() != 0 &&
            now - last_log < std::chrono::seconds(10))
            return;

        char line[vise::PerfBudgetTracker::diag_capacity + 32]{};
        int wrote = 0;
        if (snap.last_hitch[0] != '\0')
            wrote = std::snprintf(line, sizeof(line), "perf hitch: %s", snap.last_hitch);
        else
            wrote = std::snprintf(line, sizeof(line), "perf hitch: severe %lluus",
                                  static_cast<unsigned long long>(snap.last_frame_us));
        if (wrote <= 0)
            return;
        last_log = now;
        const auto level = snap.frame_severe_count > 0u ? VISE_LOG_WARN : VISE_LOG_INFO;
        log_runtime_message(level, std::string_view(line));
    } catch (...) {
    }
}

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
void note_vicehook_overlay_draw_skipped() noexcept
{
    if (!g_vicehook_overlay_blocked.load(std::memory_order_relaxed))
        return;
    if (g_vicehook_overlay_skip_logged.load(std::memory_order_relaxed))
        return;
    bool expected = false;
    if (!g_vicehook_overlay_skip_logged.compare_exchange_strong(
            expected, true, std::memory_order_relaxed, std::memory_order_relaxed))
        return;
    log_runtime_message(
        VISE_LOG_WARN,
        "ViceHook compatibility overlay draw skipped because enable_overlay=false in vise.ini; "
        "set enable_overlay=true so ViceHook plugins (such as Kerosene) can render.");
}
#endif
std::string format_hex_u32(uint32_t value);
std::string format_hex_u64(uint64_t value);
bool is_exec_in_image_bounds(uintptr_t addr, uint64_t img_base, uint32_t img_size) noexcept;

// VISE::_SHOW_HINT turns itself off after a fault; this says where.
void log_hud_hint_fault(const char* step,
                        const void* target,
                        const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::hud_hint_native_name) + ": game " + step +
                              " faulted; hints are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Checks the game code `hook` pins, resolves its addresses into `state` and
// registers VISE::_SHOW_HINT. Returns why the native is not offered, or ""
// when it is. The eight functions it calls must lie in executable game code;
// the lock and the two vtables are data.
std::string offer_hud_hint(const vise::core::HudHintHook& hook,
                           uint64_t image_base,
                           uint32_t image_size,
                           vise::core::HudHintNative& state,
                           vise::core::NativeRegistry& registry)
{
    for (const auto& check : hook.code_checks) {
        const bool inside = static_cast<uint64_t>(check.rva) + check.bytes.size() <=
                            static_cast<uint64_t>(image_size);
        if (!inside || !code_bytes_match(reinterpret_cast<const void*>(
                                             static_cast<uintptr_t>(image_base + check.rva)),
                                         check.bytes)) {
            return "the game code at " + format_hex_u32(check.rva) +
                   " is not what the profile expects";
        }
    }
    if (!vise::core::resolve_hud_hint(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"message_manager", reinterpret_cast<const void*>(state.game.message_manager)},
        {"allocate", reinterpret_cast<const void*>(state.game.allocate)},
        {"base_init", reinterpret_cast<const void*>(state.game.base_init)},
        {"part_init", reinterpret_cast<const void*>(state.game.part_init)},
        {"set_string", reinterpret_cast<const void*>(state.game.set_string)},
        {"post", reinterpret_cast<const void*>(state.game.post)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_hud_hint_fault;
    if (registry.contains(vise::core::hud_hint_native_hash) ||
        registry.register_native(vise::core::hud_hint_native_hash, &vise::core::hud_hint_native,
                                 &state, vise::core::hud_hint_native_name) != VISE_OK) {
        return "it could not be registered";
    }
    return {};
}

// VISE::_SET_INTERACTION_PROMPT_TEXT turns itself off after a fault; this says
// where.
void log_interaction_text_fault(const char* step,
                                const void* target,
                                const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::interaction_text_native_name) + ": game " +
                              step + " faulted; prompt text is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Stops the game's watchdog thread (vise/game_watchdog.hpp) through the byte
// that `located` (hooks.game_watchdog.locate) found. Returns why it was not
// stopped, or "" when it was. The byte must be writable game data.
std::string stop_game_watchdog_in_game(const vise::core::LocatorResult& located,
                                       uint64_t image_base,
                                       uint32_t image_size)
{
    if (!located.ok)
        return "its code pattern was not found (" + located.error + ")";
    const auto rva = located.rva(vise::core::game_watchdog_locate_step);
    if (!rva.has_value())
        return "its code pattern has no step named 'quit_flag'";
    if (*rva >= image_size)
        return "its code pattern led outside the game";
    auto* flag = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(image_base + *rva));
    MEMORY_BASIC_INFORMATION mbi{};
    constexpr DWORD kWritable = PAGE_READWRITE | PAGE_WRITECOPY;
    if (!VirtualQuery(flag, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u || (mbi.Protect & kWritable) == 0u) {
        return "its code pattern led to rva=" + format_hex_u32(*rva) +
               ", which is not writable game data";
    }
    if (!vise::core::stop_game_watchdog(flag))
        return "setting its flag at rva=" + format_hex_u32(*rva) + " faulted";
    return "";
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_SET_INTERACTION_PROMPT_TEXT. Returns why the
// native is not offered, or "" when it is. The three functions it calls must
// lie in executable game code; the lock is data.
std::string offer_interaction_text(const vise::core::InteractionTextHook& hook,
                                   uint64_t image_base,
                                   uint32_t image_size,
                                   vise::core::InteractionTextNative& state,
                                   vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_interaction_text(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"set_text", reinterpret_cast<const void*>(state.game.set_text)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_interaction_text_fault;
    if (registry.contains(vise::core::interaction_text_native_hash) ||
        registry.register_native(vise::core::interaction_text_native_hash,
                                 &vise::core::interaction_text_native, &state,
                                 vise::core::interaction_text_native_name) != VISE_OK) {
        return "it could not be registered";
    }
    return {};
}

// VISE::_LOAD_OUTFIT_COLLECTION's fault latch: one for the whole process, so a
// core restart inside the same game keeps the native off after a fault.
std::atomic<bool> g_outfit_collections_faulted{false};

// VISE::_LOAD_OUTFIT_COLLECTION turns itself off after a fault; this says so.
void log_outfit_collections_fault(const void* target,
                                  const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::outfit_collection_load_native_name) +
                              ": game load faulted; it is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the address `hook` holds (found by its code pattern) into `state`
// and registers VISE::_LOAD_OUTFIT_COLLECTION. Returns why the native is not
// offered, or "" when it is. The function it calls must lie in executable game
// code.
std::string offer_outfit_collections(const vise::core::OutfitCollectionsHook& hook,
                                     uint64_t image_base,
                                     uint32_t image_size,
                                     vise::core::OutfitCollectionsNative& state,
                                     vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_outfit_collections(hook, image_base, image_size, state.game))
        return "its address lies outside the game";
    if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(state.game.request), image_base,
                                 image_size)) {
        state.game = {};
        return "its request address is not executable game code";
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_outfit_collections_fault;
    state.fault_latch = &g_outfit_collections_faulted;
    if (registry.contains(vise::core::outfit_collection_load_native_hash) ||
        registry.register_native(vise::core::outfit_collection_load_native_hash,
                                 &vise::core::outfit_collection_load_native, &state,
                                 vise::core::outfit_collection_load_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_REQUEST_MODEL_OUTFIT's fault latch: one for the whole process, so a
// core restart inside the same game keeps the native off after a fault.
std::atomic<bool> g_model_outfits_faulted{false};

// VISE::_REQUEST_MODEL_OUTFIT turns itself off after a fault; this says so.
void log_model_outfits_fault(const void* target, const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::model_outfit_request_native_name) +
                              ": game request faulted; it is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_REQUEST_MODEL_OUTFIT. Returns why the native is
// not offered, or "" when it is. The functions it calls must lie in executable
// game code.
std::string offer_model_outfits(const vise::core::ModelOutfitsHook& hook,
                                uint64_t image_base,
                                uint32_t image_size,
                                vise::core::ModelOutfitsNative& state,
                                vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_model_outfits(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    for (const void* fn : {reinterpret_cast<const void*>(state.game.outfits),
                           reinterpret_cast<const void*>(state.game.outfit_id),
                           reinterpret_cast<const void*>(state.game.request)}) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(fn), image_base, image_size)) {
            state.game = {};
            return "an address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_model_outfits_fault;
    state.fault_latch = &g_model_outfits_faulted;
    if (registry.contains(vise::core::model_outfit_request_native_hash) ||
        registry.register_native(vise::core::model_outfit_request_native_hash,
                                 &vise::core::model_outfit_request_native, &state,
                                 vise::core::model_outfit_request_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_GET_OUTFIT_COLLECTION_ITEM's fault latch: one for the whole process,
// so a core restart inside the same game keeps the native off after a fault.
std::atomic<bool> g_outfit_items_faulted{false};

// VISE::_GET_OUTFIT_COLLECTION_ITEM turns itself off after a fault; this says so.
void log_outfit_items_fault(const void* target, const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::outfit_collection_item_native_name) +
                              ": reading a collection faulted; it is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_GET_OUTFIT_COLLECTION_ITEM. Returns why the
// native is not offered, or "" when it is. The functions it calls must lie in
// executable game code; the lock must not.
std::string offer_outfit_items(const vise::core::OutfitItemsHook& hook,
                               uint64_t image_base,
                               uint32_t image_size,
                               vise::core::OutfitItemsNative& state,
                               vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_outfit_items(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    for (const void* fn : {reinterpret_cast<const void*>(state.game.enter),
                           reinterpret_cast<const void*>(state.game.leave),
                           reinterpret_cast<const void*>(state.game.record)}) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(fn), image_base, image_size)) {
            state.game = {};
            return "an address is not executable game code";
        }
    }
    if (is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(state.game.lock), image_base, image_size)) {
        state.game = {};
        return "the lock lies in code, not data";
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_outfit_items_fault;
    state.fault_latch = &g_outfit_items_faulted;
    if (registry.contains(vise::core::outfit_collection_item_native_hash) ||
        registry.register_native(vise::core::outfit_collection_item_native_hash,
                                 &vise::core::outfit_collection_item_native, &state,
                                 vise::core::outfit_collection_item_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_CREATE_VEHICLE turns itself off after a fault; this says so.
void log_vehicle_create_fault(const void* target, const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::vehicle_create_native_name) +
                              ": game submit faulted; it is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the address `hook` holds (found by its code pattern) into `state`
// and registers VISE::_CREATE_VEHICLE. Returns why the native is not offered,
// or "" when it is. The function it calls must lie in executable game code.
std::string offer_vehicle_create(const vise::core::VehicleCreateHook& hook,
                                 uint64_t image_base,
                                 uint32_t image_size,
                                 vise::core::VehicleCreateNative& state,
                                 vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_vehicle_create(hook, image_base, image_size, state.game))
        return "its address lies outside the game";
    if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(state.game.submit), image_base,
                                 image_size)) {
        state.game = {};
        return "its submit address is not executable game code";
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_vehicle_create_fault;
    state.interceptor = &g_spawn_interceptor;
    if (registry.contains(vise::core::vehicle_create_native_hash) ||
        registry.register_native(vise::core::vehicle_create_native_hash,
                                 &vise::core::vehicle_create_native, &state,
                                 vise::core::vehicle_create_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

void log_objective_text_fault(const char* step,
                              const void* target,
                              const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::objective_show_native_name) + ": game " + step +
                              " faulted; objectives are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

std::string offer_objective_text(const vise::core::ObjectiveTextHook& hook,
                                 uint64_t image_base,
                                 uint32_t image_size,
                                 vise::core::ObjectiveTextNative& state,
                                 vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_objective_text(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"manager", reinterpret_cast<const void*>(state.game.manager)},
        {"set_text", reinterpret_cast<const void*>(state.game.set_text)},
        {"print", reinterpret_cast<const void*>(state.game.print)},
        {"clear", reinterpret_cast<const void*>(state.game.clear)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_objective_text_fault;
    if (registry.contains(vise::core::objective_show_native_hash) ||
        registry.contains(vise::core::objective_clear_native_hash) ||
        registry.register_native(vise::core::objective_show_native_hash,
                                 &vise::core::objective_show_native, &state,
                                 vise::core::objective_show_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    if (registry.register_native(vise::core::objective_clear_native_hash,
                                 &vise::core::objective_clear_native, &state,
                                 vise::core::objective_clear_native_name) != VISE_OK) {
        (void)registry.unregister_native(vise::core::objective_show_native_hash);
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

void log_subtitle_fault(const char* step,
                        const void* target,
                        const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::subtitle_show_native_name) + ": game " + step +
                              " faulted; subtitles are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

std::string offer_subtitle(uint64_t image_base,
                           uint32_t image_size,
                           vise::core::SubtitleNative& state,
                           vise::core::NativeRegistry& registry)
{
    if (const char* refused =
            vise::core::resolve_subtitle(static_cast<uintptr_t>(image_base), image_size,
                                         state.game)) {
        state.game = {};
        return refused;
    }
    const std::pair<const char*, const void*> functions[] = {
        {"get_data", reinterpret_cast<const void*>(state.game.get_data)},
        {"add", reinterpret_cast<const void*>(state.game.add)},
        {"remove", reinterpret_cast<const void*>(state.game.remove)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    if (state.game.add_speaker &&
        !is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(state.game.add_speaker), image_base,
                                 image_size)) {
        state.game.add_speaker = nullptr;
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_subtitle_fault;
    if (registry.contains(vise::core::subtitle_show_native_hash) ||
        registry.contains(vise::core::subtitle_clear_native_hash) ||
        registry.register_native(vise::core::subtitle_show_native_hash,
                                 &vise::core::subtitle_show_native, &state,
                                 vise::core::subtitle_show_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    if (registry.register_native(vise::core::subtitle_clear_native_hash,
                                 &vise::core::subtitle_clear_native, &state,
                                 vise::core::subtitle_clear_native_name) != VISE_OK) {
        (void)registry.unregister_native(vise::core::subtitle_show_native_hash);
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL turn themselves off after
// a fault; this says where.
void log_text_labels_fault(const char* step,
                           const void* target,
                           const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::text_label_set_native_name) + ": game " + step +
                              " faulted; text labels are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL.
// Returns why they are not offered, or "" when they are. The functions they
// call must lie in executable game code; the lock is data.
std::string offer_text_labels(const vise::core::TextLabelsHook& hook,
                              uint64_t image_base,
                              uint32_t image_size,
                              vise::core::TextLabelsNative& state,
                              vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_text_labels(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"find_entry", reinterpret_cast<const void*>(state.game.find_entry)},
        {"get_words", state.game.get_words},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_text_labels_fault;
    if (registry.contains(vise::core::text_label_set_native_hash) ||
        registry.contains(vise::core::text_label_clear_native_hash) ||
        registry.register_native(vise::core::text_label_set_native_hash,
                                 &vise::core::text_label_set_native, &state,
                                 vise::core::text_label_set_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    if (registry.register_native(vise::core::text_label_clear_native_hash,
                                 &vise::core::text_label_clear_native, &state,
                                 vise::core::text_label_clear_native_name) != VISE_OK) {
        // Set without clear would leave words no script can take back.
        (void)registry.unregister_native(vise::core::text_label_set_native_hash);
        state.game = {};
        return "it could not be registered";
    }
    if (!registry.contains(vise::core::text_label_get_native_hash))
        (void)registry.register_native(vise::core::text_label_get_native_hash,
                                       &vise::core::text_label_get_native, &state,
                                       vise::core::text_label_get_native_name);
    return {};
}

// VISE::_ADD_TEXT_MESSAGE turns itself off after a fault, or when the game's
// array or object function returns something that is not what was asked for;
// this says where.
void log_text_messages_fault(const char* step,
                             const void* target,
                             const vise::core::FaultReport& report) noexcept
{
    try {
        if (report.faulted) {
            log_runtime_fault(std::string(vise::core::text_message_add_native_name) + ": game " +
                                  step + " faulted; it is off until the game restarts",
                              target, report);
        } else {
            log_runtime_info(std::string(vise::core::text_message_add_native_name) + ": game " +
                             step + " did not return the array or object asked for; it is off until the game restarts");
        }
    } catch (...) {
    }
}

// VISE::_CREATE_PED turns itself off after a fault; this says where.
void log_ped_spawn_fault(const char* step,
                         const void* target,
                         const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::ped_spawn_native_name) + ": game " + step +
                              " faulted; ped creation is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// VISE::_CREATE_OBJECT turns itself off after a fault; this says where.
void log_object_spawn_fault(const char* step,
                            const void* target,
                            const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::object_spawn_native_name) + ": game " + step +
                              " faulted; object creation is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// VISE::_GIVE_ITEM_TO_PED turns itself off after a fault; this says where.
void log_item_give_fault(const char* step,
                         const void* target,
                         const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::item_give_native_name) + ": game " + step +
                              " faulted; item gives are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_ADD_TEXT_MESSAGE. Returns why it is not
// offered, or "" when it is. The functions it calls must lie in executable
// game code; the rest is data.
std::string offer_text_messages(const vise::core::TextMessagesHook& hook,
                                uint64_t image_base,
                                uint32_t image_size,
                                vise::core::TextMessagesNative& state,
                                vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_text_messages(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"enter_heap", reinterpret_cast<const void*>(state.game.enter_heap)},
        {"leave_heap", reinterpret_cast<const void*>(state.game.leave_heap)},
        {"new_array", reinterpret_cast<const void*>(state.game.new_array)},
        {"new_object", reinterpret_cast<const void*>(state.game.new_object)},
        {"lock_heap", reinterpret_cast<const void*>(state.game.lock_heap)},
        {"unlock_heap", reinterpret_cast<const void*>(state.game.unlock_heap)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    const std::pair<const char*, const void*> data[] = {
        {"tables", state.game.tables},         {"array_type", state.game.array_type},
        {"heap_base", state.game.heap_base},   {"young_base", state.game.young_base},
        {"card_table", state.game.card_table}, {"heaps", state.game.heaps},
    };
    for (const auto& [name, address] : data) {
        if (is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base, image_size) ||
            !is_readable_addr(reinterpret_cast<uintptr_t>(address), sizeof(uint64_t))) {
            state.game = {};
            return std::string("its ") + name + " address is not readable game data";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.readable_from = &readable_run_from;
    state.on_fault = &log_text_messages_fault;
    if (registry.contains(vise::core::text_message_add_native_hash) ||
        registry.register_native(vise::core::text_message_add_native_hash,
                                 &vise::core::text_message_add_native, &state,
                                 vise::core::text_message_add_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

// --- Async spawn task tokens ----------------------------------------------
// An async spawn is bound to the current script program's task record.
// PED::_CREATE_PED_OUTFIT_VARIANT and OBJECT::CREATE_OBJECT_NO_OFFSET take that
// record's token in their last cell; without it the dispatcher cannot bind the
// task and the next heap scan crashes. The token is found the same way
// vise-menu finds it: the current program comes from the script thread in TLS,
// then its type-range table is scanned for the task type hash.
constexpr uint64_t kPedTaskTypeHash = 0x50C400F33D4A0D55ull;
constexpr uint64_t kObjectTaskTypeHash = 0x5A67CA801EB43EC7ull;
constexpr uint64_t kVehicleTaskTypeHash = 0xB160382E3F59FF92ull;

uintptr_t read_tls_block(int32_t slot) noexcept
{
    if (slot < 0 || slot >= 128)
        return 0u;
#if defined(_MSC_VER) && defined(_M_X64)
    const uintptr_t tls_array = static_cast<uintptr_t>(__readgsqword(0x58u));
    if (tls_array < 0x10000u)
        return 0u;
    uintptr_t block = 0u;
    if (!is_readable_addr(tls_array + static_cast<uintptr_t>(slot) * sizeof(uintptr_t),
                          sizeof(block)))
        return 0u;
    std::memcpy(&block,
                reinterpret_cast<const void*>(tls_array +
                                              static_cast<uintptr_t>(slot) * sizeof(uintptr_t)),
                sizeof(block));
    return block >= 0x10000u ? block : 0u;
#else
    return 0u;
#endif
}

uintptr_t program_via_tls_slot(int32_t slot) noexcept
{
    const uintptr_t block = read_tls_block(slot);
    if (block == 0u || !is_readable_addr(block + 0x1478u, sizeof(uintptr_t)))
        return 0u;
    uintptr_t ctx = 0u;
    std::memcpy(&ctx, reinterpret_cast<const void*>(block + 0x1478u), sizeof(ctx));
    if (ctx < 0x10000u || !is_readable_addr(ctx, 0x40u + 2u * sizeof(uintptr_t)))
        return 0u;
    uintptr_t vtbl = 0u;
    std::memcpy(&vtbl, reinterpret_cast<const void*>(ctx), sizeof(vtbl));
    const uintptr_t image_base = g_script_bridge.image_base;
    const uint32_t image_size = g_script_bridge.image_size;
    constexpr uintptr_t getter_end = 0x20u + sizeof(uintptr_t);
    if (image_base == 0u || image_size < getter_end || vtbl < image_base ||
        vtbl - image_base > image_size - getter_end ||
        !is_readable_addr(vtbl + 0x20u, sizeof(uintptr_t)))
        return 0u;
    uintptr_t get_program = 0u;
    std::memcpy(&get_program, reinterpret_cast<const void*>(vtbl + 0x20u),
                sizeof(get_program));
    if (!is_exec_in_image_bounds(get_program, image_base, image_size) ||
        !has_readable_script_frame_stack(ctx))
        return 0u;
    return reinterpret_cast<uintptr_t (*)(uintptr_t)>(get_program)(ctx);
}

struct TaskTokenCache {
    uintptr_t program = 0u;
    uintptr_t table = 0u;
    uint32_t range_count = 0u;
    uint32_t token = 0u;
};

uint32_t scan_script_task_token(uint64_t type_hash, TaskTokenCache& cache) noexcept
{
    // A settled "not a redirect" with a zeroed PE index is reopened here only.
    // Script-handler probes must not re-read the title on every tick, and a
    // found redirect slot is left alone.
    reconsider_zeroed_title_tls_index();
    // Foreign TLS blocks may be smaller than the script context offset.
    const uintptr_t program = program_via_tls_slot(title_tls_slot());

    uint32_t range_count = 0u;
    uintptr_t table = 0u;
    if (program < 0x10000u || program > UINTPTR_MAX - 0x150u ||
        !is_readable_addr(program + 0x144u, 12u))
        return 0u;
    std::memcpy(&range_count, reinterpret_cast<const void*>(program + 0x144u),
                sizeof(range_count));
    std::memcpy(&table, reinterpret_cast<const void*>(program + 0x148u), sizeof(table));
    if (range_count == 0u || range_count > 64u ||
        !is_readable_addr(table, static_cast<std::size_t>(range_count) * 24u))
        return 0u;
    if (program == cache.program && table == cache.table && range_count == cache.range_count)
        return cache.token;

    struct TypeRangeEntry {
        uintptr_t mod;
        uint64_t reserved;
        uint32_t base_token;
        uint32_t end_token;
    };
    static_assert(sizeof(TypeRangeEntry) == 24u);
    constexpr uint32_t kRecordStride = 136u;
    constexpr uint32_t kBatch = 64u;
    // One spawn scans a bounded number of blocks; a missing token refuses the
    // spawn instead of stalling the script thread.
    constexpr uint32_t kMaxBlocks = 8192u;
    uint32_t blocks = 0u;

    for (uint32_t i = 0u; i < range_count; ++i) {
        if (blocks >= kMaxBlocks)
            break;
        TypeRangeEntry entry{};
        std::memcpy(&entry,
                    reinterpret_cast<const void*>(table +
                                                  static_cast<uintptr_t>(i) * sizeof(entry)),
                    sizeof(entry));
        if (entry.mod < 0x10000u || entry.mod > UINTPTR_MAX - 0x30u ||
            entry.end_token <= entry.base_token ||
            (entry.end_token - entry.base_token) > 200000u ||
            !is_readable_addr(entry.mod + 0x30u, sizeof(uintptr_t)))
            continue;
        uintptr_t records = 0u;
        std::memcpy(&records, reinterpret_cast<const void*>(entry.mod + 0x30u),
                    sizeof(records));
        if (records < 0x10000u ||
            records > UINTPTR_MAX - static_cast<uintptr_t>(entry.end_token - entry.base_token) *
                                       kRecordStride)
            continue;
        for (uint32_t first = entry.base_token; first < entry.end_token;) {
            if (blocks >= kMaxBlocks)
                break;
            ++blocks;
            const uint32_t n = std::min<uint32_t>(kBatch, entry.end_token - first);
            const uintptr_t block =
                records + static_cast<uintptr_t>(first - entry.base_token) * kRecordStride;
            const std::size_t bytes = static_cast<std::size_t>(n) * kRecordStride;
            if (!is_readable_addr(block, bytes))
                break;
            for (uint32_t t = 0u; t < n; ++t) {
                uint64_t hash = 0u;
                std::memcpy(&hash,
                            reinterpret_cast<const void*>(block +
                                                          static_cast<uintptr_t>(t) *
                                                              kRecordStride + 0x10u),
                            sizeof(hash));
                if (hash == type_hash) {
                    cache = {program, table, range_count, first + t};
                    return cache.token;
                }
            }
            first += n;
        }
    }
    cache = {program, table, range_count, 0u};
    return 0u;
}

uint32_t find_script_task_token_impl(uint64_t type_hash, TaskTokenCache& cache) noexcept
{
    struct Lookup {
        uint64_t type_hash;
        TaskTokenCache& cache;
        uint32_t token = 0u;
    } lookup{type_hash, cache};
    const auto report = vise::core::invoke_guarded([](void* user) {
        auto& call = *static_cast<Lookup*>(user);
        call.token = scan_script_task_token(call.type_hash, call.cache);
    }, &lookup);
    if (report.faulted) {
        cache = {};
        return 0u;
    }
    return lookup.token;
}

uint32_t find_ped_task_token_impl() noexcept
{
    thread_local TaskTokenCache cache{};
    return find_script_task_token_impl(kPedTaskTypeHash, cache);
}

uint32_t find_object_task_token_impl() noexcept
{
    thread_local TaskTokenCache cache{};
    return find_script_task_token_impl(kObjectTaskTypeHash, cache);
}

uint32_t find_vehicle_task_token_impl() noexcept
{
    thread_local TaskTokenCache cache{};
    return find_script_task_token_impl(kVehicleTaskTypeHash, cache);
}

template <typename T>
bool read_ped_field(uintptr_t base, uintptr_t offset, T& out) noexcept
{
    if (base < 0x10000u || base > UINTPTR_MAX - offset - sizeof(T))
        return false;
    SIZE_T copied = 0u;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(base + offset),
                             &out, sizeof(T), &copied) && copied == sizeof(T);
}

uintptr_t ped_collector_via_tls_slot(int32_t slot) noexcept
{
    const auto block = read_tls_block(slot);
    if (block == 0u)
        return 0u;
    uintptr_t owner = 0u;
    uintptr_t thread = 0u;
    uint32_t index = 0u;
    uintptr_t state = 0u;
    const auto& bridge = g_script_bridge;
    constexpr uintptr_t states = 0x0ABC3B80u + 0xB8u;
    if (!read_ped_field(block, 0x1470u, owner) || owner < 0x10000u ||
        !read_ped_field(block, 0x1478u, thread) || !is_readable_addr(thread, 16u) ||
        !read_ped_field(block, 0x1458u, index) || index >= 1024u ||
        states + (index + 1u) * sizeof(state) > bridge.image_size ||
        !read_ped_field(bridge.image_base, states + index * sizeof(state), state) ||
        state < 0x10000u || !is_readable_addr(state, 0xA0u) ||
        !is_readable_addr(owner, 0x17D4u))
        return 0u;
    return owner;
}

uintptr_t ped_collector() noexcept
{
    static std::atomic<int32_t> cached_slot{-1};
    const int32_t hint = cached_slot.load(std::memory_order_relaxed);
    if (hint >= 0 && hint < 128) {
        if (const uintptr_t owner = ped_collector_via_tls_slot(hint); owner != 0u)
            return owner;
    }
    for (int32_t slot = 0; slot < 128; ++slot) {
        if (slot == hint)
            continue;
        if (const uintptr_t owner = ped_collector_via_tls_slot(slot); owner != 0u) {
            cached_slot.store(slot, std::memory_order_relaxed);
            return owner;
        }
    }
    return 0u;
}

bool ped_task_finished(uintptr_t owner, uint32_t handle) noexcept
{
    const auto index = (handle >> 4u) & 0xFFFFFFu;
    uintptr_t table = 0u;
    uint32_t count = 0u;
    uint32_t stride = 0u;
    uint64_t tagged = 0u;
    uint8_t status = 0u;
    return (handle & 0x8000000Fu) == 0x80000002u &&
           read_ped_field(owner, 0x1610u, table) &&
           read_ped_field(owner, 0x1618u, count) && index < count && count <= 65536u &&
           read_ped_field(owner, 0x161Cu, stride) && stride >= sizeof(tagged) && stride <= 4096u &&
           read_ped_field(table, index * stride, tagged) && (tagged >> 56u) != 0u &&
           read_ped_field(static_cast<uintptr_t>(tagged & 0x00FFFFFFFFFFFFFFull), 0x12u, status) &&
           status >= 5u;
}

// Direct copy when VirtualQuery says the page is readable. ReadProcessMemory can fail on an
// execute page the process itself can read, which is where a host parks its thunk. RPM covers
// a read that crosses a page. An address VirtualQuery rejects comes back false.
bool read_title_code(uintptr_t addr, void* out, std::size_t size) noexcept
{
    if (!out || size == 0u || addr < 0x10000u || addr > UINTPTR_MAX - size)
        return false;
    if (is_readable_addr(addr, size)) {
        std::memcpy(out, reinterpret_cast<const void*>(addr), size);
        return true;
    }
    SIZE_T copied = 0u;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(addr),
                             out, size, &copied) != FALSE &&
           copied == static_cast<SIZE_T>(size);
}

// >= 0 is the slot, kTitleTlsNotRedirect means the load is still the title's own mov,
// kTitleTlsUnread means the bytes (or the thunk they call) could not be read yet.
int32_t read_redirected_title_tls_slot() noexcept
{
    const uintptr_t at = g_title_tls_load_at.load(std::memory_order_acquire);
    if (at == 0u)
        return vise::core::kTitleTlsUnread;
    uint8_t load[vise::core::title_tls_load_size]{};
    if (!read_title_code(at, load, sizeof(load)))
        return vise::core::kTitleTlsUnread;
    uintptr_t thunk = 0u;
    if (vise::core::decode_title_tls_load(load, at, thunk) != 1)
        return vise::core::kTitleTlsNotRedirect;
    uint8_t code[vise::core::title_tls_thunk_size]{};
    // Null thunk bytes stay "unread". A thunk that sits before the image (VictoryBogdy
    // uses image_base - 0x10000) and is not mapped yet must not be cached as "no redirect",
    // or every later VISE::_CREATE_PED keeps the zeroed PE index and returns 0.
    const uint8_t* thunk_bytes = read_title_code(thunk, code, sizeof(code)) ? code : nullptr;
    return vise::core::classify_title_tls_load(load, at, thunk_bytes);
}

void remember_title_tls_slot(int32_t slot) noexcept
{
    if (slot < 0)
        return;
    const int32_t previous = g_title_load_slot.exchange(slot, std::memory_order_acq_rel);
    g_title_tls_load_settled.store(true, std::memory_order_release);
    if (previous == slot)
        return;
    char line[96];
    std::snprintf(line, sizeof(line),
                  "the host redirects the title's TLS loads: its thread block is TLS slot %d",
                  slot);
    log_runtime_message(VISE_LOG_INFO, line);
}

void reconsider_zeroed_title_tls_index() noexcept
{
    if (g_title_load_slot.load(std::memory_order_acquire) >= 0)
        return;
    if (!g_title_tls_load_settled.load(std::memory_order_acquire))
        return;
    if (title_pe_tls_index() != 0)
        return;
    g_title_tls_load_settled.store(false, std::memory_order_release);
}

// pin_task reads the collector owner after this load of the TLS array. Rewritten by the host, it names the slot of
// the title's block, which the task token lookup then reads instead of the PE index the host zeroed.
void note_title_tls_load(uint64_t pin_task) noexcept
{
    constexpr uint32_t owner_tls_load_offset = 0xDCu;
    if (pin_task > static_cast<uint64_t>(UINTPTR_MAX) - owner_tls_load_offset)
        return;
    const auto at = static_cast<uintptr_t>(pin_task) + owner_tls_load_offset;
    const uintptr_t previous_at = g_title_tls_load_at.exchange(at, std::memory_order_acq_rel);
    if (previous_at != at)
        g_title_tls_load_settled.store(false, std::memory_order_release);
    // A slot already learned from this load (or an earlier offer of the same pin) sticks.
    if (g_title_load_slot.load(std::memory_order_acquire) >= 0)
        return;
    const int32_t looked = read_redirected_title_tls_slot();
    if (looked >= 0) {
        remember_title_tls_slot(looked);
        return;
    }
    if (looked == vise::core::kTitleTlsNotRedirect)
        g_title_tls_load_settled.store(true, std::memory_order_release);
}

std::string offer_ped_spawn(const vise::core::LocatorResult& located,
                            uint64_t image_base,
                            uint32_t image_size,
                            vise::core::PedSpawnNative& state,
                            vise::core::NativeRegistry& registry)
{
    // These addresses are verified for 1.0.2.1 only; another build gets no
    // native rather than a call into whatever now sits at these RVAs.
    constexpr uint32_t create_ped_rva = 0x04BC8DC0u;   // PED::_CREATE_PED_OUTFIT
    constexpr uint32_t request_model_rva = 0x04461060u; // STREAMING::REQUEST_MODEL
    if (!located.ok)
        return located.error.empty() ? "task holder helpers did not match the verified build" : located.error;
    if (located.rva("pin_task") != 0x0381A110u ||
        located.rva("unpin_task") != 0x0205D410u || located.rva("release_handle") != 0x00C18C80u)
        return "task holder helpers did not match the verified build";
    const auto pin_task_rva = *located.rva("pin_task");
    const auto unpin_task = image_base + *located.rva("unpin_task");
    if (!is_exec_in_image_bounds(unpin_task, image_base, image_size) ||
        !is_exec_in_image_bounds(image_base + *located.rva("release_handle"), image_base, image_size))
        return "task release helper is not executable game code";
    const uint64_t create_ped = image_base + create_ped_rva;
    const uint64_t request_model = image_base + request_model_rva;
    const uint64_t pin_task = image_base + pin_task_rva;
    if (!is_exec_in_image_bounds(create_ped, image_base, image_size))
        return "PED::_CREATE_PED_OUTFIT is not executable game code";
    if (!is_exec_in_image_bounds(request_model, image_base, image_size))
        return "STREAMING::REQUEST_MODEL is not executable game code";
    if (!is_exec_in_image_bounds(pin_task, image_base, image_size))
        return "the task pin helper is not executable game code";
    note_title_tls_load(pin_task);

    state.game.create_ped = reinterpret_cast<void*>(create_ped);
    state.game.request_model = reinterpret_cast<void*>(request_model);
    state.collector = &ped_collector;
    state.finished = &ped_task_finished;
    state.unpin_task = reinterpret_cast<void (*)(void*, void*)>(unpin_task);
    state.pin_task = reinterpret_cast<void (*)(void*, void*)>(pin_task);
    state.natives = &registry;
    state.find_ped_task_token = &find_ped_task_token_impl;
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_ped_spawn_fault;
    state.interceptor = &g_spawn_interceptor;
    if (registry.contains(vise::core::ped_spawn_native_hash) ||
        registry.register_native(vise::core::ped_spawn_native_hash,
                                 &vise::core::ped_spawn_native, &state,
                                 vise::core::ped_spawn_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

std::string offer_object_spawn(const vise::core::LocatorResult& located,
                               uint64_t image_base,
                               uint32_t image_size,
                               vise::core::ObjectSpawnNative& state,
                               vise::core::NativeRegistry& registry)
{
    // These addresses are verified for 1.0.2.1 only; another build gets no
    // native rather than a call into whatever now sits at these RVAs.
    constexpr uint32_t create_object_rva = 0x04C129C0u; // OBJECT::CREATE_OBJECT_NO_OFFSET
    constexpr uint32_t request_model_rva = 0x04461060u; // STREAMING::REQUEST_MODEL
    if (!located.ok)
        return located.error.empty() ? "task holder helpers did not match the verified build" : located.error;
    if (located.rva("pin_task") != 0x0381A110u ||
        located.rva("unpin_task") != 0x0205D410u || located.rva("release_handle") != 0x00C18C80u)
        return "task holder helpers did not match the verified build";
    const auto pin_task_rva = *located.rva("pin_task");
    const auto unpin_task = image_base + *located.rva("unpin_task");
    if (!is_exec_in_image_bounds(unpin_task, image_base, image_size) ||
        !is_exec_in_image_bounds(image_base + *located.rva("release_handle"), image_base, image_size))
        return "task release helper is not executable game code";
    const uint64_t create_object = image_base + create_object_rva;
    const uint64_t request_model = image_base + request_model_rva;
    const uint64_t pin_task = image_base + pin_task_rva;
    if (!is_exec_in_image_bounds(create_object, image_base, image_size))
        return "OBJECT::CREATE_OBJECT_NO_OFFSET is not executable game code";
    if (!is_exec_in_image_bounds(request_model, image_base, image_size))
        return "STREAMING::REQUEST_MODEL is not executable game code";
    if (!is_exec_in_image_bounds(pin_task, image_base, image_size))
        return "the task pin helper is not executable game code";
    note_title_tls_load(pin_task);

    state.game.create_object = reinterpret_cast<void*>(create_object);
    state.game.request_model = reinterpret_cast<void*>(request_model);
    state.collector = &ped_collector;
    state.finished = &ped_task_finished;
    state.unpin_task = reinterpret_cast<void (*)(void*, void*)>(unpin_task);
    state.pin_task = reinterpret_cast<void (*)(void*, void*)>(pin_task);
    state.natives = &registry;
    state.find_object_task_token = &find_object_task_token_impl;
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_object_spawn_fault;
    if (registry.contains(vise::core::object_spawn_native_hash) ||
        registry.register_native(vise::core::object_spawn_native_hash,
                                 &vise::core::object_spawn_native, &state,
                                 vise::core::object_spawn_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

std::string offer_item_give(const vise::core::LocatorResult& located,
                            uint64_t image_base,
                            uint32_t image_size,
                            vise::core::ItemGiveNative& state,
                            vise::core::NativeRegistry& registry)
{
    // The task holder helpers are verified for 1.0.2.1 only; another build
    // gets no native rather than a call into whatever now sits at these RVAs.
    if (!located.ok)
        return located.error.empty() ? "task holder helpers did not match the verified build" : located.error;
    if (located.rva("pin_task") != 0x0381A110u ||
        located.rva("unpin_task") != 0x0205D410u || located.rva("release_handle") != 0x00C18C80u)
        return "task holder helpers did not match the verified build";
    const uint64_t pin_task = image_base + *located.rva("pin_task");
    const uint64_t unpin_task = image_base + *located.rva("unpin_task");
    if (!is_exec_in_image_bounds(unpin_task, image_base, image_size) ||
        !is_exec_in_image_bounds(image_base + *located.rva("release_handle"), image_base, image_size))
        return "task release helper is not executable game code";
    if (!is_exec_in_image_bounds(pin_task, image_base, image_size))
        return "the task pin helper is not executable game code";
    note_title_tls_load(pin_task);

    state.collector = &ped_collector;
    state.finished = &ped_task_finished;
    state.unpin_task = reinterpret_cast<void (*)(void*, void*)>(unpin_task);
    state.pin_task = reinterpret_cast<void (*)(void*, void*)>(pin_task);
    state.natives = &registry;
    state.find_vehicle_task_token = &find_vehicle_task_token_impl;
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_item_give_fault;
    if (registry.contains(vise::core::item_give_native_hash) ||
        registry.register_native(vise::core::item_give_native_hash,
                                 &vise::core::item_give_native, &state,
                                 vise::core::item_give_native_name) != VISE_OK) {
        state.natives = nullptr;
        return "it could not be registered";
    }
    return {};
}

vise_status_t live_gta6_native_trampoline(void* user,
                                          vise::core::NativeCallContext& ctx) noexcept
{
    const auto handler = reinterpret_cast<Gta6NativeHandlerFn>(user);
    if (!handler)
        return VISE_ERR_INTERNAL;
    if (!has_valid_title_thread_tls())
        return VISE_ERR_UNAVAILABLE;

    // 32-byte alignment satisfies AVX2 vmovaps/vmovups instructions emitted by GTA VI 1.0.2.1
    // native handlers. Some struct-returning natives (e.g. OBJECT::_COMPUTE_OBJECT_PATH_POINT
    // 0xFCE6DF4CC56FA9C8) write up to 80 bytes (10 qwords) via AVX2 vmovups ymm into
    // Gta6NativeCallCtx::result; a 128-byte (16-qword) zeroed scratch buffer prevents any
    // stack overflow while preserving ABI 1.1's 4-qword return copy into ctx.returns.
    constexpr std::size_t kGta6ResultScratchQwords = 16u;
    static_assert(kGta6ResultScratchQwords * sizeof(uint64_t) >= 128u);
    static_assert(kGta6ResultScratchQwords >= vise::core::NativeCallContext::max_native_returns);

    alignas(32) uint64_t args_buf[vise::core::NativeCallContext::max_native_args]{};
    alignas(32) uint64_t res_buf[kGta6ResultScratchQwords]{};

    const uint32_t count =
        ctx.arg_count <= vise::core::NativeCallContext::max_native_args
            ? ctx.arg_count
            : static_cast<uint32_t>(vise::core::NativeCallContext::max_native_args);
    for (uint32_t i = 0u; i < count; ++i)
        args_buf[i] = ctx.args[i];

    Gta6NativeCallCtx native_ctx{
        args_buf,
        res_buf,
        static_cast<int32_t>(count),
        0,
    };
    LiveNativeInvokeContext invoke_ctx{handler, &native_ctx};
    const auto report = vise::core::invoke_guarded(invoke_gta6_native_thunk, &invoke_ctx);
    if (report.faulted) {
        log_runtime_fault("live native trampoline faulted", user, report);
        return VISE_ERR_INTERNAL;
    }

    ctx.return_count = static_cast<uint32_t>(vise::core::NativeCallContext::max_native_returns);
    for (uint32_t i = 0u; i < ctx.return_count; ++i)
        ctx.returns[i] = res_buf[i];
    if (g_tracer.is_enabled()) {
        vise_native_trace_event_v1 event{};
        event.hash = traced_hash(user);
        event.source = VISE_NATIVE_TRACE_VISE_MOD;
        event.arg_count = count;
        std::copy_n(ctx.args.begin(), 4, event.args);
        event.result = res_buf[0];
        if (event.hash)
            g_tracer.record_event(event);
    }
    return VISE_OK;
}

constexpr uint64_t kScriptPedTaskTypeHash     = 0x50C400F33D4A0D55ULL;
constexpr uint64_t kScriptObjectTaskTypeHash  = 0x5A67CA801EB43EC7ULL;
constexpr uint64_t kScriptVehicleTaskTypeHash = 0xB160382E3F59FF92ULL;

constexpr uint8_t kScriptTaskFlagPed     = 0x01u;
constexpr uint8_t kScriptTaskFlagObject  = 0x02u;
constexpr uint8_t kScriptTaskFlagVehicle = 0x04u;
constexpr uint8_t kScriptTaskFlagAll     = kScriptTaskFlagPed | kScriptTaskFlagObject | kScriptTaskFlagVehicle;

constexpr uintptr_t kMaxUserAddress = 0x00007FFFFFFEFFFFull;
constexpr DWORD kReadProtectMask =
    PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
    PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

bool is_readable_addr(uintptr_t addr, std::size_t bytes) noexcept
{
    if (addr < 0x10000u || addr > kMaxUserAddress || bytes == 0u)
        return false;
    if (addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
        (addr + bytes) > (kMaxUserAddress + 1u))
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kReadProtectMask) == 0u)
        return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + bytes) <= region_end;
}

bool has_readable_script_frame_stack(uintptr_t thread) noexcept
{
    // GetProgram walks backward from m_pCurrentFrame to m_pFrameStackBase.
    // The title advances scrCodeFrame by 0x38 at 0x03DE1FE9.
    constexpr uintptr_t frame_stride = 0x38u;
    constexpr uintptr_t max_frame_stack_span = 64u * 0x1000u;
    uintptr_t frame_base = 0u;
    uintptr_t cur_frame = 0u;
    std::memcpy(&frame_base, reinterpret_cast<const void*>(thread + 0x40u), sizeof(frame_base));
    std::memcpy(&cur_frame, reinterpret_cast<const void*>(thread + 0x48u), sizeof(cur_frame));
    if (cur_frame < frame_base)
        return false;
    const uintptr_t span = cur_frame - frame_base;
    return frame_base % alignof(uintptr_t) == 0u &&
           span <= max_frame_stack_span && span % frame_stride == 0u &&
           is_readable_addr(frame_base, span + frame_stride);
}

// How far memory can be read from `address` on, `max` at most: the committed,
// readable pages of the allocation `address` is in, up to the first gap. The
// script heap is one such run; what the game maps after it is not searched.
std::size_t readable_run_from(uint64_t address, std::size_t max) noexcept
{
    if (address < 0x10000u || address > kMaxUserAddress)
        return 0u;
    uint64_t at = address;
    const uint64_t end = address + std::min<uint64_t>(max, kMaxUserAddress + 1u - address);
    const void* allocation = nullptr;
    while (at < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(at)), &mbi,
                          sizeof(mbi)))
            break;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
            (mbi.Protect & kReadProtectMask) == 0u)
            break;
        if (!allocation)
            allocation = mbi.AllocationBase;
        else if (mbi.AllocationBase != allocation)
            break;
        const uint64_t region_end =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
        if (region_end <= at)
            break;
        at = region_end;
    }
    return static_cast<std::size_t>(std::min(at, end) - address);
}

bool is_readable_addr_cached_locked(uintptr_t addr, std::size_t bytes) noexcept
{
    if (addr < 0x10000u || addr > kMaxUserAddress || bytes == 0u ||
        addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
        (addr + bytes) > (kMaxUserAddress + 1u)) {
        return false;
    }
    const uintptr_t end = addr + bytes;
    for (const auto& entry : g_script_bridge.region_cache) {
        if (addr >= entry.base && end <= entry.end)
            return true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kReadProtectMask) == 0u) {
        return false;
    }
    const uintptr_t region_base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t region_end = region_base + mbi.RegionSize;
    if (end > region_end)
        return false;
    g_script_bridge.region_cache[g_script_bridge.region_cache_cursor] =
        ScriptReadableRegionEntry{region_base, region_end};
    g_script_bridge.region_cache_cursor =
        (g_script_bridge.region_cache_cursor + 1u) % g_script_bridge.region_cache.size();
    return true;
}

bool has_readable_script_frame_stack_cached_locked(uintptr_t thread) noexcept
{
    constexpr uintptr_t frame_stride = 0x38u;
    constexpr uintptr_t max_frame_stack_span = 64u * 0x1000u;
    uintptr_t frame_base = 0u;
    uintptr_t cur_frame = 0u;
    std::memcpy(&frame_base, reinterpret_cast<const void*>(thread + 0x40u), sizeof(frame_base));
    std::memcpy(&cur_frame, reinterpret_cast<const void*>(thread + 0x48u), sizeof(cur_frame));
    if (cur_frame < frame_base)
        return false;
    const uintptr_t span = cur_frame - frame_base;
    return frame_base % alignof(uintptr_t) == 0u &&
           span <= max_frame_stack_span && span % frame_stride == 0u &&
           is_readable_addr_cached_locked(frame_base, span + frame_stride);
}

bool is_exec_in_image_bounds(uintptr_t addr, uint64_t img_base, uint32_t img_size) noexcept
{
    if (img_base == 0u || img_size == 0u || addr < img_base || addr >= img_base + img_size)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0u &&
           (mbi.Protect & kExecMask) != 0u;
}

struct SpawnInterceptHooks {
    static constexpr std::array<uint8_t, 11> outfit_prologue{
        0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x70, 0x83, 0x79, 0x10, 0x00,
    };
    static constexpr std::array<uint8_t, 15> variant_prologue{
        0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x88,
        0x00, 0x00, 0x00, 0x83, 0x79, 0x10, 0x00,
    };
    static constexpr std::array<uint8_t, 21> submit_prologue{
        0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC,
        0x68, 0x08, 0x00, 0x00, 0xC5, 0x78, 0x29, 0xBC,
        0x24, 0x50, 0x08, 0x00, 0x00,
    };

    void* outfit_target = nullptr;
    void* variant_target = nullptr;
    void* submit_target = nullptr;
    PedSpawnInterceptHook* outfit = nullptr;
    PedSpawnInterceptHook* variant = nullptr;
    VehicleSpawnInterceptHook* submit = nullptr;

    void locate(uint64_t image_base, uint32_t image_size, uintptr_t submit_addr) noexcept
    {
        const auto verified = [=](uintptr_t address, std::span<const uint8_t> prologue) -> void* {
            if (!is_exec_in_image_bounds(address, image_base, image_size) ||
                prologue.size() > image_base + image_size - address ||
                !is_readable_addr(address, prologue.size()))
                return nullptr;
            auto* const code = reinterpret_cast<void*>(address);
            return std::memcmp(code, prologue.data(), prologue.size()) == 0 ? code : nullptr;
        };
        outfit_target = verified(image_base + 0x04BC8DC0u, outfit_prologue);
        variant_target = verified(image_base + 0x04BC8CF0u, variant_prologue);
        submit_target = verified(submit_addr, submit_prologue);
        g_spawn_interceptor.set_game_hook_installer(&SpawnInterceptHooks::install, this);
    }

    static PedSpawnInterceptHook* install_ped(void* target, const char* label,
                                             std::span<const uint8_t> prologue,
                                             std::size_t move_len) noexcept
    {
        if (!target)
            return nullptr;
        auto state = std::unique_ptr<PedSpawnInterceptHook>(
            new (std::nothrow) PedSpawnInterceptHook());
        if (state) {
            state->label = label;
            if (state->hook.install(target, reinterpret_cast<void*>(&ped_spawn_intercept_detour),
                                    state.get(), prologue, move_len, nullptr, &state->original))
                return state.release();
        }
        return nullptr;
    }

    static void install(void* user) noexcept
    {
        auto& self = *static_cast<SpawnInterceptHooks*>(user);
        self.outfit = install_ped(
            self.outfit_target, "PED::_CREATE_PED_OUTFIT", outfit_prologue, 7u);
        self.variant = install_ped(
            self.variant_target, "PED::_CREATE_PED_OUTFIT_VARIANT", variant_prologue, 11u);
        if (self.submit_target) {
            auto state = std::unique_ptr<VehicleSpawnInterceptHook>(
                new (std::nothrow) VehicleSpawnInterceptHook());
            if (state) {
                auto* const previous = g_vehicle_spawn_hook.exchange(
                    state.get(), std::memory_order_acq_rel);
                // The first four pushes occupy exactly five bytes. Patch that word
                // atomically while the title may already be submitting vehicles.
                if (state->hook.install(
                        self.submit_target, reinterpret_cast<void*>(&vehicle_spawn_intercept_detour),
                        submit_prologue, 5u, std::nullopt, nullptr, &state->original)) {
                    self.submit = state.release();
                } else {
                    g_vehicle_spawn_hook.store(previous, std::memory_order_release);
                }
            }
        }
        g_spawn_interceptor.set_game_hooks_active(self.outfit || self.variant, self.submit != nullptr);
        log_runtime_message(self.outfit ? VISE_LOG_INFO : VISE_LOG_WARN,
            self.outfit ? "spawn intercept: outfit hook installed"
                        : "spawn intercept: outfit hook unavailable");
        log_runtime_message(self.variant ? VISE_LOG_INFO : VISE_LOG_WARN,
            self.variant ? "spawn intercept: variant hook installed"
                         : "spawn intercept: variant hook unavailable");
        log_runtime_message(self.submit ? VISE_LOG_INFO : VISE_LOG_WARN,
            self.submit ? "spawn intercept: vehicle submit hook installed"
                        : "spawn intercept: vehicle submit hook unavailable");
    }

    ~SpawnInterceptHooks() noexcept
    {
        g_spawn_interceptor.set_game_hook_installer(nullptr, nullptr);
        for (auto* const ped : {outfit, variant}) {
            if (ped) {
                ped->disabled.store(true, std::memory_order_release);
                (void)ped->hook.uninstall();
            }
        }
        if (submit) {
            submit->disabled.store(true, std::memory_order_release);
            (void)submit->hook.uninstall();
        }
        g_spawn_interceptor.set_game_hooks_active(false, false);
    }
};

using PoseFkFn = void (*)(void* state, float* frame, const vise::ChannelRecord* records);
using PedFromHandleFn = void* (*)(const uint64_t* handle_16b);
using PedSkeletonOfFn = void* (*)(void* ped);

struct AnimPoseHookState {
    vise::core::JumpHook hook;
    std::atomic<void*> original{nullptr};
    std::atomic<bool> disabled{false};
    std::atomic<bool> has_overrides{false};
    vise::AnimPoseManager manager{};
};

// Never freed after hook installation so any FK worker exiting the detour stays valid.
std::atomic<AnimPoseHookState*> g_anim_pose_hook{nullptr};

struct PoseFkApplyCtx {
    AnimPoseHookState* bridge = nullptr;
    void* state = nullptr;
    float* frame = nullptr;
    const vise::ChannelRecord* records = nullptr;
};

void pose_fk_apply_thunk(void* raw)
{
    auto& ctx = *static_cast<PoseFkApplyCtx*>(raw);
    if (ctx.bridge == nullptr || ctx.state == nullptr || ctx.frame == nullptr || ctx.records == nullptr)
        return;
    const auto state_addr = reinterpret_cast<uint64_t>(ctx.state);
    if (!ctx.bridge->manager.acquire().contains_ped(state_addr))
        return;

    // +0x14 group count, then an inline array of group pointers at +0x18.
    // group+0x6C is a u16 bone count. A cutscene, streamed, or non-human
    // skeleton that does not match this layout must miss. Channel indices
    // must not invent a write window of their own.
    constexpr std::size_t kGroupCountOffset = 0x14u;
    constexpr std::size_t kGroupArrayOffset = 0x18u;
    constexpr std::size_t kGroupBoneCountOffset = 0x6Cu;
    constexpr uint32_t kMaxGroups = 64u;
    constexpr std::size_t kMaxBones = 4096u;
    const auto state_bytes = reinterpret_cast<uintptr_t>(ctx.state);
    if (!is_readable_addr(state_bytes + kGroupCountOffset, sizeof(uint32_t)))
        return;
    uint32_t group_count = 0u;
    std::memcpy(&group_count, reinterpret_cast<const uint8_t*>(ctx.state) + kGroupCountOffset,
                sizeof(group_count));
    if (group_count == 0u || group_count > kMaxGroups)
        return;
    const std::size_t group_bytes = static_cast<std::size_t>(group_count) * sizeof(uintptr_t);
    if (!is_readable_addr(state_bytes + kGroupArrayOffset, group_bytes))
        return;

    std::size_t bone_count = 0u;
    const auto* group_ptrs = reinterpret_cast<const uintptr_t*>(
        reinterpret_cast<const uint8_t*>(ctx.state) + kGroupArrayOffset);
    for (uint32_t g = 0u; g < group_count; ++g) {
        const uintptr_t group = group_ptrs[g];
        if (!is_readable_addr(group, kGroupBoneCountOffset + sizeof(uint16_t)))
            return;
        uint16_t count = 0u;
        std::memcpy(&count, reinterpret_cast<const uint8_t*>(group) + kGroupBoneCountOffset,
                    sizeof(count));
        if (count > kMaxBones || bone_count > kMaxBones - count)
            return;
        bone_count += count;
    }
    if (bone_count == 0u)
        return;
    const std::size_t record_bytes = bone_count * sizeof(vise::ChannelRecord);
    if (!is_readable_addr(reinterpret_cast<uintptr_t>(ctx.records), record_bytes))
        return;

    const std::size_t readable_bytes = readable_run_from(
        reinterpret_cast<uint64_t>(ctx.frame), vise::kPoseMaxFrameFloats * sizeof(float));
    const std::size_t readable_floats = readable_bytes / sizeof(float);
    const std::size_t frame_floats =
        vise::pose_fk_frame_span(ctx.records, bone_count, readable_floats);
    if (frame_floats == 0u)
        return;

    (void)ctx.bridge->manager.apply_to_frame(ctx.frame, frame_floats, ctx.records, bone_count,
                                             state_addr, /*skip_shared_standin=*/true);
}

void pose_fk_detour(void* state, float* frame, const vise::ChannelRecord* records)
{
    auto* const bridge = g_anim_pose_hook.load(std::memory_order_acquire);
    if (!bridge)
        return;
    auto* const original = reinterpret_cast<PoseFkFn>(bridge->original.load(std::memory_order_acquire));
    if (!original)
        return;
    if (!bridge->disabled.load(std::memory_order_acquire) &&
        bridge->has_overrides.load(std::memory_order_acquire) &&
        state != nullptr && frame != nullptr && records != nullptr) {
        PoseFkApplyCtx ctx{bridge, state, frame, records};
        const auto fault = vise::core::invoke_guarded(&pose_fk_apply_thunk, &ctx);
        if (fault.faulted) {
            bridge->disabled.store(true, std::memory_order_release);
            log_runtime_fault("anim pose FK detour faulted; disabled: ", state, fault);
        }
    }
    original(state, frame, records);
}

struct AnimPoseBridge {
    static constexpr uint32_t kPedSkeletonOfRva = 0x04E258A0u;
    static constexpr uint32_t kPedFromHandleRva = 0x0526E340u;
    static constexpr std::array<uint8_t, 16> kPedSkeletonPrologue = {
        0x56u, 0x48u, 0x83u, 0xECu, 0x20u, 0x48u, 0x89u, 0xCEu,
        0xE8u, 0x43u, 0x00u, 0x00u, 0x00u, 0x48u, 0x85u, 0xC0u,
    };

    struct PedResolveCtx {
        PedFromHandleFn ped_from_handle = nullptr;
        PedSkeletonOfFn ped_skeleton_of = nullptr;
        uint64_t ped_id = 0u;
        uint64_t out_state = 0u;
    };

    static void resolve_pose_state_thunk(void* raw)
    {
        auto& ctx = *static_cast<PedResolveCtx*>(raw);
        void* ped_ptr = nullptr;
        if (ctx.ped_from_handle) {
            const uint64_t handle[2] = {ctx.ped_id, 0u};
            ped_ptr = ctx.ped_from_handle(handle);
        }
        if (!ped_ptr && ctx.ped_id >= 0x100000000ULL &&
            is_readable_addr(static_cast<uintptr_t>(ctx.ped_id), 0x100u)) {
            ped_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(ctx.ped_id));
        }
        if (!ped_ptr || !ctx.ped_skeleton_of)
            return;
        void* const state = ctx.ped_skeleton_of(ped_ptr);
        if (state && is_readable_addr(reinterpret_cast<uintptr_t>(state), 0x200u))
            ctx.out_state = reinterpret_cast<uint64_t>(state);
    }

    struct OwnerPedEntry {
        uint64_t owner = 0u;
        uint64_t ped_key = 0u;
        uint64_t state_addr = 0u;
        float weight = 1.0f;
        vise::PoseBlend blend = vise::PoseBlend::replace;
        int64_t ttl_ms = 0;
        std::vector<vise::BoneOverride> bones;
    };

    void* fk_target = nullptr;
    PedFromHandleFn ped_from_handle = nullptr;
    PedSkeletonOfFn ped_skeleton_of = nullptr;
    AnimPoseHookState* hook_state = nullptr;
    std::mutex mutex{};
    std::vector<OwnerPedEntry> entries{};
    vise_anim_pose_api_v1 api_table{};

    AnimPoseBridge() noexcept
    {
        api_table.size = static_cast<uint32_t>(sizeof(vise_anim_pose_api_v1));
        api_table.reserved = 0u;
        api_table.ctx = this;
        api_table.set_override = &AnimPoseBridge::c_set_override;
        api_table.clear_ped = &AnimPoseBridge::c_clear_ped;
        api_table.clear_owner = &AnimPoseBridge::c_clear_owner;
        api_table.is_hook_active = &AnimPoseBridge::c_is_hook_active;
    }

    void locate(uint64_t image_base, uint32_t image_size) noexcept
    {
        const auto verified = [=](uintptr_t address, std::span<const uint8_t> prologue) -> void* {
            if (!is_exec_in_image_bounds(address, image_base, image_size) ||
                prologue.size() > image_base + image_size - address ||
                !is_readable_addr(address, prologue.size())) {
                return nullptr;
            }
            auto* const code = reinterpret_cast<void*>(address);
            return std::memcmp(code, prologue.data(), prologue.size()) == 0 ? code : nullptr;
        };
        fk_target = verified(image_base + vise::kPoseFkRva,
                             std::span<const uint8_t>(vise::kPoseFkPrologue, vise::kPoseFkPrologueSize));
        ped_from_handle = reinterpret_cast<PedFromHandleFn>(
            verified(image_base + kPedFromHandleRva, vise::core::clothing_ped_from_handle_prologue_1_0_2_1));
        ped_skeleton_of = reinterpret_cast<PedSkeletonOfFn>(
            verified(image_base + kPedSkeletonOfRva, kPedSkeletonPrologue));
    }

    [[nodiscard]] bool ready() const noexcept
    {
        return fk_target != nullptr && ped_from_handle != nullptr && ped_skeleton_of != nullptr;
    }

    [[nodiscard]] bool ensure_installed_locked() noexcept
    {
        if (hook_state != nullptr)
            return !hook_state->disabled.load(std::memory_order_acquire);
        if (!ready())
            return false;
        auto state = std::unique_ptr<AnimPoseHookState>(new (std::nothrow) AnimPoseHookState());
        if (!state)
            return false;
        auto* const prev = g_anim_pose_hook.exchange(state.get(), std::memory_order_acq_rel);
        std::string err;
        // First 6 bytes of 0x04DA5740 are push r15; push r14; push r13 (position-independent).
        if (!state->hook.install(
                fk_target, reinterpret_cast<void*>(&pose_fk_detour),
                std::span<const uint8_t>(vise::kPoseFkPrologue, vise::kPoseFkPrologueSize),
                6u, std::nullopt, &err, &state->original)) {
            g_anim_pose_hook.store(prev, std::memory_order_release);
            log_runtime_message(VISE_LOG_WARN,
                                std::string("anim pose FK hook install failed: ") + err);
            return false;
        }
        hook_state = state.release();
        log_runtime_info("anim pose FK hook installed at 0x04DA5740");
        return true;
    }

    void sync_has_overrides_locked() noexcept
    {
        if (hook_state) {
            hook_state->has_overrides.store(!entries.empty(), std::memory_order_release);
        }
    }

    static vise_status_t VISE_CALL c_set_override(void* ctx, uint64_t ped, uint64_t owner_tag,
                                                  const vise_anim_pose_override_v1* ov) noexcept
    {
        if (!ctx || !ov || ped == 0u || owner_tag == 0u)
            return VISE_ERR_INVALID_ARG;
        constexpr uint32_t kKnownPoseFlags =
            VISE_ANIM_POSE_WRITE_ROTATION | VISE_ANIM_POSE_WRITE_TRANSLATION |
            VISE_ANIM_POSE_WRITE_SCALE | VISE_ANIM_POSE_ADDITIVE;
        if ((ov->flags & ~kKnownPoseFlags) != 0u)
            return VISE_ERR_INVALID_ARG;
        constexpr uint32_t kLegacyOverrideSize =
            static_cast<uint32_t>(offsetof(vise_anim_pose_override_v1, scale_x));
#if UINTPTR_MAX == UINT64_MAX
        static_assert(offsetof(vise_anim_pose_override_v1, scale_x) == 56u,
                      "legacy pose override ends at scale_x");
        static_assert(sizeof(vise_anim_pose_override_v1) == 72u, "pose override with scale is 72 bytes");
#endif
        const bool wants_scale = (ov->flags & VISE_ANIM_POSE_WRITE_SCALE) != 0u;
        const uint32_t min_size = wants_scale
                                      ? static_cast<uint32_t>(sizeof(vise_anim_pose_override_v1))
                                      : kLegacyOverrideSize;
        if (ov->size < min_size)
            return VISE_ERR_INVALID_ARG;
        if (wants_scale &&
            (!std::isfinite(ov->scale_x) || !std::isfinite(ov->scale_y) || !std::isfinite(ov->scale_z)))
            return VISE_ERR_INVALID_ARG;
        auto& self = *static_cast<AnimPoseBridge*>(ctx);
        std::lock_guard<std::mutex> lock(self.mutex);
        if (!self.ensure_installed_locked())
            return VISE_ERR_UNAVAILABLE;

        PedResolveCtx rctx{self.ped_from_handle, self.ped_skeleton_of, ped, 0u};
        const auto fault = vise::core::invoke_guarded(&resolve_pose_state_thunk, &rctx);
        if (fault.faulted || rctx.out_state == 0u)
            return VISE_ERR_NOT_FOUND;

        vise::BoneOverride bone{};
        bone.bone = ov->bone;
        bone.write_rotation = (ov->flags & VISE_ANIM_POSE_WRITE_ROTATION) != 0u;
        bone.write_translation = (ov->flags & VISE_ANIM_POSE_WRITE_TRANSLATION) != 0u;
        bone.write_scale = wants_scale;
        bone.rotation = {ov->rot_x, ov->rot_y, ov->rot_z, ov->rot_w};
        bone.translation = {ov->pos_x, ov->pos_y, ov->pos_z};
        if (wants_scale)
            bone.scale = {ov->scale_x, ov->scale_y, ov->scale_z};

        OwnerPedEntry* target_entry = nullptr;
        for (auto& e : self.entries) {
            if (e.owner == owner_tag && (e.ped_key == ped || e.state_addr == rctx.out_state)) {
                e.ped_key = ped;
                e.state_addr = rctx.out_state;
                target_entry = &e;
                break;
            }
        }
        if (!target_entry) {
            self.entries.push_back(OwnerPedEntry{owner_tag, ped, rctx.out_state, ov->weight,
                                                 (ov->flags & VISE_ANIM_POSE_ADDITIVE) != 0u
                                                     ? vise::PoseBlend::additive
                                                     : vise::PoseBlend::replace,
                                                 ov->ttl_ms, {}});
            target_entry = &self.entries.back();
        } else {
            target_entry->weight = ov->weight;
            target_entry->blend = (ov->flags & VISE_ANIM_POSE_ADDITIVE) != 0u
                                      ? vise::PoseBlend::additive
                                      : vise::PoseBlend::replace;
            target_entry->ttl_ms = ov->ttl_ms;
        }
        bool updated = false;
        for (auto& b : target_entry->bones) {
            if (b.bone == bone.bone) {
                b = bone;
                updated = true;
                break;
            }
        }
        if (!updated)
            target_entry->bones.push_back(bone);

        vise::PoseOverrideDesc desc{};
        desc.ped = target_entry->state_addr;
        desc.owner = owner_tag;
        desc.weight = target_entry->weight;
        desc.blend = target_entry->blend;
        desc.mask = vise::PoseMask::full;
        desc.ttl_ms = target_entry->ttl_ms;
        desc.bones = target_entry->bones.data();
        desc.bone_count = target_entry->bones.size();
        const auto st = self.hook_state->manager.set_override(desc);
        if (st != vise::PoseStatus::ok)
            return VISE_ERR_INVALID_ARG;
        self.sync_has_overrides_locked();
        return VISE_OK;
    }

    static vise_status_t VISE_CALL c_clear_ped(void* ctx, uint64_t ped) noexcept
    {
        if (!ctx || ped == 0u)
            return VISE_ERR_INVALID_ARG;
        auto& self = *static_cast<AnimPoseBridge*>(ctx);
        std::lock_guard<std::mutex> lock(self.mutex);
        uint64_t state_addr = 0u;
        if (self.ready()) {
            PedResolveCtx rctx{self.ped_from_handle, self.ped_skeleton_of, ped, 0u};
            const auto fault = vise::core::invoke_guarded(&resolve_pose_state_thunk, &rctx);
            if (!fault.faulted)
                state_addr = rctx.out_state;
        }
        for (auto it = self.entries.begin(); it != self.entries.end();) {
            if (it->ped_key == ped || (state_addr != 0u && it->state_addr == state_addr)) {
                if (self.hook_state)
                    (void)self.hook_state->manager.clear_ped(it->state_addr);
                it = self.entries.erase(it);
            } else {
                ++it;
            }
        }
        if (self.hook_state && state_addr != 0u)
            (void)self.hook_state->manager.clear_ped(state_addr);
        self.sync_has_overrides_locked();
        return VISE_OK;
    }

    static vise_status_t VISE_CALL c_clear_owner(void* ctx, uint64_t owner_tag) noexcept
    {
        if (!ctx || owner_tag == 0u)
            return VISE_ERR_INVALID_ARG;
        auto& self = *static_cast<AnimPoseBridge*>(ctx);
        std::lock_guard<std::mutex> lock(self.mutex);
        for (auto it = self.entries.begin(); it != self.entries.end();) {
            if (it->owner == owner_tag)
                it = self.entries.erase(it);
            else
                ++it;
        }
        if (self.hook_state)
            (void)self.hook_state->manager.clear_owner(owner_tag);
        self.sync_has_overrides_locked();
        return VISE_OK;
    }

    static int32_t VISE_CALL c_is_hook_active(void* ctx) noexcept
    {
        if (!ctx)
            return 0;
        const auto& self = *static_cast<const AnimPoseBridge*>(ctx);
        if (!self.ready())
            return 0;
        if (self.hook_state && self.hook_state->disabled.load(std::memory_order_acquire))
            return 0;
        return 1;
    }

    const vise_anim_pose_api_v1* api() const noexcept { return &api_table; }

    ~AnimPoseBridge() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        entries.clear();
        if (hook_state) {
            hook_state->has_overrides.store(false, std::memory_order_release);
            hook_state->disabled.store(true, std::memory_order_release);
            (void)hook_state->hook.uninstall();
        }
    }
};

// Never freed after either hook goes live, so a game thread still inside a
// detour keeps a valid state after uninstall.
struct ShopCatalogHookState {
    vise::core::JumpHook create_hook;
    vise::core::JumpHook blocked_hook;
    vise::core::JumpHook cost_hook;
    std::atomic<void*> create_original{nullptr};
    std::atomic<void*> blocked_original{nullptr};
    std::atomic<void*> cost_original{nullptr};
    std::atomic<bool> disabled{false};
    vise::core::ShopCatalogManager* manager = nullptr;
    uint64_t image_base = 0u;
};

std::atomic<ShopCatalogHookState*> g_shop_catalog_hook{nullptr};

// Handler ABI at 0x03E8C990 is struct(48B),u64,u8,u64,i32,i32 -> i32 and it
// calls this impl. MSVC passes the 48-byte filter by pointer. The other five
// slots are forwarded whole so the original keeps every bit the handler wrote.
using ShopCreateCollectionFn = int32_t (*)(const void* filter48,
                                           uint64_t arg1,
                                           uint64_t arg2,
                                           uint64_t arg3,
                                           uint64_t arg4,
                                           uint64_t arg5);

// Nine flag bytes (qword + trailing byte) pack into bits 0..8. Weights match
// the fill helper at 0x03E9F480: +1, +2, +4, +8, +0x10, +0x20, +0x40, +0x80, +0x100.
uint32_t shop_filter_mask_from_flags(uint64_t flags8, uint64_t flag9) noexcept
{
    uint8_t bytes[8]{};
    std::memcpy(bytes, &flags8, sizeof(bytes));
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (bytes[i] != 0u)
            mask |= (1u << i);
    }
    if (static_cast<uint8_t>(flag9) != 0u)
        mask |= 0x100u;
    return mask;
}

void* shop_pool_base(uint64_t image_base) noexcept
{
    if (image_base == 0u)
        return nullptr;
    const uint64_t pool = image_base + vise::core::kItemDbCollectionPoolRva;
    constexpr uint64_t kPoolBytes = static_cast<uint64_t>(vise::core::kItemDbCollectionSlotCount) *
                                    static_cast<uint64_t>(vise::core::kItemDbCollectionSlotStride);
    if (pool > (std::numeric_limits<uint64_t>::max)() - kPoolBytes)
        return nullptr;
    const auto addr = static_cast<uintptr_t>(pool);
    if (!is_readable_addr(addr, static_cast<std::size_t>(kPoolBytes)))
        return nullptr;
    return reinterpret_cast<void*>(addr);
}

struct ShopRestoreCtx {
    ShopCatalogHookState* state = nullptr;
};

void shop_restore_thunk(void* raw)
{
    auto& ctx = *static_cast<ShopRestoreCtx*>(raw);
    if (!ctx.state || !ctx.state->manager)
        return;
    void* const pool = shop_pool_base(ctx.state->image_base);
    if (!pool)
        return;
    (void)ctx.state->manager->restore_pool(pool);
}

struct ShopCreatePostCtx {
    ShopCatalogHookState* state = nullptr;
    const void* filter48 = nullptr;
    uint64_t flags8 = 0u;
    uint64_t flag9 = 0u;
    int32_t slot = -1;
};

void shop_create_post_thunk(void* raw)
{
    auto& ctx = *static_cast<ShopCreatePostCtx*>(raw);
    if (!ctx.state || !ctx.state->manager)
        return;
    if (ctx.slot < 0 ||
        static_cast<std::size_t>(ctx.slot) >= vise::core::kItemDbCollectionSlotCount) {
        return;
    }

    const auto slot_index = static_cast<std::size_t>(ctx.slot);
    void* const pool = shop_pool_base(ctx.state->image_base);
    if (!pool)
        return;
    auto* const slot_base = static_cast<uint8_t*>(pool) +
                            slot_index * vise::core::kItemDbCollectionSlotStride;

    uint32_t* hashes = nullptr;
    uint16_t stock_count = 0u;
    std::memcpy(&hashes, slot_base + vise::core::kItemDbCollectionSlotHashesOffset, sizeof(hashes));
    std::memcpy(&stock_count, slot_base + vise::core::kItemDbCollectionSlotCountOffset,
                sizeof(stock_count));

    std::array<uint8_t, vise::core::kItemDbFilterBytesSize> filter{};
    const uint8_t* filter_ptr = nullptr;
    if (ctx.filter48 != nullptr &&
        is_readable_addr(reinterpret_cast<uintptr_t>(ctx.filter48), filter.size())) {
        std::memcpy(filter.data(), ctx.filter48, filter.size());
        filter_ptr = filter.data();
    }

    std::array<uint32_t, vise::core::ShopCatalogManager::max_sample_hashes> samples{};
    std::size_t sample_count = 0u;
    if (hashes != nullptr && stock_count != 0u) {
        sample_count = std::min<std::size_t>(stock_count, samples.size());
        const std::size_t sample_bytes = sample_count * sizeof(uint32_t);
        if (is_readable_addr(reinterpret_cast<uintptr_t>(hashes), sample_bytes))
            std::memcpy(samples.data(), hashes, sample_bytes);
        else
            sample_count = 0u;
    }

    const uint32_t filter_mask = shop_filter_mask_from_flags(ctx.flags8, ctx.flag9);
    ctx.state->manager->record_observed_collection(slot_index, filter_ptr, stock_count,
                                                   samples.data(), sample_count, filter_mask);
    (void)ctx.state->manager->apply_to_collection_slot(slot_base, slot_index, filter_mask);
}

int32_t shop_create_collection_detour(const void* filter48, uint64_t arg1, uint64_t arg2,
                                      uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    auto* const state = g_shop_catalog_hook.load(std::memory_order_acquire);
    if (!state)
        return 0;
    auto* const original = reinterpret_cast<ShopCreateCollectionFn>(
        state->create_original.load(std::memory_order_acquire));
    if (!original)
        return 0;

    if (!state->disabled.load(std::memory_order_acquire)) {
        // The fill path may free [slot+0x00]. Put the game pointer back first
        // so RAGE never frees a VISE buffer on slot reuse.
        ShopRestoreCtx restore{state};
        const auto fault = vise::core::invoke_guarded(&shop_restore_thunk, &restore);
        if (fault.faulted) {
            state->disabled.store(true, std::memory_order_release);
            if (state->manager)
                state->manager->set_available(false);
            log_runtime_fault("shop catalog restore faulted; disabled: ", filter48, fault);
        }
    }

    const int32_t slot = original(filter48, arg1, arg2, arg3, arg4, arg5);
    if (!state->disabled.load(std::memory_order_acquire) && slot >= 0 &&
        static_cast<std::size_t>(slot) < vise::core::kItemDbCollectionSlotCount) {
        ShopCreatePostCtx post{state, filter48, arg1, arg2, slot};
        const auto fault = vise::core::invoke_guarded(&shop_create_post_thunk, &post);
        if (fault.faulted) {
            state->disabled.store(true, std::memory_order_release);
            if (state->manager)
                state->manager->set_available(false);
            log_runtime_fault("shop catalog create detour faulted; disabled: ", filter48, fault);
        }
    }
    return slot;
}

struct ShopBlockedPostCtx {
    ShopCatalogHookState* state = nullptr;
    Gta6NativeCallCtx* call = nullptr;
};

void shop_blocked_post_thunk(void* raw)
{
    auto& ctx = *static_cast<ShopBlockedPostCtx*>(raw);
    if (!ctx.state || !ctx.state->manager || !ctx.call || !ctx.call->args || !ctx.call->result)
        return;
    const auto hash = static_cast<uint32_t>(ctx.call->args[0]);
    if (ctx.state->manager->is_force_unlocked(hash))
        ctx.call->result[0] = 0;
}

void shop_item_blocked_detour(Gta6NativeCallCtx* ctx)
{
    auto* const state = g_shop_catalog_hook.load(std::memory_order_acquire);
    if (!state)
        return;
    auto* const original = reinterpret_cast<Gta6NativeHandlerFn>(
        state->blocked_original.load(std::memory_order_acquire));
    if (!original)
        return;
    original(ctx);
    if (state->disabled.load(std::memory_order_acquire))
        return;
    ShopBlockedPostCtx post{state, ctx};
    const auto fault = vise::core::invoke_guarded(&shop_blocked_post_thunk, &post);
    if (fault.faulted) {
        state->disabled.store(true, std::memory_order_release);
        if (state->manager)
            state->manager->set_available(false);
        log_runtime_fault("shop catalog blocked detour faulted; disabled: ", ctx, fault);
    }
}

struct ShopCostPostCtx {
    ShopCatalogHookState* state = nullptr;
    Gta6NativeCallCtx* call = nullptr;
};

// Handler 0x03E8DA70 is a Gta6NativeCallCtx (cmp dword [rcx+0x10], 0).
// Both signatures agree args[0] is the item hash and the return cell is a bool.
// The cash byte inside the out-buffer is not published, so this does not store.
void shop_cost_post_thunk(void* raw)
{
    auto& ctx = *static_cast<ShopCostPostCtx*>(raw);
    if (!ctx.state || !ctx.state->manager || !ctx.call)
        return;
    if (ctx.call->args == nullptr || ctx.call->arg_count < 1)
        return;
    const auto hash = static_cast<uint32_t>(ctx.call->args[0]);
    int32_t price = 0;
    if (!ctx.state->manager->lookup_price_override(hash, price))
        return;
    // price >= 0 is a real override, including 0. The cash byte inside the
    // out-buffer is not published (kItemDbShopCostPriceOffset), so this
    // leaves the game's shop-cost result untouched.
    if (price < 0)
        return;
}

void shop_item_cost_detour(Gta6NativeCallCtx* ctx)
{
    auto* const state = g_shop_catalog_hook.load(std::memory_order_acquire);
    if (!state)
        return;
    auto* const original = reinterpret_cast<Gta6NativeHandlerFn>(
        state->cost_original.load(std::memory_order_acquire));
    if (!original)
        return;
    original(ctx);
    if (state->disabled.load(std::memory_order_acquire))
        return;
    ShopCostPostCtx post{state, ctx};
    const auto fault = vise::core::invoke_guarded(&shop_cost_post_thunk, &post);
    if (fault.faulted) {
        state->disabled.store(true, std::memory_order_release);
        if (state->manager)
            state->manager->set_available(false);
        log_runtime_fault("shop catalog price detour faulted; disabled: ", ctx, fault);
    }
}

struct ShopCatalogBridge {
    void* create_target = nullptr;
    void* blocked_target = nullptr;
    void* cost_target = nullptr;
    uint64_t image_base = 0u;
    uint32_t image_size = 0u;
    std::atomic<ShopCatalogHookState*> hook_state{nullptr};
    std::mutex mutex{};
    vise::core::ShopCatalogManager manager{};
    vise_shop_catalog_api_v1 api_table{};

    ShopCatalogBridge() noexcept
    {
        api_table.size = static_cast<uint32_t>(sizeof(vise_shop_catalog_api_v1));
        api_table.version = VISE_SHOP_CATALOG_API_VERSION;
        api_table.ctx = this;
        api_table.add_item = &ShopCatalogBridge::c_add_item;
        api_table.remove_item = &ShopCatalogBridge::c_remove_item;
        api_table.clear_owner = &ShopCatalogBridge::c_clear_owner;
        api_table.is_available = &ShopCatalogBridge::c_is_available;
        api_table.get_observed_count = &ShopCatalogBridge::c_observed_count;
        api_table.observed_collections = &ShopCatalogBridge::c_observed_collections;
    }

    void locate(uint64_t base, uint32_t size) noexcept
    {
        image_base = base;
        image_size = size;
        create_target = verified_prologue(vise::core::kItemDbCreateCollectionImplRva,
                                          vise::core::kItemDbCreateCollectionImplPrologue);
        blocked_target = verified_prologue(vise::core::kItemDbIsItemBlockedHandlerRva,
                                           vise::core::kItemDbIsItemBlockedHandlerPrologue);
        cost_target = verified_prologue(vise::core::kItemDbGetItemShopCostHandlerRva,
                                        vise::core::kItemDbGetItemShopCostHandlerPrologue);
        manager.set_available(ready());
        log_runtime_message(ready() ? VISE_LOG_INFO : VISE_LOG_WARN,
                            ready() ? "shop catalog: 1.0.2.1 prologues verified"
                                    : "shop catalog: 1.0.2.1 prologues did not match");
        if (ready() && cost_target == nullptr) {
            log_runtime_message(VISE_LOG_WARN,
                                "shop catalog: item shop cost prologue did not match; "
                                "price override stays stored");
        }
    }

    [[nodiscard]] bool ready() const noexcept
    {
        return create_target != nullptr && blocked_target != nullptr;
    }

    // First add_item, or an explicit observe request, installs both hooks.
    // Until then the prologues are only compared and no bytes are patched.
    vise_status_t enable_observe() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        return ensure_installed_locked() ? VISE_OK : VISE_ERR_UNAVAILABLE;
    }

    void shutdown() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto* const state = hook_state.load(std::memory_order_acquire);
        if (state) {
            void* const pool = shop_pool_base(state->image_base);
            if (pool)
                (void)manager.restore_pool(pool);
            state->disabled.store(true, std::memory_order_release);
            if (pool)
                (void)manager.restore_pool(pool);
            (void)state->create_hook.uninstall();
            (void)state->blocked_hook.uninstall();
            (void)state->cost_hook.uninstall();
            if (pool)
                (void)manager.restore_pool(pool);
        }
        manager.set_available(false);
    }

    const vise_shop_catalog_api_v1* api() noexcept { return &api_table; }

    ~ShopCatalogBridge() noexcept { shutdown(); }

private:
    [[nodiscard]] void* verified_prologue(uint32_t rva,
                                          const std::array<uint8_t, 16>& prologue) const noexcept
    {
        if (image_base == 0u || image_size == 0u ||
            static_cast<uint64_t>(rva) >= image_size ||
            prologue.size() > static_cast<std::size_t>(image_size - rva)) {
            return nullptr;
        }
        const auto address = static_cast<uintptr_t>(image_base + rva);
        if (!is_exec_in_image_bounds(address, image_base, image_size) ||
            !is_readable_addr(address, prologue.size())) {
            return nullptr;
        }
        auto* const code = reinterpret_cast<void*>(address);
        return vise::core::shop_catalog_prologue_matches(code, prologue.size(), prologue) ? code
                                                                                          : nullptr;
    }

    [[nodiscard]] bool ensure_installed_locked() noexcept
    {
        auto* const existing = hook_state.load(std::memory_order_acquire);
        if (existing != nullptr)
            return !existing->disabled.load(std::memory_order_acquire);
        if (!ready())
            return false;

        auto state = std::unique_ptr<ShopCatalogHookState>(new (std::nothrow) ShopCatalogHookState());
        if (!state)
            return false;
        state->manager = &manager;
        state->image_base = image_base;

        auto* const prev = g_shop_catalog_hook.exchange(state.get(), std::memory_order_acq_rel);
        std::string create_error;
        if (!state->create_hook.install(
                create_target, reinterpret_cast<void*>(&shop_create_collection_detour),
                std::span<const uint8_t>(vise::core::kItemDbCreateCollectionImplPrologue.data(),
                                         vise::core::kItemDbCreateCollectionImplPrologue.size()),
                6u, std::nullopt, &create_error, &state->create_original)) {
            g_shop_catalog_hook.store(prev, std::memory_order_release);
            log_runtime_message(VISE_LOG_WARN,
                                std::string("shop catalog create hook install failed: ") + create_error);
            return false;
        }

        std::string blocked_error;
        if (!state->blocked_hook.install(
                blocked_target, reinterpret_cast<void*>(&shop_item_blocked_detour),
                std::span<const uint8_t>(vise::core::kItemDbIsItemBlockedHandlerPrologue.data(),
                                         vise::core::kItemDbIsItemBlockedHandlerPrologue.size()),
                6u, std::nullopt, &blocked_error, &state->blocked_original)) {
            state->disabled.store(true, std::memory_order_release);
            (void)state->create_hook.uninstall();
            hook_state.store(state.release(), std::memory_order_release);
            log_runtime_message(VISE_LOG_WARN,
                                std::string("shop catalog blocked hook install failed: ") + blocked_error);
            return false;
        }

        if (cost_target != nullptr) {
            std::string cost_error;
            if (!state->cost_hook.install(
                    cost_target, reinterpret_cast<void*>(&shop_item_cost_detour),
                    std::span<const uint8_t>(vise::core::kItemDbGetItemShopCostHandlerPrologue.data(),
                                             vise::core::kItemDbGetItemShopCostHandlerPrologue.size()),
                    6u, std::nullopt, &cost_error, &state->cost_original)) {
                log_runtime_message(VISE_LOG_WARN,
                                    std::string("shop catalog price hook install failed; "
                                                "price override stays stored: ") +
                                        cost_error);
            }
        }

        const bool price_hook = state->cost_hook.installed();
        hook_state.store(state.release(), std::memory_order_release);
        log_runtime_info(price_hook
                             ? "shop catalog hooks installed; price hook armed, cash store gated"
                             : "shop catalog hooks installed; price hook not armed");
        return true;
    }

    static vise::core::ShopItemRegistration registration_from(uint64_t owner_tag,
                                                              const vise_shop_item_v1* item) noexcept
    {
        vise::core::ShopItemRegistration reg{};
        reg.item_hash = item->item_hash;
        reg.owner_tag = owner_tag;
        reg.filter_mask_match = item->filter_mask_match;
        reg.price_override = item->price_override;
        reg.force_unlock = item->force_unlock != 0u;
        reg.category_hash = item->category_hash;
        return reg;
    }

    static vise_status_t VISE_CALL c_add_item(void* ctx, uint64_t owner_tag,
                                              const vise_shop_item_v1* item) noexcept
    {
        if (!ctx || !item || item->size < sizeof(vise_shop_item_v1) || item->item_hash == 0u ||
            owner_tag == 0u) {
            return VISE_ERR_INVALID_ARG;
        }
        auto& self = *static_cast<ShopCatalogBridge*>(ctx);
        if (self.enable_observe() != VISE_OK)
            return VISE_ERR_UNAVAILABLE;
        return self.manager.add_item(registration_from(owner_tag, item));
    }

    static vise_status_t VISE_CALL c_remove_item(void* ctx, uint64_t owner_tag,
                                                 uint32_t item_hash) noexcept
    {
        if (!ctx || owner_tag == 0u)
            return VISE_ERR_INVALID_ARG;
        auto& self = *static_cast<ShopCatalogBridge*>(ctx);
        return self.manager.remove_item(owner_tag, item_hash);
    }

    static uint32_t VISE_CALL c_clear_owner(void* ctx, uint64_t owner_tag) noexcept
    {
        if (!ctx || owner_tag == 0u)
            return 0u;
        auto& self = *static_cast<ShopCatalogBridge*>(ctx);
        return self.manager.clear_owner(owner_tag);
    }

    static int32_t VISE_CALL c_is_available(void* ctx) noexcept
    {
        if (!ctx)
            return 0;
        const auto& self = *static_cast<const ShopCatalogBridge*>(ctx);
        if (!self.ready())
            return 0;
        const auto* state = self.hook_state.load(std::memory_order_acquire);
        if (state && state->disabled.load(std::memory_order_acquire))
            return 0;
        return 1;
    }

    static uint32_t VISE_CALL c_observed_count(void* ctx) noexcept
    {
        if (!ctx)
            return 0u;
        auto& self = *static_cast<ShopCatalogBridge*>(ctx);
        return static_cast<uint32_t>(self.manager.observed_count());
    }

    static vise_status_t VISE_CALL c_observed_collections(
        void* ctx,
        vise_shop_observed_collection_v1* out,
        uint32_t cap,
        uint32_t* out_count) noexcept
    {
        if (!ctx)
            return VISE_ERR_INVALID_ARG;
        auto& self = *static_cast<ShopCatalogBridge*>(ctx);
        return self.manager.copy_observed_collections(out, cap, out_count);
    }
};

// Weapon-wheel rows. The four array headers live inside two .bss singletons
// (stinkysmegma, 1.0.2.1). Stock bytes are only read. A custom name is also
// published through VISE text labels: a synthetic entry for VISE_WHEEL_<id>
// so the lookup finds it, then VISE::_SET_TEXT_LABEL so keep_text_labels
// puts the words back after a table reload.
struct ItemCatalogBridge {
    struct RegisterWork {
        vise::core::ItemCatalog* catalog = nullptr;
        vise::core::WheelCatalogView* view = nullptr;
        vise::core::WheelItemRequest request{};
        uint32_t out_id = 0u;
        vise_status_t status = VISE_ERR_INTERNAL;
    };

    struct LockCall {
        void (*fn)(void*) = nullptr;
        void* lock = nullptr;
    };

    struct CtorCall {
        using Ctor = vise::core::TextEntry* (*)(vise::core::TextEntry*);
        Ctor ctor = nullptr;
        vise::core::TextEntry* entry = nullptr;
        const void* get_words = nullptr;
        const char* words = nullptr;
        bool ok = false;
    };

    struct LabelSlot {
        uint32_t key = 0u;
        vise::core::TextEntry entry{};
    };

    struct LabelState {
        vise::core::InlineHook hook{};
        std::atomic<void*> original{nullptr};
        std::array<LabelSlot, vise::core::kWheelMaxCustom> slots{};
        std::atomic<uint32_t> count{0u};
        std::mutex writer{};
        bool installed = false;
        bool refused = false;
    };

    uint64_t image_base = 0u;
    uint32_t image_size = 0u;
    vise::core::TextLabelsNative* labels = nullptr;
    vise::core::ItemCatalog catalog{};
    vise_item_catalog_api_v1 api_table{};
    std::atomic<bool> mapped_logged{false};

    ItemCatalogBridge() noexcept
    {
        api_table.size = static_cast<uint32_t>(sizeof(vise_item_catalog_api_v1));
        api_table.version = VISE_ITEM_CATALOG_API_VERSION;
        api_table.ctx = this;
        api_table.register_item = &ItemCatalogBridge::c_register_item;
        api_table.is_registered = &ItemCatalogBridge::c_is_registered;
        api_table.registered_count = &ItemCatalogBridge::c_registered_count;
        api_table.list_registered = &ItemCatalogBridge::c_list_registered;
        api_table.is_available = &ItemCatalogBridge::c_is_available;
    }

    void locate(uint64_t base, uint32_t size, vise::core::TextLabelsNative* text_labels) noexcept
    {
        image_base = base;
        image_size = size;
        labels = text_labels;
        const bool fits = rva_in_image(vise::core::kWheelItemsSingletonRva) &&
                          rva_in_image(vise::core::kWheelRecordsSingletonRva);
        log_runtime_message(fits ? VISE_LOG_INFO : VISE_LOG_WARN,
                            fits ? "item catalog: watching 1.0.2.1 wheel singletons"
                                 : "item catalog: wheel singleton RVAs are outside the image");
    }

    void shutdown() noexcept
    {
        try {
            if (!catalog.enter())
                return;
            struct Held {
                vise::core::ItemCatalog* catalog = nullptr;
                ~Held()
                {
                    if (catalog)
                        catalog->leave();
                }
            } held{&catalog};
            const auto fault = vise::core::invoke_guarded(&ItemCatalogBridge::restore_all_thunk, &catalog);
            if (fault.faulted)
                log_runtime_fault("item catalog restore faulted: ", nullptr, fault);
        } catch (...) {
        }
    }

    const vise_item_catalog_api_v1* api() noexcept { return &api_table; }

    ~ItemCatalogBridge() noexcept { shutdown(); }

private:
    struct CatalogHold {
        vise::core::ItemCatalog* catalog = nullptr;
        bool held = false;

        explicit CatalogHold(vise::core::ItemCatalog& owner) noexcept
            : catalog(&owner), held(owner.enter())
        {
        }

        ~CatalogHold()
        {
            if (held && catalog)
                catalog->leave();
        }

        CatalogHold(const CatalogHold&) = delete;
        CatalogHold& operator=(const CatalogHold&) = delete;
    };

    [[nodiscard]] bool rva_in_image(uint32_t rva) const noexcept
    {
        return image_base != 0u && image_size > sizeof(uint64_t) &&
               static_cast<uint64_t>(rva) <= static_cast<uint64_t>(image_size) - sizeof(uint64_t) &&
               image_base <= (std::numeric_limits<uint64_t>::max)() - rva;
    }

    [[nodiscard]] static bool wheel_bytes_readable(const void* bytes, std::size_t size, void*) noexcept
    {
        if (size == 0u)
            return true;
        return is_readable_addr(reinterpret_cast<uintptr_t>(bytes), size);
    }

    static void read_u64_thunk(void* raw)
    {
        auto& slot = *static_cast<uintptr_t*>(raw);
        const auto address = slot;
        std::memcpy(&slot, reinterpret_cast<const void*>(address), sizeof(slot));
    }

    static void restore_all_thunk(void* raw)
    {
        static_cast<vise::core::ItemCatalog*>(raw)->restore_all_entered();
    }

    static void register_thunk(void* raw)
    {
        auto& work = *static_cast<RegisterWork*>(raw);
        work.status = work.catalog->register_entered(*work.view, work.request, work.out_id);
    }

    static void restore_view_thunk(void* raw)
    {
        auto& work = *static_cast<RegisterWork*>(raw);
        work.catalog->restore_entered(*work.view);
    }

    static void call_lock_thunk(void* raw)
    {
        const auto& call = *static_cast<const LockCall*>(raw);
        call.fn(call.lock);
    }

    static void ctor_thunk(void* raw)
    {
        auto& call = *static_cast<CtorCall*>(raw);
        if (!call.ctor || !call.entry || call.ctor(call.entry) != call.entry)
            return;
        if (!call.entry->vtable || call.entry->vtable[1] != call.get_words)
            return;
        call.entry->words = call.words;
        call.ok = true;
    }

    [[nodiscard]] static LabelState& label_state()
    {
        static LabelState state;
        return state;
    }

    static vise::core::TextEntry* wheel_label_resolve(uint64_t* selector,
                                                      uint32_t key,
                                                      bool hashed,
                                                      void* context)
    {
        auto& state = label_state();
        using Lookup = decltype(vise::core::TextLabelsGame::find_entry);
        auto* const original =
            reinterpret_cast<Lookup>(state.original.load(std::memory_order_acquire));
        if (original) {
            if (vise::core::TextEntry* found = original(selector, key, hashed, context))
                return found;
        }
        const uint32_t n = state.count.load(std::memory_order_acquire);
        const uint32_t limit = n < state.slots.size() ? n : static_cast<uint32_t>(state.slots.size());
        for (uint32_t i = 0u; i < limit; ++i) {
            if (state.slots[i].key == key)
                return &state.slots[i].entry;
        }
        return nullptr;
    }

    [[nodiscard]] bool read_singleton(uint32_t rva, uintptr_t& out) const noexcept
    {
        if (!rva_in_image(rva))
            return false;
        const auto address = static_cast<uintptr_t>(image_base + rva);
        if (!is_readable_addr(address, sizeof(uintptr_t)))
            return false;
        auto slot = address;
        const auto fault = vise::core::invoke_guarded(&ItemCatalogBridge::read_u64_thunk, &slot);
        if (fault.faulted || slot < 0x10000u || (slot % alignof(void*)) != 0u)
            return false;
        out = slot;
        return true;
    }

    [[nodiscard]] static bool header_at(uintptr_t object,
                                        uint32_t offset,
                                        vise::core::WheelArrayHeader*& out) noexcept
    {
        if (object < 0x10000u || offset > (std::numeric_limits<uintptr_t>::max)() - object)
            return false;
        const auto address = object + static_cast<uintptr_t>(offset);
        if ((address % alignof(vise::core::WheelArrayHeader)) != 0u)
            return false;
        if (!is_readable_addr(address, sizeof(vise::core::WheelArrayHeader)))
            return false;
        out = reinterpret_cast<vise::core::WheelArrayHeader*>(address);
        return true;
    }

    [[nodiscard]] bool resolve(vise::core::WheelCatalogView& view) noexcept
    {
        view = {};
        uintptr_t items_obj = 0u;
        uintptr_t records_obj = 0u;
        if (!read_singleton(vise::core::kWheelItemsSingletonRva, items_obj) ||
            !read_singleton(vise::core::kWheelRecordsSingletonRva, records_obj)) {
            return false;
        }
        if (!header_at(items_obj, vise::core::kWheelItemsHeaderOffset, view.items.header) ||
            !header_at(items_obj, vise::core::kWheelExtrasHeaderOffset, view.extras.header) ||
            !header_at(records_obj, vise::core::kWheelRecordsHeaderOffset, view.records.header) ||
            !header_at(records_obj, vise::core::kWheelLooksHeaderOffset, view.looks.header)) {
            return false;
        }
        view.items.stride = vise::core::kWheelItemsStride;
        view.extras.stride = vise::core::kWheelExtrasStride;
        view.records.stride = vise::core::kWheelRecordsStride;
        view.looks.stride = vise::core::kWheelLooksStride;
        view.readable = &ItemCatalogBridge::wheel_bytes_readable;
        if (!mapped_logged.exchange(true, std::memory_order_acq_rel))
            log_runtime_info("item catalog: 1.0.2.1 wheel tables readable");
        return true;
    }

    [[nodiscard]] bool labels_live() const noexcept
    {
        const auto* native = labels;
        return native && native->thread_ready && native->game.text_lock && native->game.lock &&
               native->game.unlock && native->game.find_entry && native->game.get_words &&
               !native->disabled.load(std::memory_order_acquire) && native->thread_ready();
    }

    [[nodiscard]] bool ensure_label_hook(LabelState& state)
    {
        if (state.installed)
            return true;
        if (state.refused || !labels_live())
            return false;
        const auto find_entry = reinterpret_cast<uintptr_t>(labels->game.find_entry);
        constexpr uintptr_t kFindRva = 0x37580d0u;
        if (find_entry < kFindRva || !is_exec_in_image_bounds(find_entry, image_base, image_size)) {
            state.refused = true;
            return false;
        }
        const auto base = find_entry - kFindRva;
        if (reinterpret_cast<uintptr_t>(labels->game.get_words) != base + 0x3756770u ||
            reinterpret_cast<uintptr_t>(labels->game.lock) != base + 0x4b40u ||
            reinterpret_cast<uintptr_t>(labels->game.unlock) != base + 0x4d9dab0u) {
            state.refused = true;
            return false;
        }
        constexpr uint8_t kCtor[] = {
            0x48u, 0x89u, 0xc8u, 0x48u, 0x8du, 0x15u, 0xd6u, 0xadu, 0xbbu, 0x00u, 0x48u, 0x89u, 0x10u,
            0x48u, 0xc7u, 0x40u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0xc3u};
        const auto ctor_addr = base + 0x5946c40u;
        if (!is_exec_in_image_bounds(ctor_addr, image_base, image_size) ||
            !is_readable_addr(ctor_addr, sizeof(kCtor)) ||
            std::memcmp(reinterpret_cast<const void*>(ctor_addr), kCtor, sizeof(kCtor)) != 0) {
            state.refused = true;
            return false;
        }
        constexpr uint8_t kPrologue[] = {
            0x41u, 0x57u, 0x41u, 0x56u, 0x41u, 0x55u, 0x41u, 0x54u,
            0x56u, 0x57u, 0x55u, 0x53u, 0x48u, 0x83u, 0xecu, 0x78u};
        if (!is_readable_addr(find_entry, sizeof(kPrologue))) {
            state.refused = true;
            return false;
        }

        LockCall lock_call{labels->game.lock, labels->game.text_lock};
        const auto lock_fault = vise::core::invoke_guarded(&ItemCatalogBridge::call_lock_thunk, &lock_call);
        if (lock_fault.faulted) {
            state.refused = true;
            log_runtime_fault("item catalog text-label lock faulted: ",
                              reinterpret_cast<const void*>(labels->game.lock), lock_fault);
            return false;
        }
        struct Unlock {
            vise::core::TextLabelsNative* native = nullptr;
            bool held = true;
            ~Unlock()
            {
                if (!held || !native)
                    return;
                LockCall unlock_call{native->game.unlock, native->game.text_lock};
                const auto unlock_fault =
                    vise::core::invoke_guarded(&ItemCatalogBridge::call_lock_thunk, &unlock_call);
                if (unlock_fault.faulted) {
                    native->disabled.store(true, std::memory_order_release);
                    log_runtime_fault("item catalog text-label unlock faulted: ",
                                      reinterpret_cast<const void*>(native->game.unlock), unlock_fault);
                }
            }
        } unlock{labels};
        std::string error;
        const bool installed = state.hook.install(
            reinterpret_cast<void*>(find_entry),
            reinterpret_cast<void*>(&ItemCatalogBridge::wheel_label_resolve),
            std::span<const uint8_t>(kPrologue, sizeof(kPrologue)), sizeof(kPrologue), &error,
            &state.original);
        unlock.held = false;
        LockCall unlock_call{labels->game.unlock, labels->game.text_lock};
        const auto unlock_fault =
            vise::core::invoke_guarded(&ItemCatalogBridge::call_lock_thunk, &unlock_call);
        if (unlock_fault.faulted) {
            labels->disabled.store(true, std::memory_order_release);
            log_runtime_fault("item catalog text-label unlock faulted: ",
                              reinterpret_cast<const void*>(labels->game.unlock), unlock_fault);
        }
        if (!installed) {
            state.refused = true;
            log_runtime_message(VISE_LOG_WARN,
                                std::string("item catalog: text label hook not installed (") + error +
                                    "); names stay on the catalog row");
            return false;
        }
        state.installed = true;
        log_runtime_info("item catalog: wheel name labels hooked into text lookup");
        return true;
    }

    void publish_label(uint32_t item_id) noexcept
    {
        if (!labels_live())
            return;
        const uint32_t key = catalog.label_of(item_id);
        const char* const name = catalog.name_of(item_id);
        if (key == 0u || name == nullptr || name[0] == '\0')
            return;

        const char* kept = nullptr;
        try {
            std::lock_guard<std::mutex> guard(labels->mutex);
            kept = labels->words.keep(std::string_view(name));
        } catch (...) {
            return;
        }

        bool hooked = false;
        if (kept != nullptr) {
            try {
                auto& state = label_state();
                std::lock_guard<std::mutex> writer(state.writer);
                hooked = ensure_label_hook(state);
                if (hooked) {
                    const uint32_t n = state.count.load(std::memory_order_relaxed);
                    bool found = false;
                    for (uint32_t i = 0u; i < n && i < state.slots.size(); ++i)
                        found = found || state.slots[i].key == key;
                    if (!found && n < state.slots.size()) {
                        CtorCall ctor{};
                        ctor.ctor = reinterpret_cast<CtorCall::Ctor>(
                            reinterpret_cast<uintptr_t>(labels->game.find_entry) - 0x37580d0u + 0x5946c40u);
                        ctor.entry = &state.slots[n].entry;
                        ctor.get_words = labels->game.get_words;
                        ctor.words = kept;
                        const auto fault =
                            vise::core::invoke_guarded(&ItemCatalogBridge::ctor_thunk, &ctor);
                        if (!fault.faulted && ctor.ok) {
                            state.slots[n].key = key;
                            state.count.store(n + 1u, std::memory_order_release);
                        }
                    }
                }
            } catch (...) {
                hooked = false;
            }
        }

        vise::core::NativeCallContext call;
        const char* const published = kept != nullptr ? kept : name;
        if (!call.push_u64(key) || !call.push_ptr(published))
            return;
        const vise_status_t status = vise::core::text_label_set_native(labels, call);
        if (status == VISE_OK && call.return_u64() != 0u)
            return;
        if (!hooked) {
            static std::atomic<bool> noted{false};
            if (!noted.exchange(true, std::memory_order_acq_rel)) {
                log_runtime_message(VISE_LOG_INFO,
                                    "item catalog: display name is on the wheel row; "
                                    "text lookup has no VISE_WHEEL label yet");
            }
        }
    }

    [[nodiscard]] vise_status_t register_live(const vise_wheel_item_v1& item, uint32_t& out_id)
    {
        vise::core::WheelCatalogView view{};
        if (!resolve(view))
            return VISE_ERR_UNAVAILABLE;

        RegisterWork work{};
        work.catalog = &catalog;
        work.view = &view;
        work.request.item_id = item.item_id;
        work.request.template_id = item.template_id;
        work.request.icon_hash = item.icon_hash;
        work.request.model_hash = item.model_hash;
        work.request.name = item.name;

        CatalogHold hold(catalog);
        if (!hold.held)
            return VISE_ERR_INTERNAL;
        const auto fault = vise::core::invoke_guarded(&ItemCatalogBridge::register_thunk, &work);
        if (fault.faulted) {
            const auto restore_fault =
                vise::core::invoke_guarded(&ItemCatalogBridge::restore_view_thunk, &work);
            if (restore_fault.faulted) {
                log_runtime_fault("item catalog restore after register faulted: ", item.name,
                                  restore_fault);
            }
            log_runtime_fault("item catalog register faulted; row rolled back: ", item.name, fault);
            return VISE_ERR_INTERNAL;
        }
        hold.held = false;
        catalog.leave();
        if (work.status != VISE_OK)
            return work.status;
        out_id = work.out_id;
        publish_label(work.out_id);
        return VISE_OK;
    }

    static vise_status_t VISE_CALL c_register_item(void* ctx,
                                                   const vise_wheel_item_v1* item,
                                                   uint32_t* out_id) noexcept
    {
        if (!ctx || !item || !out_id)
            return VISE_ERR_INVALID_ARG;
        if (item->size < sizeof(vise_wheel_item_v1) || item->item_id == 0u)
            return item->size < sizeof(vise_wheel_item_v1) ? VISE_ERR_ABI_MISMATCH
                                                           : VISE_ERR_INVALID_ARG;
        auto& self = *static_cast<ItemCatalogBridge*>(ctx);
        try {
            return self.register_live(*item, *out_id);
        } catch (const std::bad_alloc&) {
            return VISE_ERR_OUT_OF_MEMORY;
        } catch (...) {
            return VISE_ERR_INTERNAL;
        }
    }

    static int32_t VISE_CALL c_is_registered(void* ctx, uint32_t item_id) noexcept
    {
        if (!ctx)
            return 0;
        return static_cast<ItemCatalogBridge*>(ctx)->catalog.is_registered(item_id) ? 1 : 0;
    }

    static uint32_t VISE_CALL c_registered_count(void* ctx) noexcept
    {
        if (!ctx)
            return 0u;
        return static_cast<ItemCatalogBridge*>(ctx)->catalog.registered_count();
    }

    static vise_status_t VISE_CALL c_list_registered(void* ctx,
                                                    vise_wheel_item_info_v1* out,
                                                    uint32_t cap,
                                                    uint32_t* out_count) noexcept
    {
        if (!ctx || !out_count)
            return VISE_ERR_INVALID_ARG;
        if (cap == 0u) {
            *out_count = 0u;
            return VISE_OK;
        }
        if (!out)
            return VISE_ERR_INVALID_ARG;
        const uint32_t limit = std::min(cap, vise::core::kWheelMaxCustom);
        for (uint32_t i = 0u; i < limit; ++i) {
            if (out[i].size < sizeof(vise_wheel_item_info_v1))
                return VISE_ERR_ABI_MISMATCH;
        }
        try {
            std::array<vise::core::WheelItemRecord, vise::core::kWheelMaxCustom> records{};
            uint32_t count = 0u;
            const auto status = static_cast<ItemCatalogBridge*>(ctx)->catalog.list_registered(
                records.data(), limit, &count);
            if (status != VISE_OK)
                return status;
            if (count > limit)
                count = limit;
            for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t size = out[i].size;
                out[i].item_id = records[i].item_id;
                out[i].template_id = records[i].template_id;
                out[i].icon_hash = records[i].icon_hash;
                out[i].model_hash = records[i].model_hash;
                out[i].name_label = records[i].name_label;
                out[i].name = records[i].name;
                out[i].size = size;
            }
            *out_count = count;
            return VISE_OK;
        } catch (const std::bad_alloc&) {
            return VISE_ERR_OUT_OF_MEMORY;
        } catch (...) {
            return VISE_ERR_INTERNAL;
        }
    }

    static int32_t VISE_CALL c_is_available(void* ctx) noexcept
    {
        if (!ctx)
            return 0;
        try {
            vise::core::WheelCatalogView view{};
            return static_cast<ItemCatalogBridge*>(ctx)->resolve(view) ? 1 : 0;
        } catch (...) {
            return 0;
        }
    }
};

struct ScriptThreadProbeContext {
    void* script_thread = nullptr;
    uint64_t img_base = 0u;
    uint32_t img_size = 0u;
    bool want_script_hash = false;
    bool usable = false;
    uint8_t vm_state = 0u;
    uintptr_t program = 0u;
    uint32_t range_count = 0u;
    uint32_t script_hash = 0u;
};

void probe_script_thread_thunk(void* user)
{
    auto& ctx = *static_cast<ScriptThreadProbeContext*>(user);
    const auto thread_addr = reinterpret_cast<uintptr_t>(ctx.script_thread);
    if (!is_readable_addr_cached_locked(thread_addr, 0x58u))
        return;

    std::memcpy(&ctx.vm_state, reinterpret_cast<const void*>(thread_addr + 0x10u), sizeof(ctx.vm_state));

    if (ctx.want_script_hash) {
        uintptr_t owner_thread = 0u;
        std::memcpy(&owner_thread, reinterpret_cast<const void*>(thread_addr + 0x08u), sizeof(owner_thread));
        if (owner_thread >= 0x10000u &&
            owner_thread <= (std::numeric_limits<uintptr_t>::max)() - 0x2BCu &&
            is_readable_addr_cached_locked(owner_thread + 0x2B8u, sizeof(ctx.script_hash))) {
            std::memcpy(&ctx.script_hash, reinterpret_cast<const void*>(owner_thread + 0x2B8u), sizeof(ctx.script_hash));
        }
    }

    if (ctx.vm_state != 1u) {
        ctx.usable = true;
        return;
    }

    uintptr_t vtbl = 0u;
    std::memcpy(&vtbl, reinterpret_cast<const void*>(thread_addr), sizeof(vtbl));
    uintptr_t fn4 = 0u;
    if (vtbl != 0u && vtbl == g_script_bridge.cached_vtbl && g_script_bridge.cached_get_program_fn != 0u) {
        fn4 = g_script_bridge.cached_get_program_fn;
    } else {
        if (ctx.img_base == 0u || ctx.img_size == 0u ||
            vtbl < ctx.img_base || vtbl >= ctx.img_base + ctx.img_size ||
            !is_readable_addr_cached_locked(vtbl + 0x20u, sizeof(uintptr_t))) {
            return;
        }
        std::memcpy(&fn4, reinterpret_cast<const void*>(vtbl + 0x20u), sizeof(fn4));
        if (!is_exec_in_image_bounds(fn4, ctx.img_base, ctx.img_size))
            return;
        g_script_bridge.cached_vtbl = vtbl;
        g_script_bridge.cached_get_program_fn = fn4;
    }

    using GetProgramFn = uintptr_t (*)(void*);
    if (!has_readable_script_frame_stack_cached_locked(thread_addr))
        return;
    const uintptr_t prog = reinterpret_cast<GetProgramFn>(fn4)(ctx.script_thread);
    if (!is_readable_addr_cached_locked(prog, 0x150u))
        return;

    uint32_t count = 0u;
    uintptr_t tab = 0u;
    std::memcpy(&count, reinterpret_cast<const void*>(prog + 0x144u), sizeof(count));
    std::memcpy(&tab, reinterpret_cast<const void*>(prog + 0x148u), sizeof(tab));
    if (count == 0u || count > 64u || !is_readable_addr_cached_locked(tab, 24u))
        return;

    ctx.program = prog;
    ctx.range_count = count;
    ctx.usable = true;
}

void scan_program_task_flags_thunk(void* user)
{
    auto& scan = *static_cast<ProgramTaskScan*>(user);
    scan.readable = false;
    if (scan.program > UINTPTR_MAX - 0x150u || !is_readable_addr(scan.program + 0x144u, 12u))
        return;

    uint32_t count = 0u;
    uintptr_t table = 0u;
    std::memcpy(&count, reinterpret_cast<const void*>(scan.program + 0x144u), sizeof(count));
    std::memcpy(&table, reinterpret_cast<const void*>(scan.program + 0x148u), sizeof(table));
    if (count != scan.range_count || count == 0u || count > 64u ||
        !is_readable_addr(table, static_cast<std::size_t>(count) * 24u))
        return;
    if (table != scan.table) {
        scan.table = table;
        scan.range_index = 0u;
        scan.next_record = 0u;
        scan.flags = 0u;
    }
    scan.readable = true;

    struct TypeRangeEntry {
        uintptr_t mod;
        uint64_t reserved;
        uint32_t base_token;
        uint32_t end_token;
    };
    static_assert(sizeof(TypeRangeEntry) == 24u);

    constexpr uint32_t record_stride = 136u;
    uint32_t budget = 4096u;
    while (scan.range_index < count && scan.flags != kScriptTaskFlagAll && budget != 0u) {
        TypeRangeEntry entry{};
        std::memcpy(&entry, reinterpret_cast<const void*>(table + scan.range_index * sizeof(entry)),
                    sizeof(entry));
        uintptr_t records = 0u;
        if (entry.mod >= 0x10000u && entry.mod <= kMaxUserAddress &&
            is_readable_addr(entry.mod + 0x30u, sizeof(records))) {
            std::memcpy(&records, reinterpret_cast<const void*>(entry.mod + 0x30u), sizeof(records));
        }
        const uint32_t total = entry.end_token > entry.base_token ? entry.end_token - entry.base_token : 0u;
        if (records < 0x10000u || records > kMaxUserAddress || total > 200000u || scan.next_record >= total) {
            ++scan.range_index;
            scan.next_record = 0u;
            continue;
        }

        const uint32_t requested = std::min(budget, total - scan.next_record);
        const uintptr_t first = records + static_cast<uintptr_t>(scan.next_record) * record_stride;
        // Check each mapped region once and stop at an unreadable page or a new allocation.
        const auto readable = static_cast<uint32_t>(
            readable_run_from(first, requested * record_stride) / record_stride);
        for (uint32_t i = 0u; i < readable && scan.flags != kScriptTaskFlagAll; ++i) {
            uint64_t hash = 0u;
            std::memcpy(&hash, reinterpret_cast<const void*>(first + i * record_stride + 0x10u),
                        sizeof(hash));
            if (hash == kScriptPedTaskTypeHash)
                scan.flags |= kScriptTaskFlagPed;
            else if (hash == kScriptObjectTaskTypeHash)
                scan.flags |= kScriptTaskFlagObject;
            else if (hash == kScriptVehicleTaskTypeHash)
                scan.flags |= kScriptTaskFlagVehicle;
        }
        budget -= readable;
        scan.next_record += readable;
        if (readable < requested || scan.next_record == total) {
            ++scan.range_index;
            scan.next_record = 0u;
        }
    }
}

uint8_t lookup_program_task_flags_locked(uintptr_t prog, uint32_t range_count,
                                        bool& faulted) noexcept
{
    return g_script_bridge.program_cache.lookup_or_scan(
        prog,
        range_count,
        [&faulted](uintptr_t program, uint32_t ranges) noexcept -> std::optional<uint8_t> {
            auto& bridge = g_script_bridge;
            if (std::chrono::steady_clock::now() < bridge.next_program_scan_at)
                return std::nullopt;
            auto& pending = bridge.program_scans;
            auto scan = std::find_if(pending.begin(), pending.end(), [program](const auto& entry) {
                return entry.program == program;
            });
            if (scan == pending.end()) {
                scan = std::find_if(pending.begin(), pending.end(), [](const auto& entry) {
                    return entry.program == 0u;
                });
                if (scan == pending.end()) {
                    scan = pending.begin() + bridge.next_program_scan_slot;
                    bridge.next_program_scan_slot = (bridge.next_program_scan_slot + 1u) % pending.size();
                }
            }
            if (scan->program != program || scan->range_count != ranges)
                *scan = {program, ranges};

            const auto report = vise::core::invoke_guarded(scan_program_task_flags_thunk, &*scan);
            if (report.faulted || !scan->readable) {
                faulted = true;
                *scan = {};
                return std::nullopt;
            }
            if (scan->range_index < ranges && scan->flags != kScriptTaskFlagAll) {
                // A due tick can see several interpreter visits in one frame.
                bridge.next_program_scan_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
                return std::nullopt;
            }
            const uint8_t flags = scan->flags;
            *scan = {};
            return flags;
        });
}

// Caller holds dispatch_lock (or no script thread can be in the hook).
void publish_pin_hint() noexcept
{
    const auto& pin = g_script_bridge.scheduler.rich_pin;
    const auto until = pin.hold_deadline(g_script_bridge.scheduler.tick_interval);
    // Close the window first, so a reader never pairs a new thread with an old deadline.
    g_script_bridge.pin_hint_until.store(std::numeric_limits<int64_t>::min(), std::memory_order_release);
    g_script_bridge.pin_hint.store(until == std::chrono::steady_clock::time_point::min() ? 0u : pin.pinned,
                                   std::memory_order_release);
    g_script_bridge.pin_hint_until.store(until.time_since_epoch().count(), std::memory_order_release);
}

// True when another script thread holds the rich pin right now: this visit
// would only be turned away by RichThreadPin::observe, so skip the dispatch block.
bool other_thread_holds_pin(uintptr_t thread) noexcept
{
    const uintptr_t pinned = g_script_bridge.pin_hint.load(std::memory_order_acquire);
    if (pinned == 0u || pinned == thread)
        return false;
    const int64_t until = g_script_bridge.pin_hint_until.load(std::memory_order_acquire);
    return std::chrono::steady_clock::now().time_since_epoch().count() < until;
}

// Acquires dispatch_lock once no script thread is inside a tick, and resets
// scheduler.rich_pin before returning. The lock stays held: the caller nulls
// the bridge, then clears it. script_tick_detour() mutates rich_pin under
// dispatch_lock (not g_core_dispatch_mutex); taking dispatch_lock outside
// g_core_dispatch_mutex preserves that order. False on timeout, lock not held.
bool quiesce_script_bridge(std::chrono::milliseconds timeout) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (g_script_bridge.in_dispatch.load(std::memory_order_acquire) == 0u &&
            !g_script_bridge.dispatch_lock.test_and_set(std::memory_order_acquire)) {
            // Story ticks bump in_dispatch without dispatch_lock. Recheck after
            // the acquire so a tick that entered in that window is not declared done.
            if (g_script_bridge.in_dispatch.load(std::memory_order_acquire) == 0u) {
                g_script_bridge.scheduler.rich_pin.reset();
                publish_pin_hint();
                return true;
            }
            g_script_bridge.dispatch_lock.clear(std::memory_order_release);
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::yield();
    }
}

// 500 ms is only how long we wait before saying so. A tick still inside
// core->dispatch (scriptWait yields the fiber and keeps in_dispatch) must not
// come back onto a freed Core, so a timeout is not permission to null it.
// A few more tries, then keep waiting: pointers are cleared only once the
// detour has left, and this stack frame (Core, spawners, text labels) stays up.
void clear_script_bridge() noexcept
{
    g_script_bridge.active.store(false, std::memory_order_release);
    bool quiesced = quiesce_script_bridge(std::chrono::milliseconds(500));
    if (!quiesced) {
        log_runtime_message(
            VISE_LOG_WARN,
            "script-thread shutdown: a tick still holds core after 500 ms "
            "(in_dispatch or dispatch_lock); not releasing core, spawners, or text labels");
        for (uint32_t attempt = 0u; attempt < 4u && !quiesced; ++attempt)
            quiesced = quiesce_script_bridge(std::chrono::milliseconds(500));
    }
    if (!quiesced) {
        log_runtime_message(
            VISE_LOG_WARN,
            "script-thread shutdown: dispatch still in flight; core stays alive and "
            "vise_core stays loaded until the game exits");
        uint32_t waits = 0u;
        while (!quiesced) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            quiesced = quiesce_script_bridge(std::chrono::milliseconds(500));
            ++waits;
            if (waits % 10u == 0u) {
                log_runtime_message(
                    VISE_LOG_WARN,
                    "script-thread shutdown: still inside a script tick; core was not released");
            }
        }
    }
    {
        std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
        g_script_bridge.ped_spawn = nullptr;
        g_script_bridge.object_spawn = nullptr;
        g_script_bridge.item_give = nullptr;
        g_script_bridge.core = nullptr;
        g_script_bridge.story = nullptr;
        g_script_bridge.text_labels = nullptr;
    }
    g_script_bridge.dispatch_lock.clear(std::memory_order_release);
}

// Called on the script thread while a tick is due. True when the game script
// running now has a resource container (or when the profile names no check).
bool script_context_ready(std::chrono::steady_clock::time_point now) noexcept
{
    if (g_script_bridge.context_probe_faulted.load(std::memory_order_acquire))
        return false;
    void* const probe = g_script_bridge.context_probe.load(std::memory_order_acquire);
    if (!probe)
        return true;

    ScriptContextProbeCall call{reinterpret_cast<Gta6ScriptContainerFn>(probe), nullptr};
    const auto report = vise::core::invoke_guarded(script_context_probe_thunk, &call);
    if (report.faulted) {
        g_script_bridge.context_probe_faulted.store(true, std::memory_order_release);
        log_runtime_fault("script-context check faulted; script ticks stopped", probe, report);
        return false;
    }

    if (call.container != nullptr) {
        if (g_script_bridge.warned_waiting) {
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - g_script_bridge.waiting_since);
            try {
                log_runtime_message(VISE_LOG_INFO,
                                    "script ticks resumed: a game script with a resource container ran after " +
                                        std::to_string(waited.count()) + " ms");
            } catch (...) {
            }
        }
        g_script_bridge.waiting = false;
        g_script_bridge.warned_waiting = false;
        return true;
    }

    ++g_script_bridge.window_passed;
    if (!g_script_bridge.waiting) {
        g_script_bridge.waiting = true;
        g_script_bridge.waiting_since = now;
    } else if (!g_script_bridge.warned_waiting &&
               now - g_script_bridge.waiting_since >= std::chrono::seconds(5)) {
        g_script_bridge.warned_waiting = true;
        log_runtime_message(VISE_LOG_WARN,
                            "script ticks paused: no game script with a resource container has run for 5 s");
    }
    return false;
}

// For the first minute with the check on: how many ticks ran and how many
// script contexts were passed over, every 10 s.
void report_script_context_window(std::chrono::steady_clock::time_point now) noexcept
{
    if (!g_script_bridge.context_probe.load(std::memory_order_acquire))
        return;
    ++g_script_bridge.window_ticks;
    if (g_script_bridge.window_start == std::chrono::steady_clock::time_point{}) {
        g_script_bridge.window_start = now;
        return;
    }
    if (now - g_script_bridge.window_start < std::chrono::seconds(10))
        return;
    const uint32_t target_hz = g_script_bridge.configured_tick_hz;
    const bool low_rate =
        target_hz >= 10u &&
        (g_script_bridge.window_ticks * 2u < static_cast<uint64_t>(target_hz) * 10u);
    if (g_script_bridge.reports < 6u || (low_rate && g_script_bridge.low_rate_warnings < 3u)) {
        if (g_script_bridge.reports < 6u)
            ++g_script_bridge.reports;
        if (low_rate)
            ++g_script_bridge.low_rate_warnings;
        try {
            char rate_buf[48]{};
            const double actual_hz = static_cast<double>(g_script_bridge.window_ticks) / 10.0;
            if (target_hz == 0u)
                std::snprintf(rate_buf, sizeof(rate_buf), "%.1f Hz, every game frame", actual_hz);
            else
                std::snprintf(rate_buf, sizeof(rate_buf), "%.1f Hz / target %u Hz", actual_hz,
                              target_hz);
            log_runtime_message(
                low_rate ? VISE_LOG_WARN : VISE_LOG_INFO,
                std::string(low_rate ? "script ticks below configured tick_hz: "
                                     : "script ticks: ") +
                    std::to_string(g_script_bridge.window_ticks) + " in the last 10 s (" +
                    rate_buf + "); " + std::to_string(g_script_bridge.window_passed) +
                    " game script contexts passed over (no resource container)");
        } catch (...) {
        }
    }
    g_script_bridge.window_start = now;
    g_script_bridge.window_ticks = 0u;
    g_script_bridge.window_passed = 0u;
}

bool pin_vise_core() noexcept;
#include "vehicle_labels.inc"

constexpr uint64_t kGetFrameCountHash = 0x030EFF3E882056A7ull;  // MISC::GET_FRAME_COUNT

struct FrameCountRead {
    const vise::core::NativeRegistry* registry = nullptr;
    bool ok = false;
    uint32_t frame = 0u;
};

void read_frame_count_thunk(void* user)
{
    auto& read = *static_cast<FrameCountRead*>(user);
    vise::core::NativeCallContext ctx{};
    if (read.registry->invoke(kGetFrameCountHash, ctx) == VISE_OK && ctx.return_count >= 1u) {
        read.frame = static_cast<uint32_t>(ctx.returns[0]);
        read.ok = true;
    }
}

// The game's frame number, from the script thread about to run (TLS and script
// context already checked). Empty when the native is not there or faults, or
// once shutdown has begun. Under g_core_dispatch_mutex, as the dispatch is:
// clear_script_bridge() clears `core` under it, so a visit that outlives its
// drain wait never reads through a released Core or registry. The caller does
// not hold the mutex (the dispatch block takes it after this returns).
std::optional<uint32_t> read_game_frame_count() noexcept
{
    std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
    if (!g_script_bridge.active.load(std::memory_order_acquire))
        return std::nullopt;
    const auto* registry = g_script_bridge.core ? g_script_bridge.core->native_registry() : nullptr;
    if (!registry || !registry->contains(kGetFrameCountHash))
        return std::nullopt;
    FrameCountRead read{};
    read.registry = registry;
    if (vise::core::invoke_guarded(read_frame_count_thunk, &read).faulted || !read.ok)
        return std::nullopt;
    return read.frame;
}

thread_local bool g_in_story_tick = false;
thread_local uintptr_t g_active_script_thread = 0u;

void script_tick_detour(void* script_thread)
{
    auto* orig = reinterpret_cast<Gta6ScriptInterpFn>(g_script_bridge.original_interp.load(std::memory_order_acquire));

    // Story work needs its own interpreter visit even when the trainer is
    // dispatching on a different game script. VM calls can reenter this hook.
    thread_local bool in_vise_tick = false;
    if (g_in_story_tick) {
        if (orig)
            orig(script_thread);
        return;
    }
    if (!in_vise_tick && g_script_bridge.active.load(std::memory_order_acquire)) {
        // Same shape as the plugin DispatchScopeGuard: a throw from story->tick
        // must not leave in_dispatch elevated or the shutdown drain never finishes.
        struct StoryInDispatchGuard {
            bool tick_flag = false;
            StoryInDispatchGuard() noexcept
            {
                g_script_bridge.in_dispatch.fetch_add(1u, std::memory_order_acq_rel);
            }
            ~StoryInDispatchGuard() noexcept
            {
                if (tick_flag)
                    g_in_story_tick = false;
                g_script_bridge.in_dispatch.fetch_sub(1u, std::memory_order_acq_rel);
            }
        } story_guard;
        if (g_script_bridge.active.load(std::memory_order_acquire) &&
            g_script_bridge.story && g_script_bridge.story->pending()) {
            g_in_story_tick = true;
            story_guard.tick_flag = true;
            g_script_bridge.story->tick(reinterpret_cast<uintptr_t>(script_thread));
        }
    }

    // Runs on every interpreter visit, including while the menu is closed.
    // A fault in the map-row drain must not kill the script thread.
    (void)vise::core::invoke_guarded([](void*) { vise::core::game_ui_map_rows_tick(); }, nullptr);

    // Dispatch VISE plugins BEFORE orig(script_thread) executes.
    // At entry to scrThread_interp (0x03DE2550), tls[0]+0x1478 == script_thread, m_vmState == 1,
    // and m_pCurrentFrame (+0x48) holds the live scrCodeFrame with a valid scrProgram*.
    // After orig(script_thread) returns, a finished frame has already popped +0x48 below
    // m_pFrameStackBase (+0x40), causing vtable[4]() (GetProgram) to walk off the frame stack.
    if (g_script_bridge.active.load(std::memory_order_acquire)) {
        if (!in_vise_tick && !other_thread_holds_pin(reinterpret_cast<uintptr_t>(script_thread)) &&
            !g_script_bridge.dispatch_lock.test_and_set(std::memory_order_acquire)) {
            g_script_bridge.in_dispatch.fetch_add(1u, std::memory_order_acq_rel);
            struct DispatchScopeGuard {
                bool& reentrancy_flag;
                ~DispatchScopeGuard() noexcept
                {
                    reentrancy_flag = false;
                    publish_pin_hint();
                    g_script_bridge.in_dispatch.fetch_sub(1u, std::memory_order_acq_rel);
                    g_script_bridge.dispatch_lock.clear(std::memory_order_release);
                }
            } guard{in_vise_tick};

            if (g_script_bridge.active.load(std::memory_order_acquire) && g_script_bridge.core) {
                const auto now = std::chrono::steady_clock::now();
                const auto thread_key = reinterpret_cast<uintptr_t>(script_thread);
                // game_tick = frame: each visit of the pinned rich thread is a game
                // frame, so it ticks whether or not tick_interval has passed.
                const bool frame_visit =
                    g_script_bridge.scheduler.is_frame_visit(now, thread_key);
                const bool due = g_script_bridge.scheduler.is_due(now) || frame_visit;
                // While a full rich thread is pinned and still inside the fallback
                // window, every other thread is one pointer compare and nothing else.
                const auto pin_gate = g_script_bridge.scheduler.rich_pin.observe(
                    now, g_script_bridge.scheduler.tick_interval, thread_key, due);
                // A due tick also waits for a game script that has a resource container
                // (see script_context_ready). The interpreter's caller (0x03DE1F10) has
                // already made this script the current one, so the check holds before
                // orig() runs. Only such scripts reach the scheduler, which still prefers
                // the rich gameplay script among them. The pinned thread is always
                // among those that get checked, so a reused scrThread* cannot stay pinned.
                if (pin_gate == vise::core::RichThreadPin::Gate::proceed && due) {
                    std::optional<uint32_t> game_frame;
                    if (!has_valid_title_thread_tls() || !script_context_ready(now)) {
                        g_script_bridge.scheduler.rich_pin.note_context_blocked(
                            now, g_script_bridge.scheduler.tick_interval, thread_key);
                    } else if (g_script_bridge.scheduler.every_frame &&
                               (game_frame = read_game_frame_count()).has_value() &&
                               g_script_bridge.scheduler.ticked_in_frame(*game_frame)) {
                        // game_tick = frame: this game frame already had its tick (the
                        // game enters some script threads twice in a frame).
                    } else {
                        ScriptThreadProbeContext probe{};
                        probe.script_thread = script_thread;
                        probe.img_base = g_script_bridge.image_base;
                        probe.img_size = g_script_bridge.image_size;
                        probe.want_script_hash = !g_script_bridge.logged_rich_program.load(std::memory_order_relaxed);
                        const auto probe_report = vise::core::invoke_guarded(probe_script_thread_thunk, &probe);
                        if (probe_report.faulted) {
                            g_script_bridge.region_cache.fill(ScriptReadableRegionEntry{});
                            g_script_bridge.region_cache_cursor = 0u;
                            g_script_bridge.cached_vtbl = 0u;
                            g_script_bridge.cached_get_program_fn = 0u;
                        }
                        bool scan_faulted = false;
                        const bool vm_running =
                            !probe_report.faulted && probe.usable && probe.vm_state == 1u;
                        const uint8_t task_flags = vm_running
                            ? lookup_program_task_flags_locked(probe.program, probe.range_count,
                                                               scan_faulted)
                            : 0u;
                        const bool has_ped = (task_flags & kScriptTaskFlagPed) != 0u;
                        const bool has_obj = (task_flags & kScriptTaskFlagObject) != 0u;
                        const bool has_veh = (task_flags & kScriptTaskFlagVehicle) != 0u;

                        const bool clean = !probe_report.faulted && probe.usable && !scan_faulted;
                        const auto decision = clean
                            ? g_script_bridge.scheduler.evaluate(
                                now, vm_running, has_ped, has_obj, has_veh, frame_visit)
                            : vise::core::ScriptTickDecision::defer;
                        const bool full_rich =
                            (decision == vise::core::ScriptTickDecision::dispatch_rich) &&
                            vm_running && has_ped && has_obj && has_veh;
                        auto& pin = g_script_bridge.scheduler.rich_pin;
                        if (full_rich && thread_key != pin.pinned &&
                            !g_script_bridge.scheduler.every_frame)
                            game_frame = read_game_frame_count();
                        pin.note_probed(now, thread_key, full_rich, game_frame);

                        if (vise::core::is_dispatch_decision(decision)) {
                            if (full_rich && pin.pinned == thread_key &&
                                !g_script_bridge.logged_rich_program.exchange(true, std::memory_order_acq_rel)) {
                                try {
                                    log_runtime_info(
                                        "script-thread bridge locked onto rich scrProgram=" +
                                        format_hex_u64(static_cast<uint64_t>(probe.program)) +
                                        " (script_hash=" + format_hex_u32(probe.script_hash) +
                                        ", ped_task=" + std::string(has_ped ? "true" : "false") +
                                        ", obj_task=" + std::string(has_obj ? "true" : "false") +
                                        ", veh_task=" + std::string(has_veh ? "true" : "false") +
                                        ", ranges=" + std::to_string(probe.range_count) + ")");
                                } catch (...) {
                                }
                            }

                            const double dt_seconds = g_script_bridge.scheduler.commit_dispatch(now);
                            if (game_frame.has_value())
                                g_script_bridge.scheduler.note_tick_frame(*game_frame);

                            in_vise_tick = true;
                            g_active_script_thread = reinterpret_cast<uintptr_t>(script_thread);
                            try {
                                std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                                if (g_script_bridge.active.load(std::memory_order_acquire) && g_script_bridge.core) {
                                    if (g_script_bridge.ped_spawn)
                                        vise::core::collect_ped_tasks(*g_script_bridge.ped_spawn);
                                    if (g_script_bridge.object_spawn)
                                        vise::core::collect_object_tasks(*g_script_bridge.object_spawn);
                                    if (g_script_bridge.item_give)
                                        vise::core::collect_item_tasks(*g_script_bridge.item_give);
                                    if (g_script_bridge.story)
                                        g_script_bridge.story->sample_mission_flag();
                                    (void)g_script_bridge.core->dispatch(dt_seconds);
                                    note_perf_hitch(*g_script_bridge.core);
                                    replay_held_story_saves();
                                    vise::core::game_ui_game_thread_tick(g_game_ui);
                                    // Game text labels a script gave words: point them
                                    // at those words again if the game reloaded its
                                    // tables (at most once a second).
                                    if (g_script_bridge.text_labels) {
                                        vehicle_labels::start(*g_script_bridge.text_labels);
                                        vise::core::keep_text_labels(*g_script_bridge.text_labels, now);
                                    }
                                    vise::core::keep_native_items();
                                    vise::core::keep_native_store();
                                }
                            } catch (...) {
                            }
                            g_active_script_thread = 0u;
                            in_vise_tick = false;

                            const uint64_t ticks =
                                g_script_bridge.total_ticks.fetch_add(1u, std::memory_order_relaxed) + 1u;
                            publish_runtime_tick_count(ticks);
                            report_script_context_window(now);
                        }
                    }
                }
            }
        }
    }

    if (orig)
        orig(script_thread);
}

std::string path_to_utf8(const std::filesystem::path& path)
{
    const auto utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

std::filesystem::path utf8_to_path(std::string_view utf8)
{
    std::u8string u8;
    u8.reserve(utf8.size());
    for (char ch : utf8)
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
    return std::filesystem::path(u8);
}

std::string format_hex_u32(uint32_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x00000000";
    for (std::size_t i = 0; i < 8u; ++i) {
        const unsigned shift = static_cast<unsigned>((7u - i) * 4u);
        out[2u + i] = digits[(value >> shift) & 0x0Fu];
    }
    return out;
}

std::string format_hex_u64(uint64_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x0000000000000000";
    for (std::size_t i = 0; i < 16u; ++i) {
        const unsigned shift = static_cast<unsigned>((15u - i) * 4u);
        out[2u + i] = digits[(value >> shift) & 0x0Fu];
    }
    return out;
}

struct CodeHeaderCopy {
    const void* src = nullptr;
    void* dst = nullptr;
    std::size_t length = 0u;
};

void copy_code_headers_thunk(void* user)
{
    auto& copy = *static_cast<CodeHeaderCopy*>(user);
    std::memcpy(copy.dst, copy.src, copy.length);
}

// Appends the readable runs of [rva, rva + size): committed, readable, no
// guard page. Neighbouring readable regions are one run even when their
// protections differ (a hooked page), so a pattern isn't cut in two.
void append_readable_runs(uint64_t image_base, uint32_t rva, uint32_t size,
                          std::vector<vise::core::CodeRange>& out)
{
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    const uint64_t end = image_base + rva + size;
    uint64_t cursor = image_base + rva;
    uint64_t run_start = 0u;
    bool in_run = false;
    const auto close_run = [&](uint64_t run_end) {
        if (in_run && run_end > run_start) {
            out.push_back(vise::core::CodeRange{static_cast<uint32_t>(run_start - image_base),
                                                static_cast<uint32_t>(run_end - run_start)});
        }
        in_run = false;
    };
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cursor)), &mbi,
                         sizeof(mbi)) == 0)
            break;
        const uint64_t region_end = std::min<uint64_t>(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize,
            end);
        if (region_end <= cursor)
            break;
        const bool ok = mbi.State == MEM_COMMIT &&
                        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0u &&
                        (mbi.Protect & readable) != 0u;
        if (ok && !in_run) {
            run_start = cursor;
            in_run = true;
        } else if (!ok) {
            close_run(cursor);
        }
        cursor = region_end;
    }
    close_run(cursor);
}

// The game's executable code, for the profile's code patterns: the readable
// parts of the executable sections its headers list. Empty, with `problem`
// set, when the headers can't be read or no code can.
std::vector<vise::core::CodeRange> game_code_ranges(uint64_t image_base, uint32_t image_size,
                                                    std::string& problem)
{
    constexpr std::size_t header_bytes = 0x1000u;
    std::array<std::byte, header_bytes> headers{};
    CodeHeaderCopy copy{reinterpret_cast<const void*>(static_cast<uintptr_t>(image_base)),
                        headers.data(), header_bytes};
    if (image_size < header_bytes ||
        !is_readable_addr(static_cast<uintptr_t>(image_base), header_bytes) ||
        vise::core::invoke_guarded(copy_code_headers_thunk, &copy).faulted) {
        problem = "the game's headers can't be read";
        return {};
    }
    const auto sections = vise::core::executable_code_ranges(headers, image_size);
    std::vector<vise::core::CodeRange> runs;
    for (const auto& section : sections)
        append_readable_runs(image_base, section.rva, section.size, runs);
    if (runs.empty())
        problem = sections.empty() ? "the game's headers list no executable code"
                                   : "none of the game's code can be read";
    return runs;
}

struct LocateCall {
    std::span<const vise::core::LocatorStep> steps;
    const vise::core::LocatorImage* image = nullptr;
    vise::core::LocatorResult result{};
};

void locate_thunk(void* user)
{
    auto& call = *static_cast<LocateCall*>(user);
    call.result = vise::core::locate_code(call.steps, *call.image);
}

// Runs a locator on the game's code, under the fault guard.
vise::core::LocatorResult locate_in_game(std::span<const vise::core::LocatorStep> steps,
                                         uint64_t image_base, uint32_t image_size,
                                         std::span<const vise::core::CodeRange> code)
{
    const vise::core::LocatorImage image{
        std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(image_base)), image_size),
        code};
    LocateCall call{steps, &image, {}};
    const auto report = vise::core::invoke_guarded(locate_thunk, &call);
    if (report.faulted) {
        vise::core::LocatorResult failed{};
        failed.error = "reading the game's code faulted (" +
                       vise::core::format_fault_report(report) + ")";
        return failed;
    }
    return std::move(call.result);
}

// ViceHook nativeWatch delivery. The bridge passes a post-call trampoline.
// Game-script calls reach it only through the verified interpreter hook below
// (ScriptTraceHook, build 1.0.2.1). No watch is reported as installed unless
// that hook is actually on.
struct VhNativeTap {
    std::mutex mutex;
    vise_vh_native_post_fn post = nullptr;
    void* post_ctx = nullptr;
    std::vector<uint64_t> ids;
    std::atomic<uint32_t> count{0u};
};

VhNativeTap g_vh_native_tap;

void vh_native_tap_after(void* handler, Gta6NativeCallCtx* ctx) noexcept;
int vh_native_watch_bind(uint64_t id, int add, vise_vh_native_post_fn post, void* post_ctx) noexcept;
void vh_native_tap_shutdown() noexcept;

// ---------------------------------------------------------------------------
// Native watch: read-only logging of selected game natives.
//
// Each profile "native_watch" entry hooks one native handler with a NearHook.
// When the game calls it, the detour logs the call's argument slots and a few
// levels of memory behind each pointer argument, then runs the original
// handler unchanged. It only reads, through guarded copies of committed,
// readable pages, and changes nothing the game sees.
// ---------------------------------------------------------------------------

struct NativeWatchState {
    std::string name;
    uint64_t image_base = 0u;
    uint64_t image_size = 0u;
    vise::core::NearHook hook;
    std::atomic<void*> original{nullptr};
    std::atomic<uint32_t> calls{0u};
    std::atomic<uint32_t> dumps{0u};
    std::atomic<uint64_t> last_fingerprint{0u};
};

std::atomic<uint32_t> g_native_watch_in_flight{0u};

// Full dumps per native; later calls are only counted, as are repeats of the
// call dumped last.
constexpr uint32_t kNativeWatchMaxDumps = 24u;
constexpr std::size_t kNativeWatchMaxLines = 80u;
constexpr int kNativeWatchMaxDepth = 3;

struct GuardedCopy {
    const void* src = nullptr;
    void* dst = nullptr;
    std::size_t length = 0u;
};

void guarded_copy_thunk(void* user)
{
    auto& copy = *static_cast<GuardedCopy*>(user);
    std::memcpy(copy.dst, copy.src, copy.length);
}

bool watch_address_plausible(uint64_t address) noexcept
{
    return address >= 0x10000u && address <= 0x00007FFFFFFEFFFFull;
}

// Committed and readable, with no guard page (touching one would take the
// guard away from the thread that owns it).
bool watch_range_readable(uint64_t address, std::size_t length) noexcept
{
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    const uint64_t end = address + length;
    if (end < address)
        return false;
    uint64_t cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cursor)), &mbi,
                         sizeof(mbi)) == 0)
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u || (mbi.Protect & readable) == 0u)
            return false;
        const uint64_t region_end =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
        if (region_end <= cursor)
            return false;
        cursor = region_end;
    }
    return true;
}

// Copies up to `length` bytes from `address`; when the whole range isn't
// readable, falls back to the bytes before the next page boundary. Returns the
// number of bytes copied (0 when nothing could be read).
std::size_t watch_read(uint64_t address, void* out, std::size_t length) noexcept
{
    if (length == 0u || !watch_address_plausible(address))
        return 0u;
    std::size_t want = length;
    if (!watch_range_readable(address, want)) {
        const uint64_t to_page_end = 0x1000u - (address & 0xFFFu);
        if (to_page_end >= want || !watch_range_readable(address, to_page_end))
            return 0u;
        want = static_cast<std::size_t>(to_page_end);
    }
    GuardedCopy copy{reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), out, want};
    return vise::core::invoke_guarded(guarded_copy_thunk, &copy).faulted ? 0u : want;
}

#if VISE_NEAR_HOOK_WIN64
void vh_native_tap_after(void* handler, Gta6NativeCallCtx* ctx) noexcept
{
    if (!handler || !ctx || g_vh_native_tap.count.load(std::memory_order_acquire) == 0u)
        return;
    const uint64_t hash = traced_hash(handler);
    if (hash == 0u)
        return;

    vise_vh_native_post_fn post = nullptr;
    void* post_ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vh_native_tap.mutex);
        if (!g_vh_native_tap.post ||
            std::find(g_vh_native_tap.ids.begin(), g_vh_native_tap.ids.end(), hash) ==
                g_vh_native_tap.ids.end()) {
            return;
        }
        post = g_vh_native_tap.post;
        post_ctx = g_vh_native_tap.post_ctx;
    }

    Gta6NativeCallCtx frame{};
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) != sizeof(frame) ||
        frame.arg_count < 0)
        return;
    const uint32_t argc = std::min<uint32_t>(static_cast<uint32_t>(frame.arg_count),
                                             VISE_NATIVE_MAX_ARGS);
    uint64_t args[VISE_NATIVE_MAX_ARGS]{};
    if (argc != 0u) {
        const std::size_t bytes = static_cast<std::size_t>(argc) * sizeof(uint64_t);
        if (watch_read(reinterpret_cast<uintptr_t>(frame.args), args, bytes) != bytes)
            return;
    }
    uint64_t ret = 0u;
    if (frame.result)
        (void)watch_read(reinterpret_cast<uintptr_t>(frame.result), &ret, sizeof(ret));

    struct Delivery {
        vise_vh_native_post_fn post;
        void* post_ctx;
        uint64_t hash;
        const uint64_t* args;
        uint32_t argc;
        uint64_t ret;
    } delivery{post, post_ctx, hash, argc != 0u ? args : nullptr, argc, ret};
    (void)vise::core::invoke_guarded([](void* user) {
        const auto& call = *static_cast<const Delivery*>(user);
        call.post(call.post_ctx, call.hash, call.args, call.argc, call.ret);
    }, &delivery);
}

bool hold_story_save(uint64_t hash, Gta6NativeCallCtx* ctx) noexcept
{
    unsigned index = 2;
    Gta6NativeCallCtx frame{};
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) != sizeof(frame) ||
        !frame.result)
        return false;
    if (hash == vise::natives::MISC::_PLM_QUEUE_SAVEGAME_OPERATION) {
        uint32_t op = 0;
        if (frame.arg_count != 1 ||
            watch_read(reinterpret_cast<uintptr_t>(frame.args), &op, sizeof(op)) != sizeof(op) ||
            op > 1)
            return false;
        index = op;
    } else if (frame.arg_count != 0) {
        return false;
    }
    if (!g_story_save_hold.intercept(index))
        return false;
    const uint64_t accepted = 1;
    GuardedCopy result{&accepted, frame.result, sizeof(accepted)};
    return !vise::core::invoke_guarded(guarded_copy_thunk, &result).faulted;
}

// The interpreter has already prepared RCX and the Win64 shadow space.
// Only tracer reads are guarded. The original handler retains its normal fault semantics.
void trace_script_call(Gta6NativeCallCtx* ctx, Gta6NativeHandlerFn handler)
{
    if (g_story_save_hold.enabled()) {
        const auto address = reinterpret_cast<uintptr_t>(handler);
        const uint64_t hash = address == g_story_save_operation.load(std::memory_order_relaxed)
            ? vise::natives::MISC::_PLM_QUEUE_SAVEGAME_OPERATION
            : address == g_story_autosave.load(std::memory_order_relaxed)
                ? vise::natives::MISC::_REQUEST_SCRIPT_SAVE : 0;
        if (hash && hold_story_save(hash, ctx))
            return;
    }
    const auto call_handler = [&]() {
        handler(ctx);
        vh_native_tap_after(reinterpret_cast<void*>(handler), ctx);
    };
    if (!g_tracer.is_enabled())
        return call_handler();
    const auto trace_read = [](const void* source, void* out, std::size_t length) noexcept {
#if defined(_MSC_VER)
        return vise::core::read_native_trace_memory(source, out, length);
#else
        return watch_read(reinterpret_cast<uintptr_t>(source), out, length) == length;
#endif
    };
    vise_native_trace_event_v1 event{};
    event.hash = traced_hash(reinterpret_cast<void*>(handler));
    Gta6NativeCallCtx frame{};
    if (!event.hash || !g_tracer.may_record_game_call(event.hash) ||
        !trace_read(ctx, &frame, sizeof(frame)) ||
        frame.arg_count < 0)
        return call_handler();

    event.source = VISE_NATIVE_TRACE_GAME_SCRIPT;
    event.arg_count = static_cast<uint32_t>(frame.arg_count);
    const auto bytes = std::min(event.arg_count, 4u) * sizeof(uint64_t);
    if (bytes && !trace_read(frame.args, event.args, bytes))
        return call_handler();
    handler(ctx);
    uint64_t result = 0u;
    if (frame.result && trace_read(frame.result, &result, sizeof(result)))
        event.result = result;
    g_tracer.record_event(event);
    vh_native_tap_after(reinterpret_cast<void*>(handler), ctx);
}

// Reuse NearHook's suspended, atomic patch primitive. The jump covers five
// bytes of a six-byte pair. Execution resumes after both instructions.
struct ScriptTraceHook {
    static constexpr uintptr_t site_rva = 0x03DE7503;
    static constexpr std::array<uint8_t, 14> expected{
        0x48, 0x8d, 0x8c, 0x24, 0xa8, 0, 0, 0, // lea rcx,[rsp+a8h]
        0xc5, 0xf8, 0x77, 0x41, 0xff, 0xd7      // vzeroupper / call r15
    };
    static constexpr size_t offset = 8;
    uint8_t* site = nullptr;
    std::array<uint8_t, 14> patched = expected;
    bool installed = false;
    bool ready = false;
    std::mutex mutex;

    bool prepare() noexcept
    {
        namespace mem = vise::core::hook_memory;
        const auto address = reinterpret_cast<uintptr_t>(site);
        if ((address & 7u) > 3u)
            return false;
        mem::ExecutableBlock block(address);
        auto* stub = block.data();
        int32_t displacement{};
        if (!stub || !mem::rel32(address + offset + 5, reinterpret_cast<uintptr_t>(stub),
                                 displacement))
            return false;
        // Keep the original stack alignment and use a real call/return pair.
        const uint8_t prefix[]{
            0xc5, 0xf8, 0x77, // vzeroupper
            0x4c, 0x89, 0xfa, // mov rdx,r15
            0x48, 0xb8        // mov rax,imm64
        };
        const auto detour = reinterpret_cast<uintptr_t>(&trace_script_call);
        std::memcpy(stub, prefix, sizeof(prefix));
        std::memcpy(stub + sizeof(prefix), &detour, sizeof(detour));
        stub[16] = 0xff;
        stub[17] = 0xd0; // call rax
        mem::write_abs_jmp64(stub + 18, address + expected.size());
        if (!block.make_executable())
            return false;
        patched[offset] = 0xe9;
        std::memcpy(patched.data() + offset + 1, &displacement, sizeof(displacement));
        block.retain(); // pinned like the DLL, including calls returning after detach
        ready = true;
        return true;
    }

    bool toggle(bool on) noexcept
    {
        std::scoped_lock lock(mutex);
        on = on || g_story_save_hold.enabled() ||
             g_vh_native_tap.count.load(std::memory_order_acquire) != 0u;
        if (installed == on || !site)
            return installed;
        const auto& before = on ? expected : patched;
        const auto& after = on ? patched : expected;
        GuardedCompare cmp{site, before.data(), before.size(), false};
        if (vise::core::invoke_guarded(guarded_compare_thunk, &cmp).faulted || !cmp.equal ||
            (!ready && !prepare()))
            return installed;
        const auto result = vise::core::hook_memory::patch_code(
            site, before, offset, std::span(after).subspan(offset, 5));
        if (result.committed)
            installed = on;
        return installed;
    }
};

ScriptTraceHook g_script_trace;
#endif

int vh_native_watch_bind(uint64_t id, int add, vise_vh_native_post_fn post, void* post_ctx) noexcept
{
    if (id == 0u)
        return 0;
#if !VISE_NEAR_HOOK_WIN64
    (void)add;
    (void)post;
    (void)post_ctx;
    return 0;
#else
    if (add) {
        if (!post || !g_script_trace.site)
            return 0;
        bool armed = false;
        bool inserted = false;
        {
            std::lock_guard<std::mutex> lock(g_vh_native_tap.mutex);
            g_vh_native_tap.post = post;
            g_vh_native_tap.post_ctx = post_ctx;
            const auto found = std::find(g_vh_native_tap.ids.begin(), g_vh_native_tap.ids.end(), id);
            if (found == g_vh_native_tap.ids.end()) {
                try {
                    g_vh_native_tap.ids.push_back(id);
                    armed = true;
                    inserted = true;
                } catch (...) {
                    armed = false;
                }
            } else {
                armed = true;
            }
            // Publish count BEFORE toggling the hook so a concurrent remove on
            // another thread cannot observe count == 0 and uninstall the hook.
            g_vh_native_tap.count.store(static_cast<uint32_t>(g_vh_native_tap.ids.size()),
                                        std::memory_order_release);
        }
        if (!armed)
            return 0;
        if (!g_script_trace.toggle(true)) {
            if (inserted) {
                std::lock_guard<std::mutex> lock(g_vh_native_tap.mutex);
                const auto found =
                    std::find(g_vh_native_tap.ids.begin(), g_vh_native_tap.ids.end(), id);
                if (found != g_vh_native_tap.ids.end())
                    g_vh_native_tap.ids.erase(found);
                if (g_vh_native_tap.ids.empty())
                    g_vh_native_tap.post = nullptr;
                g_vh_native_tap.count.store(static_cast<uint32_t>(g_vh_native_tap.ids.size()),
                                            std::memory_order_release);
            }
            return 0;
        }
        return 1;
    }

    bool empty = false;
    {
        std::lock_guard<std::mutex> lock(g_vh_native_tap.mutex);
        const auto found = std::find(g_vh_native_tap.ids.begin(), g_vh_native_tap.ids.end(), id);
        if (found != g_vh_native_tap.ids.end())
            g_vh_native_tap.ids.erase(found);
        if (g_vh_native_tap.ids.empty())
            g_vh_native_tap.post = nullptr;
        g_vh_native_tap.count.store(static_cast<uint32_t>(g_vh_native_tap.ids.size()),
                                    std::memory_order_release);
        empty = g_vh_native_tap.ids.empty();
    }
    if (empty)
        (void)g_script_trace.toggle(g_tracer.is_enabled());
    return 1;
#endif
}

void vh_native_tap_shutdown() noexcept
{
    {
        std::lock_guard<std::mutex> lock(g_vh_native_tap.mutex);
        g_vh_native_tap.ids.clear();
        g_vh_native_tap.post = nullptr;
        g_vh_native_tap.post_ctx = nullptr;
        g_vh_native_tap.count.store(0u, std::memory_order_release);
    }
#if VISE_NEAR_HOOK_WIN64
    if (g_script_trace.site)
        (void)g_script_trace.toggle(g_tracer.is_enabled());
#endif
}

#if !VISE_NEAR_HOOK_WIN64
void vh_native_tap_after(void*, Gta6NativeCallCtx*) noexcept {}
#endif

// 1.0.2.1 checks job->state == 1 before accepting another free-roam autosave.
// The job slot is bound only when the game's RIP-relative check matches.
int autosave_running() noexcept
{
    const auto slot = g_autosave_job_slot.load(std::memory_order_acquire);
    uintptr_t job = 0;
    if (!slot || watch_read(slot, &job, sizeof(job)) != sizeof(job))
        return -1;
    if (!job)
        return 0;
    uint32_t state = 0;
    return watch_read(job + 8, &state, sizeof(state)) == sizeof(state) ? state == 1u : -1;
}

void replay_held_story_saves() noexcept
{
    if (!g_story_save_hold.enabled())
        return;
    g_story_save_hold.tick([](unsigned index) {
        const auto address = index < 2 ? g_story_save_operation.load(std::memory_order_relaxed)
                                       : g_story_autosave.load(std::memory_order_relaxed);
        vise::core::NativeCallContext ctx{};
        if (index < 2) {
            ctx.arg_count = 1;
            ctx.args[0] = index;
        }
        return live_gta6_native_trampoline(reinterpret_cast<void*>(address), ctx) == VISE_OK &&
               ctx.returns[0] != 0;
    });
}

std::string format_hex_compact(uint64_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    if (value == 0u)
        return "0";
    char buf[16];
    std::size_t n = 0u;
    while (value != 0u) {
        buf[n++] = digits[value & 0x0Fu];
        value >>= 4u;
    }
    std::string out = "0x";
    while (n > 0u)
        out.push_back(buf[--n]);
    return out;
}

bool watch_in_image(const NativeWatchState& w, uint64_t value) noexcept
{
    return w.image_size != 0u && value >= w.image_base && value < w.image_base + w.image_size;
}

std::string format_watch_qword(const NativeWatchState& w, uint64_t value)
{
    if (watch_in_image(w, value))
        return "M+" + format_hex_compact(value - w.image_base);
    return format_hex_compact(value);
}

bool watch_text_byte(unsigned char c) noexcept
{
    return c >= 0x20u && c < 0x7Fu;
}

// A run of printable ASCII (one byte or one UTF-16 unit per char) that ends in
// a terminator or the buffer, at least 4 chars, at least 3 of them letters.
std::string watch_text_run(const unsigned char* bytes, std::size_t size, std::size_t stride)
{
    std::string text;
    std::size_t letters = 0u;
    std::size_t i = 0u;
    for (; i + stride <= size; i += stride) {
        const unsigned char c = bytes[i];
        if (!watch_text_byte(c) || (stride == 2u && bytes[i + 1u] != 0u))
            break;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            ++letters;
        text.push_back(static_cast<char>(c));
    }
    const bool terminated =
        i + stride > size || (bytes[i] == 0u && (stride == 1u || bytes[i + 1u] == 0u));
    if (text.size() < 4u || letters < 3u || !terminated)
        return {};
    if (text.size() > 96u) {
        text.resize(96u);
        text += "...";
    }
    return text;
}

// Text found at `address`: a C string, a UTF-16 string, or a script string
// with its chars after a 0x28-byte header (count at +8, stride at +0x10).
std::string describe_watch_text(uint64_t address)
{
    unsigned char bytes[0x28u + 0xC0u]{};
    const std::size_t got = watch_read(address, bytes, sizeof(bytes));
    if (got == 0u)
        return {};
    std::string text = watch_text_run(bytes, std::min<std::size_t>(got, 0xC0u), 1u);
    if (!text.empty())
        return "\"" + text + "\"";
    text = watch_text_run(bytes, std::min<std::size_t>(got, 0xC0u), 2u);
    if (!text.empty())
        return "u\"" + text + "\"";
    if (got > 0x28u) {
        uint32_t count = 0u;
        uint32_t stride = 0u;
        std::memcpy(&count, bytes + 8u, sizeof(count));
        std::memcpy(&stride, bytes + 0x10u, sizeof(stride));
        const std::size_t body = got - 0x28u;
        if (stride == 1u || stride == 2u) {
            text = watch_text_run(bytes + 0x28u, body, stride);
            if (!text.empty())
                return "str(count=" + std::to_string(count) + ",stride=" +
                       std::to_string(stride) + ")\"" + text + "\"";
        }
        text = watch_text_run(bytes + 0x28u, body, 1u);
        if (!text.empty())
            return "+0x28\"" + text + "\"";
    }
    return {};
}

struct WatchDump {
    const NativeWatchState* w = nullptr;
    std::string out;
    std::size_t lines = 0u;
    bool truncated = false;
};

void watch_emit(WatchDump& d, int depth, const std::string& line)
{
    if (d.lines >= kNativeWatchMaxLines) {
        d.truncated = true;
        return;
    }
    d.out += "\n  ";
    d.out.append(static_cast<std::size_t>(depth) * 2u, ' ');
    d.out += line;
    ++d.lines;
}

struct WatchNode {
    uint64_t address = 0u;
    int depth = 0;
    std::string path;
};

// Level by level from `root`, so every field of the object shows before the
// line budget runs out: one line of qwords per object (16, 8, then 6), with
// any text found there. Heap pointers are followed down to
// kNativeWatchMaxDepth; pointers into the game image (type descriptors,
// vtables) only from the root, and nothing behind them. The deepest level is
// printed only when it holds text. Paths read as arg0+0x18+0x10: the qword at
// offset 0x18 of arg0, then offset 0x10 of what it points to.
void watch_dump_tree(WatchDump& d, uint64_t root, const std::string& root_path)
{
    static constexpr std::size_t qwords_at_depth[] = {16u, 8u, 6u};
    static_assert(sizeof(qwords_at_depth) / sizeof(qwords_at_depth[0]) ==
                  static_cast<std::size_t>(kNativeWatchMaxDepth));

    std::vector<WatchNode> queue;
    std::vector<uint64_t> seen;
    queue.push_back(WatchNode{root, 0, root_path});
    for (std::size_t head = 0u; head < queue.size(); ++head) {
        if (d.lines >= kNativeWatchMaxLines) {
            d.truncated = true;
            return;
        }
        const WatchNode node = queue[head];
        if (std::find(seen.begin(), seen.end(), node.address) != seen.end())
            continue;
        seen.push_back(node.address);

        const std::string text = describe_watch_text(node.address);
        if (node.depth >= kNativeWatchMaxDepth) {
            if (!text.empty())
                watch_emit(d, node.depth,
                           node.path + " -> " + format_hex_compact(node.address) + " text " + text);
            continue;
        }

        const std::size_t want = qwords_at_depth[node.depth];
        uint64_t q[16]{};
        const std::size_t got =
            watch_read(node.address, q, want * sizeof(uint64_t)) / sizeof(uint64_t);
        std::string line = node.path + " -> " + format_watch_qword(*d.w, node.address) + ":";
        if (got == 0u) {
            watch_emit(d, node.depth, line + " unreadable");
            continue;
        }
        for (std::size_t i = 0u; i < got; ++i)
            line += " " + format_watch_qword(*d.w, q[i]);
        if (!text.empty())
            line += "  text " + text;
        watch_emit(d, node.depth, line);

        if (watch_in_image(*d.w, node.address))
            continue; // what an image pointer leads to is the game's own data
        for (std::size_t i = 0u; i < got; ++i) {
            const uint64_t v = q[i];
            if (!watch_address_plausible(v) || (v & 7u) != 0u)
                continue;
            if (watch_in_image(*d.w, v) && node.depth != 0)
                continue;
            if (queue.size() >= 512u)
                break;
            queue.push_back(
                WatchNode{v, node.depth + 1, node.path + "+" + format_hex_compact(i * 8u)});
        }
    }
}

uint64_t watch_fingerprint(const uint64_t* words, std::size_t count) noexcept
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0u; i < count; ++i) {
        h ^= words[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

// Logs one call before the original runs. Returns true when it was dumped (so
// the result is logged too).
bool native_watch_log_call(NativeWatchState& w, Gta6NativeCallCtx* ctx, uint32_t call_no)
{
    if (w.dumps.load(std::memory_order_relaxed) >= kNativeWatchMaxDumps)
        return false;

    Gta6NativeCallCtx frame{};
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) != sizeof(frame))
        return false;
    const auto argc = static_cast<std::size_t>(
        std::clamp<int32_t>(frame.arg_count, 0, static_cast<int32_t>(VISE_NATIVE_MAX_ARGS)));
    uint64_t args[VISE_NATIVE_MAX_ARGS]{};
    const std::size_t args_read =
        argc == 0u ? 0u
                   : watch_read(reinterpret_cast<uintptr_t>(frame.args), args,
                                argc * sizeof(uint64_t)) / sizeof(uint64_t);

    // Fingerprint: the argument slots plus the first 0x60 bytes behind the first one.
    uint64_t print_words[VISE_NATIVE_MAX_ARGS + 12u]{};
    std::memcpy(print_words, args, args_read * sizeof(uint64_t));
    if (args_read > 0u)
        (void)watch_read(args[0], print_words + args_read, 12u * sizeof(uint64_t));
    const uint64_t print = watch_fingerprint(print_words, args_read + 12u);
    if (w.last_fingerprint.exchange(print, std::memory_order_relaxed) == print &&
        w.dumps.load(std::memory_order_relaxed) > 0u)
        return false;
    // Take a dump slot only while one is left, so calls on several threads at
    // once can't go past the limit.
    uint32_t taken = w.dumps.load(std::memory_order_relaxed);
    do {
        if (taken >= kNativeWatchMaxDumps)
            return false;
    } while (!w.dumps.compare_exchange_weak(taken, taken + 1u, std::memory_order_relaxed));
    const uint32_t dump_no = taken + 1u;

    WatchDump d{};
    d.w = &w;
    d.out = "native watch: " + w.name + " call #" + std::to_string(call_no) + " (dump " +
            std::to_string(dump_no) + "/" + std::to_string(kNativeWatchMaxDumps) + ") thread=" +
            std::to_string(GetCurrentThreadId()) + " argc=" + std::to_string(frame.arg_count) +
            " args=[";
    for (std::size_t i = 0u; i < args_read; ++i) {
        if (i != 0u)
            d.out += " ";
        d.out += format_watch_qword(w, args[i]);
    }
    d.out += "]";
    for (std::size_t i = 0u; i < args_read; ++i) {
        if (!watch_address_plausible(args[i]))
            continue;
        watch_dump_tree(d, args[i], "arg" + std::to_string(i));
    }
    if (d.truncated)
        d.out += "\n  (more lines left out)";
    log_runtime_message(VISE_LOG_INFO, d.out);
    return true;
}

void native_watch_log_result(NativeWatchState& w,
                             Gta6NativeCallCtx* ctx,
                             uint32_t call_no,
                             uint64_t rax)
{
    Gta6NativeCallCtx frame{};
    std::string line = "native watch: " + w.name + " call #" + std::to_string(call_no) +
                       " returned rax=" + format_watch_qword(w, rax);
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) == sizeof(frame)) {
        uint64_t result[2]{};
        const std::size_t got =
            watch_read(reinterpret_cast<uintptr_t>(frame.result), result, sizeof(result)) /
            sizeof(uint64_t);
        line += " result=[";
        for (std::size_t i = 0u; i < got; ++i) {
            if (i != 0u)
                line += " ";
            line += format_watch_qword(w, result[i]);
        }
        line += "]";
    }
    log_runtime_message(VISE_LOG_INFO, line);
}

// Entered from the NearHook stub as detour(ctx, state). Runs the original
// handler exactly once whatever the logging does.
uint64_t native_watch_detour(Gta6NativeCallCtx* ctx, NativeWatchState* w)
{
    using HandlerWithRax = uint64_t (*)(Gta6NativeCallCtx*);
    g_native_watch_in_flight.fetch_add(1u, std::memory_order_acq_rel);
    const auto original =
        reinterpret_cast<HandlerWithRax>(w->original.load(std::memory_order_acquire));
    const uint32_t call_no = w->calls.fetch_add(1u, std::memory_order_relaxed) + 1u;

    bool dumped = false;
    try {
        dumped = native_watch_log_call(*w, ctx, call_no);
    } catch (...) {
        dumped = false;
    }

    const uint64_t rax = original != nullptr ? original(ctx) : 0u;

    if (dumped) {
        try {
            native_watch_log_result(*w, ctx, call_no, rax);
        } catch (...) {
        }
    }
    g_native_watch_in_flight.fetch_sub(1u, std::memory_order_acq_rel);
    return rax;
}

// Keeps vise_core loaded until the game exits. Taken before the worker installs
// any hook: a game thread can be inside a hook's stub or detour at any time,
// shutdown included, so the module must never unload after.
bool pin_vise_core() noexcept
{
    HMODULE self = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCWSTR>(&native_watch_detour), &self) != 0;
}

// Removes the watches and waits briefly for calls still inside a detour, so
// their logging is done before shutdown goes on. vise_core is already pinned
// (see pin_vise_core), so a thread still on its way through never runs
// unloaded code.
void remove_native_watches(std::vector<NativeWatchState*>& watches) noexcept
{
    if (watches.empty())
        return;
    bool all_removed = true;
    for (auto* state : watches) {
        const bool removed = state->hook.uninstall();
        all_removed = all_removed && removed;
        try {
            log_runtime_message(VISE_LOG_INFO,
                                "native watch: " + state->name + " called " +
                                    std::to_string(state->calls.load(std::memory_order_relaxed)) +
                                    " times, " +
                                    std::to_string(state->dumps.load(std::memory_order_relaxed)) +
                                    " logged" + (removed ? "" : " (hook could not be removed)"));
        } catch (...) {
        }
    }
    watches.clear();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (g_native_watch_in_flight.load(std::memory_order_acquire) != 0u &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    const bool drained = g_native_watch_in_flight.load(std::memory_order_acquire) == 0u;
    if (all_removed && drained)
        return;
    log_runtime_message(VISE_LOG_WARN,
                        std::string_view("native watch: a hook or a call is still in place; "
                                         "vise_core stays loaded until the game exits"));
}

// Removes the watches when the worker leaves their scope by any path.
struct NativeWatchRemoval {
    std::vector<NativeWatchState*>& watches;
    ~NativeWatchRemoval() noexcept { remove_native_watches(watches); }
};

// ---------------------------------------------------------------------------
// Timecycle variable overrides: a NearHook on the game's timecycle update
// writes the overrides VISE::_SET_TIMECYCLE_VAR_OVERRIDE holds into the frame's
// array once the game has applied its modifiers.
// ---------------------------------------------------------------------------

// Never freed: a game thread can be inside the detour at any time, even after
// the hook is removed.
struct TimecycleUpdateHook {
    vise::core::TimecycleVarsNative native;
    vise::core::NearHook hook;
    std::atomic<void*> original{nullptr};
};

// The timecycle natives' fault latch: one for the whole process, so a core
// restart inside the same game keeps them off after a fault.
std::atomic<bool> g_timecycle_vars_faulted{false};

// Takes the timecycle update hook out when the worker leaves by any path, an
// exception included. The state stays allocated (see TimecycleUpdateHook).
struct TimecycleHookRemoval {
    TimecycleUpdateHook*& state;
    ~TimecycleHookRemoval() noexcept
    {
        if (state != nullptr && state->hook.installed())
            (void)state->hook.uninstall();
    }
};

// Entered from the NearHook stub as detour(rcx, state). Runs the game's update
// exactly once, then writes the overrides.
uint64_t timecycle_update_detour(void* rcx, TimecycleUpdateHook* state)
{
    using Update = uint64_t (*)(void*);
    const auto original = reinterpret_cast<Update>(state->original.load(std::memory_order_acquire));
    const uint64_t rax = original != nullptr ? original(rcx) : 0u;
    vise::core::apply_timecycle_overrides(state->native);
    return rax;
}

// The timecycle natives turn themselves off after a fault; this says so.
void log_timecycle_vars_fault(const void* target, const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::timecycle_var_set_native_name) +
                              ": reading the game's timecycle name table faulted; the timecycle "
                              "natives are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state`, hooks the game's timecycle update and registers the three timecycle
// natives. Returns why they are not offered, or "" when they are.
std::string offer_timecycle_vars(const vise::core::TimecycleVarsHook& hook,
                                 uint64_t image_base,
                                 uint32_t image_size,
                                 TimecycleUpdateHook& state,
                                 vise::core::NativeRegistry& registry)
{
    if (g_timecycle_vars_faulted.load(std::memory_order_acquire))
        return "they faulted earlier in this game and stay off until it restarts";
    if (!vise::core::resolve_timecycle_vars(hook, image_base, image_size, state.native.game))
        return "an address lies outside the game";
    if (hook.update == 0u || hook.update_move_len == 0u || hook.update_move_len > image_size ||
        hook.update > image_size - hook.update_move_len) {
        state.native.game = {};
        return "its update address is not executable game code";
    }
    void* const update = reinterpret_cast<void*>(static_cast<uintptr_t>(image_base + hook.update));
    if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(update), image_base, image_size)) {
        state.native.game = {};
        return "its update address is not executable game code";
    }
    if (registry.contains(vise::core::timecycle_var_set_native_hash) ||
        registry.contains(vise::core::timecycle_var_clear_native_hash) ||
        registry.contains(vise::core::timecycle_var_get_native_hash)) {
        state.native.game = {};
        return "they are already registered";
    }
    state.native.thread_ready = &has_valid_title_thread_tls;
    state.native.on_fault = &log_timecycle_vars_fault;
    state.native.fault_latch = &g_timecycle_vars_faulted;
    std::string hook_error;
    if (!state.hook.install(update, reinterpret_cast<void*>(&timecycle_update_detour), &state,
                            hook.update_prologue, hook.update_move_len, &hook_error,
                            &state.original)) {
        state.native.game = {};
        return "the timecycle update hook could not be installed: " + hook_error;
    }
    const struct {
        uint64_t hash;
        vise::core::NativeHandler fn;
        const char* name;
    } natives[] = {
        {vise::core::timecycle_var_set_native_hash, &vise::core::timecycle_var_set_native,
         vise::core::timecycle_var_set_native_name},
        {vise::core::timecycle_var_clear_native_hash, &vise::core::timecycle_var_clear_native,
         vise::core::timecycle_var_clear_native_name},
        {vise::core::timecycle_var_get_native_hash, &vise::core::timecycle_var_get_native,
         vise::core::timecycle_var_get_native_name},
    };
    for (std::size_t i = 0u; i < std::size(natives); ++i) {
        if (registry.register_native(natives[i].hash, natives[i].fn, &state.native,
                                     natives[i].name) != VISE_OK) {
            // All three or none: an override no script can clear must not be
            // possible. The hook stays; with no override it writes nothing.
            for (std::size_t j = 0u; j < i; ++j)
                (void)registry.unregister_native(natives[j].hash);
            return "they could not be registered";
        }
    }
    return {};
}

std::string_view log_level_label(vise_log_level_t level) noexcept
{
    switch (level) {
    case VISE_LOG_TRACE: return "TRACE";
    case VISE_LOG_DEBUG: return "DEBUG";
    case VISE_LOG_INFO:  return "INFO";
    case VISE_LOG_WARN:  return "WARN";
    case VISE_LOG_ERROR: return "ERROR";
    default:             return "INFO";
    }
}

std::string format_config_summary(const vise::core::CoreConfig& config)
{
    return "tick_hz=" + std::to_string(config.tick_hz) +
           " game_tick=" + std::string(config.game_tick == vise::core::GameTick::frame ? "frame" : "fixed") +
           " enable_plugin_watch=" + (config.enable_plugin_watch ? "true" : "false") +
           " poll_interval_ms=" + std::to_string(config.poll_interval_ms) +
           " log_level=" + std::string(log_level_label(config.min_log_level)) +
           " enable_luau_watch=" + std::string(config.enable_luau_watch ? "true" : "false") +
           " enable_overlay=" + std::string(config.enable_overlay ? "true" : "false") +
           " overlay_defer_until_ready=" +
           std::string(config.overlay_defer_until_ready ? "true" : "false") +
           " overlay_init_delay_ms=" + std::to_string(config.overlay_init_delay_ms) +
           " frame_gen_compat=" +
           std::string(vise::core::frame_gen_compat_mode_name(config.frame_gen_compat)) +
           (!config.enable_save_blob ? " enable_save_blob=false" : "") +
           (config.stop_game_watchdog ? " stop_game_watchdog=true" : "") +
           (config.dev_bridge_enabled
                ? (" dev_bridge=127.0.0.1:" + std::to_string(config.dev_bridge_port) +
                   (config.dev_bridge_token.empty() ? "" : " dev_bridge_auth=bearer"))
                : "") +
           " profiles_dir='" + config.profiles_dir +
           "' plugins_dir='" + config.plugins_dir +
           "' scripts_dir='" + config.scripts_dir + "'";
}

bool read_native_map_file(const std::filesystem::path& path,
                          std::string& out_contents,
                          std::string& out_error)
{
    constexpr std::size_t max_native_map_bytes = 16u * 1024u * 1024u;

    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        out_error = "native map path is a directory";
        return false;
    }

    std::ifstream stream(path, std::ios::in | std::ios::binary);
    if (!stream.is_open()) {
        out_error = "failed to open native map file";
        return false;
    }

    out_contents.clear();
    std::array<char, 4096> buffer{};
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = stream.gcount();
        if (count > 0) {
            const auto chunk_size = static_cast<std::size_t>(count);
            if (out_contents.size() > max_native_map_bytes - chunk_size) {
                out_error = "native map file exceeds maximum supported size";
                return false;
            }
            out_contents.append(buffer.data(), chunk_size);
        }
    }

    if (stream.bad()) {
        out_error = "failed to read native map file";
        return false;
    }

    return true;
}

std::optional<std::filesystem::path> module_directory(HMODULE module)
{
    if (!module)
        return std::nullopt;

    std::size_t capacity = 512u;
    while (capacity <= 32768u) {
        std::wstring buffer(capacity, L'\0');
        const DWORD written = GetModuleFileNameW(
            module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (written == 0u)
            return std::nullopt;
        if (static_cast<std::size_t>(written) < buffer.size()) {
            buffer.resize(static_cast<std::size_t>(written));
            return std::filesystem::path(buffer).parent_path();
        }
        capacity *= 2u;
    }

    return std::nullopt;
}

// The host owns the core module until all notifications have returned.
// Never hand out plugin addresses. The first core session is the only one
// eligible for startup, so a stale notification cannot enter a later session.
struct StartupParticipation {
    vise_vfs::ProviderSession users{};
    vise_vfs_filesystem_ready_fn ready = nullptr;
    std::atomic<DWORD> phase2_thread{0};
    std::uintptr_t coordinator_image = 0;
    DWORD loader_thread = 0;
    using Mount1021 = int (VISE_CALL*)(std::uintptr_t);
    Mount1021 mount = nullptr;
    std::atomic<bool> delivered{false};

    // Secondary rejection check only. The synchronous host event supplies
    // ownership and ordering. Never use a state snapshot to schedule work.
    bool in_startup_window() const noexcept
    {
        if (!coordinator_image || GetCurrentThreadId() == loader_thread)
            return false;
        struct States {
            short current = 0;
            short requested = 0;
            short pending = 0;
        } states{};
        SIZE_T copied = 0;
        // 1.0.2.1: 000661E4 selects the coordinator, 053EBED8 reads its states.
        return ReadProcessMemory(GetCurrentProcess(),
                                  reinterpret_cast<const void*>(coordinator_image + 0x071273B0u),
                                  &states, sizeof(states), &copied) != FALSE &&
               copied == sizeof(states) && states.current == 2 && states.requested == 2 &&
               states.pending == -1;
    }

    void prepare(vise::offline::PluginManager& manager, std::uintptr_t supported_image)
    {
        auto query = manager.find_loaded_symbol<vise_vfs_startup_query_fn>(VISE_VFS_STARTUP_QUERY_V1);
        auto fn = vise_vfs_discover_startup_v1(query);
        if (!fn || !users.begin_publication())
            return;
        wchar_t opt[2]{};
        if (supported_image &&
            GetEnvironmentVariableW(L"VISE_PRIVATE_STARTUP_ADDONS", opt, 2) == 1 && opt[0] == L'1' &&
            !GetEnvironmentVariableW(L"VISE_PRIVATE_XML_CONTROL", nullptr, 0) &&
            !GetEnvironmentVariableW(L"VISE_PRIVATE_MOUNT_CONTROL", nullptr, 0)) {
            mount = manager.find_loaded_symbol<Mount1021>("vise_vfs_private_mount_1021");
        }
        coordinator_image = supported_image;
        loader_thread = GetCurrentThreadId();
        ready = fn;
        users.finish_publication(true);
    }

    void retire()
    {
        users.stop_acquisitions();
        // Runs only on the owner worker, outside loader and dispatch locks.
        while (!users.wait_for_adapter_drain(std::chrono::seconds(1))) {
        }
        mount = nullptr;
        ready = nullptr;
    }
};

StartupParticipation startup_participation;

struct StartupRetirement {
    bool active = true;
    void stop()
    {
        if (active) {
            startup_participation.retire();
            active = false;
        }
    }
    ~StartupRetirement() { stop(); }
};

struct TraceConfig {
    bool enabled = false;
    bool unnamed_only = false;
    bool dump = false;
    std::string file = "vise_native_trace.log";
};

// The shared parser accepts only [vise] and [luau]. Blank the private
// section in place to preserve line numbers for its diagnostics.
vise::core::CoreConfigResult load_runtime_config(const std::filesystem::path& path,
                                                 TraceConfig& trace)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > 256u * 1024u)
        return vise::core::load_core_config_file(path);
    std::ifstream in(path, std::ios::binary);
    std::string text(static_cast<size_t>(size), '\0');
    if (!in.read(text.data(), static_cast<std::streamsize>(size)) ||
        text.find('\0') != std::string::npos)
        return vise::core::load_core_config_file(path);

    const auto trim = [](std::string_view s) {
        const auto first = s.find_first_not_of(" \t\r");
        return first == s.npos ? std::string_view{} :
            s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
    };
    bool section = false;
    for (size_t pos = text.starts_with("\xef\xbb\xbf") ? 3u : 0u; pos < text.size();) {
        const auto end = std::min(text.find('\n', pos), text.size());
        std::string_view line(text.data() + pos, end - pos);
        line = trim(line.substr(0, line.find_first_of("#;")));
        if (line.starts_with('['))
            section = line == "[tracer]";
        if (section) {
            const auto eq = line.find('=');
            if (eq != line.npos) {
                const auto key = trim(line.substr(0, eq));
                auto value = trim(line.substr(eq + 1));
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                    value = value.substr(1, value.size() - 2);
                const bool on = value == "true" || value == "1";
                if (key == "enabled")
                    trace.enabled = on;
                else if (key == "unnamed_only")
                    trace.unnamed_only = on;
                else if (key == "dump_on_shutdown")
                    trace.dump = on;
                else if (key == "log_file" && !value.empty())
                    trace.file = value;
            }
            std::fill_n(text.data() + pos, end - pos, ' ');
        }
        pos = end + 1;
    }
    auto result = vise::core::parse_core_config(text);
    result.file_found = true;
    return result;
}

struct TraceSession {
    const TraceConfig& config;
    ~TraceSession()
    {
        g_story_save_hold.enable(0);
        g_autosave_job_slot.store(0, std::memory_order_release);
        g_tracer.set_enabled(false);
#if VISE_NEAR_HOOK_WIN64
        (void)g_script_trace.toggle(false);
#endif
        g_handler_hashes.store(nullptr, std::memory_order_release);
        if (config.dump) {
            const auto format = config.file.ends_with(".jsonl")
                ? VISE_NATIVE_TRACE_JSONL : VISE_NATIVE_TRACE_LOG;
            if (g_tracer.dump_to_file(nullptr, format) != VISE_OK)
                log_runtime_message(VISE_LOG_WARN, "native tracer: shutdown dump failed");
        }
        g_tracer.configure({}, {}, nullptr);
        if (g_tracer.stats().game_hook_active)
            log_runtime_message(VISE_LOG_WARN, "native tracer: dispatch hook could not be removed");
    }
};

class CoreRuntime {
public:
    CoreRuntime() = default;

    ~CoreRuntime()
    {
        // During abnormal process termination without an explicit shutdown,
        // avoid std::terminate from a joinable thread handle.
        if (worker_.joinable())
            worker_.detach();
    }

    CoreRuntime(const CoreRuntime&) = delete;
    CoreRuntime& operator=(const CoreRuntime&) = delete;

    int bootstrap(const wchar_t* root_dir)
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (active_)
            return 1;

        std::filesystem::path root_path;
        if (root_dir != nullptr && root_dir[0] != L'\0') {
            root_path = std::filesystem::path(root_dir);
        } else {
            const auto dir = module_directory(g_core_module);
            if (!dir.has_value() || dir->empty()) {
                g_state.store(VISE_CORE_FAILED, std::memory_order_release);
                return 0;
            }
            root_path = *dir;
        }

        if (!root_path.is_absolute()) {
            std::error_code abs_ec;
            const auto abs_root = std::filesystem::absolute(root_path, abs_ec);
            if (!abs_ec && !abs_root.empty())
                root_path = abs_root;
        }

        std::error_code dir_ec;
        if (!std::filesystem::is_directory(root_path, dir_ec) || dir_ec) {
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            return 0;
        }

        if (!open_log(root_path / L"vise.log")) {
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            return 0;
        }

        std::string bundle_version = "0.7.1";
        {
            std::ifstream bundle_in(root_path / L"vise-bundle.json", std::ios::binary);
            if (bundle_in) {
                std::string raw((std::istreambuf_iterator<char>(bundle_in)),
                                std::istreambuf_iterator<char>());
                const std::size_t key_pos = raw.find("\"version\"");
                if (key_pos != std::string::npos) {
                    const std::size_t colon = raw.find(':', key_pos + 9u);
                    const std::size_t q1 = colon != std::string::npos ? raw.find('"', colon + 1u) : std::string::npos;
                    const std::size_t q2 = q1 != std::string::npos ? raw.find('"', q1 + 1u) : std::string::npos;
                    if (q2 != std::string::npos && q2 > q1 + 1u && (q2 - q1 - 1u) <= 64u)
                        bundle_version = raw.substr(q1 + 1u, q2 - q1 - 1u);
                }
            }
        }
        log(VISE_LOG_INFO,
            "vise_core bootstrap started; version=" + bundle_version + "; root=" + path_to_utf8(root_path));
        {
            std::lock_guard<std::mutex> meta_lock(meta_mutex_);
            bundle_version_ = bundle_version;
            start_time_ = std::chrono::steady_clock::now();
        }

        TraceConfig trace_config;
        const auto config_result = load_runtime_config(root_path / L"vise.ini", trace_config);
        vise::core::CoreConfig config{};
        if (config_result.ok) {
            config = config_result.config;
            vise::core::apply_dev_bridge_env_overrides(config);
            if (config_result.file_found) {
                log(VISE_LOG_INFO,
                    "loaded config from 'vise.ini': " + format_config_summary(config));
            } else {
                log(VISE_LOG_INFO,
                    "vise.ini not found; using defaults: " + format_config_summary(config));
            }
        } else {
            config = config_result.config; // every line that did parse; defaults for the rest
            vise::core::apply_dev_bridge_env_overrides(config);
            log(VISE_LOG_WARN,
                "problem in 'vise.ini' (" + config_result.error +
                    "); using: " + format_config_summary(config));
        }
        min_log_level_.store(static_cast<int32_t>(config.min_log_level),
                             std::memory_order_relaxed);

        auto loaded = load_profiles_and_maps(root_path / utf8_to_path(config.profiles_dir));

        g_loaded_plugins.store(0u, std::memory_order_relaxed);
        g_failed_plugins.store(0u, std::memory_order_relaxed);
        g_reloadable_plugins.store(0u, std::memory_order_relaxed);
        g_matched_image_base.store(0u, std::memory_order_relaxed);
        reset_runtime_tick_count();
        g_luau_watch_active.store(0u, std::memory_order_relaxed);
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
        g_vicehook_overlay_skip_logged.store(false, std::memory_order_relaxed);
        g_vicehook_overlay_blocked.store(!config.enable_overlay, std::memory_order_relaxed);
        g_overlay_defer_until_ready.store(config.overlay_defer_until_ready, std::memory_order_release);
        g_overlay_init_delay_ms.store(config.overlay_init_delay_ms, std::memory_order_release);
#endif
        g_state.store(VISE_CORE_WAITING_FOR_IMAGE, std::memory_order_release);

        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex_);
            stop_requested_ = false;
            plugin_reload_requests_.clear();
        }

        try {
            worker_ = std::thread(&CoreRuntime::worker_main,
                                  this,
                                  root_path,
                                  config,
                                  trace_config,
                                  std::move(loaded.profiles),
                                  std::move(loaded.native_maps));
        } catch (...) {
            log(VISE_LOG_ERROR, "failed to spawn vise_core worker thread");
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            g_vicehook_overlay_blocked.store(false, std::memory_order_relaxed);
            g_vicehook_overlay_skip_logged.store(false, std::memory_order_relaxed);
#endif
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            close_log();
            return 0;
        }

        active_ = true;
        return 1;
    }

    int request_plugin_reload(const char* name_or_path)
    {
        auto path = name_or_path ? utf8_to_path(name_or_path) : std::filesystem::path{};
        {
            std::lock_guard lock(wait_mutex_);
            if (stop_requested_ || g_state.load(std::memory_order_acquire) != VISE_CORE_ACTIVE)
                return 0;
            if (std::find(plugin_reload_requests_.begin(), plugin_reload_requests_.end(), path) !=
                plugin_reload_requests_.end()) {
                return 1;
            }
            if (plugin_reload_requests_.size() >= 32u)
                return 0;
            plugin_reload_requests_.push_back(std::move(path));
        }
        wait_cv_.notify_all();
        return 1;
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!active_) {
            g_state.store(VISE_CORE_STOPPED, std::memory_order_release);
            return;
        }

        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex_);
            stop_requested_ = true;
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            overlay_stop_.request_stop();
#endif
        }
        wait_cv_.notify_all();

        if (worker_.joinable()) {
            if (worker_.get_id() == std::this_thread::get_id()) {
                worker_.detach();
            } else {
                worker_.join();
            }
        }

        g_loaded_plugins.store(0u, std::memory_order_relaxed);
        g_failed_plugins.store(0u, std::memory_order_relaxed);
        g_reloadable_plugins.store(0u, std::memory_order_relaxed);
        g_matched_image_base.store(0u, std::memory_order_relaxed);
        reset_runtime_tick_count();
        g_luau_watch_active.store(0u, std::memory_order_relaxed);
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
        g_vicehook_overlay_blocked.store(false, std::memory_order_relaxed);
        g_vicehook_overlay_skip_logged.store(false, std::memory_order_relaxed);
#endif
        g_state.store(VISE_CORE_STOPPED, std::memory_order_release);
        active_ = false;

        log(VISE_LOG_INFO, "vise_core shutdown complete");
        close_log();
    }

    void log_error(std::string_view message) noexcept
    {
        try {
            log(VISE_LOG_ERROR, message);
        } catch (...) {
        }
    }

    void log_info(std::string_view message) noexcept
    {
        try {
            log(VISE_LOG_INFO, message);
        } catch (...) {
        }
    }

    void log_message(vise_log_level_t level, std::string_view message) noexcept
    {
        try {
            log(level, message);
        } catch (...) {
        }
    }

private:
    bool open_log(const std::filesystem::path& path)
    {
        return log_writer_.open(path);
    }

    void close_log()
    {
        log_writer_.close();
    }

    void log(vise_log_level_t level, std::string_view message)
    {
        // Keep the history even when vise.log cannot be opened (ABI 1.7 read_log).
        const uint64_t prev_seq = log_history_.last_sequence();
        const uint64_t new_seq = log_history_.append(level, message);
        if (new_seq > prev_seq) {
            const uint64_t now_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            std::lock_guard<std::mutex> ts_lock(log_ts_mutex_);
            const uint64_t count = new_seq - prev_seq;
            const uint64_t first = (count > VISE_LOG_HISTORY_LINES)
                                       ? (new_seq - VISE_LOG_HISTORY_LINES + 1u)
                                       : (prev_seq + 1u);
            for (uint64_t s = first; s <= new_seq; ++s) {
                log_timestamps_[static_cast<std::size_t>(s % VISE_LOG_HISTORY_LINES)] = {s, now_ms};
            }
        }
        // vise.log is written on the log writer's own thread. An error waits
        // until it is on the file, in case the game dies right after it.
        log_writer_.write_line(log_level_label(level), message, level >= VISE_LOG_ERROR);
    }

    uint64_t lookup_log_timestamp_ms(uint64_t seq) const noexcept
    {
        std::lock_guard<std::mutex> ts_lock(log_ts_mutex_);
        const auto& slot = log_timestamps_[static_cast<std::size_t>(seq % VISE_LOG_HISTORY_LINES)];
        return (slot.seq == seq) ? slot.timestamp_ms : 0u;
    }

    static void plugin_log_sink(void* context,
                                vise_log_level_t level,
                                vise_str_view_t message) noexcept
    {
        if (!context)
            return;
        try {
            auto* self = static_cast<CoreRuntime*>(context);
            const int32_t threshold = self->min_log_level_.load(std::memory_order_relaxed);
            if (static_cast<int32_t>(level) < threshold)
                return;
            std::string_view view;
            if (message.data != nullptr && message.len > 0u)
                view = std::string_view(message.data, message.len);
            self->log(level, view);
        } catch (...) {
        }
    }

    struct ProfileCatalog {
        std::vector<vise::core::Profile> profiles;
        std::vector<vise::core::NativeMapParseResult> native_maps;
    };

    ProfileCatalog load_profiles_and_maps(const std::filesystem::path& profiles_dir)
    {
        ProfileCatalog catalog{};

        auto dir_result = vise::core::load_profiles_from_directory(profiles_dir);
        if (!dir_result.directory_available) {
            log(VISE_LOG_WARN,
                "profiles directory unavailable: '" + path_to_utf8(profiles_dir) + "'");
            return catalog;
        }

        if (min_log_level_.load(std::memory_order_relaxed) <= static_cast<int32_t>(VISE_LOG_DEBUG)) {
            for (const auto& schema_path : dir_result.skipped_schema_paths) {
                log(VISE_LOG_DEBUG,
                    "skipped JSON schema file '" + path_to_utf8(schema_path.filename()) + "'");
            }
        }

        std::size_t native_map_files_loaded = 0u;
        std::size_t native_map_entries_loaded = 0u;

        for (const auto& map_path : dir_result.native_map_paths) {
            const std::string filename = path_to_utf8(map_path.filename());
            std::string raw_json;
            std::string io_error;
            if (!read_native_map_file(map_path, raw_json, io_error)) {
                log(VISE_LOG_WARN,
                    "failed to load native map '" + filename + "': " + io_error);
                continue;
            }

            auto map_result = vise::core::parse_native_map_json(raw_json);
            if (map_result.error == vise::core::NativeMapError::none) {
                ++native_map_files_loaded;
                native_map_entries_loaded += map_result.entries.size();
                std::string details = "loaded native map";
                if (!map_result.build.empty())
                    details += " build='" + map_result.build + "'";
                details += " entries=" + std::to_string(map_result.entries.size()) +
                           " from '" + filename + "'";
                log(VISE_LOG_INFO, details);
                catalog.native_maps.push_back(std::move(map_result));
            } else {
                log(VISE_LOG_WARN,
                    "failed to parse native map '" + filename + "': " + map_result.message);
            }
        }

        for (auto& entry : dir_result.profiles) {
            const std::string filename = path_to_utf8(entry.path.filename());
            log(VISE_LOG_INFO,
                "loaded profile build='" + entry.profile.build +
                    "' executable='" + entry.profile.executable +
                    "' image_size=" + std::to_string(entry.profile.pe_image_size) +
                    " coff_timestamp=" + format_hex_u32(entry.profile.coff_timestamp) +
                    " from '" + filename + "'");
            catalog.profiles.push_back(std::move(entry.profile));
        }

        for (const auto& failure : dir_result.failures) {
            const std::string filename = path_to_utf8(failure.path.filename());
            log(VISE_LOG_WARN,
                "failed to load profile '" + filename + "': " + failure.message);
        }

        if (native_map_files_loaded > 0u) {
            log(VISE_LOG_INFO,
                "native map catalog load complete: files=" +
                    std::to_string(native_map_files_loaded) +
                    ", entries=" + std::to_string(native_map_entries_loaded));
        }
        if (native_map_entries_loaded == 0u) {
            log(VISE_LOG_WARN,
                "no native map entries loaded from '" + path_to_utf8(profiles_dir) +
                    "'; natives cannot be resolved");
        }

        if (catalog.profiles.empty()) {
            log(VISE_LOG_WARN,
                "no valid profiles loaded from '" + path_to_utf8(profiles_dir) + "'");
        }

        return catalog;
    }

    void worker_main(std::filesystem::path root_path,
                     vise::core::CoreConfig config,
                     TraceConfig trace_config,
                     std::vector<vise::core::Profile> profiles,
                     std::vector<vise::core::NativeMapParseResult> native_maps)
    {
        try {
            struct DevBridgeRuntimeState {
                std::mutex mutex;
                std::string build = "unmatched";
                vise::offline::Core* core = nullptr;
                vise::offline::PluginManager* manager = nullptr;
                vise_luau_dev_list_scripts_fn luau_list_scripts = nullptr;
                vise_luau_dev_reload_fn luau_reload = nullptr;
                vise_luau_dev_eval_fn luau_eval = nullptr;
                vise_menu_dev_state_fn menu_state = nullptr;
            };

            DevBridgeRuntimeState dev_bridge_state{};
            vise::core::DevBridge dev_bridge{};
            struct DevBridgeStopGuard {
                vise::core::DevBridge& bridge;
                DevBridgeRuntimeState& state;
                bool stopped = false;

                ~DevBridgeStopGuard() { reset(); }

                void reset()
                {
                    if (stopped)
                        return;
                    stopped = true;
                    {
                        std::lock_guard<std::mutex> lock(state.mutex);
                        state.core = nullptr;
                        state.manager = nullptr;
                        state.luau_list_scripts = nullptr;
                        state.luau_reload = nullptr;
                        state.luau_eval = nullptr;
                        state.menu_state = nullptr;
                    }
                    bridge.stop();
                }
            } dev_bridge_outer_guard{dev_bridge, dev_bridge_state};

            if (config.dev_bridge_enabled) {
                vise::core::DevBridgeConfig db_cfg{};
                db_cfg.enabled = true;
                db_cfg.bind_address = "127.0.0.1";
                db_cfg.port = config.dev_bridge_port;
                db_cfg.token = config.dev_bridge_token;

                vise::core::DevBridgeCallbacks db_cb{};
                db_cb.log_history = &log_history_;
                db_cb.lookup_log_timestamp_ms = [this](uint64_t seq) {
                    return lookup_log_timestamp_ms(seq);
                };
                db_cb.log = [this](vise_log_level_t lvl, std::string_view msg) {
                    log(lvl, msg);
                };
                db_cb.get_health = [this, &dev_bridge_state]() {
                    vise::core::DevBridgeHealth h{};
                    {
                        std::lock_guard<std::mutex> meta_lock(meta_mutex_);
                        h.vise_version = bundle_version_;
                        const auto now = std::chrono::steady_clock::now();
                        if (now >= start_time_) {
                            h.uptime_ms = static_cast<uint64_t>(
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    now - start_time_).count());
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                        h.build = dev_bridge_state.build;
                        h.luau_eval_ready = (dev_bridge_state.luau_eval != nullptr);
                    }
                    h.tick_count = g_tick_count.load(std::memory_order_relaxed);
                    h.game_thread_ready =
                        (g_state.load(std::memory_order_acquire) == VISE_CORE_ACTIVE) &&
                        (h.tick_count > 0u);
                    h.plugin_count = g_loaded_plugins.load(std::memory_order_relaxed);
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
                    {
                        std::lock_guard<std::mutex> ov_lock(g_active_overlay_mutex);
                        if (g_active_dx12_overlay != nullptr && g_active_dx12_overlay->installed()) {
                            h.overlay_installed = true;
                            h.fps = g_active_dx12_overlay->stats().fps;
                        }
                    }
#endif
                    return h;
                };
                db_cb.get_perf = [&dev_bridge_state]() {
                    vise::offline::Core* active_core = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                        active_core = dev_bridge_state.core;
                    }
                    return active_core ? active_core->perf_budget()
                                       : vise::PerfBudgetTracker::Snapshot{};
                };
                db_cb.get_plugins = [&dev_bridge_state]() {
                    std::vector<vise::core::DevBridgePluginInfo> out;
                    vise::offline::PluginManager* active_mgr = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                        active_mgr = dev_bridge_state.manager;
                    }
                    if (!active_mgr)
                        return out;
                    for (const auto& name : active_mgr->loaded_names()) {
                        out.push_back({name, "", true});
                    }
                    for (const auto& name : active_mgr->plain_names()) {
                        out.push_back({name, "plain", true});
                    }
                    return out;
                };
                db_cb.get_luau_list_scripts = [&dev_bridge_state]() {
                    std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                    return dev_bridge_state.luau_list_scripts;
                };
                db_cb.get_luau_reload = [&dev_bridge_state]() {
                    std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                    return dev_bridge_state.luau_reload;
                };
                db_cb.get_luau_eval = [&dev_bridge_state]() {
                    std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                    return dev_bridge_state.luau_eval;
                };
                db_cb.get_menu_state = [&dev_bridge_state]() {
                    std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                    return dev_bridge_state.menu_state;
                };
                db_cb.capture_screenshot = [](uint32_t timeout_ms) {
                    vise::core::DevBridgeScreenshot out{};
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
                    vise::core::Dx12ImGuiOverlay* active_overlay = nullptr;
                    {
                        std::lock_guard<std::mutex> ov_lock(g_active_overlay_mutex);
                        active_overlay = g_active_dx12_overlay;
                    }
                    if (active_overlay == nullptr || !active_overlay->installed()) {
                        out.error = "DX12 overlay is not installed";
                        return out;
                    }
                    auto shot = active_overlay->capture_backbuffer(timeout_ms);
                    out.ok = shot.ok;
                    out.width = shot.width;
                    out.height = shot.height;
                    out.rgba = std::move(shot.rgba);
                    out.error = std::move(shot.error);
#else
                    (void)timeout_ms;
                    out.error = "DX12 overlay support disabled in this build";
#endif
                    return out;
                };

                std::string db_error;
                if (dev_bridge.start(db_cfg, std::move(db_cb), &db_error)) {
                    log(VISE_LOG_INFO,
                        "DevBridge HTTP server listening on http://127.0.0.1:" +
                            std::to_string(dev_bridge.bound_port()) +
                            (config.dev_bridge_token.empty() ? " (no auth token)" : " (bearer auth enabled)"));
                } else {
                    log(VISE_LOG_WARN, "DevBridge failed to start: " + db_error);
                }
            }

            std::optional<vise::core::MappedImageMatch> match;
            const vise::core::Profile* matched_profile = nullptr;
            const auto poll_interval = std::chrono::milliseconds(config.poll_interval_ms);

            // A normal launch maps the game image within seconds. Past this, say
            // what the core is waiting for: an unknown game build waits forever.
            const auto warn_at = std::chrono::steady_clock::now() + poll_interval * 800;
            bool warned_unmatched = false;

            while (true) {
                const void* hint_base = nullptr;
                uint64_t hint_size = 0;
                {
                    std::scoped_lock hint_lock(g_image_hint_mutex);
                    hint_base = g_image_hint_base;
                    hint_size = g_image_hint_size;
                }
                for (const auto& profile : profiles) {
                    auto candidate = vise::core::match_mapped_pe_for_profile(hint_base, hint_size, profile);
                    if (candidate) {
                        match = std::move(candidate);
                        matched_profile = &profile;
                        break;
                    }
                }
                if (match)
                    break;
                for (const auto& profile : profiles) {
                    auto candidate = vise::core::find_mapped_pe_for_profile(profile);
                    if (candidate.has_value()) {
                        match = std::move(candidate);
                        matched_profile = &profile;
                        break;
                    }
                }

                if (match.has_value())
                    break;

                if (!warned_unmatched && std::chrono::steady_clock::now() >= warn_at) {
                    warned_unmatched = true;
                    std::string known;
                    for (const auto& profile : profiles) {
                        known += (known.empty() ? "" : ", ") + profile.build +
                                 " (image_size=" + std::to_string(profile.pe_image_size) +
                                 " coff_timestamp=" + format_hex_u32(profile.coff_timestamp) + ")";
                    }
                    log(VISE_LOG_WARN,
                        "still waiting for a game image that matches a loaded profile; known builds: " +
                            (known.empty() ? std::string("none") : known));
                }

                std::unique_lock<std::mutex> lock(wait_mutex_);
                if (wait_cv_.wait_for(lock, poll_interval,
                                      [this]() { return stop_requested_; })) {
                    log(VISE_LOG_INFO, "shutdown requested before target image match");
                    return;
                }
            }

            const auto matched_base = static_cast<uint64_t>(match->base_address);
            log(VISE_LOG_INFO,
                "matched target image: build='" + matched_profile->build +
                    "' executable='" + matched_profile->executable +
                    "' base=" + format_hex_u64(matched_base) +
                    " image_size=" + std::to_string(match->identity.image_size) +
                    " coff_timestamp=" + format_hex_u32(match->identity.coff_timestamp));

            if (!pin_vise_core()) {
                log(VISE_LOG_ERROR,
                    "vise_core could not keep itself loaded until the game exits, which its game "
                    "hooks need; stopping");
                g_state.store(VISE_CORE_FAILED, std::memory_order_release);
                return;
            }

            // The game opens some archives (its font archive among them) only
            // while it starts, and closes them again: its two archive
            // factories are watched from now on, before anything else here.
            // A game thread may be inside a detour, about to call the original
            // through its trampoline, when they come off (the exception path
            // too): the trampolines stay for the rest of the process.
            struct KeptTrampolineHook : vise::core::InlineHook {
                ~KeptTrampolineHook() noexcept { (void)uninstall_keep_trampoline(); }
            };
            KeptTrampolineHook archive_create_hook{};
            KeptTrampolineHook archive_create_plain_hook{};
            if (vise::core::game_ui_archive_watch_start(g_game_ui, matched_base,
                                                        match->identity.image_size)) {
                constexpr std::array<uint8_t, 16> create_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83,
                    0xEC, 0x30, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCB,
                };
                constexpr std::array<uint8_t, 15> create_plain_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                    0x28, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF,
                };
                std::string create_error;
                std::string create_plain_error;
                // install() fills the original's slot before it patches, so a
                // game thread never enters a detour without the original
                const bool create_ok = archive_create_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x00FC2490u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_archive_create), create_prologue,
                    create_prologue.size(), &create_error,
                    vise::core::game_ui_archive_original(false));
                const bool create_plain_ok = archive_create_plain_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x011A8970u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_archive_create_plain),
                    create_plain_prologue, create_plain_prologue.size(), &create_plain_error,
                    vise::core::game_ui_archive_original(true));
                if (create_ok && create_plain_ok) {
                    log(VISE_LOG_INFO, "game ui: archive factory hooks installed");
                } else {
                    log(VISE_LOG_WARN, "game ui: archive factory hooks: " +
                                           (create_ok ? std::string("open ok") : create_error) +
                                           "; " +
                                           (create_plain_ok ? std::string("plain ok")
                                                            : create_plain_error));
                }
            }

            // Declared before the registry so they outlive it: VISE::_SHOW_HINT's,
            // VISE::_SET_INTERACTION_PROMPT_TEXT's, VISE::_SET_TEXT_LABEL's and
            // VISE::_ADD_TEXT_MESSAGE's, VISE::_LOAD_OUTFIT_COLLECTION's, and
            // VISE::_CREATE_VEHICLE's registrations point here.
            vise::core::HudHintNative hud_hint_state{};
            vise::core::InteractionTextNative interaction_text_state{};
            vise::core::TextLabelsNative text_labels_state{
                config.text_label_max_overrides, config.text_label_store_kib};
            vise::core::TextMessagesNative text_messages_state{};
            vise::core::OutfitCollectionsNative outfit_collections_state{};
            vise::core::ModelOutfitsNative model_outfits_state{};
            vise::core::OutfitItemsNative outfit_items_state{};
            vise::core::VehicleCreateNative vehicle_create_state{};
            TimecycleUpdateHook* timecycle_hook_state = nullptr;
            TimecycleHookRemoval timecycle_hook_removal{timecycle_hook_state};
            SpawnInterceptHooks spawn_intercept_hooks{};
            AnimPoseBridge anim_pose_bridge{};
            ShopCatalogBridge shop_catalog_bridge{};
            ItemCatalogBridge item_catalog_bridge{};
            vise::core::PedSpawnNative ped_spawn_state{};
            vise::core::ObjectSpawnNative object_spawn_state{};
            vise::core::ItemGiveNative item_give_state{};
            vise::core::ObjectiveTextNative objective_text_state{};
            vise::core::SubtitleNative subtitle_state{};
            vise::core::GpsRouteNative gps_route_state{};
            vise::core::CashNative cash_state{};
            // Process lifetime, not this worker's: a core restart has to put
            // back the scales this native replaced, and a fault stays latched.
            static vise::core::FragBreakingNative frag_breaking_state{};
            vise::core::ClothingInventoryNative clothing_inventory_state{};
            vise::core::StoryFlow story_state{};
            bool text_labels_offered = false;
            vise::core::NativeRegistry native_registry{};
            vise::core::NativeTracer::Names known_native_names;
            auto hashes = std::make_shared<HandlerHashes>();
            std::size_t named_natives = 0u;
            std::size_t unverified_natives = 0u;
            std::vector<std::string> skipped_samples;
            constexpr std::size_t kMaxSkippedInfoSamples = 16u;
            auto note_skipped_native = [&](const vise::core::NativeMapEntry& entry,
                                           const char* reason) {
                ++unverified_natives;
                const std::string label =
                    (entry.name.empty() ? format_hex_u64(entry.hash)
                                        : (entry.name + " (" + format_hex_u64(entry.hash) + ")")) +
                    " [" + reason + "]";
                log(VISE_LOG_DEBUG, "native handler skipped: " + label);
                if (skipped_samples.size() < kMaxSkippedInfoSamples) {
                    skipped_samples.push_back(label);
                }
            };
            // The .pdata table bounds each catalog handler to its own function.
            const void* catalog_pdata = nullptr;
            std::size_t catalog_pdata_count = 0u;
            {
                PdataDirectoryContext dir_ctx{};
                dir_ctx.image_begin =
                    reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(matched_base));
                dir_ctx.image_size = match->identity.image_size;
                const auto dir_report =
                    vise::core::invoke_guarded(read_pdata_directory_thunk, &dir_ctx);
                if (!dir_report.faulted && dir_ctx.valid) {
                    catalog_pdata = dir_ctx.image_begin + dir_ctx.exception_rva;
                    catalog_pdata_count = static_cast<std::size_t>(dir_ctx.exception_size) /
                                          sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);
                } else {
                    log(VISE_LOG_WARN,
                        "native handler verification: no readable .pdata, catalog handlers "
                        "are checked without function bounds");
                }
            }
            for (const auto& map : native_maps) {
                if (!map.build.empty() && map.build != matched_profile->build)
                    continue;
                for (const auto& entry : map.entries) {
                    if (entry.hash == 0u)
                        continue;
                    if (!entry.name.empty())
                        known_native_names.emplace(entry.hash, entry.name);
                    if (!entry.rva.has_value())
                        continue;
                    if (*entry.rva >= match->identity.image_size) {
                        note_skipped_native(entry, "rva out of image");
                        continue;
                    }
                    void* handler_addr =
                        reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + *entry.rva));
                    const NativeHandlerCheck handler_check =
                        verify_gta6_native_handler(matched_base,
                                                   match->identity.image_size,
                                                   *entry.rva,
                                                   entry.hash,
                                                   catalog_pdata,
                                                   catalog_pdata_count);
                    if (!handler_check.verified()) {
                        if (handler_check.faulted) {
                            note_skipped_native(entry, "fault reading handler");
                        } else if (handler_check.stub.check ==
                                   vise::core::NativeStubCheck::other_hash) {
                            const std::string reason =
                                std::string(vise::core::native_stub_check_reason(
                                    handler_check.stub.check)) +
                                ", handler has " + format_hex_u64(handler_check.stub.hash);
                            note_skipped_native(entry, reason.c_str());
                        } else {
                            note_skipped_native(
                                entry,
                                vise::core::native_stub_check_reason(handler_check.stub.check));
                        }
                        continue;
                    }
                    hashes->emplace(handler_addr, entry.hash);
                    if (native_registry.register_native(
                            entry.hash, &live_gta6_native_trampoline, handler_addr, entry.name) ==
                        VISE_OK) {
                        if (!entry.name.empty())
                            ++named_natives;
                    }
                }
            }
            if (named_natives > 0u || unverified_natives > 0u) {
                log(VISE_LOG_INFO,
                    "live native handler verification: verified=" +
                        std::to_string(named_natives) +
                        ", skipped=" + std::to_string(unverified_natives));
                if (!skipped_samples.empty()) {
                    std::string detail_line = "skipped native handlers (";
                    detail_line += std::to_string(skipped_samples.size());
                    if (unverified_natives > skipped_samples.size()) {
                        detail_line += " of " + std::to_string(unverified_natives);
                    }
                    detail_line += "): ";
                    for (std::size_t i = 0u; i < skipped_samples.size(); ++i) {
                        if (i > 0u)
                            detail_line += ", ";
                        detail_line += skipped_samples[i];
                    }
                    log(VISE_LOG_INFO, detail_line);
                }
            }

            const auto pdata_discovered =
                discover_pdata_native_handlers(matched_base, match->identity.image_size);
            for (const auto& item : pdata_discovered) {
                hashes->emplace(item.handler_addr, item.hash);
                if (native_registry.contains(item.hash))
                    continue;
                std::string_view canonical_name{};
                if (const auto it = known_native_names.find(item.hash);
                    it != known_native_names.end()) {
                    canonical_name = it->second;
                }
                if (native_registry.register_native(
                        item.hash, &live_gta6_native_trampoline, item.handler_addr,
                        canonical_name) == VISE_OK) {
                    if (!canonical_name.empty())
                        ++named_natives;
                }
            }

            TraceSession trace_session{trace_config};
            g_tracer.set_enabled(false);
            g_tracer.clear_records();
            g_tracer.clear_filters();
            g_tracer.set_flags(trace_config.unnamed_only, true, true, 0);
            vise::core::NativeTracer::HookControl control = nullptr;
#if VISE_NEAR_HOOK_WIN64
            if (matched_profile->build == "1.0.2.1" && !hashes->empty() &&
                match->identity.image_size >= ScriptTraceHook::site_rva + ScriptTraceHook::expected.size()) {
                auto* site = reinterpret_cast<uint8_t*>(matched_base + ScriptTraceHook::site_rva);
                if (!g_script_trace.installed && g_script_trace.site != site) {
                    g_script_trace.site = site;
                    g_script_trace.ready = false;
                }
                if (g_script_trace.site == site)
                    control = [](bool on) noexcept { return g_script_trace.toggle(on); };
            }
#endif
            g_handler_hashes.store(std::move(hashes), std::memory_order_release);
            g_tracer.configure(std::move(known_native_names),
                               root_path / utf8_to_path(trace_config.file), control);
            g_tracer.set_enabled(trace_config.enabled);
            if (trace_config.enabled && !g_tracer.stats().game_hook_active)
                log(VISE_LOG_WARN, "native tracer: game dispatch hook unavailable");

            // Profile entries given as code patterns (`locate`, see
            // vise/code_locator.hpp) are found here, before any hook changes the
            // game's code, and become the same entries with fixed addresses.
            std::optional<vise::core::ScriptContextProbe> script_context_cfg =
                matched_profile->script_context;
            std::optional<vise::core::HudHintHook> hud_hint_cfg = matched_profile->hud_hint;
            std::optional<vise::core::InteractionTextHook> interaction_text_cfg =
                matched_profile->interaction_text;
            std::optional<vise::core::TextLabelsHook> text_labels_cfg = matched_profile->text_labels;
            std::optional<vise::core::TextMessagesHook> text_messages_cfg =
                matched_profile->text_messages;
            std::optional<vise::core::OutfitCollectionsHook> outfit_collections_cfg =
                matched_profile->outfit_collections;
            std::optional<vise::core::ModelOutfitsHook> model_outfits_cfg =
                matched_profile->model_outfits;
            std::optional<vise::core::OutfitItemsHook> outfit_items_cfg =
                matched_profile->outfit_items;
            std::optional<vise::core::VehicleCreateHook> vehicle_create_cfg =
                matched_profile->vehicle_create;
            std::optional<vise::core::TimecycleVarsHook> timecycle_vars_cfg =
                matched_profile->timecycle_vars;
            std::optional<vise::core::ObjectiveTextHook> objective_text_cfg =
                matched_profile->objective_text;
            const bool locate_context = matched_profile->script_tick.has_value() &&
                                        script_context_cfg.has_value() &&
                                        !script_context_cfg->locate.empty();
            const bool locate_hint = hud_hint_cfg.has_value() && !hud_hint_cfg->locate.empty();
            const bool locate_text = interaction_text_cfg.has_value();
            const bool locate_labels = text_labels_cfg.has_value();
            const bool locate_messages = text_messages_cfg.has_value();
            const bool locate_outfits = outfit_collections_cfg.has_value();
            const bool locate_model_outfits = model_outfits_cfg.has_value();
            const bool locate_outfit_items = outfit_items_cfg.has_value();
            const bool locate_vehicles = vehicle_create_cfg.has_value();
            const bool locate_timecycle = timecycle_vars_cfg.has_value();
            const bool locate_objective = objective_text_cfg.has_value();
            // Looked for only when vise.ini asks for it.
            const bool locate_watchdog =
                config.stop_game_watchdog && matched_profile->game_watchdog.has_value();
            if (config.stop_game_watchdog && !locate_watchdog) {
                log(VISE_LOG_WARN, "stop_game_watchdog: the profile for build '" +
                                       matched_profile->build +
                                       "' has no hooks.game_watchdog; the game's watchdog keeps running");
            }
            vise::core::LocatorResult ped_located{};
            const bool locate_ped = !matched_profile->ped_spawn.empty() && matched_profile->build == "1.0.2.1";
            if (locate_ped || locate_context || locate_hint || locate_text || locate_labels || locate_messages ||
                locate_outfits || locate_model_outfits || locate_outfit_items || locate_vehicles ||
                locate_timecycle || locate_watchdog ||
                locate_objective) {
                const auto search_start = std::chrono::steady_clock::now();
                std::string code_problem;
                const auto code_ranges =
                    game_code_ranges(matched_base, match->identity.image_size, code_problem);
                vise::core::LocatorResult context_located{};
                vise::core::LocatorResult hint_located{};
                vise::core::LocatorResult text_located{};
                vise::core::LocatorResult labels_located{};
                vise::core::LocatorResult messages_located{};
                vise::core::LocatorResult outfits_located{};
                vise::core::LocatorResult model_outfits_located{};
                vise::core::LocatorResult outfit_items_located{};
                vise::core::LocatorResult vehicles_located{};
                vise::core::LocatorResult timecycle_located{};
                vise::core::LocatorResult watchdog_located{};
                vise::core::LocatorResult objective_located{};
                if (code_ranges.empty()) {
                    context_located.error = code_problem;
                    hint_located.error = code_problem;
                    text_located.error = code_problem;
                    labels_located.error = code_problem;
                    messages_located.error = code_problem;
                    outfits_located.error = code_problem;
                    model_outfits_located.error = code_problem;
                    outfit_items_located.error = code_problem;
                    vehicles_located.error = code_problem;
                    timecycle_located.error = code_problem;
                    watchdog_located.error = code_problem;
                    objective_located.error = code_problem;
                } else {
                    if (locate_ped)
                        ped_located = locate_in_game(matched_profile->ped_spawn, matched_base,
                                                     match->identity.image_size, code_ranges);
                    if (locate_context) {
                        context_located = locate_in_game(script_context_cfg->locate, matched_base,
                                                         match->identity.image_size, code_ranges);
                    }
                    if (locate_hint) {
                        hint_located = locate_in_game(hud_hint_cfg->locate, matched_base,
                                                      match->identity.image_size, code_ranges);
                    }
                    if (locate_text) {
                        text_located = locate_in_game(interaction_text_cfg->locate, matched_base,
                                                      match->identity.image_size, code_ranges);
                    }
                    if (locate_labels) {
                        labels_located = locate_in_game(text_labels_cfg->locate, matched_base,
                                                        match->identity.image_size, code_ranges);
                    }
                    if (locate_messages) {
                        messages_located = locate_in_game(text_messages_cfg->locate, matched_base,
                                                          match->identity.image_size, code_ranges);
                    }
                    if (locate_outfits) {
                        outfits_located = locate_in_game(outfit_collections_cfg->locate,
                                                         matched_base, match->identity.image_size,
                                                         code_ranges);
                    }
                    if (locate_model_outfits) {
                        model_outfits_located = locate_in_game(model_outfits_cfg->locate,
                                                               matched_base,
                                                               match->identity.image_size,
                                                               code_ranges);
                    }
                    if (locate_outfit_items) {
                        outfit_items_located = locate_in_game(outfit_items_cfg->locate,
                                                              matched_base,
                                                              match->identity.image_size,
                                                              code_ranges);
                    }
                    if (locate_vehicles) {
                        vehicles_located = locate_in_game(vehicle_create_cfg->locate, matched_base,
                                                          match->identity.image_size, code_ranges);
                    }
                    if (locate_timecycle) {
                        timecycle_located = locate_in_game(timecycle_vars_cfg->locate, matched_base,
                                                           match->identity.image_size, code_ranges);
                    }
                    if (locate_watchdog) {
                        watchdog_located =
                            locate_in_game(matched_profile->game_watchdog->locate, matched_base,
                                           match->identity.image_size, code_ranges);
                    }
                    if (locate_objective) {
                        objective_located = locate_in_game(objective_text_cfg->locate, matched_base,
                                                           match->identity.image_size, code_ranges);
                    }
                }
                const auto search_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - search_start)
                                           .count();
                uint64_t code_bytes = 0u;
                for (const auto& range : code_ranges)
                    code_bytes += range.size;
                log(VISE_LOG_INFO, "profile code patterns searched " +
                                       std::to_string(code_bytes / (1024u * 1024u)) +
                                       " MiB of code (" + std::to_string(code_ranges.size()) +
                                       " readable runs) in " + std::to_string(search_ms) + " ms");
                if (locate_context) {
                    const auto rva = context_located.rva(vise::core::script_context_locate_step);
                    if (!context_located.ok || !rva.has_value()) {
                        log(VISE_LOG_WARN,
                            "script-context check off: its code pattern was not found (" +
                                context_located.error + "); ticks run in any script context");
                        script_context_cfg.reset();
                    } else if (!is_exec_in_image_bounds(
                                   static_cast<uintptr_t>(matched_base + *rva), matched_base,
                                   match->identity.image_size)) {
                        // A step reached through rel32 or offset, with no expect,
                        // can land anywhere in the image; the probe is called.
                        log(VISE_LOG_WARN,
                            "script-context check off: its code pattern led to rva=" +
                                format_hex_u32(*rva) +
                                ", which is not executable game code; ticks run in any script context");
                        script_context_cfg.reset();
                    } else {
                        script_context_cfg->rva = *rva;
                    }
                }
                if (locate_hint) {
                    vise::core::HudHintHook located_hint{};
                    if (hint_located.ok &&
                        vise::core::hud_hint_from_located(hint_located, located_hint)) {
                        hud_hint_cfg = std::move(located_hint);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::hud_hint_native_name) +
                                               " not offered: its game code was not found (" +
                                               (hint_located.ok
                                                    ? std::string("an address has no step")
                                                    : hint_located.error) +
                                               ")");
                        hud_hint_cfg.reset();
                    }
                }
                if (locate_text) {
                    vise::core::InteractionTextHook located_text{};
                    if (text_located.ok &&
                        vise::core::interaction_text_from_located(text_located, located_text)) {
                        interaction_text_cfg = std::move(located_text);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::interaction_text_native_name) +
                                               " not offered: its game code was not found (" +
                                               (text_located.ok
                                                    ? std::string("an address has no step")
                                                    : text_located.error) +
                                               ")");
                        interaction_text_cfg.reset();
                    }
                }
                if (locate_labels) {
                    vise::core::TextLabelsHook located_labels{};
                    if (labels_located.ok &&
                        vise::core::text_labels_from_located(labels_located, located_labels)) {
                        text_labels_cfg = std::move(located_labels);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::text_label_set_native_name) +
                                               " not offered: its game code was not found (" +
                                               (labels_located.ok
                                                    ? std::string("an address has no step")
                                                    : labels_located.error) +
                                               ")");
                        text_labels_cfg.reset();
                    }
                }
                if (locate_messages) {
                    vise::core::TextMessagesHook located_messages{};
                    if (messages_located.ok &&
                        vise::core::text_messages_from_located(messages_located,
                                                               located_messages)) {
                        text_messages_cfg = std::move(located_messages);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::text_message_add_native_name) +
                                               " not offered: its game code was not found (" +
                                               (messages_located.ok
                                                    ? std::string("an address has no step")
                                                    : messages_located.error) +
                                               ")");
                        text_messages_cfg.reset();
                    }
                }
                if (locate_outfits) {
                    vise::core::OutfitCollectionsHook located_outfits{};
                    if (outfits_located.ok &&
                        vise::core::outfit_collections_from_located(outfits_located,
                                                                    located_outfits)) {
                        outfit_collections_cfg = std::move(located_outfits);
                    } else {
                        log(VISE_LOG_WARN,
                            std::string(vise::core::outfit_collection_load_native_name) +
                                " not offered: its game code was not found (" +
                                (outfits_located.ok ? std::string("an address has no step")
                                                    : outfits_located.error) +
                                ")");
                        outfit_collections_cfg.reset();
                    }
                }
                if (locate_model_outfits) {
                    vise::core::ModelOutfitsHook located_model_outfits{};
                    if (model_outfits_located.ok &&
                        vise::core::model_outfits_from_located(model_outfits_located,
                                                               located_model_outfits)) {
                        model_outfits_cfg = std::move(located_model_outfits);
                    } else {
                        log(VISE_LOG_WARN,
                            std::string(vise::core::model_outfit_request_native_name) +
                                " not offered: its game code was not found (" +
                                (model_outfits_located.ok ? std::string("an address has no step")
                                                          : model_outfits_located.error) +
                                ")");
                        model_outfits_cfg.reset();
                    }
                }
                if (locate_outfit_items) {
                    vise::core::OutfitItemsHook located_outfit_items{};
                    if (outfit_items_located.ok &&
                        vise::core::outfit_items_from_located(outfit_items_located,
                                                              located_outfit_items)) {
                        outfit_items_cfg = std::move(located_outfit_items);
                    } else {
                        log(VISE_LOG_WARN,
                            std::string(vise::core::outfit_collection_item_native_name) +
                                " not offered: its game code was not found (" +
                                (outfit_items_located.ok ? std::string("an address has no step")
                                                         : outfit_items_located.error) +
                                ")");
                        outfit_items_cfg.reset();
                    }
                }
                if (locate_vehicles) {
                    vise::core::VehicleCreateHook located_vehicles{};
                    if (vehicles_located.ok &&
                        vise::core::vehicle_create_from_located(vehicles_located,
                                                                located_vehicles)) {
                        vehicle_create_cfg = std::move(located_vehicles);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::vehicle_create_native_name) +
                                               " not offered: its game code was not found (" +
                                               (vehicles_located.ok
                                                    ? std::string("an address has no step")
                                                    : vehicles_located.error) +
                                               ")");
                        vehicle_create_cfg.reset();
                    }
                }
                if (locate_timecycle) {
                    vise::core::TimecycleVarsHook located_timecycle{};
                    if (timecycle_located.ok &&
                        vise::core::timecycle_vars_from_located(
                            timecycle_located, *timecycle_vars_cfg, located_timecycle)) {
                        timecycle_vars_cfg = std::move(located_timecycle);
                    } else {
                        log(VISE_LOG_WARN,
                            std::string(vise::core::timecycle_var_set_native_name) +
                                " not offered: its game code was not found (" +
                                (timecycle_located.ok
                                     ? std::string("an address has no step, or the update "
                                                   "pattern does not start with update_move_len "
                                                   "literal bytes")
                                     : timecycle_located.error) +
                                ")");
                        timecycle_vars_cfg.reset();
                    }
                }
                if (locate_objective) {
                    vise::core::ObjectiveTextHook located_objective{};
                    if (objective_located.ok &&
                        vise::core::objective_text_from_located(objective_located,
                                                                located_objective)) {
                        objective_text_cfg = std::move(located_objective);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::objective_show_native_name) +
                                               " not offered: its game code was not found (" +
                                               (objective_located.ok
                                                    ? std::string("an address has no step")
                                                    : objective_located.error) +
                                               ")");
                        objective_text_cfg.reset();
                    }
                }
                if (locate_watchdog) {
                    const std::string refused = stop_game_watchdog_in_game(
                        watchdog_located, matched_base, match->identity.image_size);
                    if (refused.empty()) {
                        log(VISE_LOG_INFO,
                            "stop_game_watchdog: the game's watchdog thread was asked to stop; "
                            "the game no longer ends itself after 30 s without progress, so a "
                            "real hang lasts until the game is closed");
                    } else {
                        log(VISE_LOG_WARN, "stop_game_watchdog: the game's watchdog keeps running: " +
                                               refused);
                    }
                }
            }

            if (!config.enable_save_blob) {
                log(VISE_LOG_INFO, "save blob disabled by vise.ini (enable_save_blob = false)");
            } else if (const char* refused = vise::core::install_save_blob(
                           matched_base,
                           [](bool warn, const char* line) {
                               log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, line);
                           })) {
                log(VISE_LOG_WARN, std::string("save blob not installed: ") + refused);
            } else {
                log(VISE_LOG_INFO, "save blob installed (story saves carry the scripts' blobs)");
            }

            // VISE::_SHOW_HINT, the game's own hint box: offered only when the
            // profile's hooks.hud_hint names its game code and every code check
            // there matches, or its code patterns found it.
            if (hud_hint_cfg.has_value()) {
                const std::string refused =
                    offer_hud_hint(*hud_hint_cfg, matched_base,
                                   match->identity.image_size, hud_hint_state, native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::hud_hint_native_name) +
                            " ready (the game's hint box; " +
                            (hud_hint_cfg->code_checks.empty()
                                 ? std::string("found by the profile's code patterns")
                                 : std::to_string(hud_hint_cfg->code_checks.size()) +
                                       " profile code checks passed") +
                            ")");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::hud_hint_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_INTERACTION_PROMPT_TEXT, an interaction prompt with a
            // mod's own words: offered only when the profile's
            // hooks.interaction_text code patterns found its game code.
            if (interaction_text_cfg.has_value()) {
                const std::string refused =
                    offer_interaction_text(*interaction_text_cfg, matched_base,
                                           match->identity.image_size, interaction_text_state,
                                           native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::interaction_text_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::interaction_text_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL, a game text
            // label with a mod's own words: offered only when the profile's
            // hooks.text_labels code patterns found the game's text lookup.
            if (text_labels_cfg.has_value()) {
                const std::string refused =
                    offer_text_labels(*text_labels_cfg, matched_base, match->identity.image_size,
                                      text_labels_state, native_registry);
                if (refused.empty()) {
                    text_labels_offered = true;
                    log(VISE_LOG_INFO, std::string(vise::core::text_label_set_native_name) + " and " +
                                           vise::core::text_label_clear_native_name +
                                           " ready (found by the profile's code patterns), " +
                                           std::to_string(text_labels_state.overrides().size()) +
                                           " overrides, " +
                                           std::to_string(text_labels_state.words.capacity() / 1024u) +
                                           " KiB word store");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::text_label_set_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_ADD_TEXT_MESSAGE, a game text message in the phone: offered
            // only when the profile's hooks.text_messages code patterns found the
            // message tables and the script heap's functions.
            if (text_messages_cfg.has_value()) {
                const std::string refused =
                    offer_text_messages(*text_messages_cfg, matched_base,
                                        match->identity.image_size, text_messages_state,
                                        native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::text_message_add_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::text_message_add_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_LOAD_OUTFIT_COLLECTION, the look of an outfit collection
            // loaded so it can dress a ped: offered only when the profile's
            // hooks.outfit_collections code pattern found the game's load.
            if (outfit_collections_cfg.has_value()) {
                const std::string refused =
                    offer_outfit_collections(*outfit_collections_cfg, matched_base,
                                             match->identity.image_size, outfit_collections_state,
                                             native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::outfit_collection_load_native_name) +
                            " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN,
                        std::string(vise::core::outfit_collection_load_native_name) +
                            " not offered: " + refused);
                }
            }

            // VISE::_REQUEST_MODEL_OUTFIT, one of a ped model's outfits loaded
            // without a ped of that model: offered only when the profile's
            // hooks.model_outfits code patterns found the game's functions.
            if (model_outfits_cfg.has_value()) {
                const std::string refused =
                    offer_model_outfits(*model_outfits_cfg, matched_base,
                                        match->identity.image_size, model_outfits_state,
                                        native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::model_outfit_request_native_name) +
                            " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN,
                        std::string(vise::core::model_outfit_request_native_name) +
                            " not offered: " + refused);
                }
            }

            // VISE::_GET_OUTFIT_COLLECTION_ITEM, the items of an outfit
            // collection: offered only when the profile's hooks.outfit_items
            // code patterns found the game's collection records and their lock.
            if (outfit_items_cfg.has_value()) {
                const std::string refused =
                    offer_outfit_items(*outfit_items_cfg, matched_base,
                                       match->identity.image_size, outfit_items_state,
                                       native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::outfit_collection_item_native_name) +
                            " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN,
                        std::string(vise::core::outfit_collection_item_native_name) +
                            " not offered: " + refused);
                }
            }

            // VISE::_CREATE_VEHICLE, a vehicle of any model put in the world:
            // offered only when the profile's hooks.vehicle_create code pattern
            // found the game's create queue.
            if (vehicle_create_cfg.has_value()) {
                const std::string refused =
                    offer_vehicle_create(*vehicle_create_cfg, matched_base,
                                         match->identity.image_size, vehicle_create_state,
                                         native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::vehicle_create_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::vehicle_create_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_TIMECYCLE_VAR_OVERRIDE, VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE
            // and VISE::_GET_TIMECYCLE_VAR: offered only when the profile's
            // hooks.timecycle_vars code patterns found the game's timecycle
            // update and its tables. The state is never freed (see
            // TimecycleUpdateHook); the hook comes out when the worker stops,
            // by any path (TimecycleHookRemoval).
            if (timecycle_vars_cfg.has_value()) {
                timecycle_hook_state = new TimecycleUpdateHook();
                const std::string refused =
                    offer_timecycle_vars(*timecycle_vars_cfg, matched_base,
                                         match->identity.image_size, *timecycle_hook_state,
                                         native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::timecycle_var_set_native_name) +
                                           ", " + vise::core::timecycle_var_clear_native_name +
                                           " and " + vise::core::timecycle_var_get_native_name +
                                           " ready (found by the profile's code patterns)");
                } else {
                    if (!timecycle_hook_state->hook.installed()) {
                        delete timecycle_hook_state;
                        timecycle_hook_state = nullptr;
                    }
                    log(VISE_LOG_WARN, std::string(vise::core::timecycle_var_set_native_name) +
                                           " and the other timecycle natives not offered: " +
                                           refused);
                }
            }

            // VISE::_CREATE_PED, one ped at a position, through the same
            // PED::_CREATE_PED_OUTFIT path vise-menu uses. Offered on the
            // build those two addresses were verified against.
            if (matched_profile->build == "1.0.2.1") {
                const std::string refused =
                    offer_ped_spawn(ped_located, matched_base, match->identity.image_size, ped_spawn_state,
                                    native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::ped_spawn_native_name) +
                                           " ready (PED::_CREATE_PED_OUTFIT)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::ped_spawn_native_name) +
                                           " not offered: " + refused);
                }
            } else {
                log(VISE_LOG_INFO, std::string(vise::core::ped_spawn_native_name) +
                                       " not offered: only verified for build 1.0.2.1");
            }

            // VISE::_CREATE_OBJECT, one prop/object at a position, through
            // OBJECT::CREATE_OBJECT_NO_OFFSET with the active script's object
            // task token and pinned async task holder.
            if (matched_profile->build == "1.0.2.1") {
                const std::string refused =
                    offer_object_spawn(ped_located, matched_base, match->identity.image_size,
                                       object_spawn_state, native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::object_spawn_native_name) +
                                           " ready (OBJECT::CREATE_OBJECT_NO_OFFSET)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::object_spawn_native_name) +
                                           " not offered: " + refused);
                }
            } else {
                log(VISE_LOG_INFO, std::string(vise::core::object_spawn_native_name) +
                                       " not offered: only verified for build 1.0.2.1");
            }

            // VISE::_GIVE_ITEM_TO_PED, one inventory item for a ped, through
            // WEAPON::_GIVE_WEAPON_TO_PED_WITH_OPTIONS with the active script's
            // vehicle task token and pinned async task holder.
            if (matched_profile->build == "1.0.2.1") {
                const std::string refused =
                    offer_item_give(ped_located, matched_base, match->identity.image_size,
                                    item_give_state, native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::item_give_native_name) +
                                           " ready (WEAPON::_GIVE_WEAPON_TO_PED_WITH_OPTIONS)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::item_give_native_name) +
                                           " not offered: " + refused);
                }
            } else {
                log(VISE_LOG_INFO, std::string(vise::core::item_give_native_name) +
                                       " not offered: only verified for build 1.0.2.1");
            }

            // Record the 1.0.2.1 handlers now. The first enabled spawn filter or rule
            // installs the hooks after rechecking the prologues.
            if (matched_profile->build == "1.0.2.1") {
                spawn_intercept_hooks.locate(
                    matched_base, match->identity.image_size,
                    reinterpret_cast<uintptr_t>(vehicle_create_state.game.submit));
                anim_pose_bridge.locate(matched_base, match->identity.image_size);
                shop_catalog_bridge.locate(matched_base, match->identity.image_size);
                item_catalog_bridge.locate(matched_base, match->identity.image_size,
                                           text_labels_offered ? &text_labels_state : nullptr);
            }

            if (objective_text_cfg.has_value()) {
                const std::string refused =
                    offer_objective_text(*objective_text_cfg, matched_base,
                                         match->identity.image_size, objective_text_state,
                                         native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::objective_show_native_name) + " and " +
                                           vise::core::objective_clear_native_name +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::objective_show_native_name) +
                                           " not offered: " + refused);
                }
            }

            if (matched_profile->build == "1.0.2.1" &&
                native_registry.contains(vise::core::gps_route_init_params_hash) &&
                native_registry.contains(vise::core::gps_route_start_hash) &&
                !native_registry.contains(vise::core::gps_route_native_hash)) {
                gps_route_state.natives = &native_registry;
                if (native_registry.register_native(vise::core::gps_route_native_hash,
                                                    &vise::core::gps_route_native,
                                                    &gps_route_state,
                                                    vise::core::gps_route_native_name) == VISE_OK)
                    log(VISE_LOG_INFO, std::string(vise::core::gps_route_native_name) + " ready");
            } else {
                log(VISE_LOG_INFO, std::string(vise::core::gps_route_native_name) +
                                       " not offered");
            }

            // VISE::_SET_ENTITY_CAN_BREAK: 1.0.2.1 only, the fragment code checked byte for byte.
            // After a fault it stays off until the game restarts, across core restarts too.
            static std::atomic<bool> frag_breaking_faulted{false};
            if (frag_breaking_faulted.load(std::memory_order_acquire)) {
                log(VISE_LOG_WARN, std::string(vise::core::frag_breaking_native_name) +
                                       " not offered: it faulted earlier in this game");
            } else if (matched_profile->build == "1.0.2.1" &&
                       !native_registry.contains(vise::core::frag_breaking_native_hash)) {
                if (const char* refused = vise::core::resolve_frag_breaking(
                        static_cast<uintptr_t>(matched_base), frag_breaking_state.game)) {
                    log(VISE_LOG_WARN, std::string(vise::core::frag_breaking_native_name) +
                                           " not offered: " + refused);
                } else {
                    frag_breaking_state.thread_ready = &has_valid_title_thread_tls;
                    frag_breaking_state.on_fault = [](const void* target,
                                                      const vise::core::FaultReport& report) noexcept {
                        frag_breaking_faulted.store(true, std::memory_order_release);
                        try {
                            log_runtime_fault(std::string(vise::core::frag_breaking_native_name) +
                                                  ": game call faulted; it is off until the game restarts",
                                              target, report);
                        } catch (...) {
                        }
                    };
                    if (native_registry.register_native(vise::core::frag_breaking_native_hash,
                                                        &vise::core::frag_breaking_native,
                                                        &frag_breaking_state,
                                                        vise::core::frag_breaking_native_name) == VISE_OK)
                        log(VISE_LOG_INFO, std::string(vise::core::frag_breaking_native_name) + " ready");
                }
            }

            // VISE::_ADD_CASH: 1.0.2.1 only, its inventory code checked byte for byte.
            if (matched_profile->build == "1.0.2.1" &&
                !native_registry.contains(vise::core::cash_native_hash)) {
                if (const char* refused = vise::core::resolve_cash(
                        static_cast<uintptr_t>(matched_base), cash_state.game)) {
                    log(VISE_LOG_WARN, std::string(vise::core::cash_native_name) +
                                           " not offered: " + refused);
                } else {
                    cash_state.notify_field = &vise::core::game_ui_notify_field;
                    cash_state.log = [](bool warn, const char* line) {
                        log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, line);
                    };
                    if (native_registry.register_native(vise::core::cash_native_hash,
                                                        &vise::core::cash_native, &cash_state,
                                                        vise::core::cash_native_name) == VISE_OK)
                        log(VISE_LOG_INFO, std::string(vise::core::cash_native_name) + " ready");

                    if (cash_state.game.get_bank_total) {
                        using namespace vise::core;
                        if (native_registry.register_native(bank_balance_native_hash,
                                                            &bank_balance_native, &cash_state,
                                                            bank_balance_native_name) == VISE_OK)
                            log(VISE_LOG_INFO, std::string(bank_balance_native_name) + " ready");
                        if (native_registry.register_native(lx_bank_native_hash,
                                                            &bank_balance_native, &cash_state,
                                                            lx_bank_native_name) == VISE_OK)
                            log(VISE_LOG_INFO, std::string(lx_bank_native_name) + " ready");
                    } else {
                        log(VISE_LOG_WARN, "VISE::_GET_BANK_BALANCE and VISE::_LX_BANK unavailable: bank sum differs from 1.0.2.1");
                    }

                    if (cash_state.game.has_bank_credit()) {
                        using namespace vise::core;
                        if (native_registry.register_native(bank_credit_native_hash,
                                                            &bank_credit_native, &cash_state,
                                                            bank_credit_native_name) == VISE_OK)
                            log(VISE_LOG_INFO, std::string(bank_credit_native_name) + " ready");
                        if (native_registry.register_native(bank_room_native_hash,
                                                            &bank_room_native, &cash_state,
                                                            bank_room_native_name) == VISE_OK)
                            log(VISE_LOG_INFO, std::string(bank_room_native_name) + " ready");
                    } else {
                        log(VISE_LOG_WARN, "VISE::_BANK_CREDIT and VISE::_BANK_ROOM unavailable: bank transaction prologues differ from 1.0.2.1");
                    }
                }
            }

            if (matched_profile->build == "1.0.2.1") {
                const std::string refused =
                    offer_subtitle(matched_base, match->identity.image_size, subtitle_state,
                                   native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::subtitle_show_native_name) +
                                           " and " + vise::core::subtitle_clear_native_name +
                                           " ready (1.0.2.1 SubtitleData verified)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::subtitle_show_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_WARDROBE_*: 1.0.2.1 only, verified byte-for-byte against game_scarlett_master.exe.
            if (matched_profile->build == "1.0.2.1" &&
                !native_registry.contains(vise::core::wardrobe_item_count_native_hash)) {
                if (const char* refused = vise::core::resolve_clothing_inventory(
                        static_cast<uintptr_t>(matched_base), match->identity.image_size,
                        clothing_inventory_state.game)) {
                    log(VISE_LOG_WARN, std::string("VISE::_WARDROBE_* not offered: ") + refused);
                } else {
                    clothing_inventory_state.thread_ready = &has_valid_title_thread_tls;
                    clothing_inventory_state.current_tick = []() noexcept {
                        return g_tick_count.load(std::memory_order_acquire);
                    };
                    clothing_inventory_state.log = [](bool warn, const char* line) {
                        log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, line);
                    };
                    clothing_inventory_state.on_fault =
                        [](const char* step, const void* target,
                           const vise::core::FaultReport& report) noexcept {
                            try {
                                log_runtime_fault(
                                    std::string("VISE::_WARDROBE: ") + (step ? step : "call") +
                                        " faulted; wardrobe natives disabled until restart",
                                    target, report);
                            } catch (...) {
                            }
                        };
                    if (vise::core::register_clothing_inventory_natives(
                            native_registry, clothing_inventory_state) == VISE_OK) {
                        log(VISE_LOG_INFO,
                            "VISE::_WARDROBE_ITEM_COUNT / _GET_ITEM / _HAS_ITEM / _ADD_ITEM ready");
                    }
                    if (vise::core::register_native_items(
                            native_registry, static_cast<uintptr_t>(matched_base),
                            match->identity.image_size, &has_valid_title_thread_tls,
                            [](bool warn, const char* line) {
                                log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, line);
                            }) == VISE_OK) {
                        log(VISE_LOG_INFO, "VISE::_ITEM_INFO_ADD / _WARDROBE_GRANT / _WARDROBE_SLOT_OF / _ITEM_SET_ADD_LIKE / _ITEM_SET_ADD_SECTION / _TEXT_SET / _ITEM_SET_NAME ready");
                    }
                    if (vise::core::register_native_store(
                            native_registry, static_cast<uintptr_t>(matched_base),
                            match->identity.image_size, &has_valid_title_thread_tls,
                            [](bool warn, const char* line) {
                                log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, line);
                            }) == VISE_OK) {
                        log(VISE_LOG_INFO, "VISE::_STORE_ITEM_ADD / _ITEM_SET_ADD_TO_NODE / _STORE_ITEM_INFO ready");
                    }
                    if (vise::core::register_native_counter(
                            native_registry, static_cast<uintptr_t>(matched_base),
                            match->identity.image_size, &has_valid_title_thread_tls,
                            [](bool warn, const char* line) {
                                log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, line);
                            }) == VISE_OK) {
                        log(VISE_LOG_INFO, "VISE::_STORE_RACKS_WATCH / _STORE_COUNTER_OPEN ready");
                    }
                }
            }

            const bool story_build = matched_profile->build == "1.0.2.1";
            log(VISE_LOG_INFO,
                "live native discovery complete: named=" + std::to_string(named_natives) +
                    ", pdata_total=" + std::to_string(pdata_discovered.size()) +
                    ", total_registered=" + std::to_string(native_registry.count()));

            uint32_t game_ui_hud_verified = 0u;
            uint32_t game_ui_hud_missing = 0u;
            const std::string game_ui_scripts_dir =
                path_to_utf8(root_path / utf8_to_path(config.scripts_dir));
            const std::string game_ui_packages_dir = path_to_utf8(
                vise::mod_package::packages_root_for_scripts(root_path, config.scripts_dir));
            const bool game_ui_ready = vise::core::init_game_ui(
                g_game_ui, matched_base, match->identity.image_size, matched_profile->build,
                game_ui_scripts_dir, game_ui_packages_dir, &native_registry,
                &has_valid_title_thread_tls,
                &has_valid_title_script, &log_game_ui_message, nullptr, game_ui_hud_verified,
                game_ui_hud_missing, config.min_log_level);

            // Game UI detours: every entry pattern below is a complete, non-RIP-relative
            // x86-64 prologue verified for 1.0.2.1.
            static vise::core::InlineHook text_lookup_hook{};
            vise::core::InlineHook button_event_hook{};
            vise::core::InlineHook radio_parser_hook{};
            vise::core::InlineHook asset_override_hook{};
            vise::core::InlineHook picture_ready_hook{};
            vise::core::InlineHook picture_size_hook{};
            vise::core::JumpHook pause_parse_hook{};
            vise::core::JumpHook pause_attach_hook{};
            vise::core::JumpHook pause_send_hook{};
            vise::core::JumpHook pause_route_hook{};
            vise::core::InlineHook settings_count_hook{};
            static vise::core::InlineHook settings_change_hook{};
            vise::core::NearHook phone_register_hook{};
            vise::core::NearHook phone_unregister_hook{};
            vise::core::NearHook phone_field_hook{};
            vise::core::NearHook phone_cleared_hook{};
            vise::core::NearHook phone_text_hook{};
            vise::core::NearHook phone_contact_peek_hook{};
            vise::core::InlineHook phone_item_source_hook{};
            vise::core::JumpHook map_search_hook{};
            vise::core::CallHook map_style_test_hook{};
            vise::core::JumpHook map_sprite_lookup_hook{};
            vise::core::JumpHook map_sprite_set_hook{};
            vise::core::JumpHook map_cat_setter_hook{};
            vise::core::CallHook map_cat_test_hooks[2]{};
            vise::core::CallHook map_row_first_search_hooks[3]{};
            vise::core::CallHook map_row_second_search_hook{};
            vise::core::CallHook map_row_record_search_hook{};
            vise::core::CallHook map_row_push_hook{};
            vise::core::CallHook map_row_colour_hook{};
            vise::core::NearHook map_row_register_type_hook{};
            vise::core::JumpHook map_row_event_deliver_hook{};
            vise::core::CallHook map_row_invoke_hook{};
            bool text_hook_ok = false;
            bool button_hook_ok = false;
            bool override_ok = false;
            bool radio_ok = false;
            bool phone_ok = false;
            if (g_game_ui.page_symbols_ok) {
                constexpr std::array<uint8_t, 16> text_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x78,
                };
                constexpr std::array<uint8_t, 16> button_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38,
                };
                std::string hook_error;
                auto& text_trampoline = vise::core::game_ui_text_original();
                void* const text_target = reinterpret_cast<void*>(
                    static_cast<uintptr_t>(matched_base + 0x37580D0u));
                const bool text_stock = text_lookup_hook.install(
                    text_target,
                    reinterpret_cast<void*>(&vise::core::game_ui_text_lookup),
                    text_prologue, text_prologue.size(), &hook_error, &text_trampoline);
                const bool text_chained = !text_stock && text_lookup_hook.install_lmb_relay(
                    text_target,
                    reinterpret_cast<void*>(&vise::core::game_ui_text_lookup),
                    text_prologue, &hook_error, &text_trampoline);
                if (text_stock || text_chained) {
                    text_hook_ok = true;
                    log(VISE_LOG_INFO, text_chained
                        ? "game ui: text lookup hook chained in front of LMB relay"
                        : "game ui: text lookup hook installed");
                } else {
                    log(VISE_LOG_WARN, "game ui: text lookup hook not installed: " + hook_error);
                }
                hook_error.clear();
                std::atomic<void*> button_trampoline{nullptr};
                if (button_event_hook.install(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(
                            matched_base + 0x2358620u)),
                        reinterpret_cast<void*>(&vise::core::game_ui_button_event),
                        button_prologue, button_prologue.size(), &hook_error,
                        &button_trampoline)) {
                    vise::core::game_ui_button_hook_install(button_trampoline.load());
                    button_hook_ok = true;
                    log(VISE_LOG_INFO, "game ui: alert button hook installed");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: alert button hook not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_text_ready(g_game_ui, text_hook_ok);
            if (text_hook_ok && !g_game_ui.text_ready.load(std::memory_order_acquire))
                log(VISE_LOG_WARN,
                    "game ui text keys: off, the title's text check did not match");
            vise::core::game_ui_set_pages_ready(g_game_ui, text_hook_ok && button_hook_ok);
            log(VISE_LOG_INFO,
                std::string("game ui pages: ") +
                    (g_game_ui.page_ready ? "ready (text and button hooks installed)"
                                          : "unavailable"));

            if (g_game_ui.pause_symbols_ok && g_game_ui.page_ready) {
                auto& tr = vise::core::game_ui_pause_trampolines();
                constexpr std::array<uint8_t, 19> parse_prologue = {
                    0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56,
                    0x57, 0x53, 0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 18> attach_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83,
                    0xEC, 0x50, 0x80, 0xB9, 0x7E, 0x01, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 15> send_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B,
                    0x01, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF,
                };
                constexpr std::array<uint8_t, 16> route_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48,
                    0x89, 0xCF, 0x48, 0x89, 0xD6, 0x8B, 0x49, 0x1C,
                };
                std::string hook_error;
                const auto at = [matched_base](uint32_t rva) {
                    return reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + rva));
                };
                const bool parse_ok = pause_parse_hook.install(
                    at(0x4062610u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_parse_array),
                    parse_prologue, 5u, std::nullopt, &hook_error, &tr.parse);
                hook_error.clear();
                const bool attach_ok = parse_ok && pause_attach_hook.install(
                    at(0x57E5AB0u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_attach), attach_prologue,
                    5u, std::nullopt, &hook_error, &tr.attach);
                hook_error.clear();
                const bool send_ok = attach_ok && pause_send_hook.install(
                    at(0x591110u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_send), send_prologue,
                    6u, std::nullopt, &hook_error, &tr.send);
                hook_error.clear();
                const bool route_ok = send_ok && pause_route_hook.install(
                    at(0x22BEE30u),
                    reinterpret_cast<void*>(&vise::core::game_ui_pause_route), route_prologue,
                    7u, std::nullopt, &hook_error, &tr.route);
                if (parse_ok && attach_ok && send_ok && route_ok) {
                    vise::core::game_ui_set_pause_ready(g_game_ui, true);
                    log(VISE_LOG_INFO, "game ui pause rows: ready (four detours installed)");
                } else {
                    (void)pause_route_hook.uninstall();
                    (void)pause_send_hook.uninstall();
                    (void)pause_attach_hook.uninstall();
                    (void)pause_parse_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui pause rows: not installed: " + hook_error);
                }
            }
            log(VISE_LOG_INFO, std::string("game ui pause rows: ") +
                                   (g_game_ui.pause_ready ? "ready" : "unavailable"));

            if (g_game_ui.settings_symbols_ok && text_hook_ok) {
                constexpr std::array<uint8_t, 19> count_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x48,
                    0x89, 0xCF, 0x48, 0x8B, 0x89, 0x20, 0x02, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 19> change_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57,
                    0x55, 0x53, 0x48, 0x81, 0xEC, 0x38, 0x07, 0x00, 0x00,
                };
                std::string hook_error;
                auto& count_trampoline = vise::core::game_ui_settings_count_original();
                auto& change_trampoline = vise::core::game_ui_settings_change_original();
                const auto at = [matched_base](uint32_t rva) {
                    return reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + rva));
                };
                const bool count_ok = settings_count_hook.install(
                    at(0x239E0A0u),
                    reinterpret_cast<void*>(&vise::core::game_ui_settings_section_count),
                    count_prologue, count_prologue.size(), &hook_error, &count_trampoline);
                hook_error.clear();
                const bool change_stock = count_ok && settings_change_hook.install(
                    at(0x23A7A20u),
                    reinterpret_cast<void*>(&vise::core::game_ui_settings_value_change),
                    change_prologue, change_prologue.size(), &hook_error, &change_trampoline);
                const bool change_chained = count_ok && !change_stock &&
                    settings_change_hook.install_lmb_relay(
                        at(0x23A7A20u),
                        reinterpret_cast<void*>(&vise::core::game_ui_settings_value_change),
                        change_prologue, &hook_error, &change_trampoline);
                const bool change_ok = change_stock || change_chained;
                if (count_ok && change_ok) {
                    g_game_ui.game.settings_value_change = reinterpret_cast<void (*)(void*, void*)>(
                        change_trampoline.load(std::memory_order_acquire));
                    if (change_chained)
                        log(VISE_LOG_INFO, "game ui: settings change hook chained in front of LMB relay");
                    vise::core::game_ui_set_settings_ready(g_game_ui, true);
                    log(VISE_LOG_INFO, "game ui settings rows: ready (two detours installed)");
                } else {
                    (void)settings_change_hook.uninstall();
                    (void)settings_count_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui settings rows: not installed: " + hook_error);
                }
            }
            log(VISE_LOG_INFO, std::string("game ui settings rows: ") +
                                   (g_game_ui.settings_ready ? "ready" : "unavailable"));

            if (g_game_ui.picture_ready && g_game_ui.picture_override_symbols_ok) {
                constexpr std::array<uint8_t, 15> asset_prologue = {
                    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                    0x58, 0x48, 0x89, 0xCF, 0x4C, 0x89, 0xC1,
                };
                constexpr std::array<uint8_t, 19> ready_prologue = {
                    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57,
                    0x53, 0x48, 0x83, 0xEC, 0x30, 0x4C, 0x8B, 0x79, 0x08,
                };
                constexpr std::array<uint8_t, 15> size_prologue = {
                    0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0xC7,
                    0x01, 0x00, 0x00, 0x00, 0x00, 0x48, 0x85, 0xD2,
                };
                const auto at = [matched_base](uint32_t rva) {
                    return reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + rva));
                };
                auto& originals = vise::core::game_ui_picture_trampolines();
                std::string hook_error;
                const bool asset_ok = asset_override_hook.install(
                    at(0x4037A10u),
                    reinterpret_cast<void*>(&vise::core::game_ui_asset_override),
                    asset_prologue, asset_prologue.size(), &hook_error, &originals.asset);
                const bool ready_ok = asset_ok && picture_ready_hook.install(
                    at(0x13B8A20u), reinterpret_cast<void*>(&vise::core::game_ui_picture_ready),
                    ready_prologue, ready_prologue.size(), &hook_error, &originals.ready);
                override_ok = ready_ok && picture_size_hook.install(
                    at(0x15BE960u), reinterpret_cast<void*>(&vise::core::game_ui_picture_size),
                    size_prologue, size_prologue.size(), &hook_error, &originals.size);
                if (override_ok) {
                    log(VISE_LOG_INFO,
                        "game ui: picture asset override and image gates installed");
                } else {
                    (void)picture_ready_hook.uninstall();
                    (void)asset_override_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui: picture asset override not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_override_ready(g_game_ui, override_ok);
            log(VISE_LOG_INFO,
                std::string("game ui picture override: ") +
                    (g_game_ui.picture_override ? "ready" : "unavailable"));

            if (g_game_ui.radio_symbols_ok) {
                constexpr std::array<uint8_t, 18> radio_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00,
                    0x00, 0x48, 0x8D, 0x5C, 0x24, 0x28, 0x48, 0x89, 0xCF,
                };
                std::string hook_error;
                std::atomic<void*> radio_trampoline{nullptr};
                if (radio_parser_hook.install(
                        reinterpret_cast<void*>(
                            static_cast<uintptr_t>(matched_base + 0x5B23F90u)),
                        reinterpret_cast<void*>(&vise::core::game_ui_radio_parser),
                        radio_prologue, radio_prologue.size(), &hook_error,
                        &radio_trampoline)) {
                    vise::core::game_ui_radio_hook_install(radio_trampoline.load());
                    radio_ok = true;
                    log(VISE_LOG_INFO, "game ui: radio station parser hook installed");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: radio station parser hook not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_radio_ready(g_game_ui, radio_ok);
            log(VISE_LOG_INFO,
                std::string("game ui radio: ") +
                    (g_game_ui.radio_ready ? "ready" : "unavailable"));

            // Phone: the home grid and wallpaper live in the phone script's
            // heap. Watch the binding commands that name the home object and
            // the script's own wallpaper notification; the writer runs only
            // inside the grid fill window (M1) under the fault guard.
            // The hook prologues must end on whole instructions. The symbol
            // checks use shorter prefixes (they end inside the final `js`), so
            // the hook lengths below include the full `js rel8`/`js rel32`.
            constexpr bool enable_phone_hooks = true;
            if (enable_phone_hooks && g_game_ui.phone_symbols_ok) {
                constexpr std::array<uint8_t, 18> register_prologue = {
                    0x56, 0x48, 0x83, 0xEC, 0x30, 0x83, 0x79, 0x10, 0x00, 0x48,
                    0x89, 0xCE, 0x0F, 0x88, 0x89, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 14> unregister_prologue = {
                    0x56, 0x48, 0x83, 0xEC, 0x30, 0x83, 0x79, 0x10,
                    0x00, 0x48, 0x89, 0xCE, 0x78, 0x7F,
                };
                constexpr std::array<uint8_t, 15> field_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79,
                    0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x28,
                };
                constexpr std::array<uint8_t, 15> cleared_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79,
                    0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x28,
                };
                constexpr std::array<uint8_t, 16> phone_text_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x83,
                    0x79, 0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x44,
                };
                std::string hook_error;
                std::atomic<void*> register_trampoline{nullptr};
                std::atomic<void*> unregister_trampoline{nullptr};
                std::atomic<void*> field_trampoline{nullptr};
                std::atomic<void*> cleared_trampoline{nullptr};
                std::atomic<void*> text_trampoline{nullptr};
                const bool register_ok = phone_register_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CCEE0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_register_object),
                    nullptr, register_prologue, 5u, &hook_error, &register_trampoline);
                hook_error.clear();
                const bool unregister_ok = register_ok && phone_unregister_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CE460u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_unregister_object),
                    nullptr, unregister_prologue, 5u, &hook_error, &unregister_trampoline);
                hook_error.clear();
                const bool field_ok = unregister_ok && phone_field_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CC9A0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_field_changed),
                    nullptr, field_prologue, 6u, &hook_error, &field_trampoline);
                hook_error.clear();
                const bool cleared_ok = field_ok && phone_cleared_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x44CC860u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_array_cleared),
                    nullptr, cleared_prologue, 6u, &hook_error, &cleared_trampoline);
                hook_error.clear();
                const bool text_ok = cleared_ok && phone_text_hook.install(
                    reinterpret_cast<void*>(
                        static_cast<uintptr_t>(matched_base + 0x37589B0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_text_created),
                    nullptr, phone_text_prologue, 7u, &hook_error, &text_trampoline);
                if (register_ok && unregister_ok && field_ok && cleared_ok && text_ok) {
                    vise::core::game_ui_phone_hook_install(
                        register_trampoline.load(), unregister_trampoline.load(),
                        field_trampoline.load(), cleared_trampoline.load(),
                        text_trampoline.load());
                    phone_ok = true;
                    log(VISE_LOG_INFO, "game ui: phone home and grid hooks installed");
                } else {
                    // A partial set would leave global UI commands hooked with a
                    // broken trampoline, so take down whatever did install.
                    phone_text_hook.uninstall();
                    phone_cleared_hook.uninstall();
                    phone_field_hook.uninstall();
                    phone_unregister_hook.uninstall();
                    phone_register_hook.uninstall();
                    log(VISE_LOG_WARN,
                        "game ui: phone hooks not installed: register=" +
                            std::to_string(register_ok ? 1 : 0) + " unregister=" +
                            std::to_string(unregister_ok ? 1 : 0) + " field=" +
                            std::to_string(field_ok ? 1 : 0) + " cleared=" +
                            std::to_string(cleared_ok ? 1 : 0) + " text=" +
                            std::to_string(text_ok ? 1 : 0) + " error=" + hook_error);
                }
            }
            vise::core::game_ui_set_phone_ready(g_game_ui, phone_ok);
            bool peek_hook_ok = false;
            if (phone_ok && text_hook_ok &&
                (g_game_ui.phone_contact_symbols_ok || g_game_ui.phone_event_symbols_ok)) {
                constexpr std::array<uint8_t, 15> peek_prologue = {
                    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79,
                    0x10, 0x00, 0x48, 0x89, 0xCE, 0x78, 0x35,
                };
                static std::atomic<void*> peek_trampoline{nullptr};
                std::string hook_error;
                peek_hook_ok = phone_contact_peek_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x44CCBA0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_peek_message),
                    &peek_trampoline, peek_prologue, 13u, &hook_error, &peek_trampoline);
                if (!peek_hook_ok)
                    log(VISE_LOG_WARN, "game ui: phone peek hook not installed: " + hook_error);
            }
            vise::core::game_ui_set_phone_events_ready(g_game_ui, peek_hook_ok);
            vise::core::game_ui_set_phone_contacts_ready(g_game_ui, peek_hook_ok);
            bool item_source_hook_ok = false;
            if (phone_ok && peek_hook_ok && g_game_ui.phone_item_source_symbols_ok) {
                constexpr std::array<uint8_t, 18> item_source_prologue = {
                    0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xF8, 0x00,
                    0x00, 0x00, 0x83, 0xB9, 0x38, 0x01, 0x00, 0x00, 0x00,
                };
                std::string hook_error;
                item_source_hook_ok = phone_item_source_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x023039C0u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_phone_item_source_request),
                    item_source_prologue, item_source_prologue.size(), &hook_error,
                    &vise::core::game_ui_phone_item_source_original());
                if (item_source_hook_ok) {
                    log(VISE_LOG_INFO, "game ui: phone item source hook installed");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: phone item source hook not installed: " + hook_error);
                }
            }
            vise::core::game_ui_set_phone_item_source_ready(g_game_ui, item_source_hook_ok);
            log(VISE_LOG_INFO,
                std::string("game ui phone: ") +
                    (g_game_ui.phone_ready ? "ready" : "unavailable"));

            // vise_core is already pinned for live detours and blip records.
            bool map_ok = false;
            if (g_game_ui.map_symbols_ok) {
                constexpr std::array<uint8_t, 6> search_prologue = {
                    0x56, 0x66, 0x85, 0xD2, 0x74, 0x4D,
                };
                constexpr std::array<uint8_t, 5> style_test_call = {
                    0xE8, 0xB4, 0x8E, 0x77, 0xFD,
                };
                std::string hook_error;
                const bool search_ok = map_search_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x13CAC80u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_style_search),
                    search_prologue, 0u, std::nullopt, &hook_error);
                const bool test_ok = search_ok && map_style_test_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x2A5D487u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_style_shown),
                    style_test_call, vise::core::game_ui_map_style_test_original(), &hook_error);
                if (search_ok && test_ok) {
                    map_ok = true;
                    log(VISE_LOG_INFO,
                        "game ui: map style search and style set test hooks installed");
                } else {
                    const bool test_removed =
                        !map_style_test_hook.installed() || map_style_test_hook.uninstall();
                    const bool search_removed =
                        !map_search_hook.installed() || map_search_hook.uninstall();
                    const bool map_removed = test_removed && search_removed;
                    log(VISE_LOG_WARN,
                        "game ui: map style hooks not installed: search=" +
                            std::to_string(search_ok ? 1 : 0) + " style_test=" +
                            std::to_string(test_ok ? 1 : 0) + " error=" + hook_error +
                            (map_removed ? "" : "; a patch could not be taken out"));
                }
            }
            vise::core::game_ui_set_map_ready(g_game_ui, map_ok);
            log(VISE_LOG_INFO,
                std::string("game ui map styles: ") +
                    (g_game_ui.map_ready.load(std::memory_order_acquire) ? "ready"
                                                                        : "unavailable"));

            bool map_sprites_ok = false;
            bool map_list_sprites_ok = false;
            bool map_sizing_ok = false;
            if (g_game_ui.map_sprites_symbols_ok) {
                constexpr std::array<uint8_t, 8> sprite_lookup_prologue = {
                    0x56, 0x0F, 0xB7, 0x15, 0x78, 0x72, 0xCD, 0x07,
                };
                constexpr std::array<uint8_t, 7> sprite_setter_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30,
                };
                std::string sprite_err;
                map_sprites_ok = map_sprite_lookup_hook.install(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + 0x1CC3750u)),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_sprite_lookup),
                    sprite_lookup_prologue, sprite_lookup_prologue.size(),
                    vise::core::JumpHook::RipRelative{1u, 7u}, &sprite_err,
                    &vise::core::game_ui_map_sprite_lookup_original());
                if (map_sprites_ok) {
                    // The pause-map list calls 0x1CC3750 from 0x5A05D8D; its
                    // return address dispatches inside game_ui_map_sprite_lookup.
                    map_list_sprites_ok = g_game_ui.map_list_sprites_symbols_ok;
                    if (g_game_ui.map_sizing_symbols_ok) {
                        std::string size_err;
                        map_sizing_ok = map_sprite_set_hook.install(
                            reinterpret_cast<void*>(
                                static_cast<uintptr_t>(matched_base + 0x13017A0u)),
                            reinterpret_cast<void*>(&vise::core::game_ui_map_set_sprite),
                            sprite_setter_prologue, sprite_setter_prologue.size(), std::nullopt,
                            &size_err, &vise::core::game_ui_map_sprite_setter_original());
                        if (!map_sizing_ok)
                            log(VISE_LOG_WARN,
                                "game ui: map blip sizing hook not installed: " + size_err);
                    }
                    log(VISE_LOG_INFO,
                        "game ui: map sprite hooks installed (lookup=1 list=" +
                            std::to_string(map_list_sprites_ok ? 1 : 0) +
                            " sizing=" + std::to_string(map_sizing_ok ? 1 : 0) + ")");
                } else {
                    log(VISE_LOG_WARN,
                        "game ui: map sprite lookup hook not installed: " + sprite_err);
                }
            }
            vise::core::game_ui_set_map_sprites_ready(g_game_ui, map_sprites_ok,
                                                      map_list_sprites_ok, map_sizing_ok);
            log(VISE_LOG_INFO,
                std::string("game ui map sprites: ") +
                    (g_game_ui.map_sprites_ready.load(std::memory_order_acquire) ? "ready"
                                                                                : "unavailable"));

            bool map_rows_ok = false;
            bool map_row_colour_ok = false;
            if (map_ok && phone_ok && text_hook_ok && g_game_ui.map_rows_symbols_ok) {
                auto& tr = vise::core::game_ui_map_row_trampolines();
                constexpr std::array<uint8_t, 10> cat_setter_prologue = {
                    0x56, 0x57, 0x53, 0x4C, 0x8B, 0x0D, 0x3E, 0x1B, 0x64, 0x06,
                };
                constexpr std::array<uint8_t, 5> cat_test_0_call = {
                    0xE8, 0xE3, 0xB4, 0xC6, 0xFA,
                };
                constexpr std::array<uint8_t, 5> cat_test_1_call = {
                    0xE8, 0x1F, 0x46, 0x14, 0xFB,
                };
                constexpr std::array<uint8_t, 5> first_search_0_call = {
                    0xE8, 0x9F, 0x5C, 0x7C, 0xFF,
                };
                constexpr std::array<uint8_t, 5> first_search_1_call = {
                    0xE8, 0x34, 0x5C, 0x7C, 0xFF,
                };
                constexpr std::array<uint8_t, 5> first_search_2_call = {
                    0xE8, 0xD6, 0x5B, 0x7C, 0xFF,
                };
                constexpr std::array<uint8_t, 5> second_search_call = {
                    0xE8, 0x58, 0x5D, 0x7C, 0xFF,
                };
                constexpr std::array<uint8_t, 5> record_search_call = {
                    0xE8, 0x67, 0x61, 0x44, 0x03,
                };
                constexpr std::array<uint8_t, 5> push_call = {
                    0xE8, 0xFD, 0x52, 0xC8, 0xFE,
                };
                constexpr std::array<uint8_t, 18> register_type_prologue = {
                    0x56, 0x48, 0x83, 0xEC, 0x30, 0x83, 0x79, 0x10, 0x00,
                    0x48, 0x89, 0xCE, 0x0F, 0x88, 0x8C, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 10> event_deliver_prologue = {
                    0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00,
                };
                constexpr std::array<uint8_t, 5> invoke_call = {
                    0xE8, 0x49, 0x7B, 0x87, 0xFE,
                };
                constexpr std::array<uint8_t, 5> row_colour_call = {
                    0xE8, 0x4A, 0x00, 0x00, 0x00,
                };
                const auto addr = [matched_base](uint32_t rva) {
                    return reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + rva));
                };
                std::string hook_error;
                const bool ok1 = map_cat_setter_hook.install(
                    addr(0x1586310u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_cat_set),
                    cat_setter_prologue, 10u, vise::core::JumpHook::RipRelative{3u, 7u},
                    &hook_error, &tr.cat_setter);
                const bool ok2 = ok1 && map_cat_test_hooks[0].install(
                    addr(0x556AE58u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_cat_shown_0),
                    cat_test_0_call, tr.cat_test_0, &hook_error);
                const bool ok3 = ok2 && map_cat_test_hooks[1].install(
                    addr(0x5091D1Cu),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_cat_shown_1),
                    cat_test_1_call, tr.cat_test_1, &hook_error);
                const bool ok4 = ok3 && map_row_first_search_hooks[0].install(
                    addr(0x2B1822Cu),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_search_shown_0),
                    first_search_0_call, tr.first_search_0, &hook_error);
                const bool ok5 = ok4 && map_row_first_search_hooks[1].install(
                    addr(0x2B18297u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_search_shown_1),
                    first_search_1_call, tr.first_search_1, &hook_error);
                const bool ok6 = ok5 && map_row_first_search_hooks[2].install(
                    addr(0x2B182F5u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_search_shown_2),
                    first_search_2_call, tr.first_search_2, &hook_error);
                const bool ok7 = ok6 && map_row_second_search_hook.install(
                    addr(0x2B18173u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_search_highlight),
                    second_search_call, tr.second_search, &hook_error);
                const bool ok8 = ok7 && map_row_record_search_hook.install(
                    addr(0x22AD5A4u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_record_search),
                    record_search_call, tr.record_search, &hook_error);
                const bool ok9 = ok8 && map_row_push_hook.install(
                    addr(0x3E9590Eu),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_push),
                    push_call, tr.push, &hook_error);
                const bool ok10 = ok9 && map_row_register_type_hook.install(
                    addr(0x44CD140u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_register_type),
                    nullptr, register_type_prologue, 5u, &hook_error, &tr.register_type);
                const bool ok11 = ok10 && map_row_event_deliver_hook.install(
                    addr(0xB449B0u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_event_deliver),
                    event_deliver_prologue, 10u, std::nullopt, &hook_error, &tr.event_deliver);
                const bool ok12 = ok11 && map_row_invoke_hook.install(
                    addr(0x2303B62u),
                    reinterpret_cast<void*>(&vise::core::game_ui_map_row_invoke),
                    invoke_call, tr.invoke, &hook_error);
                if (ok12) {
                    map_rows_ok = true;
                    if (g_game_ui.map_row_colours_symbols_ok) {
                        std::string colour_error;
                        map_row_colour_ok = map_row_colour_hook.install(
                            addr(0x591A21u),
                            reinterpret_cast<void*>(&vise::core::game_ui_map_row_colour),
                            row_colour_call, tr.row_colour, &colour_error);
                        if (!map_row_colour_ok) {
                            log(VISE_LOG_WARN,
                                "game ui: map row colour hook not installed: " + colour_error);
                        }
                    }
                    log(VISE_LOG_INFO,
                        std::string("game ui: map filter row hooks installed (colour=") +
                            (map_row_colour_ok ? "1" : "0") + ")");
                } else {
                    const bool r12 = !map_row_invoke_hook.installed() || map_row_invoke_hook.uninstall();
                    const bool r11 = !map_row_event_deliver_hook.installed() ||
                                     map_row_event_deliver_hook.uninstall();
                    const bool r10 = !map_row_register_type_hook.installed() ||
                                     map_row_register_type_hook.uninstall();
                    const bool r9 = !map_row_push_hook.installed() || map_row_push_hook.uninstall();
                    const bool r8 = !map_row_record_search_hook.installed() ||
                                    map_row_record_search_hook.uninstall();
                    const bool r7 = !map_row_second_search_hook.installed() ||
                                    map_row_second_search_hook.uninstall();
                    const bool r6 = !map_row_first_search_hooks[2].installed() ||
                                    map_row_first_search_hooks[2].uninstall();
                    const bool r5 = !map_row_first_search_hooks[1].installed() ||
                                    map_row_first_search_hooks[1].uninstall();
                    const bool r4 = !map_row_first_search_hooks[0].installed() ||
                                    map_row_first_search_hooks[0].uninstall();
                    const bool r3 = !map_cat_test_hooks[1].installed() ||
                                    map_cat_test_hooks[1].uninstall();
                    const bool r2 = !map_cat_test_hooks[0].installed() ||
                                    map_cat_test_hooks[0].uninstall();
                    const bool r1 = !map_cat_setter_hook.installed() ||
                                    map_cat_setter_hook.uninstall();
                    const bool all_removed =
                        r12 && r11 && r10 && r9 && r8 && r7 && r6 && r5 && r4 && r3 && r2 && r1;
                    log(VISE_LOG_WARN,
                        "game ui: map filter row hooks not installed: error=" + hook_error +
                            (all_removed ? "" : "; a patch could not be taken out"));
                }
            }
            log(VISE_LOG_INFO,
                "game ui address table: hud verified=" + std::to_string(game_ui_hud_verified) +
                    " missing=" + std::to_string(game_ui_hud_missing) + "; pause verified=" +
                    std::to_string(g_game_ui.status_pause_verified) + " of " +
                    std::to_string(7u) + "; settings verified=" +
                    std::to_string(g_game_ui.status_settings_verified) + " of " +
                    std::to_string(7u) +
                    " (no game call is made until every required byte matches); ready=" +
                    std::string(game_ui_ready ? "yes" : "no"));

            vise::offline::Core core(&CoreRuntime::plugin_log_sink, this, config.enable_overlay);
            (void)core.set_log_history(&log_history_); // Before any plugin loads.
            core.set_target_image(matched_base, match->identity.image_size,
                                  match->identity.coff_timestamp, matched_profile->build);
            // This core runs inside the game it matched, so plugins may hook it.
            core.set_hooks_enabled(true);
            core.set_menu_open(g_external_menu_open.load(std::memory_order_acquire));
            struct ActiveCoreGuard {
                explicit ActiveCoreGuard(vise::offline::Core* ptr) noexcept
                {
                    std::lock_guard<std::mutex> lk(g_active_core_mutex);
                    g_active_core = ptr;
                    g_spawn_interceptor.set_event_sink(
                        [](void* user, std::string_view name, std::string_view payload) noexcept {
                            auto* c = static_cast<vise::offline::Core*>(user);
                            if (c)
                                (void)c->emit_event(name, payload, VISE_EVENT_EMIT_DEFERRED);
                        },
                        [](void* user) noexcept -> bool {
                            auto* c = static_cast<vise::offline::Core*>(user);
                            return c != nullptr && c->event_subscription_count() > 0u;
                        },
                        ptr);
                }
                ~ActiveCoreGuard() noexcept
                {
                    g_spawn_interceptor.set_event_sink(nullptr, nullptr, nullptr);
                    g_spawn_interceptor.clear_all();
                    std::lock_guard<std::mutex> lk(g_active_core_mutex);
                    g_active_core = nullptr;
                    g_external_menu_open.store(false, std::memory_order_release);
                }
            } active_core_guard(&core);
            struct PauseMenuBridgeGuard {
                vise::offline::Core& core_ref;
                bool active = false;
                explicit PauseMenuBridgeGuard(vise::offline::Core& c) noexcept : core_ref(c)
                {
                    if (!g_game_ui.pause_ready.load(std::memory_order_acquire))
                        return;
                    const vise::offline::Core::PauseMenuBackend backend{
                        &g_game_ui,
                        [](void* user, std::string_view label, uint32_t* out_id) noexcept {
                            return vise::core::game_ui_pause_plugin_row_add(
                                *static_cast<vise::core::GameUiRuntime*>(user), label, out_id);
                        },
                        [](void* user, uint32_t row_id) noexcept {
                            return vise::core::game_ui_pause_plugin_row_remove(
                                *static_cast<vise::core::GameUiRuntime*>(user), row_id);
                        },
                        [](void* user, uint32_t row_id, bool page_active,
                           bool restore_focus) noexcept {
                            return vise::core::game_ui_pause_plugin_set_page_active(
                                *static_cast<vise::core::GameUiRuntime*>(user), row_id,
                                page_active, restore_focus);
                        },
                        [](void* user, std::string_view label, uint32_t icon_kind,
                           uint32_t icon_index, uint64_t icon_key, uint32_t* out_id) noexcept {
                            return vise::core::game_ui_pause_plugin_row_add_ex(
                                *static_cast<vise::core::GameUiRuntime*>(user), label,
                                icon_kind, icon_index, icon_key, out_id);
                        },
                    };
                    core_ref.set_pause_menu_backend(&backend);
                    vise::core::game_ui_set_pause_callbacks(
                        g_game_ui,
                        [](void* user, uint32_t row_id) noexcept -> int32_t {
                            return static_cast<vise::offline::Core*>(user)
                                           ->dispatch_pause_select_row(row_id)
                                       ? 1
                                       : 0;
                        },
                        [](void* user, uint32_t row_id, uint32_t kind, uint64_t event_rva,
                           void* router, void* event) noexcept -> int32_t {
                            vise_pause_command_v1 cmd{};
                            cmd.size = sizeof(cmd);
                            cmd.kind = kind;
                            cmd.event_rva = event_rva;
                            cmd.router = router;
                            cmd.event = event;
                            return static_cast<vise::offline::Core*>(user)
                                           ->dispatch_pause_command_row(row_id, cmd)
                                       ? 1
                                       : 0;
                        },
                        [](void* user) noexcept {
                            static_cast<vise::offline::Core*>(user)->notify_pause_menu_rebuilt();
                        },
                        &core_ref);
                    active = true;
                }
                ~PauseMenuBridgeGuard() noexcept
                {
                    if (!active)
                        return;
                    vise::core::game_ui_set_pause_callbacks(
                        g_game_ui, nullptr, nullptr, nullptr, nullptr);
                    core_ref.set_pause_menu_backend(nullptr);
                }
            } pause_menu_bridge_guard(core);
            if (native_registry.count() > 0u) {
                core.set_native_registry(&native_registry);
                log(VISE_LOG_INFO,
                    "native registry attached to core (count=" +
                        std::to_string(native_registry.count()) + ")");
            }

            const uint32_t safe_tick_hz = std::max<uint32_t>(config.tick_hz, 1u);
            const auto tick_interval =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(1.0 / static_cast<double>(safe_tick_hz)));

            vise::core::InlineHook script_hook{};
            bool using_script_thread_hook = false;
            if (matched_profile->script_tick.has_value() &&
                matched_profile->script_tick->rva < match->identity.image_size) {
                const auto& hook_cfg = *matched_profile->script_tick;
                void* target_addr = reinterpret_cast<void*>(
                    static_cast<uintptr_t>(matched_base + hook_cfg.rva));
                std::string hook_error;

                g_script_bridge.active.store(false, std::memory_order_relaxed);
                g_script_bridge.ped_spawn = &ped_spawn_state;
                g_script_bridge.object_spawn = &object_spawn_state;
                g_script_bridge.item_give = &item_give_state;
                g_script_bridge.core = &core;
                g_script_bridge.story = story_build ? &story_state : nullptr;
                g_script_bridge.text_labels = text_labels_offered ? &text_labels_state : nullptr;
                g_script_bridge.image_base = matched_base;
                g_script_bridge.image_size = match->identity.image_size;
                g_script_bridge.scheduler.reset(tick_interval);
                publish_pin_hint();
                g_script_bridge.scheduler.every_frame =
                    (config.game_tick == vise::core::GameTick::frame);
                g_script_bridge.total_ticks.store(0u, std::memory_order_relaxed);
                g_script_bridge.logged_rich_program.store(false, std::memory_order_relaxed);
                g_script_bridge.program_cache.clear();
                g_script_bridge.program_scans.fill({});
                g_script_bridge.next_program_scan_slot = 0u;
                g_script_bridge.next_program_scan_at = {};
                g_script_bridge.region_cache.fill(ScriptReadableRegionEntry{});
                g_script_bridge.region_cache_cursor = 0u;
                g_script_bridge.cached_vtbl = 0u;
                g_script_bridge.cached_get_program_fn = 0u;
                g_script_bridge.original_interp.store(nullptr, std::memory_order_release);

                g_script_bridge.context_probe.store(nullptr, std::memory_order_relaxed);
                g_script_bridge.context_probe_faulted.store(false, std::memory_order_relaxed);
                g_script_bridge.window_ticks = 0u;
                g_script_bridge.window_passed = 0u;
                g_script_bridge.window_start = {};
                g_script_bridge.reports = 0u;
                g_script_bridge.low_rate_warnings = 0u;
                // 0: game_tick = frame, no fixed rate to warn against.
                g_script_bridge.configured_tick_hz =
                    (config.game_tick == vise::core::GameTick::frame) ? 0u : config.tick_hz;
                g_script_bridge.waiting = false;
                g_script_bridge.warned_waiting = false;
                if (script_context_cfg.has_value()) {
                    const auto& probe_cfg = *script_context_cfg;
                    void* probe_addr = nullptr;
                    if (probe_cfg.rva < match->identity.image_size &&
                        probe_cfg.prologue.size() <=
                            static_cast<std::size_t>(match->identity.image_size - probe_cfg.rva)) {
                        probe_addr = reinterpret_cast<void*>(
                            static_cast<uintptr_t>(matched_base + probe_cfg.rva));
                    }
                    // A located function was matched by its code pattern instead.
                    const bool located = !probe_cfg.locate.empty();
                    if (probe_addr && (located || code_bytes_match(probe_addr, probe_cfg.prologue))) {
                        g_script_bridge.context_probe.store(probe_addr, std::memory_order_relaxed);
                        log(VISE_LOG_INFO,
                            "script ticks wait for a game script with a resource container (check at " +
                                format_hex_u64(matched_base + probe_cfg.rva) +
                                ", rva=" + format_hex_u32(probe_cfg.rva) +
                                (located ? ", found by the profile's code pattern)" : ")"));
                    } else {
                        log(VISE_LOG_WARN,
                            "script-context check skipped: the code at rva=" +
                                format_hex_u32(probe_cfg.rva) +
                                " does not match the profile; ticks run in any script context");
                    }
                }

                if (script_hook.install(target_addr,
                                        reinterpret_cast<void*>(&script_tick_detour),
                                        hook_cfg.prologue,
                                        hook_cfg.patch_len,
                                        &hook_error,
                                        &g_script_bridge.original_interp)) {
                    using_script_thread_hook = true;
                    log(VISE_LOG_INFO,
                        "script-thread inline hook installed at " +
                            format_hex_u64(matched_base + hook_cfg.rva) +
                            " (rva=" + format_hex_u32(hook_cfg.rva) +
                            ", patch_len=" + std::to_string(hook_cfg.patch_len) + ")");
                } else {
                    g_script_bridge.ped_spawn = nullptr;
                    g_script_bridge.object_spawn = nullptr;
                    g_script_bridge.item_give = nullptr;
                    g_script_bridge.core = nullptr;
                    g_script_bridge.story = nullptr;
                    g_script_bridge.text_labels = nullptr;
                    log(VISE_LOG_WARN,
                        "script-thread inline hook skipped (" + hook_error +
                            "); using worker tick loop");
                }
            }

            if (story_build) {
                story_state.install(static_cast<uintptr_t>(matched_base), native_registry,
                                    using_script_thread_hook, [](bool warn, const char* message) {
                    log_runtime_message(warn ? VISE_LOG_WARN : VISE_LOG_INFO, message);
                });
            }

            g_game_ui.map_rows_peek_only = peek_hook_ok && !using_script_thread_hook;
            vise::core::game_ui_set_map_rows_ready(
                g_game_ui, map_rows_ok && (peek_hook_ok || using_script_thread_hook), map_row_colour_ok);
            log(VISE_LOG_INFO,
                std::string("game ui map rows: ") +
                    (g_game_ui.map_rows_ready.load(std::memory_order_acquire) ? "ready"
                                                                             : "unavailable"));
            log(VISE_LOG_INFO,
                std::string("game ui surfaces: ") + g_game_ui.status_text.data());
            const vise_gameui_api_v1* game_ui_api = vise::core::make_game_ui_api(g_game_ui);

            const std::filesystem::path plugins_dir =
                root_path / utf8_to_path(config.plugins_dir);
            struct ViceHookServices {
                vise::offline::Core& core;
                const vise_gameui_api_v1* game_ui;
                const vise_anim_pose_api_v1* anim_pose;
                std::mutex& wait_mutex;
                std::condition_variable& wait_cv;
                std::atomic_bool reload_requested{false};
            } vicehook_services{core, game_ui_api, anim_pose_bridge.ready() ? &anim_pose_bridge.api_table : nullptr,
                                wait_mutex_, wait_cv_};
            wchar_t launcher_path[MAX_PATH]{};
            const DWORD launcher_length = GetModuleFileNameW(nullptr, launcher_path, MAX_PATH);
            const std::string vicehook_layer = launcher_length && launcher_length < MAX_PATH
                ? "VISE (" + path_to_utf8(std::filesystem::path(launcher_path).filename()) + ")"
                : "VISE";
            const std::string vicehook_log = path_to_utf8(root_path / L"vise.log");
            constexpr std::array<uint8_t, 13> autosave_job_check{
                0x48, 0x8B, 0x0D, 0x8D, 0x71, 0xFF, 0x04, 0xB0, 0x01, 0x83, 0x79, 0x08, 0x01};
            const bool autosave_verified = matched_profile->build == "1.0.2.1" &&
                code_bytes_match(reinterpret_cast<void*>(matched_base + 0x028BB4ECu), autosave_job_check);
            if (autosave_verified)
                g_autosave_job_slot.store(matched_base + 0x078B2680u, std::memory_order_release);
            const std::string vicehook_patterns = std::string(autosave_verified ? "1" : "0") +
                " of 7 engine patterns resolved; not found: pin, unpin, script_call, newobj, "
                "gc_heap_base, gc_heap_size" + (autosave_verified ? "" : ", autosave_job");
            vise_vh_compat_services_v1 vicehook_options{};
            vicehook_options.size = sizeof(vicehook_options);
            vicehook_options.live_game = 1;
            vicehook_options.ctx = &vicehook_services;
            vicehook_options.layer = vise::view(vicehook_layer);
            vicehook_options.log_path = vise::view(vicehook_log);
            vicehook_options.patterns = vise::view(vicehook_patterns);
            vicehook_options.native_count = [](void* ctx) -> int {
                const auto& services = *static_cast<ViceHookServices*>(ctx);
                return vise::compat::ViceHookHostAttachment::query_native_count(&services.core);
            };
            vicehook_options.wake_reload_worker = [](void* ctx) {
                auto& services = *static_cast<ViceHookServices*>(ctx);
                {
                    std::lock_guard lock(services.wait_mutex);
                    services.reload_requested.store(true, std::memory_order_relaxed);
                }
                services.wait_cv.notify_one();
            };
            vicehook_options.mission_flag = [](void* ctx) -> int {
                const auto* ui = static_cast<ViceHookServices*>(ctx)->game_ui;
                int32_t flag = 0;
                return ui && ui->mission_flag_get && ui->mission_flag_get(ui->ctx, &flag) == VISE_OK
                    ? flag : -1;
            };
            vicehook_options.hold_saves = [](void*, uint32_t ms) { return g_story_save_hold.hold(ms); };
            vicehook_options.drop_saves = [](void*, uint32_t bits) { g_story_save_hold.drop(bits); };
            vicehook_options.autosave_running = [](void*) { return autosave_running(); };
            vicehook_options.get_gameui_api = [](void*, void* out_api, uint32_t api_size) -> int {
                return vise_core_get_gameui_api(out_api, api_size);
            };
            vicehook_options.get_anim_pose_api = [](void* ctx) -> const vise_anim_pose_api_v1* {
                return static_cast<ViceHookServices*>(ctx)->anim_pose;
            };
            vicehook_options.set_flow_running = [](void*, int run) -> int {
                if (!g_script_bridge.story || g_active_script_thread == 0u || g_in_story_tick)
                    return 0;
                struct StoryTickGuard {
                    bool prev;
                    explicit StoryTickGuard() noexcept : prev(g_in_story_tick) { g_in_story_tick = true; }
                    ~StoryTickGuard() noexcept { g_in_story_tick = prev; }
                } guard;
                (void)guard;
                return g_script_bridge.story->set_running_sync(g_active_script_thread, run != 0) ? 1 : 0;
            };
            vicehook_options.native_watch_tap =
                [](void*, uint64_t id, int add, vise_vh_native_post_fn post, void* post_ctx) -> int {
                    return vh_native_watch_bind(id, add, post, post_ctx);
                };
            struct VhNativeTapGuard {
                ~VhNativeTapGuard() noexcept { vh_native_tap_shutdown(); }
            } vh_native_tap_guard;
            (void)vh_native_tap_guard;
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            vicehook_options.draw_image = [](void*, vise_str_view_t utf8_path,
                                             float x, float y, float w, float h,
                                             float r, float g, float b, float a) -> int {
                if (g_vicehook_overlay_blocked.load(std::memory_order_relaxed)) {
                    note_vicehook_overlay_draw_skipped();
                    return 0;
                }
                if (!utf8_path.data || utf8_path.len == 0u)
                    return 0;
                vise::core::Dx12ImGuiOverlay* active_overlay = nullptr;
                {
                    std::lock_guard<std::mutex> ov_lock(g_active_overlay_mutex);
                    active_overlay = g_active_dx12_overlay;
                }
                if (!active_overlay)
                    return 0;
                const auto path = utf8_to_path(std::string_view(utf8_path.data, utf8_path.len));
                return active_overlay->draw_image_file(path, x, y, w, h, r, g, b, a) ? 1 : 0;
            };
            // The bridge paints ViceHook's overlay on the CPU, the way ViceHook does, and the
            // DX12 overlay shows the picture as one full-viewport texture.
            vicehook_options.layer_update = [](void*, const uint8_t* rgba, uint32_t width,
                                               uint32_t height, uint32_t stride) -> int {
                if (g_vicehook_overlay_blocked.load(std::memory_order_relaxed)) {
                    note_vicehook_overlay_draw_skipped();
                    return 0;
                }
                std::lock_guard<std::mutex> ov_lock(g_active_overlay_mutex);
                return g_active_dx12_overlay &&
                       g_active_dx12_overlay->set_compat_layer(rgba, width, height, stride) ? 1 : 0;
            };
            vicehook_options.layer_draw = [](void*, float x, float y, float w, float h) -> int {
                if (g_vicehook_overlay_blocked.load(std::memory_order_relaxed)) {
                    note_vicehook_overlay_draw_skipped();
                    return 0;
                }
                vise::core::Dx12ImGuiOverlay* active_overlay = nullptr;
                {
                    std::lock_guard<std::mutex> ov_lock(g_active_overlay_mutex);
                    active_overlay = g_active_dx12_overlay;
                }
                return active_overlay && active_overlay->draw_compat_layer(x, y, w, h) ? 1 : 0;
            };
#endif
            vise::compat::ViceHookHostAttachment vicehook_compat(core);
            std::size_t vicehook_hud_callbacks = 0u;
            using vise::offline::detail::inspect_vicehook_binary;
            using vise::offline::detail::ViceHookBinary;
            const auto attach_vicehook = [&] {
                for (const auto& dir : {root_path, root_path / "compat", plugins_dir}) {
                    const auto candidate = dir / "ViceHook.dll";
                    const auto hud_before = core.hud_count();
                    if (inspect_vicehook_binary(candidate) == ViceHookBinary::vise_bridge &&
                        vicehook_compat.attach_from_path(candidate, &vicehook_options)) {
                        vicehook_hud_callbacks = core.hud_count() - hud_before;
                        log(VISE_LOG_INFO, "attached ViceHook compatibility bridge from '" +
                                               path_to_utf8(vicehook_compat.path()) + "'");
                        return true;
                    }
                }
                return false;
            };
            const bool external_loaded = vise::compat::is_external_vicehook_loaded_in_process();
            const bool external_on_disk =
                inspect_vicehook_binary(root_path / "mods" / "ViceHook.dll") == ViceHookBinary::external;
            const bool defer_vicehook = external_loaded || external_on_disk;
            if (external_loaded) {
                log(VISE_LOG_INFO, "external ViceHook.dll already loaded; skipping VISE bridge preload");
            } else if (external_on_disk) {
                log(VISE_LOG_INFO, "external mods/ViceHook.dll detected; deferring VISE bridge preload");
            } else {
                (void)attach_vicehook();
            }
            vise::offline::PluginManager manager(core, {
                .watch = config.enable_plugin_watch,
                .extension = u8".asi",
                .dispatch_mutex = &g_core_dispatch_mutex,
                .prepare_load = [&](const auto& target, const auto& source) {
                    if (!defer_vicehook || vicehook_compat.attached() ||
                        !vise::offline::detail::imports_vicehook(target, source)) {
                        return true;
                    }
                    std::lock_guard<std::mutex> lock(g_core_dispatch_mutex);
                    if (vise::compat::is_external_vicehook_loaded_in_process()) {
                        log(VISE_LOG_WARN, "external ViceHook.dll already owns the DLL basename; "
                                           "VISE bridge unavailable for '" + path_to_utf8(source) + "'");
                        return false;
                    }
                    return attach_vicehook();
                },
                .record_load = [&](const auto& result) {
                    if (const auto record = vicehook_compat.control().record_plugin) {
                        const uint32_t error = result.status == VISE_OK ? 0u :
                            result.os_error ? result.os_error : ERROR_BAD_EXE_FORMAT;
                        record(vise::view(result.plugin_name), error);
                    }
                },
                .vicehook_on_load = [&](auto entry) {
                    if (const auto invoke = vicehook_compat.control().on_load)
                        invoke(entry);
                },
                .vicehook_before_unload = [&](void* module) {
                    if (const auto unload = vicehook_compat.control().before_unload)
                        unload(module);
                },
            });

            std::error_code plugins_ec;
            if (!std::filesystem::is_directory(plugins_dir, plugins_ec) || plugins_ec) {
                log(VISE_LOG_WARN,
                    "plugins directory unavailable: '" + path_to_utf8(plugins_dir) + "'");
            }

            const std::filesystem::path packages_dir =
                vise::mod_package::packages_root_for_scripts(root_path, config.scripts_dir);
            const auto package_scan = vise::mod_package::scan_packages(packages_dir);
            if (!package_scan.root_error.empty())
                log(VISE_LOG_WARN, package_scan.root_error);
            for (const auto& link : package_scan.skipped_links) {
                log(VISE_LOG_WARN,
                    "package path skipped (symbolic link or reparse point): '" +
                        path_to_utf8(link) + "'");
            }
            for (const auto& invalid : package_scan.invalid) {
                log(VISE_LOG_WARN, "package '" + invalid.id + "' skipped: " + invalid.error);
            }
            if (!package_scan.active.empty() || !package_scan.disabled.empty() ||
                !package_scan.invalid.empty()) {
                log(VISE_LOG_INFO,
                    "package scan: active=" + std::to_string(package_scan.active.size()) +
                        ", disabled=" + std::to_string(package_scan.disabled.size()) +
                        ", invalid=" + std::to_string(package_scan.invalid.size()));
            }

            // A package is the explicit record for its native files, so it
            // wins over a flat plugins/<name> copy of the same filename.
            std::vector<vise::offline::PluginManager::ExcludedPlugin> package_exclusions;
            for (const auto& declared :
                 vise::mod_package::declared_package_plugins(package_scan)) {
                const auto exists = std::find_if(
                    package_exclusions.begin(), package_exclusions.end(),
                    [&declared](const vise::offline::PluginManager::ExcludedPlugin& item) {
                        return vise::mod_package::same_plugin_filename(item.filename,
                                                                       declared.filename);
                    });
                if (exists == package_exclusions.end()) {
                    package_exclusions.push_back(
                        {declared.filename,
                         "package '" + declared.package_id + "' provides this plugin"});
                }
            }

            const auto report = manager.load_directory(plugins_dir, package_exclusions);
            StartupRetirement startup_retirement;
            const bool coordinator_1021 = matched_profile->build == "1.0.2.1" &&
                                          match->identity.image_size == 184995840u &&
                                          match->identity.coff_timestamp == 0x6AF783D4u;
            startup_participation.prepare(
                manager, coordinator_1021 ? static_cast<std::uintptr_t>(matched_base) : 0u);
            for (const auto& plugin_name : manager.loaded_names()) {
                log(VISE_LOG_INFO, "loaded plugin '" + plugin_name + "'");
            }
            for (const auto& plain_name : report.plain) {
                log(VISE_LOG_INFO,
                    "loaded plain ASI '" + plain_name +
                        "' (no vise_plugin_init, so VISE keeps it loaded but does not call it)");
            }
            for (const auto& failure : report.failures) {
                log(VISE_LOG_ERROR, failure.message);
            }
            for (const auto& excluded : report.excluded) {
                log(VISE_LOG_INFO,
                    "flat plugin '" + excluded.filename + "' not loaded: " + excluded.reason);
            }
            log(VISE_LOG_INFO,
                "plugin directory load complete: loaded=" + std::to_string(report.loaded) +
                    ", failed=" + std::to_string(report.failures.size()) +
                    ", plain=" + std::to_string(report.plain.size()));

            const auto package_report = manager.load_package_plugins(package_scan, root_path);
            for (const auto& plugin_name : package_report.plain) {
                log(VISE_LOG_INFO,
                    "loaded plain package plugin '" + plugin_name +
                        "' (no vise_plugin_init, so VISE keeps it loaded but does not call it)");
            }
            for (const auto& rejected : package_report.rejected) {
                log(VISE_LOG_WARN, rejected.message);
            }
            for (const auto& failure : package_report.failures) {
                log(VISE_LOG_ERROR, failure.message);
            }
            if (!package_scan.active.empty()) {
                log(VISE_LOG_INFO,
                    "package plugin load complete: loaded=" +
                        std::to_string(package_report.loaded) + ", failed=" +
                        std::to_string(package_report.failures.size()) + ", plain=" +
                        std::to_string(package_report.plain.size()) + ", packages=" +
                        std::to_string(package_scan.active.size()));
            }

            const auto luau_set_gameui_bridge =
                manager.find_loaded_symbol<vise_luau_set_gameui_bridge_fn>(
                    "vise_luau_set_gameui_bridge", "vise-luau.asi");
            bool luau_gameui_bound = false;
            if (luau_set_gameui_bridge != nullptr) {
                const vise_status_t bound = luau_set_gameui_bridge(game_ui_api);
                if (bound == VISE_OK) {
                    luau_gameui_bound = true;
                    log(VISE_LOG_INFO,
                        std::string("Luau game UI bridge bound (available=") +
                            (g_game_ui.api.available != 0u ? "yes" : "no") + ")");
                } else {
                    log(VISE_LOG_WARN,
                        std::string("Luau game UI bridge refused (status=") +
                            vise_status_name(bound) + ")");
                }
            }

            const auto luau_set_spawn_bridge =
                manager.find_loaded_symbol<vise_luau_set_spawn_bridge_fn>(
                    "vise_luau_set_spawn_bridge", "vise-luau.asi");
            bool luau_spawn_bound = false;
            if (luau_set_spawn_bridge != nullptr) {
                const vise_status_t bound = luau_set_spawn_bridge(g_spawn_interceptor.api());
                if (bound == VISE_OK) {
                    luau_spawn_bound = true;
                    log(VISE_LOG_INFO, "Luau spawn interception bridge bound");
                } else {
                    log(VISE_LOG_WARN,
                        std::string("Luau spawn interception bridge refused (status=") +
                            vise_status_name(bound) + ")");
                }
            }

            const auto luau_set_anim_pose_bridge =
                manager.find_loaded_symbol<vise_luau_set_anim_pose_bridge_fn>(
                    "vise_luau_set_anim_pose_bridge", "vise-luau.asi");
            bool luau_anim_pose_bound = false;
            if (luau_set_anim_pose_bridge != nullptr) {
                const vise_status_t bound = luau_set_anim_pose_bridge(anim_pose_bridge.api());
                if (bound == VISE_OK) {
                    luau_anim_pose_bound = true;
                    log(VISE_LOG_INFO,
                        std::string("Luau anim pose FK bridge bound (ready=") +
                            (anim_pose_bridge.ready() ? "yes" : "no") + ")");
                } else {
                    log(VISE_LOG_WARN,
                        std::string("Luau anim pose FK bridge refused (status=") +
                            vise_status_name(bound) + ")");
                }
            }

            const auto luau_set_shop_bridge =
                manager.find_loaded_symbol<vise_luau_set_shop_bridge_fn>(
                    "vise_luau_set_shop_bridge", "vise-luau.asi");
            bool luau_shop_bound = false;
            if (luau_set_shop_bridge != nullptr) {
                const vise_status_t bound = luau_set_shop_bridge(shop_catalog_bridge.api());
                if (bound == VISE_OK) {
                    luau_shop_bound = true;
                    log(VISE_LOG_INFO,
                        std::string("Luau shop catalog bridge bound (ready=") +
                            (shop_catalog_bridge.ready() ? "yes" : "no") + ")");
                } else {
                    log(VISE_LOG_WARN,
                        std::string("Luau shop catalog bridge refused (status=") +
                            vise_status_name(bound) + ")");
                }
            }

            const auto luau_set_item_catalog_bridge =
                manager.find_loaded_symbol<vise_luau_set_item_catalog_bridge_fn>(
                    "vise_luau_set_item_catalog_bridge", "vise-luau.asi");
            bool luau_item_bound = false;
            if (luau_set_item_catalog_bridge != nullptr) {
                const vise_status_t bound = luau_set_item_catalog_bridge(item_catalog_bridge.api());
                if (bound == VISE_OK) {
                    luau_item_bound = true;
                    const auto* item_api = item_catalog_bridge.api();
                    const bool item_ready = item_api->is_available &&
                                             item_api->is_available(item_api->ctx) != 0;
                    log(VISE_LOG_INFO,
                        std::string("Luau item catalog bridge bound (ready=") +
                            (item_ready ? "yes" : "no") + ")");
                } else {
                    log(VISE_LOG_WARN,
                        std::string("Luau item catalog bridge refused (status=") +
                            vise_status_name(bound) + ")");
                }
            }

            std::filesystem::path scripts_dir =
                root_path / utf8_to_path(config.scripts_dir);
            if (!scripts_dir.is_absolute()) {
                std::error_code abs_ec;
                const auto abs_scripts = std::filesystem::absolute(scripts_dir, abs_ec);
                if (!abs_ec && !abs_scripts.empty())
                    scripts_dir = abs_scripts;
            }

            if (config.enable_luau_watch) {
                const auto watch_dir =
                    manager.find_loaded_symbol<vise_luau_watch_directory_fn>(
                        "vise_luau_watch_directory", "vise-luau.asi");
                if (watch_dir != nullptr) {
                    std::error_code scripts_ec;
                    std::error_code packages_ec;
                    const bool scripts_ready =
                        std::filesystem::is_directory(scripts_dir, scripts_ec) && !scripts_ec;
                    // A package-only install may omit the flat scripts folder when
                    // its sibling package root exists.
                    const bool packages_ready =
                        std::filesystem::is_directory(packages_dir, packages_ec) && !packages_ec;
                    if (scripts_ready || packages_ready) {
                        const std::string utf8_scripts_dir = path_to_utf8(scripts_dir);
                        const vise_status_t watch_status = watch_dir(vise::view(utf8_scripts_dir));
                        if (watch_status == VISE_OK) {
                            g_luau_watch_active.store(1u, std::memory_order_relaxed);
                            log(VISE_LOG_INFO,
                                "luau directory watch active: '" + utf8_scripts_dir + "'");
                        } else {
                            log(VISE_LOG_WARN,
                                "vise_luau_watch_directory failed for '" + utf8_scripts_dir +
                                    "' (status=" + std::string(vise_status_name(watch_status)) +
                                    ")");
                        }
                    } else {
                        log(VISE_LOG_INFO,
                            "luau directory watch skipped; directory unavailable: '" +
                                path_to_utf8(scripts_dir) + "'");
                    }
                }
            }

            const auto publish_plugin_counts = [](vise::offline::PluginManager::Counts counts) {
                g_loaded_plugins.store(static_cast<uint32_t>(counts.loaded), std::memory_order_relaxed);
                g_failed_plugins.store(static_cast<uint32_t>(counts.failed), std::memory_order_relaxed);
                g_reloadable_plugins.store(static_cast<uint32_t>(counts.reloadable),
                                           std::memory_order_relaxed);
            };
            publish_plugin_counts(manager.counts());
            g_matched_image_base.store(matched_base, std::memory_order_relaxed);
            reset_runtime_tick_count();
            g_state.store(VISE_CORE_ACTIVE, std::memory_order_release);

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            vise::core::Dx12ImGuiOverlay overlay{};
            vise_luau_set_ui_bridge_fn luau_set_ui_bridge = nullptr;
            vise_luau_ui_bridge_v1 luau_ui_bridge{};
            bool luau_ui_bound = false;
            struct OverlayTeardown {
                vise::core::Dx12ImGuiOverlay& overlay;
                vise_luau_set_ui_bridge_fn& set_ui_bridge;
                bool& ui_bound;

                ~OverlayTeardown() { reset(); }

                void reset() {
                    if (overlay.installed()) {
                        {
                            std::lock_guard<std::mutex> lock(g_active_overlay_mutex);
                            g_active_dx12_overlay = nullptr;
                        }
                        overlay.uninstall();
                    }
                    if (ui_bound) {
                        (void)set_ui_bridge(nullptr);
                        ui_bound = false;
                    }
                }
            } overlay_teardown{overlay, luau_set_ui_bridge, luau_ui_bound};
            std::jthread overlay_install;
            if (config.enable_overlay) {
                luau_set_ui_bridge = manager.find_loaded_symbol<vise_luau_set_ui_bridge_fn>(
                    "vise_luau_set_ui_bridge", "vise-luau.asi");
                const auto luau_dispatch_ui =
                    manager.find_loaded_symbol<vise_luau_dispatch_ui_fn>(
                        "vise_luau_dispatch_ui", "vise-luau.asi");

                const bool vise_menu_loaded =
                    manager.find_loaded_symbol<const void*>("vise_menu_get_ext_v1", "vise-menu.asi") != nullptr;
                const auto menu_install_pending =
                    manager.find_loaded_symbol<bool (VISE_CALL*)() noexcept>(
                        "vise_menu_dx12_install_pending", "vise-menu.asi");

                vise::core::Dx12ImGuiOverlay::Config overlay_cfg{};
                overlay_cfg.prefer_warp = false;
                overlay_cfg.enable_insert_toggle = !vise_menu_loaded;
                overlay_cfg.enable_f2_toggle = false;
                overlay_cfg.use_default_window = false;
                overlay_cfg.frame_gen_compat = config.frame_gen_compat;
                overlay_cfg.in_process_overlay_required =
                    vise::core::frame_gen_overlay_required(manager.has_vicehook_plugins(),
                        core.hud_count(), vicehook_hud_callbacks, core.ui_count());
                if (overlay_cfg.frame_gen_compat == vise::core::FrameGenCompatMode::automatic &&
                    overlay_cfg.in_process_overlay_required &&
                    vise::core::frame_gen_stack_detected(
                        vise::core::query_frame_gen_signals(overlay_cfg.frame_gen_compat))) {
                    log(VISE_LOG_INFO,
                        "Frame generation stack detected while in-process overlay consumers are active; "
                        "keeping DX12 overlay enabled (set frame_gen_compat = safe in vise.ini to "
                        "prioritize DLSS/FSR Frame Generation over in-process ViceHook overlays)");
                }
                overlay.set_render_fn([&core]() {
                    std::unique_lock<std::mutex> core_lock(g_core_dispatch_mutex, std::try_to_lock);
                    if (core_lock.owns_lock()) {
                        (void)core.dispatch_ui();
                    }
                });
                // The asset roots serve every caller of the UI draw bridge: vise-luau.asi
                // and native plugins that take it from vise_core_get_ui_bridge. The flat
                // scripts folder stays first; package assets resolve under packages/.
                overlay.set_asset_roots(
                    {scripts_dir,
                     vise::mod_package::packages_root_for_scripts(root_path,
                                                                  config.scripts_dir)});
                g_game_ui.overlay_game_atlas_store = &vise::core::store_installed_game_atlas;
                if (luau_set_ui_bridge != nullptr && luau_dispatch_ui != nullptr) {
                    const auto imgui_bridge = vise::core::make_imgui_ui_draw_bridge();
                    luau_ui_bridge.size = sizeof(vise_luau_ui_bridge_v1);
                    luau_ui_bridge.ctx = imgui_bridge.ctx;
                    luau_ui_bridge.begin_window = imgui_bridge.begin_window;
                    luau_ui_bridge.end_window = imgui_bridge.end_window;
                    luau_ui_bridge.text = imgui_bridge.text;
                    luau_ui_bridge.button = imgui_bridge.button;
                    luau_ui_bridge.checkbox = imgui_bridge.checkbox;
                    luau_ui_bridge.slider_float = imgui_bridge.slider_float;
                    luau_ui_bridge.slider_int = imgui_bridge.slider_int;
                    luau_ui_bridge.separator = imgui_bridge.separator;
                    luau_ui_bridge.same_line = imgui_bridge.same_line;
                    luau_ui_bridge.push_color = imgui_bridge.push_style_color;
                    luau_ui_bridge.pop_color = imgui_bridge.pop_style_color;
                    luau_ui_bridge.draw_rect = imgui_bridge.draw_rect;
                    luau_ui_bridge.draw_text = imgui_bridge.draw_text;
                    luau_ui_bridge.draw_line = imgui_bridge.draw_line;
                    luau_ui_bridge.draw_image = imgui_bridge.draw_image;
                    luau_ui_bridge.load_font = imgui_bridge.load_font;
                    luau_ui_bridge.push_font = imgui_bridge.push_font;
                    luau_ui_bridge.pop_font = imgui_bridge.pop_font;
                    luau_ui_bridge.measure_text = imgui_bridge.measure_text;
                    luau_ui_bridge.draw_text_ex = imgui_bridge.draw_text_ex;
                    luau_ui_bridge.create_canvas = imgui_bridge.create_canvas;
                    luau_ui_bridge.update_canvas = imgui_bridge.update_canvas;
                    luau_ui_bridge.draw_canvas = imgui_bridge.draw_canvas;
                    luau_ui_bridge.destroy_canvas = imgui_bridge.destroy_canvas;
                    luau_ui_bridge.get_viewport_size = imgui_bridge.get_viewport_size;
                    luau_ui_bridge.push_clip_rect = imgui_bridge.push_clip_rect;
                    luau_ui_bridge.pop_clip_rect = imgui_bridge.pop_clip_rect;
                    luau_ui_bridge.draw_rect_outline = imgui_bridge.draw_rect_outline;
                    luau_ui_bridge.draw_game_atlas = imgui_bridge.draw_game_atlas;
                    if (luau_set_ui_bridge(&luau_ui_bridge) == VISE_OK) {
                        luau_ui_bound = true;
                        log(VISE_LOG_INFO, "Luau custom UI/HUD bridge bound to DX12 ImGui overlay");
                    }
                }
                overlay.set_hud_fn([&overlay, &core, luau_ui_bound, luau_dispatch_ui]() {
                    if (luau_ui_bound && luau_dispatch_ui != nullptr)
                        (void)luau_dispatch_ui(overlay.visible() ? 1 : 0);
                    if (core.hud_count() > 0u) {
                        const auto draw_api = vise::core::make_public_overlay_draw_api(&overlay);
                        vise::offline::Core::HudCallbackScope scope{};
                        scope.context = &overlay;
                        scope.save = [](void* ctx) noexcept -> uint64_t {
                            const auto saved =
                                static_cast<vise::core::Dx12ImGuiOverlay*>(ctx)->clip_depth();
                            return static_cast<uint64_t>(saved.stack_depth);
                        };
                        scope.restore = [](void* ctx, uint64_t packed) noexcept {
                            vise::core::Dx12ImGuiOverlay::ClipDepth saved{};
                            saved.stack_depth = static_cast<std::size_t>(packed);
                            static_cast<vise::core::Dx12ImGuiOverlay*>(ctx)->restore_clip_depth(saved);
                        };
                        (void)core.dispatch_hud(&draw_api, &scope);
                    }
                });
                overlay.set_key_fn([&core](uint32_t vk, bool down, uint32_t mods) {
                    if (core.key_count() > 0u)
                        (void)core.dispatch_key(vk, down, mods);
                }, [&vicehook_compat](uint32_t vk) {
                    const auto blocked = vicehook_compat.control().key_blocked;
                    return blocked && blocked(vk);
                });
                if (config.overlay_defer_until_ready) {
                    log(VISE_LOG_INFO,
                        "DX12 overlay probe deferred until the first script tick plus " +
                            std::to_string(config.overlay_init_delay_ms) +
                            " ms (avoids the NVIDIA boot shader-compile deadlock)");
                } else {
                    log(VISE_LOG_WARN,
                        "overlay_defer_until_ready=false: DX12 probe may run during boot shader compilation");
                }
                try {
                    const auto install = [&, overlay_cfg, vise_menu_loaded, menu_install_pending](
                                             std::stop_token stop) {
                        try {
                            bool logged_transient = false;
                            while (!stop.stop_requested()) {
                                // Menu hooks first so the core can come off the chain before plugin shutdown.
                                // Boot settle is required: D3D12Core + a visible window is true while
                                // VODKA is still compiling boot pipelines (frame 3, no script tick).
                                if (!vise::core::wait_for_dx12_overlay_ready(
                                        stop, menu_install_pending, &overlay_boot_settled))
                                    return;

                                const HRESULT overlay_hr = overlay.install_auto_hook(overlay_cfg);
                                if (SUCCEEDED(overlay_hr)) {
                                    if (overlay.wrapper_detected())
                                        log(VISE_LOG_WARN,
                                            "DX12 wrapper detected: probe entry points differ. "
                                            "Using verified live slots. Private vtables may limit overlay coverage.");
                                    {
                                        std::lock_guard<std::mutex> lock(g_active_overlay_mutex);
                                        g_active_dx12_overlay = &overlay;
                                    }
                                    log(VISE_LOG_INFO,
                                        vise_menu_loaded
                                            ? "DX12 ImGui overlay installed (Insert toggle yielded to vise-menu.asi)"
                                            : "DX12 ImGui overlay installed (toggle: Insert)");
                                    return;
                                }

                                const auto hr_bits = static_cast<uint32_t>(overlay_hr);
                                if (vise::core::is_frame_gen_safe_skip(hr_bits)) {
                                    // The in-process DX12 hook stays off. vise-menu.asi
                                    // keeps drawing on its external D3D11 overlay.
                                    overlay_teardown.reset();
                                    log(VISE_LOG_INFO, vise::core::frame_gen_safe_skip_message());
                                    return;
                                }
                                if (vise::core::overlay_device_failure_is_transient(hr_bits)) {
                                    if (!logged_transient) {
                                        logged_transient = true;
                                        log(VISE_LOG_WARN,
                                            "DX12 overlay probe hit a transient device error (hr=" +
                                                format_hex_u32(hr_bits) +
                                                "); retrying after the game is ticking");
                                    }
                                    uint32_t slept = 0u;
                                    while (slept < vise::core::overlay_probe_retry_ms &&
                                           !stop.stop_requested()) {
                                        const uint32_t remain =
                                            vise::core::overlay_probe_retry_ms - slept;
                                        const uint32_t slice = remain < 50u ? remain : 50u;
                                        Sleep(static_cast<DWORD>(slice));
                                        slept += slice;
                                    }
                                    continue;
                                }

                                overlay_teardown.reset();
                                log(VISE_LOG_WARN,
                                    "DX12 ImGui overlay installation failed (hr=" +
                                        format_hex_u32(hr_bits) +
                                        "); continuing without overlay");
                                return;
                            }
                        } catch (...) {
                            overlay_teardown.reset();
                            log(VISE_LOG_WARN, "DX12 ImGui overlay installation failed");
                        }
                    };
                    std::lock_guard<std::mutex> wait_lock(wait_mutex_);
                    if (!stop_requested_) {
                        overlay_install = std::jthread(install);
                        overlay_stop_ = overlay_install.get_stop_source();
                    }
                } catch (...) {
                    overlay_teardown.reset();
                    log(VISE_LOG_WARN, "failed to spawn DX12 ImGui overlay installer");
                }
            } else {
                log(VISE_LOG_INFO, "DX12 ImGui overlay disabled by config (enable_overlay=false)");
            }
#endif

            // Stop DevBridge BEFORE overlay, script bridge, core, or plugin manager unwind.
            {
                const auto luau_dev_list =
                    manager.find_loaded_symbol<vise_luau_dev_list_scripts_fn>(
                        "vise_luau_dev_list_scripts", "vise-luau.asi");
                const auto luau_dev_reload =
                    manager.find_loaded_symbol<vise_luau_dev_reload_fn>(
                        "vise_luau_dev_reload", "vise-luau.asi");
                const auto luau_dev_eval =
                    manager.find_loaded_symbol<vise_luau_dev_eval_fn>(
                        "vise_luau_dev_eval", "vise-luau.asi");
                const auto menu_dev_state =
                    manager.find_loaded_symbol<vise_menu_dev_state_fn>(
                        "vise_menu_dev_state", "vise-menu.asi");
                std::lock_guard<std::mutex> lock(dev_bridge_state.mutex);
                dev_bridge_state.build = matched_profile->build;
                dev_bridge_state.core = &core;
                dev_bridge_state.manager = &manager;
                dev_bridge_state.luau_list_scripts = luau_dev_list;
                dev_bridge_state.luau_reload = luau_dev_reload;
                dev_bridge_state.luau_eval = luau_dev_eval;
                dev_bridge_state.menu_state = menu_dev_state;
            }
            struct DevBridgeSessionGuard {
                DevBridgeStopGuard& outer;
                ~DevBridgeSessionGuard() { outer.reset(); }
            } dev_bridge_session_guard{dev_bridge_outer_guard};

            // Stop dispatch before the plugin manager unwinds on an exception.
            struct ScriptBridgeTeardown {
                ~ScriptBridgeTeardown() { clear_script_bridge(); }
            } script_bridge_teardown;
            if (using_script_thread_hook)
                g_script_bridge.active.store(true, std::memory_order_release);

            // Read-only watches on game natives the profile names. Each state
            // is immortal once its hook went live: a game thread may still be
            // inside the detour after uninstall.
            std::vector<NativeWatchState*> native_watches;
            // Reserved first, so recording a live watch never allocates; the
            // guard removes them if the worker leaves by an exception.
            native_watches.reserve(matched_profile->native_watch.size());
            NativeWatchRemoval native_watch_removal{native_watches};
            for (const auto& entry : matched_profile->native_watch) {
                const std::string where = entry.name + " (rva=" + format_hex_u32(entry.rva) + ")";
                if (entry.rva >= match->identity.image_size ||
                    entry.prologue.size() >
                        static_cast<std::size_t>(match->identity.image_size - entry.rva)) {
                    log(VISE_LOG_WARN, "native watch skipped: " + where + " is outside the image");
                    continue;
                }
                void* watch_target =
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + entry.rva));
                if (!code_bytes_match(watch_target, entry.prologue)) {
                    log(VISE_LOG_WARN, "native watch skipped: the code of " + where +
                                           " does not match the profile");
                    continue;
                }
                auto* state = new NativeWatchState();
                state->name = entry.name;
                state->image_base = matched_base;
                state->image_size = match->identity.image_size;
                std::string watch_error;
                if (!state->hook.install(watch_target,
                                         reinterpret_cast<void*>(&native_watch_detour),
                                         state,
                                         entry.prologue,
                                         entry.move_len,
                                         &watch_error,
                                         &state->original)) {
                    log(VISE_LOG_WARN,
                        "native watch skipped: " + where + " (" + watch_error + ")");
                    delete state; // never went live, so nothing can reach it
                    continue;
                }
                native_watches.push_back(state);
            }
            if (!matched_profile->native_watch.empty()) {
                log(VISE_LOG_INFO,
                    "native watch: " + std::to_string(native_watches.size()) + " of " +
                        std::to_string(matched_profile->native_watch.size()) +
                        " natives hooked (read-only logging, up to " +
                        std::to_string(kNativeWatchMaxDumps) + " calls each)");
            }

#if VISE_NEAR_HOOK_WIN64
            if (vicehook_compat.attached() && using_script_thread_hook &&
                g_script_trace.site == reinterpret_cast<uint8_t*>(matched_base + ScriptTraceHook::site_rva)) {
                const auto op = matched_base + 0x03E8EB30u;
                const auto autosave = matched_base + 0x04461180u;
                const bool has_op = traced_hash(reinterpret_cast<void*>(op)) ==
                    vise::natives::MISC::_PLM_QUEUE_SAVEGAME_OPERATION;
                const bool has_autosave = traced_hash(reinterpret_cast<void*>(autosave)) ==
                    vise::natives::MISC::_REQUEST_SCRIPT_SAVE;
                g_story_save_operation.store(has_op ? op : 0, std::memory_order_relaxed);
                g_story_autosave.store(has_autosave ? autosave : 0, std::memory_order_relaxed);
                const uint32_t supported = (has_op ? 3u : 0u) | (has_autosave ? 4u : 0u);
                if (supported && g_script_trace.toggle(true))
                    g_story_save_hold.enable(supported);
            }
#endif
            auto total_ticks = vise::offline::run_plugin_worker(
                manager, {wait_mutex_, wait_cv_, stop_requested_, plugin_reload_requests_,
                          &vicehook_services.reload_requested},
                config.enable_plugin_watch, !using_script_thread_hook, tick_interval,
                [&core](double dt_seconds, uint64_t ticks) {
                    std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                    (void)core.dispatch(dt_seconds);
                    note_perf_hitch(core);
                    publish_runtime_tick_count(ticks);
                },
                publish_plugin_counts, [&] {
                    const auto& control = vicehook_compat.control();
                    if (control.take_reload && control.take_reload()) {
                        try {
                            manager.reload_vicehook();
                        } catch (...) {
                            log(VISE_LOG_ERROR, "ViceHook plugin reload failed");
                        }
                        control.finish_reload();
                    }
                });
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            if (overlay_install.joinable()) {
                overlay_install.request_stop();
                overlay_install.join();
            }
#endif
            if (dev_bridge.running()) {
                dev_bridge_outer_guard.reset();
                log(VISE_LOG_INFO, "DevBridge HTTP server stopped");
            } else {
                dev_bridge_outer_guard.reset();
            }
            if (!vise::core::game_ui_restore_map_strip(g_game_ui, std::chrono::milliseconds(500)))
                log(VISE_LOG_WARN, "game ui: timed out restoring the stock map strip");
            if (using_script_thread_hook) {
                ped_spawn_state.stopping.store(true, std::memory_order_release);
                object_spawn_state.stopping.store(true, std::memory_order_release);
                item_give_state.stopping.store(true, std::memory_order_release);
            }
            if ((using_script_thread_hook || g_game_ui.map_rows_peek_only) &&
                !vise::core::game_ui_release_on_game_thread(g_game_ui, std::chrono::milliseconds(500)))
                log(VISE_LOG_WARN, "game ui: texture set and map row picture cleanup incomplete");
            if (using_script_thread_hook) {
                // Only a live script thread may drop completed task handles.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                while ((ped_spawn_state.pending.load(std::memory_order_acquire) ||
                        object_spawn_state.pending.load(std::memory_order_acquire) ||
                        item_give_state.pending.load(std::memory_order_acquire)) &&
                       std::chrono::steady_clock::now() < deadline)
                    Sleep(5);
                if (ped_spawn_state.pending.load(std::memory_order_acquire))
                    log(VISE_LOG_WARN, "ped spawn: still waiting for task completion at shutdown");
                if (object_spawn_state.pending.load(std::memory_order_acquire))
                    log(VISE_LOG_WARN, "object spawn: still waiting for task completion at shutdown");
                if (item_give_state.pending.load(std::memory_order_acquire))
                    log(VISE_LOG_WARN, "item give: still waiting for task completion at shutdown");
                // active is cleared inside clear_script_bridge. Pointers stay until
                // in_dispatch is 0 and dispatch_lock is free; a timeout parks there
                // instead of freeing Core under a live detour.
                clear_script_bridge();
                (void)script_hook.uninstall();
                // original_interp stays: a thread already in the detour still calls it.
                total_ticks = g_script_bridge.total_ticks.load(std::memory_order_relaxed);
                log(VISE_LOG_INFO, "script-thread inline hook uninstalled");
            }

            remove_native_watches(native_watches);
            if (timecycle_hook_state != nullptr && timecycle_hook_state->hook.installed()) {
                const bool removed = timecycle_hook_state->hook.uninstall();
                log(removed ? VISE_LOG_INFO : VISE_LOG_WARN,
                    std::string("timecycle update hook ") +
                        (removed ? "removed" : "could not be removed") + "; overrides were written in " +
                        std::to_string(timecycle_hook_state->native.frames.load(
                            std::memory_order_relaxed)) +
                        " frames");
            }

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            const bool overlay_installed = overlay.installed();
            overlay_teardown.reset();
            if (overlay_installed)
                log(VISE_LOG_INFO, "DX12 ImGui overlay uninstalled");
#endif
            if (luau_anim_pose_bound && luau_set_anim_pose_bridge != nullptr) {
                (void)luau_set_anim_pose_bridge(nullptr);
                luau_anim_pose_bound = false;
            }
            if (luau_item_bound && luau_set_item_catalog_bridge != nullptr) {
                (void)luau_set_item_catalog_bridge(nullptr);
                luau_item_bound = false;
            }
            item_catalog_bridge.shutdown();
            if (luau_shop_bound && luau_set_shop_bridge != nullptr) {
                (void)luau_set_shop_bridge(nullptr);
                luau_shop_bound = false;
            }
            shop_catalog_bridge.shutdown();
            if (luau_spawn_bound && luau_set_spawn_bridge != nullptr) {
                (void)luau_set_spawn_bridge(nullptr);
                luau_spawn_bound = false;
            }
            if (luau_gameui_bound && luau_set_gameui_bridge != nullptr) {
                (void)luau_set_gameui_bridge(nullptr);
                luau_gameui_bound = false;
            }
            // Unpublish first so any remaining patch uses the title's code.
            const bool map_rows_drained = vise::core::game_ui_map_rows_stop();
            const bool mr_colour =
                !map_row_colour_hook.installed() || map_row_colour_hook.uninstall();
            const bool mr_invoke =
                !map_row_invoke_hook.installed() || map_row_invoke_hook.uninstall();
            const bool mr_deliver =
                !map_row_event_deliver_hook.installed() || map_row_event_deliver_hook.uninstall();
            const bool mr_regtype =
                !map_row_register_type_hook.installed() || map_row_register_type_hook.uninstall();
            const bool mr_push = !map_row_push_hook.installed() || map_row_push_hook.uninstall();
            const bool mr_record =
                !map_row_record_search_hook.installed() || map_row_record_search_hook.uninstall();
            const bool mr_second =
                !map_row_second_search_hook.installed() || map_row_second_search_hook.uninstall();
            const bool mr_first2 = !map_row_first_search_hooks[2].installed() ||
                                   map_row_first_search_hooks[2].uninstall();
            const bool mr_first1 = !map_row_first_search_hooks[1].installed() ||
                                   map_row_first_search_hooks[1].uninstall();
            const bool mr_first0 = !map_row_first_search_hooks[0].installed() ||
                                   map_row_first_search_hooks[0].uninstall();
            const bool mr_cat1 =
                !map_cat_test_hooks[1].installed() || map_cat_test_hooks[1].uninstall();
            const bool mr_cat0 =
                !map_cat_test_hooks[0].installed() || map_cat_test_hooks[0].uninstall();
            const bool mr_setter =
                !map_cat_setter_hook.installed() || map_cat_setter_hook.uninstall();
            const bool map_rows_removed = mr_colour && mr_invoke && mr_deliver && mr_regtype &&
                                          mr_push && mr_record && mr_second && mr_first2 &&
                                          mr_first1 && mr_first0 && mr_cat1 && mr_cat0 && mr_setter;
            if (!map_rows_drained || !map_rows_removed)
                log(VISE_LOG_WARN,
                    std::string("game ui: map row ") +
                        (map_rows_removed ? "detour call still running" : "hooks left in place") +
                        "; vise_core stays loaded until the game exits");
            const bool map_drained = vise::core::game_ui_map_stop();
            const bool sprites_drained = vise::core::game_ui_map_sprites_stop();
            const bool test_removed =
                !map_style_test_hook.installed() || map_style_test_hook.uninstall();
            const bool search_removed = !map_search_hook.installed() || map_search_hook.uninstall();
            const bool size_removed =
                !map_sprite_set_hook.installed() || map_sprite_set_hook.uninstall();
            const bool sprite_removed =
                !map_sprite_lookup_hook.installed() || map_sprite_lookup_hook.uninstall();
            const bool map_removed =
                test_removed && search_removed && size_removed && sprite_removed;
            if (!map_drained || !sprites_drained || !map_removed)
                log(VISE_LOG_WARN,
                    std::string("game ui: map ") +
                        (map_removed ? "detour call still running" : "hooks left in place") +
                        "; vise_core stays loaded until the game exits");
            vise::core::game_ui_shutdown(g_game_ui);
            (void)radio_parser_hook.uninstall();
            (void)archive_create_hook.uninstall_keep_trampoline();
            (void)archive_create_plain_hook.uninstall_keep_trampoline();
            (void)settings_change_hook.uninstall();
            (void)settings_count_hook.uninstall();
            (void)pause_route_hook.uninstall();
            (void)pause_send_hook.uninstall();
            (void)pause_attach_hook.uninstall();
            (void)pause_parse_hook.uninstall();
            (void)button_event_hook.uninstall();
            (void)text_lookup_hook.uninstall();

            core.set_native_registry(nullptr);
            log(VISE_LOG_INFO, "tick loop stopped; total_ticks=" + std::to_string(total_ticks));
            log(VISE_LOG_INFO, "unloading plugins");
            startup_retirement.stop();
            const auto phase2_tid = startup_participation.phase2_thread.load();
            if (phase2_tid != 0u)
                log(VISE_LOG_INFO, "Phase 2 notification thread=" + std::to_string(phase2_tid));
            manager.unload_all();
            vicehook_compat.detach();
            g_luau_watch_active.store(0u, std::memory_order_relaxed);
            log(VISE_LOG_INFO, "vise_core worker stopped");
        } catch (...) {
            (void)vise::core::game_ui_map_rows_stop();
            (void)vise::core::game_ui_map_stop();
            (void)vise::core::game_ui_map_sprites_stop();
            clear_script_bridge();
            log(VISE_LOG_ERROR, "unexpected exception in vise_core worker thread");
            g_luau_watch_active.store(0u, std::memory_order_relaxed);
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
        }
    }

    struct LogTimestampSlot {
        uint64_t seq = 0u;
        uint64_t timestamp_ms = 0u;
    };

    std::mutex lifecycle_mutex_;
    mutable std::mutex meta_mutex_;
    std::string bundle_version_ = "0.7.1";
    std::chrono::steady_clock::time_point start_time_ = std::chrono::steady_clock::now();
    vise::core::LogHistory log_history_;
    mutable std::mutex log_ts_mutex_;
    std::array<LogTimestampSlot, VISE_LOG_HISTORY_LINES> log_timestamps_{};
    vise::core::LogWriter log_writer_;
    std::atomic<int32_t> min_log_level_{static_cast<int32_t>(VISE_LOG_INFO)};
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    bool active_ = false;
    bool stop_requested_ = false;
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
    std::stop_source overlay_stop_{std::nostopstate};
#endif
    std::vector<std::filesystem::path> plugin_reload_requests_;
    std::thread worker_;
};

CoreRuntime& runtime()
{
    // Intentionally immortal on process exit: destroying a joinable std::thread
    // during DLL_PROCESS_DETACH (lpvReserved != nullptr) calls std::terminate()
    // (0xC0000409) or deadlocks the loader lock. Explicit teardown uses
    // vise_core_shutdown().
    static CoreRuntime* instance = new CoreRuntime();
    return *instance;
}

void log_runtime_info(std::string_view message) noexcept
{
    try {
        runtime().log_info(message);
    } catch (...) {
    }
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept
{
    try {
        std::string message(prefix);
        if (target != nullptr) {
            message += " (handler=";
            message += format_hex_u64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target)));
            message += ")";
        }
        message += ": ";
        message += vise::core::format_fault_report(report);
        runtime().log_error(message);
    } catch (...) {
    }
}

void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept
{
    runtime().log_message(level, message);
}

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_core_module = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

// Only the original v1 filesystem barrier may trigger resolver installation.
// A Phase 2 notification alone never calls this function.
vise_vfs_startup_result VISE_CALL forward_filesystem_ready(void) noexcept
{
    try {
        auto& startup = startup_participation;
        auto lease = startup.users.acquire();
        if (!lease)
            return VISE_VFS_NO_RUNTIME;
        if (startup.delivered.exchange(true))
            return VISE_VFS_UNAVAILABLE;
        return startup.ready();
    } catch (...) {
        return VISE_VFS_UNAVAILABLE;
    }
}

// Optional host adapter entry. Called synchronously by the lifecycle owner
// at phase 2, never by plugin discovery. Private mount is explicitly opt-in.
VISE_CORE_API int VISE_CALL vise_core_notify_phase2_v1(void)
{
    try {
        auto& startup = startup_participation;
        auto lease = startup.users.acquire();
        if (!lease || !startup.in_startup_window())
            return 0;
        DWORD empty = 0;
        if (!startup.phase2_thread.compare_exchange_strong(empty, GetCurrentThreadId()))
            return 0;
        // The reference adapter disarms its per-thread trigger before entry.
        // Never forward to the global resolver barrier from this context.
        if (startup.mount) {
            const int mounted = startup.mount(startup.coordinator_image);
            std::fprintf(stderr, "VISE_NATIVE_MOUNT thread=%lu published=%d\n",
                         static_cast<unsigned long>(GetCurrentThreadId()), mounted);
        }
        return 1;
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API const vise_vfs_startup_api_v1* VISE_CALL vise_vfs_query_startup_v1(void)
{
    static const vise_vfs_startup_api_v1 table{
        sizeof(vise_vfs_startup_api_v1), 1u, &forward_filesystem_ready};
    return &table;
}

VISE_CORE_API void VISE_CALL vise_core_set_game_image(const void* image_base, uint64_t image_size)
{
    std::scoped_lock lock(g_image_hint_mutex);
    g_image_hint_base = image_base;
    g_image_hint_size = image_size;
}

VISE_CORE_API int VISE_CALL vise_core_bootstrap(const wchar_t* root_dir)
{
    try {
        return runtime().bootstrap(root_dir);
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API int VISE_CALL vise_core_bootstrap_utf8(const char* root_dir)
{
    try {
        if (!root_dir || root_dir[0] == '\0')
            return runtime().bootstrap(nullptr);
        const std::wstring wide_root = utf8_to_path(root_dir).wstring();
        return runtime().bootstrap(wide_root.c_str());
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API void VISE_CALL vise_core_shutdown(void)
{
    try {
        runtime().shutdown();
    } catch (...) {
    }
}

VISE_CORE_API int VISE_CALL vise_core_get_status(vise_core_status_info_t* out_status)
{
    if (!out_status || out_status->size < VISE_CORE_STATUS_INFO_V1_SIZE)
        return 0;

    const uint32_t requested_size = out_status->size;
    const uint32_t full_size = static_cast<uint32_t>(sizeof(vise_core_status_info_t));
    const uint32_t copy_size = (requested_size < full_size) ? requested_size : full_size;

    vise_core_status_info_t snapshot{};
    snapshot.size = copy_size;
    snapshot.state = g_state.load(std::memory_order_acquire);
    snapshot.loaded_plugins = g_loaded_plugins.load(std::memory_order_relaxed);
    snapshot.failed_plugins = g_failed_plugins.load(std::memory_order_relaxed);
    snapshot.matched_image_base = g_matched_image_base.load(std::memory_order_relaxed);
    snapshot.tick_count = g_tick_count.load(std::memory_order_relaxed);
    snapshot.luau_watch_active = g_luau_watch_active.load(std::memory_order_relaxed);
    snapshot.reserved = 0u;

    std::memcpy(out_status, &snapshot, copy_size);
    return 1;
}

VISE_CORE_API int VISE_CALL vise_core_reload_plugin(const char* name_or_path)
{
    try {
        return runtime().request_plugin_reload(name_or_path);
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API uint32_t VISE_CALL vise_core_get_reloadable_plugin_count(void)
{
    return g_state.load(std::memory_order_acquire) == VISE_CORE_ACTIVE
        ? g_reloadable_plugins.load(std::memory_order_relaxed) : 0u;
}

VISE_CORE_API int VISE_CALL vise_core_get_native_tracer_bridge(void* out, uint32_t size)
{
    if (!out || size < sizeof(vise_native_tracer_api_v1))
        return 0;
    const auto api = g_tracer.bridge();
    std::memcpy(out, &api, sizeof(api));
    return 1;
}

VISE_CORE_API void VISE_CALL vise_core_set_input_capture(int active)
{
#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
    std::lock_guard<std::mutex> ov_lock(g_active_overlay_mutex);
    if (g_active_dx12_overlay != nullptr) {
        const bool on = (active != 0);
        g_active_dx12_overlay->set_input_swallow(on);
        g_active_dx12_overlay->set_text_input_active(on);
    }
#else
    (void)active;
#endif
}

VISE_CORE_API int VISE_CALL vise_core_get_ui_bridge(void* out_bridge, uint32_t bridge_size)
{
    if (out_bridge == nullptr || bridge_size < sizeof(uint32_t))
        return 0;
#ifdef _WIN32
    auto bridge = vise::core::make_imgui_ui_draw_bridge();
    const uint32_t copy_size =
        bridge_size < sizeof(bridge) ? bridge_size : static_cast<uint32_t>(sizeof(bridge));
    bridge.size = copy_size;
    std::memcpy(out_bridge, &bridge, copy_size);
    return 1;
#else
    (void)out_bridge;
    (void)bridge_size;
    return 0;
#endif
}

VISE_CORE_API int VISE_CALL vise_core_get_gameui_api(void* out_api, uint32_t api_size)
{
    if (out_api == nullptr || api_size < sizeof(uint32_t))
        return 0;
    const vise_gameui_api_v1& api = g_game_ui.api;
    if (api.size == 0u || api.ctx == nullptr)
        return 0;
    const uint32_t copy_size = api_size < api.size ? api_size : api.size;
    std::memcpy(out_api, &api, copy_size);
    std::memcpy(out_api, &copy_size, sizeof(copy_size));
    return 1;
}

VISE_CORE_API void VISE_CALL vise_core_set_menu_open(int32_t open)
{
    const bool is_open = (open != 0);
    g_external_menu_open.store(is_open, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_active_core_mutex);
    if (g_active_core != nullptr)
        g_active_core->set_menu_open(is_open);
}

} // extern "C"

