#include <vise/clothing_inventory.hpp>

#include <cstdio>
#include <cstring>
#include <limits>

namespace vise::core {
namespace {

constexpr uintptr_t min_valid_pointer = 0x10000u;

bool valid_ptr(const void* ptr) noexcept
{
    return reinterpret_cast<uintptr_t>(ptr) >= min_valid_pointer;
}

bool in_image(uintptr_t rva, std::size_t size, uint32_t image_size) noexcept
{
    if (rva == 0u || image_size == 0u)
        return false;
    if (size > static_cast<std::size_t>(image_size))
        return false;
    return rva <= static_cast<uintptr_t>(image_size) - size;
}

bool is_inventory_id_domain(uint64_t value) noexcept
{
    if (value > UINT32_MAX)
        return false;
    const uint32_t prefix = static_cast<uint32_t>(value) & 0xFF000000u;
    return prefix == 0xC0000000u || prefix == 0xD0000000u || prefix == 0xB0000000u ||
           prefix == 0xA3000000u;
}

void log_message(const ClothingInventoryNative& state, bool warn, const char* line) noexcept
{
    if (state.log && line)
        state.log(warn, line);
}

void record_fault(ClothingInventoryNative& state, const char* step, const void* target,
                  const FaultReport& report) noexcept
{
    state.disabled.store(true, std::memory_order_release);
    if (state.on_fault)
        state.on_fault(step, target, report);
    if (state.log) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "VISE::_WARDROBE: %s faulted (code 0x%08X); wardrobe natives disabled",
                      step ? step : "call", report.exception_code);
        state.log(true, line);
    }
}

struct ResolveCall {
    uintptr_t base = 0u;
    uint32_t image_size = 0u;
    ClothingInventoryOffsets offsets{};
    bool matched = false;
    bool has_ecs_lookup = false;
    bool has_ped_lookup = false;
    bool has_inv_by_id = false;
    bool has_item_info = false;
    bool has_no_tx_id = false;
    const char* failure_reason = nullptr;
};

template <std::size_t N>
bool match_prologue(uintptr_t base, uint32_t image_size, uintptr_t rva,
                    const std::array<uint8_t, N>& expected) noexcept
{
    if (!in_image(rva, N, image_size))
        return false;
    return std::memcmp(reinterpret_cast<const void*>(base + rva), expected.data(), N) == 0;
}

void resolve_thunk(void* user)
{
    auto& call = *static_cast<ResolveCall*>(user);
    if (!match_prologue(call.base, call.image_size, call.offsets.local_inventory,
                        clothing_local_inventory_prologue_1_0_2_1)) {
        call.failure_reason = "local_inventory prologue differs from 1.0.2.1";
        return;
    }
    if (!match_prologue(call.base, call.image_size, call.offsets.create_inv_item,
                        clothing_create_inv_item_prologue_1_0_2_1)) {
        call.failure_reason = "CreateInvItem prologue differs from 1.0.2.1";
        return;
    }
    if (!match_prologue(call.base, call.image_size, call.offsets.enqueue_add_item,
                        clothing_enqueue_add_item_prologue_1_0_2_1)) {
        call.failure_reason = "EnqueueAddItem prologue differs from 1.0.2.1";
        return;
    }
    if (!match_prologue(call.base, call.image_size, call.offsets.mirror_add,
                        clothing_mirror_add_prologue_1_0_2_1)) {
        call.failure_reason = "MirrorAdd prologue differs from 1.0.2.1";
        return;
    }

    call.has_ecs_lookup = match_prologue(call.base, call.image_size, call.offsets.inventory_from_ecs_id,
                                         clothing_inventory_from_ecs_prologue_1_0_2_1);
    call.has_ped_lookup = match_prologue(call.base, call.image_size, call.offsets.ped_from_handle,
                                         clothing_ped_from_handle_prologue_1_0_2_1);
    call.has_inv_by_id =
        in_image(call.offsets.inventory_manager, sizeof(void*), call.image_size) &&
        match_prologue(call.base, call.image_size, call.offsets.inventory_by_id,
                       clothing_inventory_by_id_prologue_1_0_2_1);
    call.has_item_info = match_prologue(call.base, call.image_size, item_info_lookup_rva_1_0_2_1,
                                        item_info_lookup_prologue_1_0_2_1);
    call.has_no_tx_id = in_image(call.offsets.no_transaction_id, sizeof(uint32_t), call.image_size);
    call.matched = true;
}

