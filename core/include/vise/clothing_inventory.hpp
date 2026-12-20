#pragma once

// Binary-verified GTA VI 1.0.2.1 Wardrobe & Clothing Inventory API.
//
// Reads the protagonist's CInventory::Ext4 clothing container (*(inv + 0x90))
// and grants clothing items through the game's CreateInvItem / EnqueueAddItem
// transaction pipeline with SEH fault guards, prologue verification, duplicate
// suppression, and per-tick rate limiting.
//
// Built-in natives:
//   VISE::_WARDROBE_ITEM_COUNT(ped)                       -> uint32_t
//   VISE::_WARDROBE_GET_ITEM(ped, index)                  -> uint32_t
//   VISE::_WARDROBE_HAS_ITEM(ped, item_hash)              -> bool
//   VISE::_WARDROBE_ADD_ITEM(ped, item_hash, slot_hash)   -> bool
//
// Each native accepts either a single-cell ped / inventory identifier (0 for
// local protagonist, an inventory ID such as 0xC0000002 / 0xC0000003, or a
// single-cell handle) or a 16-byte Ped handle passed as two 64-bit cells
// (ped_lo, ped_hi) before the remaining arguments. A zero high cell paired
// with 0 or an inventory id in the 0xC0 / 0xD0 / 0xB0 / 0xA3 prefix domain
// resolves as the single-cell form. A non-zero high cell is only a ped
// handle and is never reread as an inventory id.

#include <vise.h>
#include <vise/fault_guard.hpp>
#include <vise/native_registry.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace vise::core {

inline constexpr uint64_t wardrobe_item_count_native_hash = 0x5649534557524443ull; // "VISEWRDC"
inline constexpr const char* wardrobe_item_count_native_name = "VISE::_WARDROBE_ITEM_COUNT";

inline constexpr uint64_t wardrobe_get_item_native_hash = 0x5649534557524447ull; // "VISEWRDG"
inline constexpr const char* wardrobe_get_item_native_name = "VISE::_WARDROBE_GET_ITEM";

inline constexpr uint64_t wardrobe_has_item_native_hash = 0x5649534557524448ull; // "VISEWRDH"
inline constexpr const char* wardrobe_has_item_native_name = "VISE::_WARDROBE_HAS_ITEM";

inline constexpr uint64_t wardrobe_add_item_native_hash = 0x5649534557524441ull; // "VISEWRDA"
inline constexpr const char* wardrobe_add_item_native_name = "VISE::_WARDROBE_ADD_ITEM";

// Fork additions (native store & wardrobe work): read-only views of the game's
// item info table (CItemInfoManager, the table inventory items point into).
//   VISE::_ITEM_INFO_FIND(item_hash) -> u64 address of the item's info, 0 when unknown
//   VISE::_ITEM_INFO_COUNT()         -> u32 number of item infos
//   VISE::_ITEM_INFO_HASH_AT(index)  -> u32 item hash at a sorted index
inline constexpr uint64_t item_info_find_native_hash = 0x564953454954464Eull; // "VISEITFN"
inline constexpr const char* item_info_find_native_name = "VISE::_ITEM_INFO_FIND";
inline constexpr uint64_t item_info_count_native_hash = 0x5649534549544354ull; // "VISEITCT"
inline constexpr const char* item_info_count_native_name = "VISE::_ITEM_INFO_COUNT";
inline constexpr uint64_t item_info_hash_at_native_hash = 0x5649534549544841ull; // "VISEITHA"
inline constexpr const char* item_info_hash_at_native_name = "VISE::_ITEM_INFO_HASH_AT";
// VISE::_GAME_IMAGE_BASE() -> u64 load address of game_scarlett_master.exe (for vise.memory.read).
inline constexpr uint64_t game_image_base_native_hash = 0x5649534547424153ull; // "VISEGBAS"
inline constexpr const char* game_image_base_native_name = "VISE::_GAME_IMAGE_BASE";

// 1.0.2.1: item info lookup 0x03339ED0 loads the manager from .data 0x0ABB75A0
// (mov rax, [rip+0x0787D6C0] at 0x03339ED9); 0x00B1ED80 binary-searches
// entries at [mgr+0x58], u16 count at [mgr+0x60], stride 0x68, key u32 at +0,
// info = entry + 8.
inline constexpr uintptr_t item_info_manager_rva_1_0_2_1 = 0x0ABB75A0u;
inline constexpr uintptr_t item_info_lookup_rva_1_0_2_1 = 0x03339ED0u;
inline constexpr std::array<uint8_t, 16> item_info_lookup_prologue_1_0_2_1 = {
    0x48u, 0x83u, 0xECu, 0x28u, 0x48u, 0x85u, 0xD2u, 0x75u,
    0x19u, 0x48u, 0x8Bu, 0x05u, 0xC0u, 0xD6u, 0x87u, 0x07u};
inline constexpr std::size_t item_info_entries_offset = 0x58u;
inline constexpr std::size_t item_info_count_offset = 0x60u;
inline constexpr std::size_t item_info_stride = 0x68u;