// One-cell form: local protagonist, an inventory id, or a ped handle whose high cell is 0.
// Must run under invoke_guarded.
void* resolve_inventory_one_cell(const ClothingInventoryGame& game, uint64_t ped_lo)
{
    if (ped_lo == 0u)
        return game.local_inventory ? game.local_inventory() : nullptr;

    if (is_inventory_id_domain(ped_lo) && game.inventory_manager && game.inventory_by_id) {
        void* const mgr = *game.inventory_manager;
        if (valid_ptr(mgr))
            return game.inventory_by_id(mgr, static_cast<uint32_t>(ped_lo));
    }

    if (game.ped_from_handle && game.inventory_from_ecs_id) {
        const uint64_t handle[2] = {ped_lo, 0u};
        void* const ped = game.ped_from_handle(handle);
        if (valid_ptr(ped)) {
            uint32_t ecs_id = 0u;
            std::memcpy(&ecs_id, static_cast<const uint8_t*>(ped) + cped_ecs_id_offset,
                        sizeof(ecs_id));
            if (ecs_id != 0u)
                return game.inventory_from_ecs_id(ecs_id);
        }
    }
    return nullptr;
}

// Reads CInventory* for the requested ped/inventory identifier. Must run under invoke_guarded.
// A script VM passes handles as two cells. An extra zero high cell on local player or an
// inventory id (0xC0/0xD0/0xB0/0xA3) is the one-cell form, not a 16-byte ped. Any non-zero
// high cell stays on the ped-handle path and is not reinterpreted as an inventory id.
void* resolve_inventory_unguarded(const ClothingInventoryGame& game, uint64_t ped_lo,
                                  uint64_t ped_hi, bool has_hi)
{
    if (has_hi && ped_hi == 0u && (ped_lo == 0u || is_inventory_id_domain(ped_lo)))
        return resolve_inventory_one_cell(game, ped_lo);

    if (has_hi) {
        if (!game.ped_from_handle || !game.inventory_from_ecs_id)
            return nullptr;
        const uint64_t handle[2] = {ped_lo, ped_hi};
        void* const ped = game.ped_from_handle(handle);
        if (!valid_ptr(ped))
            return nullptr;
        uint32_t ecs_id = 0u;
        std::memcpy(&ecs_id, static_cast<const uint8_t*>(ped) + cped_ecs_id_offset, sizeof(ecs_id));
        if (ecs_id == 0u)
            return nullptr;
        return game.inventory_from_ecs_id(ecs_id);
    }

    return resolve_inventory_one_cell(game, ped_lo);
}

struct Ext4View {
    const uint8_t* container = nullptr;
    const void* const* items = nullptr;
    uint32_t count = 0u;
};

// Reads *(inv + 0x90) -> {arr = *(ext4 + 0x08), cnt = *(u16*)(ext4 + 0x10)}.
// Must run under invoke_guarded.
bool read_ext4_view_unguarded(const void* inventory, Ext4View& out)
{
    out = {};
    if (!valid_ptr(inventory))
        return false;
    const uint8_t* ext4 = nullptr;
    std::memcpy(&ext4, static_cast<const uint8_t*>(inventory) + cinventory_ext4_offset,
                sizeof(ext4));
    if (!valid_ptr(ext4))
        return false;

    uint16_t raw_count = 0u;
    std::memcpy(&raw_count, ext4 + ext4_count_offset, sizeof(raw_count));
    const void* const* arr = nullptr;
    std::memcpy(&arr, ext4 + ext4_items_ptr_offset, sizeof(arr));

    out.container = ext4;
    if (raw_count == 0u || !valid_ptr(arr)) {
        out.items = nullptr;
        out.count = 0u;
        return true;
    }
    out.items = arr;
    out.count = raw_count <= wardrobe_max_ext4_items ? static_cast<uint32_t>(raw_count)
                                                     : wardrobe_max_ext4_items;
    return true;
}

// Reads item_hash = *(u32*)(*(item + 0x38) + 0x08). Must run under invoke_guarded.
uint32_t read_item_hash_unguarded(const void* item)
{
    if (!valid_ptr(item))
        return 0u;
    const uint8_t* p_info = nullptr;
    std::memcpy(&p_info, static_cast<const uint8_t*>(item) + inv_item_info_offset, sizeof(p_info));
    if (!valid_ptr(p_info))
        return 0u;
    uint32_t hash = 0u;
    std::memcpy(&hash, p_info + item_info_hash_offset, sizeof(hash));
    return hash;
}

struct CountCall {
    const ClothingInventoryGame* game = nullptr;
    uint64_t ped_lo = 0u;
    uint64_t ped_hi = 0u;
    bool has_hi = false;
    uint32_t count = 0u;
};

void count_thunk(void* user)
{
    auto& call = *static_cast<CountCall*>(user);
    void* const inv = resolve_inventory_unguarded(*call.game, call.ped_lo, call.ped_hi, call.has_hi);
    Ext4View view{};
    if (read_ext4_view_unguarded(inv, view))
        call.count = view.count;
}

struct GetItemCall {
    const ClothingInventoryGame* game = nullptr;
    uint64_t ped_lo = 0u;
    uint64_t ped_hi = 0u;
    bool has_hi = false;
    uint32_t index = 0u;
    uint32_t item_hash = 0u;
};

void get_item_thunk(void* user)
{
    auto& call = *static_cast<GetItemCall*>(user);
    void* const inv = resolve_inventory_unguarded(*call.game, call.ped_lo, call.ped_hi, call.has_hi);
    Ext4View view{};
    if (!read_ext4_view_unguarded(inv, view) || call.index >= view.count || !view.items)
        return;
    call.item_hash = read_item_hash_unguarded(view.items[call.index]);
}

struct HasItemCall {
    const ClothingInventoryGame* game = nullptr;
    uint64_t ped_lo = 0u;
    uint64_t ped_hi = 0u;
    bool has_hi = false;
    uint32_t target_hash = 0u;
    bool found = false;
};

void has_item_thunk(void* user)
{
    auto& call = *static_cast<HasItemCall*>(user);
    void* const inv = resolve_inventory_unguarded(*call.game, call.ped_lo, call.ped_hi, call.has_hi);
    Ext4View view{};
    if (!read_ext4_view_unguarded(inv, view) || !view.items)
        return;
    for (uint32_t i = 0u; i < view.count; ++i) {
        if (read_item_hash_unguarded(view.items[i]) == call.target_hash) {
            call.found = true;
            return;
        }
    }
}

struct AddPrepCall {
    const ClothingInventoryGame* game = nullptr;
    uint64_t ped_lo = 0u;
    uint64_t ped_hi = 0u;
    bool has_hi = false;
    uint32_t item_hash = 0u;
    void* inventory = nullptr;
    bool already_owned = false;
    uint8_t parent_guid[16]{};
};

void add_prep_thunk(void* user)
{
    auto& call = *static_cast<AddPrepCall*>(user);
    void* const inv = resolve_inventory_unguarded(*call.game, call.ped_lo, call.ped_hi, call.has_hi);
    if (!valid_ptr(inv))
        return;
    call.inventory = inv;

    Ext4View view{};
    if (read_ext4_view_unguarded(inv, view)) {
        if (view.container)
            std::memcpy(call.parent_guid, view.container + ext4_guid_offset,
                        sizeof(call.parent_guid));
        if (view.items) {
            for (uint32_t i = 0u; i < view.count; ++i) {
                if (read_item_hash_unguarded(view.items[i]) == call.item_hash) {
                    call.already_owned = true;
                    return;
                }
            }
        }
    }
}