// Default slot sentinel (SLOTID_NONE) used when slot_hash == 0.
inline constexpr uint32_t wardrobe_default_slot_hash = 0xA1212100u;

// Default transaction reason passed to EnqueueAddItem.
inline constexpr uint32_t wardrobe_default_add_reason = 0u;

// Per-tick grant cap protecting the fixed-size Msg_add / clothing item pools.
inline constexpr uint32_t wardrobe_max_grants_per_tick = 6u;

// Upper bound on Ext4 child traversal to guard against corrupted memory.
inline constexpr uint32_t wardrobe_max_ext4_items = 4096u;

// Binary-verified 1.0.2.1 struct field offsets (game_scarlett_master.exe).
inline constexpr std::size_t cinventory_ext4_offset = 0x90u;
inline constexpr std::size_t ext4_items_ptr_offset = 0x08u;
inline constexpr std::size_t ext4_count_offset = 0x10u;
inline constexpr std::size_t ext4_guid_offset = 0x20u;
inline constexpr std::size_t inv_item_guid_offset = 0x20u;
inline constexpr std::size_t inv_item_parent_offset = 0x30u;
inline constexpr std::size_t inv_item_info_offset = 0x38u;
inline constexpr std::size_t item_info_hash_offset = 0x08u;
inline constexpr std::size_t inv_item_slot_hash_offset = 0x40u;
inline constexpr std::size_t inv_item_equipped_flags_offset = 0x44u;
inline constexpr std::size_t cped_ecs_id_offset = 0x9Cu;

// Verified 1.0.2.1 RVAs and prologues from game_scarlett_master.exe.
struct ClothingInventoryOffsets {
    uintptr_t local_inventory = 0x02EDE700u;
    uintptr_t inventory_from_ecs_id = 0x004DD470u;
    uintptr_t ped_from_handle = 0x0526E340u;
    uintptr_t inventory_manager = 0x0A922BD8u;
    uintptr_t inventory_by_id = 0x00B44D50u;
    uintptr_t create_inv_item = 0x00D302C0u;
    uintptr_t enqueue_add_item = 0x02ED7000u;
    uintptr_t mirror_add = 0x02EE6830u;
    uintptr_t no_transaction_id = 0x0AB3CD80u;
};

inline constexpr ClothingInventoryOffsets clothing_inventory_offsets_1_0_2_1{};

inline constexpr std::array<uint8_t, 8> clothing_local_inventory_prologue_1_0_2_1 = {
    0x48u, 0x8Bu, 0x05u, 0x31u, 0x87u, 0xC7u, 0x07u, 0x48u};
inline constexpr std::array<uint8_t, 16> clothing_inventory_from_ecs_prologue_1_0_2_1 = {
    0x48u, 0x83u, 0xECu, 0x28u, 0xE8u, 0x17u, 0x00u, 0x00u,
    0x00u, 0x48u, 0x85u, 0xC0u, 0x74u, 0x09u, 0x48u, 0x8Bu};
inline constexpr std::array<uint8_t, 16> clothing_ped_from_handle_prologue_1_0_2_1 = {
    0x56u, 0x48u, 0x83u, 0xECu, 0x20u, 0xE8u, 0x86u, 0x8Fu,
    0x1Cu, 0xFBu, 0x48u, 0x85u, 0xC0u, 0x74u, 0x1Eu, 0x48u};
inline constexpr std::array<uint8_t, 16> clothing_inventory_by_id_prologue_1_0_2_1 = {
    0x56u, 0x57u, 0x53u, 0x48u, 0x83u, 0xECu, 0x20u, 0x48u,
    0x8Du, 0xB1u, 0x00u, 0x78u, 0x00u, 0x00u, 0x48u, 0x89u};
inline constexpr std::array<uint8_t, 16> clothing_create_inv_item_prologue_1_0_2_1 = {
    0x48u, 0x83u, 0xECu, 0x38u, 0x89u, 0xD0u, 0x48u, 0x89u,
    0xCAu, 0x48u, 0x8Bu, 0x49u, 0x10u, 0x44u, 0x89u, 0x4Cu};
inline constexpr std::array<uint8_t, 16> clothing_enqueue_add_item_prologue_1_0_2_1 = {
    0x41u, 0x57u, 0x41u, 0x56u, 0x56u, 0x57u, 0x55u, 0x53u,
    0x48u, 0x83u, 0xECu, 0x58u, 0x49u, 0x8Bu, 0x00u, 0x44u};
inline constexpr std::array<uint8_t, 16> clothing_mirror_add_prologue_1_0_2_1 = {
    0x41u, 0x56u, 0x56u, 0x57u, 0x53u, 0x48u, 0x83u, 0xECu,
    0x38u, 0x48u, 0x89u, 0xD3u, 0x48u, 0x89u, 0xCAu, 0x48u};