struct AddSubmitCall {
    const ClothingInventoryGame* game = nullptr;
    void* inventory = nullptr;
    uint32_t item_hash = 0u;
    uint32_t slot_hash = wardrobe_default_slot_hash;
    const uint8_t* parent_guid = nullptr;
    void* created_item = nullptr;
    bool enqueued = false;
};

void add_submit_thunk(void* user)
{
    auto& call = *static_cast<AddSubmitCall*>(user);
    alignas(16) uint8_t aligned_guid[16]{};
    if (call.parent_guid)
        std::memcpy(aligned_guid, call.parent_guid, sizeof(aligned_guid));
    void* const created =
        call.game->create_inv_item(call.inventory, call.item_hash, aligned_guid, call.slot_hash);
    if (!valid_ptr(created))
        return;
    call.created_item = created;

    const uint32_t sentinel = call.game->no_transaction_id ? *call.game->no_transaction_id : 0u;
    uint32_t out_err = sentinel;
    call.game->enqueue_add_item(call.inventory, &out_err, created, true,
                                wardrobe_default_add_reason);
    call.enqueued = call.game->no_transaction_id ? (out_err != sentinel) : true;
}

bool can_run(const ClothingInventoryNative& state) noexcept
{
    if (state.disabled.load(std::memory_order_acquire))
        return false;
    if (state.thread_ready && !state.thread_ready())
        return false;
    return true;
}

uint64_t read_current_tick(const ClothingInventoryNative& state) noexcept
{
    return state.current_tick ? state.current_tick()
                              : state.fallback_tick.load(std::memory_order_acquire);
}

bool try_consume_rate_slot(ClothingInventoryNative& state, uint64_t& reserved_tick) noexcept
{
    const uint64_t tick = read_current_tick(state);
    std::lock_guard<std::mutex> lock(state.rate_mutex);
    if (!state.rate_window_initialized || state.rate_limit_tick != tick) {
        state.rate_window_initialized = true;
        state.rate_limit_tick = tick;
        state.grants_in_tick = 0u;
    }
    if (state.grants_in_tick >= wardrobe_max_grants_per_tick)
        return false;
    ++state.grants_in_tick;
    reserved_tick = tick;
    return true;
}

void refund_rate_slot(ClothingInventoryNative& state, uint64_t reserved_tick) noexcept
{
    std::lock_guard<std::mutex> lock(state.rate_mutex);
    if (state.rate_window_initialized && state.rate_limit_tick == reserved_tick &&
        state.grants_in_tick > 0u) {
        --state.grants_in_tick;
    }
}

} // namespace

bool verify_clothing_inventory_prologues(const uint8_t* create_inv_item_bytes,
                                         std::size_t create_inv_item_size,
                                         const uint8_t* enqueue_add_item_bytes,
                                         std::size_t enqueue_add_item_size,
                                         const uint8_t* mirror_add_bytes,
                                         std::size_t mirror_add_size) noexcept
{
    if (!create_inv_item_bytes || !enqueue_add_item_bytes || !mirror_add_bytes)
        return false;
    if (create_inv_item_size < clothing_create_inv_item_prologue_1_0_2_1.size() ||
        enqueue_add_item_size < clothing_enqueue_add_item_prologue_1_0_2_1.size() ||
        mirror_add_size < clothing_mirror_add_prologue_1_0_2_1.size())
        return false;
    return std::memcmp(create_inv_item_bytes, clothing_create_inv_item_prologue_1_0_2_1.data(),
                       clothing_create_inv_item_prologue_1_0_2_1.size()) == 0 &&
           std::memcmp(enqueue_add_item_bytes, clothing_enqueue_add_item_prologue_1_0_2_1.data(),
                       clothing_enqueue_add_item_prologue_1_0_2_1.size()) == 0 &&
           std::memcmp(mirror_add_bytes, clothing_mirror_add_prologue_1_0_2_1.data(),
                       clothing_mirror_add_prologue_1_0_2_1.size()) == 0;
}

const char* resolve_clothing_inventory_with_offsets(uintptr_t image_base, uint32_t image_size,
                                                    const ClothingInventoryOffsets& offsets,
                                                    ClothingInventoryGame& out) noexcept
{
    if (image_base == 0u)
        return "no image base";
    if (image_size == 0u)
        return "empty image size";
    if (static_cast<uintptr_t>(image_size) > std::numeric_limits<uintptr_t>::max() - image_base)
        return "image range overflow";

    ResolveCall call{};
    call.base = image_base;
    call.image_size = image_size;
    call.offsets = offsets;
    const FaultReport report = invoke_guarded(resolve_thunk, &call);
    if (report.faulted)
        return "wardrobe inventory code could not be read";
    if (!call.matched)
        return call.failure_reason ? call.failure_reason
                                   : "wardrobe inventory bytes differ from 1.0.2.1";

    out = {};
    out.local_inventory = reinterpret_cast<void* (*)()>(image_base + offsets.local_inventory);
    out.create_inv_item = reinterpret_cast<void* (*)(void*, uint32_t, const void*, uint32_t)>(
        image_base + offsets.create_inv_item);
    out.enqueue_add_item = reinterpret_cast<void (*)(void*, uint32_t*, void*, bool, uint32_t)>(
        image_base + offsets.enqueue_add_item);
    out.mirror_add = reinterpret_cast<void (*)(uint32_t*, void*, void*, uint32_t)>(
        image_base + offsets.mirror_add);
    if (call.has_ecs_lookup) {
        out.inventory_from_ecs_id =
            reinterpret_cast<void* (*)(uint32_t)>(image_base + offsets.inventory_from_ecs_id);
    }
    if (call.has_ped_lookup) {
        out.ped_from_handle =
            reinterpret_cast<void* (*)(const uint64_t*)>(image_base + offsets.ped_from_handle);
    }
    if (call.has_inv_by_id) {
        out.inventory_manager =
            reinterpret_cast<void* const*>(image_base + offsets.inventory_manager);
        out.inventory_by_id =
            reinterpret_cast<void* (*)(void*, uint32_t)>(image_base + offsets.inventory_by_id);
    }
    if (call.has_no_tx_id) {
        out.no_transaction_id =
            reinterpret_cast<const uint32_t*>(image_base + offsets.no_transaction_id);
    }
    out.image_base = image_base;
    if (call.has_item_info) {
        out.item_info_manager =
            reinterpret_cast<void* const*>(image_base + item_info_manager_rva_1_0_2_1);
    }
    return nullptr;
}

const char* resolve_clothing_inventory(uintptr_t image_base, uint32_t image_size,
                                       ClothingInventoryGame& out) noexcept
{
    return resolve_clothing_inventory_with_offsets(image_base, image_size,
                                                   clothing_inventory_offsets_1_0_2_1, out);
}

void wardrobe_advance_tick(ClothingInventoryNative& state) noexcept
{
    state.fallback_tick.fetch_add(1u, std::memory_order_acq_rel);
}

uint32_t wardrobe_item_count(ClothingInventoryNative& state, uint64_t ped_lo, uint64_t ped_hi,
                             bool has_hi) noexcept
{
    if (!can_run(state))
        return 0u;
    CountCall call{&state.game, ped_lo, ped_hi, has_hi, 0u};
    const FaultReport report = invoke_guarded(count_thunk, &call);
    if (report.faulted) {
        record_fault(state, "wardrobe_item_count",
                     reinterpret_cast<const void*>(state.game.local_inventory), report);
        return 0u;
    }
    return call.count;
}