struct ClothingInventoryGame {
    void* (*local_inventory)() = nullptr;
    void* (*inventory_from_ecs_id)(uint32_t ecs_id) = nullptr;
    void* (*ped_from_handle)(const uint64_t* handle_16b) = nullptr;
    void* const* inventory_manager = nullptr;
    void* (*inventory_by_id)(void* manager, uint32_t inv_id) = nullptr;
    void* (*create_inv_item)(void* dst_inv, uint32_t item_hash, const void* parent_guid_16b,
                             uint32_t slot_hash) = nullptr;
    void (*enqueue_add_item)(void* dst_inv, uint32_t* out_err, void* new_item, bool notify,
                             uint32_t reason) = nullptr;
    void (*mirror_add)(uint32_t* out_err, void* src_inv, void* src_item, uint32_t reason) = nullptr;
    const uint32_t* no_transaction_id = nullptr;
    void* const* item_info_manager = nullptr; // nullptr when the lookup bytes differ
    uintptr_t image_base = 0u;
};

using ClothingInventoryLog = void (*)(bool warn, const char* line);
using ClothingInventoryFaultCallback = void (*)(const char* step, const void* target,
                                                const FaultReport& report) noexcept;
using ClothingInventoryThreadReady = bool (*)() noexcept;
using ClothingInventoryTickFn = uint64_t (*)() noexcept;

struct ClothingInventoryNative {
    ClothingInventoryGame game{};
    ClothingInventoryThreadReady thread_ready = nullptr;
    ClothingInventoryTickFn current_tick = nullptr;
    ClothingInventoryLog log = nullptr;
    ClothingInventoryFaultCallback on_fault = nullptr;
    std::atomic<bool> disabled{false};
    std::atomic<uint64_t> fallback_tick{0u};

    std::mutex rate_mutex{};
    bool rate_window_initialized = false;
    uint64_t rate_limit_tick = 0u;
    uint32_t grants_in_tick = 0u;
};

// Verifies the 1.0.2.1 prologues of CreateInvItem, EnqueueAddItem, and MirrorAdd.
bool verify_clothing_inventory_prologues(const uint8_t* create_inv_item_bytes,
                                         std::size_t create_inv_item_size,
                                         const uint8_t* enqueue_add_item_bytes,
                                         std::size_t enqueue_add_item_size,
                                         const uint8_t* mirror_add_bytes,
                                         std::size_t mirror_add_size) noexcept;

// Resolves verified 1.0.2.1 wardrobe inventory functions against `image_base`.
// Returns nullptr on success, or a diagnostic reason string on mismatch/fault.
const char* resolve_clothing_inventory(uintptr_t image_base, uint32_t image_size,
                                       ClothingInventoryGame& out) noexcept;

// Resolves using explicit offsets (primarily for deterministic unit testing).
const char* resolve_clothing_inventory_with_offsets(uintptr_t image_base, uint32_t image_size,
                                                    const ClothingInventoryOffsets& offsets,
                                                    ClothingInventoryGame& out) noexcept;

// Advances the internal fallback tick counter (used when current_tick is unset).
void wardrobe_advance_tick(ClothingInventoryNative& state) noexcept;

// Direct C++ API backed by guarded CInventory::Ext4 traversal and transaction grant.
uint32_t wardrobe_item_count(ClothingInventoryNative& state, uint64_t ped_lo, uint64_t ped_hi = 0u,
                             bool has_hi = false) noexcept;
uint32_t wardrobe_get_item(ClothingInventoryNative& state, uint64_t ped_lo, uint32_t index,
                           uint64_t ped_hi = 0u, bool has_hi = false) noexcept;
bool wardrobe_has_item(ClothingInventoryNative& state, uint64_t ped_lo, uint32_t item_hash,
                       uint64_t ped_hi = 0u, bool has_hi = false) noexcept;
bool wardrobe_add_item(ClothingInventoryNative& state, uint64_t ped_lo, uint32_t item_hash,
                       uint32_t slot_hash = 0u, uint64_t ped_hi = 0u, bool has_hi = false) noexcept;

// Fork: guarded reads of the item info table.
uint64_t item_info_find(ClothingInventoryNative& state, uint32_t item_hash) noexcept;
uint32_t item_info_count(ClothingInventoryNative& state) noexcept;
uint32_t item_info_hash_at(ClothingInventoryNative& state, uint32_t index) noexcept;

// Built-in native handlers.
vise_status_t wardrobe_item_count_native(void* user, NativeCallContext& ctx) noexcept;
vise_status_t wardrobe_get_item_native(void* user, NativeCallContext& ctx) noexcept;
vise_status_t wardrobe_has_item_native(void* user, NativeCallContext& ctx) noexcept;
vise_status_t wardrobe_add_item_native(void* user, NativeCallContext& ctx) noexcept;

// Registers all four VISE::_WARDROBE_* built-in natives into `registry`.
vise_status_t register_clothing_inventory_natives(NativeRegistry& registry,
                                                  ClothingInventoryNative& state) noexcept;

} // namespace vise::core