uint32_t wardrobe_get_item(ClothingInventoryNative& state, uint64_t ped_lo, uint32_t index,
                           uint64_t ped_hi, bool has_hi) noexcept
{
    if (!can_run(state))
        return 0u;
    GetItemCall call{&state.game, ped_lo, ped_hi, has_hi, index, 0u};
    const FaultReport report = invoke_guarded(get_item_thunk, &call);
    if (report.faulted) {
        record_fault(state, "wardrobe_get_item",
                     reinterpret_cast<const void*>(state.game.local_inventory), report);
        return 0u;
    }
    return call.item_hash;
}

bool wardrobe_has_item(ClothingInventoryNative& state, uint64_t ped_lo, uint32_t item_hash,
                       uint64_t ped_hi, bool has_hi) noexcept
{
    if (item_hash == 0u || !can_run(state))
        return false;
    HasItemCall call{&state.game, ped_lo, ped_hi, has_hi, item_hash, false};
    const FaultReport report = invoke_guarded(has_item_thunk, &call);
    if (report.faulted) {
        record_fault(state, "wardrobe_has_item",
                     reinterpret_cast<const void*>(state.game.local_inventory), report);
        return false;
    }
    return call.found;
}

bool wardrobe_add_item(ClothingInventoryNative& state, uint64_t ped_lo, uint32_t item_hash,
                       uint32_t slot_hash, uint64_t ped_hi, bool has_hi) noexcept
{
    if (item_hash == 0u || !can_run(state))
        return false;
    if (!state.game.create_inv_item || !state.game.enqueue_add_item)
        return false;

    AddPrepCall prep{};
    prep.game = &state.game;
    prep.ped_lo = ped_lo;
    prep.ped_hi = ped_hi;
    prep.has_hi = has_hi;
    prep.item_hash = item_hash;
    const FaultReport prep_report = invoke_guarded(add_prep_thunk, &prep);
    if (prep_report.faulted) {
        record_fault(state, "wardrobe_add_item.inspect",
                     reinterpret_cast<const void*>(state.game.local_inventory), prep_report);
        return false;
    }
    if (!prep.inventory)
        return false;
    if (prep.already_owned)
        return true;

    uint64_t reserved_tick = 0u;
    if (!try_consume_rate_slot(state, reserved_tick)) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "VISE::_WARDROBE_ADD_ITEM: rate limit reached (%u grants/tick); "
                      "deferring item 0x%08X",
                      wardrobe_max_grants_per_tick, item_hash);
        log_message(state, true, line);
        return false;
    }

    const uint32_t effective_slot = slot_hash != 0u ? slot_hash : wardrobe_default_slot_hash;
    AddSubmitCall submit{};
    submit.game = &state.game;
    submit.inventory = prep.inventory;
    submit.item_hash = item_hash;
    submit.slot_hash = effective_slot;
    submit.parent_guid = prep.parent_guid;
    const FaultReport submit_report = invoke_guarded(add_submit_thunk, &submit);
    if (submit_report.faulted || !submit.enqueued)
        refund_rate_slot(state, reserved_tick);
    if (submit_report.faulted) {
        const void* const fault_target =
            submit.created_item ? reinterpret_cast<const void*>(state.game.enqueue_add_item)
                                : reinterpret_cast<const void*>(state.game.create_inv_item);
        record_fault(state, submit.created_item ? "EnqueueAddItem" : "CreateInvItem", fault_target,
                     submit_report);
        return false;
    }
    return submit.enqueued;
}

vise_status_t wardrobe_item_count_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 1u && ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    const bool has_hi = ctx.arg_count == 2u;
    const uint64_t ped_lo = ctx.arg_u64(0);
    const uint64_t ped_hi = has_hi ? ctx.arg_u64(1) : 0u;
    ctx.set_return_u64(wardrobe_item_count(*state, ped_lo, ped_hi, has_hi));
    return VISE_OK;
}

vise_status_t wardrobe_get_item_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 2u && ctx.arg_count != 3u)
        return VISE_ERR_INVALID_ARG;
    const bool has_hi = ctx.arg_count == 3u;
    const uint64_t ped_lo = ctx.arg_u64(0);
    const uint64_t ped_hi = has_hi ? ctx.arg_u64(1) : 0u;
    const uint64_t raw_index = ctx.arg_u64(has_hi ? 2u : 1u);
    if (raw_index > UINT32_MAX)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(
        wardrobe_get_item(*state, ped_lo, static_cast<uint32_t>(raw_index), ped_hi, has_hi));
    return VISE_OK;
}

vise_status_t wardrobe_has_item_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 2u && ctx.arg_count != 3u)
        return VISE_ERR_INVALID_ARG;
    const bool has_hi = ctx.arg_count == 3u;
    const uint64_t ped_lo = ctx.arg_u64(0);
    const uint64_t ped_hi = has_hi ? ctx.arg_u64(1) : 0u;
    const uint64_t raw_hash = ctx.arg_u64(has_hi ? 2u : 1u);
    if (raw_hash > UINT32_MAX)
        return VISE_ERR_INVALID_ARG;
    const uint32_t item_hash = static_cast<uint32_t>(raw_hash);
    ctx.set_return_i32(wardrobe_has_item(*state, ped_lo, item_hash, ped_hi, has_hi) ? 1 : 0);
    return VISE_OK;
}

vise_status_t wardrobe_add_item_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 3u && ctx.arg_count != 4u)
        return VISE_ERR_INVALID_ARG;
    const bool has_hi = ctx.arg_count == 4u;
    const uint64_t ped_lo = ctx.arg_u64(0);
    const uint64_t ped_hi = has_hi ? ctx.arg_u64(1) : 0u;
    const uint64_t raw_item = ctx.arg_u64(has_hi ? 2u : 1u);
    const uint64_t raw_slot = ctx.arg_u64(has_hi ? 3u : 2u);
    if (raw_item > UINT32_MAX || raw_slot > UINT32_MAX)
        return VISE_ERR_INVALID_ARG;
    const uint32_t item_hash = static_cast<uint32_t>(raw_item);
    const uint32_t slot_hash = static_cast<uint32_t>(raw_slot);
    ctx.set_return_i32(
        wardrobe_add_item(*state, ped_lo, item_hash, slot_hash, ped_hi, has_hi) ? 1 : 0);
    return VISE_OK;
}

namespace {

struct ItemInfoCall {
    void* const* manager_slot = nullptr;
    uint32_t item_hash = 0u;
    uint32_t index = 0u;
    uint64_t found = 0u;
    uint32_t count = 0u;
    uint32_t hash_at = 0u;
};

bool item_info_table(void* const* slot, const uint8_t*& entries, uint32_t& count) noexcept
{
    entries = nullptr;
    count = 0u;
    if (!slot)
        return false;
    const auto* mgr = static_cast<const uint8_t*>(*slot);
    if (!valid_ptr(mgr))
        return false;
    std::memcpy(&entries, mgr + item_info_entries_offset, sizeof(entries));
    uint16_t n = 0u;
    std::memcpy(&n, mgr + item_info_count_offset, sizeof(n));
    if (!valid_ptr(entries) || n == 0u)
        return false;
    count = n;
    return true;
}

void item_info_find_thunk(void* user)
{
    auto& call = *static_cast<ItemInfoCall*>(user);
    const uint8_t* entries = nullptr;
    uint32_t count = 0u;
    if (!item_info_table(call.manager_slot, entries, count))
        return;
    uint32_t lo = 0u;
    uint32_t hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        uint32_t key = 0u;
        std::memcpy(&key, entries + static_cast<std::size_t>(mid) * item_info_stride, sizeof(key));
        if (key < call.item_hash)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (lo >= count)
        return;
    uint32_t key = 0u;
    std::memcpy(&key, entries + static_cast<std::size_t>(lo) * item_info_stride, sizeof(key));
    if (key == call.item_hash)
        call.found = reinterpret_cast<uint64_t>(entries + static_cast<std::size_t>(lo) * item_info_stride + 8u);
}

void item_info_count_thunk(void* user)
{
    auto& call = *static_cast<ItemInfoCall*>(user);
    const uint8_t* entries = nullptr;
    (void)item_info_table(call.manager_slot, entries, call.count);
}

void item_info_hash_at_thunk(void* user)
{
    auto& call = *static_cast<ItemInfoCall*>(user);
    const uint8_t* entries = nullptr;
    uint32_t count = 0u;
    if (!item_info_table(call.manager_slot, entries, count) || call.index >= count)
        return;
    std::memcpy(&call.hash_at, entries + static_cast<std::size_t>(call.index) * item_info_stride,
                sizeof(call.hash_at));
}

} // namespace

uint64_t item_info_find(ClothingInventoryNative& state, uint32_t item_hash) noexcept
{
    if (item_hash == 0u || !state.game.item_info_manager || !can_run(state))
        return 0u;
    ItemInfoCall call{state.game.item_info_manager, item_hash};
    if (invoke_guarded(item_info_find_thunk, &call).faulted)
        return 0u;
    return call.found;
}

uint32_t item_info_count(ClothingInventoryNative& state) noexcept
{
    if (!state.game.item_info_manager || !can_run(state))
        return 0u;
    ItemInfoCall call{state.game.item_info_manager};
    if (invoke_guarded(item_info_count_thunk, &call).faulted)
        return 0u;
    return call.count;
}

uint32_t item_info_hash_at(ClothingInventoryNative& state, uint32_t index) noexcept
{
    if (!state.game.item_info_manager || !can_run(state))
        return 0u;
    ItemInfoCall call{state.game.item_info_manager};
    call.index = index;
    if (invoke_guarded(item_info_hash_at_thunk, &call).faulted)
        return 0u;
    return call.hash_at;
}

namespace {

vise_status_t item_info_find_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 1u || ctx.arg_u64(0) > UINT32_MAX)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(item_info_find(*state, static_cast<uint32_t>(ctx.arg_u64(0))));
    return VISE_OK;
}

vise_status_t item_info_count_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 0u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(item_info_count(*state));
    return VISE_OK;
}

vise_status_t item_info_hash_at_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 1u || ctx.arg_u64(0) > UINT32_MAX)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(item_info_hash_at(*state, static_cast<uint32_t>(ctx.arg_u64(0))));
    return VISE_OK;
}

vise_status_t game_image_base_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const state = static_cast<ClothingInventoryNative*>(user);
    if (!state)
        return VISE_ERR_INTERNAL;
    if (ctx.arg_count != 0u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(static_cast<uint64_t>(state->game.image_base));
    return VISE_OK;
}

} // namespace

vise_status_t register_clothing_inventory_natives(NativeRegistry& registry,
                                                  ClothingInventoryNative& state) noexcept
{
    const struct Entry {
        uint64_t hash;
        NativeHandler handler;
        const char* name;
    } entries[] = {
        {wardrobe_item_count_native_hash, &wardrobe_item_count_native,
         wardrobe_item_count_native_name},
        {wardrobe_get_item_native_hash, &wardrobe_get_item_native, wardrobe_get_item_native_name},
        {wardrobe_has_item_native_hash, &wardrobe_has_item_native, wardrobe_has_item_native_name},
        {wardrobe_add_item_native_hash, &wardrobe_add_item_native, wardrobe_add_item_native_name},
        {item_info_find_native_hash, &item_info_find_native, item_info_find_native_name},
        {item_info_count_native_hash, &item_info_count_native, item_info_count_native_name},
        {item_info_hash_at_native_hash, &item_info_hash_at_native, item_info_hash_at_native_name},
        {game_image_base_native_hash, &game_image_base_native, game_image_base_native_name},
    };
    for (const auto& entry : entries) {
        if (registry.contains(entry.hash))
            continue;
        const vise_status_t status =
            registry.register_native(entry.hash, entry.handler, &state, entry.name);
        if (status != VISE_OK)
            return status;
    }
    return VISE_OK;
}

} // namespace vise::core
