// Mod-defined clothing items for the game's own wardrobe.
// See native_items.hpp for the natives. Game 1.0.2.1 addresses:
//   0x0ABB75A0  item info manager slot (entries +0x58, u16 count +0x60, stride 0x68)
//   0x00B1ED80  item info lookup (mgr, hash) -> entry + 8 or null
//   0x02EBAE30  item factory (desc): desc+0 GUID, +0x38 hash, +0x3C slot, +0x60 info
//   0x0ABB8E50  item set db slot (records +0x10, u16 count +0x18, stride 0x28)
//   0x02EDE700  local player inventory
// Wardrobe container = *(inv + 0x90): children at +0x08, u16 count at +0x10.
// Item: +0x20 GUID (16 bytes), +0x38 info, +0x40 slot hash.
#include <vise/native_items.hpp>
#include <vise/sorted_table.hpp>
#include <vise/weapon_register.hpp>
#if defined(_WIN32) && defined(_MSC_VER) && defined(_M_X64)
#include <vise/fault_guard.hpp>
#include <vise/jump_hook.hpp>
#include "native_clothing_memory.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef exception_code

#include <algorithm>
#include <array>
#include <charconv>
#include <cerrno>
#include <cstdint>
#include <string_view>
#include <stdexcept>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

namespace vise::core {
namespace {

constexpr uintptr_t manager_rva = 0x0ABB75A0u;
constexpr uintptr_t lookup_rva = 0x00B1ED80u;
constexpr uintptr_t factory_rva = 0x02EBAE30u;
constexpr uintptr_t set_db_rva = 0x0ABB8E50u;
constexpr uintptr_t local_inventory_rva = 0x02EDE700u;
constexpr uintptr_t guid_find_rva = 0x05416470u;   // (core, guid*) -> item or null
constexpr uintptr_t guid_insert_rva = 0x01791CF0u; // (core + 0x60, out*, guid*)

constexpr std::array<uint8_t, 16> lookup_bytes{0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x89, 0xD6,
                                               0x48, 0x89, 0xCF, 0xE8, 0x80, 0xFB, 0xE1, 0xFF};
constexpr std::array<uint8_t, 11> factory_bytes{0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                                                0x30, 0x48, 0x8B, 0x79, 0x60};
// mov rax,[rip+disp32] / test rax,rax / je +0B / mov ecx,[rax+0x9C]: disp32 not checked.
constexpr std::array<uint8_t, 3> inv_bytes_a{0x48, 0x8B, 0x05};
constexpr std::array<uint8_t, 9> inv_bytes_b{0x48, 0x85, 0xC0, 0x74, 0x0B, 0x8B, 0x88, 0x9C, 0x00};

constexpr std::array<uint8_t, 16> guid_find_bytes{0x48, 0x83, 0x3A, 0x00, 0x74, 0x18, 0x48, 0x83,
                                                  0x7A, 0x08, 0x00, 0x49, 0x89, 0xD0, 0x74, 0x0E};
constexpr std::array<uint8_t, 15> guid_insert_bytes{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                                    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30};

constexpr std::size_t entry_size = 0x68u;
constexpr std::size_t max_items = 256u;

using LookupFn = void* (*)(void* mgr, uint32_t hash);
using FactoryFn = void* (*)(void* desc);
using LocalInventoryFn = void* (*)();
using VoidFn2 = void (*)(void*, uint64_t);
using AddChildFn = uint8_t (*)(void* parent, void* item, uint32_t slot);
using GuidFindFn = void* (*)(void* core, const void* guid);
using GuidInsertFn = void (*)(void* map, void* out, const void* guid);

struct ModItem {
    std::atomic<uint32_t> hash{0u};
    uint8_t* entry = nullptr; // entry_size bytes, never freed
    // UI data (script thread only): the hash whose UI entry is copied (the
    // template, or the item itself when the game has its own UI entry), the
    // text hash shown as its name (0 = the source's own name).
    uint32_t ui_source = 0u;
    uint32_t template_hash = 0u;
    uint32_t name_text = 0u;
    // Icon key swap applied to the cloned UI raw records (0 = keep).
    uint64_t icon_from = 0u;
    uint64_t icon_to = 0u;
    uint32_t last_icon_swapped = 0u;
    // Set once ui_apply has looked for the game's own UI entry of the hash
    // (items registered from the preload list get their UI data later, on
    // the script thread).
    bool ui_seen = false;
    bool name_dirty = false;
    // UI data to put in at the next flush (script thread only). Each change to
    // the UI table copies all of it and the old copy is never freed, so new
    // items and names are gathered and go in together (flush_ui).
    bool ui_queued = false;
    // UNLOCK_IS_UNLOCK_FLAG_SET (flag hook): 1 = the game said no and we
    // said yes; logged once on the script thread.
    std::atomic<uint8_t> flag_seen{0u};
    uint8_t flag_logged = 0u;
};

// A mod text: what the text lookup hook answers for `hash`.
struct ModText {
    std::atomic<uint32_t> hash{0u};
    std::atomic<const char*> words{nullptr}; // never freed
};
constexpr std::size_t max_texts = 256u;

// UNLOCK_IS_VISIBLE / UNLOCK_IS_UNLOCKED implementations (hash, u32) -> bool.
// The wardrobe lists an item, and shows a tab, only when the item is visible
// in the unlock table; mod items have no unlock record, so answer yes for them.
constexpr uintptr_t unlock_visible_rva = 0x044D2510u;
constexpr uintptr_t unlock_unlocked_rva = 0x01500390u;
// UNLOCK_IS_UNLOCK_FLAG_SET impl (handler 0x044CB810): the same lookup with mask
// 8. The store's purchase check (shared.cs type_038FA463B2307109.Method_74,
// via func_72F83D / func_616ACB) gives state 5 when it is false; the row then
// reads text 0x92CA49B3 (func_0804F8, "currently sold out") and is disabled.
constexpr uintptr_t unlock_flag_rva = 0x020F4290u;
constexpr std::array<uint8_t, 9> unlock_bytes{0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x3D};
using UnlockFn = bool (*)(uint32_t hash, uint32_t arg);
// The inventory transaction's unlock check (item, flag mask byte*, error list)
// -> bool. Buying, and later steps of the same transaction (0x02ED24A0,
// 0x02ED2909, 0x02ED3F1A ...), ask it whether the item is unlocked. It reads
// the unlock table directly (0x006132A0 / 0x006132B0), so the hooks above
// never see it; without an unlock record a purchase fails with 0xB1362542.
constexpr uintptr_t acquire_check_rva = 0x02EC3CA0u;
// push r14 / push rsi / push rdi / push rbx (5 bytes, moved) / sub rsp,0x98
constexpr std::array<uint8_t, 12> acquire_check_bytes{0x41, 0x56, 0x56, 0x57, 0x53, 0x48,
                                                      0x81, 0xEC, 0x98, 0x00, 0x00, 0x00};
using AcquireCheckFn = bool (*)(uint32_t hash, uint8_t* mask, void* errors);

struct PreloadEntry {
    uint32_t hash = 0u;
    uint32_t template_hash = 0u;
    std::atomic<bool> done{false};
};
constexpr std::size_t max_preload = 64u;

struct State {
    uintptr_t base = 0u;
    uint32_t image_size = 0u;
    NativeItemsThreadReady thread_ready = nullptr;
    NativeItemsLog log = nullptr;
    JumpHook hook;
    std::atomic<void*> original{nullptr};
    bool hook_tried = false;
    std::atomic<bool> disabled{false};
    std::atomic<bool> stopping{false};
    std::array<ModItem, max_items> items{};
    std::atomic<uint32_t> item_count{0u};
    bool ui_ok = false; // the game allocator matched: UI data cloning offered
    uint64_t last_keep_ms = 0u;
    uint64_t last_flush_ms = 0u;
    bool text_ok = false; // the text lookup matched: text natives offered
    JumpHook text_hook;
    std::atomic<void*> text_original{nullptr};
    bool text_hook_tried = false;
    std::array<ModText, max_texts> texts{};
    std::atomic<uint32_t> text_count{0u};
    JumpHook visible_hook;
    JumpHook unlocked_hook;
    std::atomic<void*> visible_original{nullptr};
    std::atomic<void*> unlocked_original{nullptr};
    JumpHook flag_hook;
    std::atomic<void*> flag_original{nullptr};
    JumpHook acquire_hook;
    std::atomic<void*> acquire_original{nullptr};
    std::atomic<uint32_t> acquire_logged{0u};
    bool unlock_hooks_tried = false;
    // Serializes hook installs and item appends: the preload worker and the
    // item load hook add items off the script thread.
    std::mutex add_mu;
    // Preload list (vise_item_preload.txt next to vise_core.dll): items to
    // register before the story save loads, so loaded items aren't dropped.
    std::wstring preload_path;
    std::array<PreloadEntry, max_preload> preload{};
    uint32_t preload_count = 0u;              // fixed once the worker starts
    std::atomic<uint32_t> preload_pending{0u}; // entries not registered yet
    bool load_ok = false;                      // the item load prologue matched
    JumpHook load_hook;
    std::atomic<void*> load_original{nullptr};
};

State* g_state = nullptr; // never freed: the hook may run on any thread

void logf(bool warn, const char* fmt, ...) noexcept
{
    if (!g_state || !g_state->log)
        return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    try { g_state->log(warn, line); } catch (...) {}
}

uint8_t* find_mod_entry(uint32_t hash) noexcept
{
    State* s = g_state;
    const uint32_t n = s->item_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->items[i].hash.load(std::memory_order_relaxed) == hash)
            return s->items[i].entry;
    }
    return nullptr;
}

ModItem* find_mod_item(uint32_t hash) noexcept
{
    State* s = g_state;
    const uint32_t n = s->item_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->items[i].hash.load(std::memory_order_relaxed) == hash)
            return &s->items[i];
    }
    return nullptr;
}

// UI data clone (defined below, with the item set helpers).
int32_t ui_apply(ModItem& item, bool force_name) noexcept;
void set_fault(const char* name, uint32_t a, const FaultReport& r);

void* lookup_detour(void* mgr, uint32_t hash)
{
    auto original = reinterpret_cast<LookupFn>(g_state->original.load(std::memory_order_acquire));
    if (!original || !mgr)
        return nullptr;
    void* found = original(mgr, hash);
    if (found || g_state->stopping)
        return found;
    uint8_t* e = find_mod_entry(hash);
    return e ? e + 8u : nullptr;
}

bool visible_detour(uint32_t hash, uint32_t arg)
{
    if (!g_state->stopping.load(std::memory_order_acquire) && find_mod_entry(hash))
        return true;
    auto original = reinterpret_cast<UnlockFn>(g_state->visible_original.load(std::memory_order_acquire));
    return original ? original(hash, arg) : false;
}

bool unlocked_detour(uint32_t hash, uint32_t arg)
{
    if (!g_state->stopping.load(std::memory_order_acquire) && find_mod_entry(hash))
        return true;
    auto original = reinterpret_cast<UnlockFn>(g_state->unlocked_original.load(std::memory_order_acquire));
    return original ? original(hash, arg) : false;
}

bool flag_detour(uint32_t hash, uint32_t arg)
{
    auto original = reinterpret_cast<UnlockFn>(g_state->flag_original.load(std::memory_order_acquire));
    const bool r = original ? original(hash, arg) : false;
    if (r || g_state->stopping.load(std::memory_order_acquire))
        return r;
    ModItem* it = find_mod_item(hash);
    if (!it)
        return false;
    uint8_t want = 0u;
    it->flag_seen.compare_exchange_strong(want, 1u, std::memory_order_relaxed);
    return true;
}

bool acquire_detour(uint32_t hash, uint8_t* mask, void* errors)
{
    if (!g_state->stopping.load(std::memory_order_acquire) && find_mod_entry(hash)) {
        if (g_state->acquire_logged.fetch_add(1u, std::memory_order_relaxed) < 8u)
            logf(false, "VISE item %08X: the purchase's unlock check answered yes", hash);
        return true;
    }
    auto original = reinterpret_cast<AcquireCheckFn>(g_state->acquire_original.load(std::memory_order_acquire));
    return original ? original(hash, mask, errors) : false;
}

void ensure_unlock_hooks()
{
    State* s = g_state;
    if (s->unlock_hooks_tried)
        return;
    s->unlock_hooks_tried = true;
    const struct {
        uintptr_t rva;
        void* detour;
        JumpHook* hook;
        std::atomic<void*>* original;
        const char* name;
    } hooks[] = {
        {unlock_visible_rva, reinterpret_cast<void*>(&visible_detour), &s->visible_hook, &s->visible_original,
         "unlock visible"},
        {unlock_unlocked_rva, reinterpret_cast<void*>(&unlocked_detour), &s->unlocked_hook, &s->unlocked_original,
         "unlock unlocked"},
        {unlock_flag_rva, reinterpret_cast<void*>(&flag_detour), &s->flag_hook, &s->flag_original,
         "unlock flag set"},
    };
    for (const auto& h : hooks) {
        std::string err;
        const bool ok = native_clothing::install_hook(*h.hook, *h.original, s->base, s->image_size, h.rva,
                                                     h.detour, unlock_bytes, 6u, err);
        logf(!ok, "VISE::_ITEM_INFO_ADD: %s hook %s%s", h.name, ok ? "installed" : "refused: ", ok ? "" : err.c_str());
    }
    std::string err;
    const bool ok = native_clothing::install_hook(s->acquire_hook, s->acquire_original, s->base, s->image_size,
                                                 acquire_check_rva, reinterpret_cast<void*>(&acquire_detour),
                                                 acquire_check_bytes, 5u, err);
    logf(!ok, "VISE::_ITEM_INFO_ADD: purchase unlock check hook %s%s", ok ? "installed" : "refused: ",
         ok ? "" : err.c_str());
}

bool ready() noexcept
{
    return g_state && !g_state->disabled && !g_state->stopping &&
           g_state->thread_ready && g_state->thread_ready();
}

// ---- _ITEM_INFO_ADD -------------------------------------------------------

struct InfoAddCall {
    uintptr_t base;
    uint32_t hash;
    uint32_t template_hash;
    uint8_t template_entry[entry_size]; // out
    bool found_template;
    bool already;                  // out: the game itself knows the hash
};

void info_add_thunk(void* user)
{
    auto& c = *static_cast<InfoAddCall*>(user);
    void* mgr = *reinterpret_cast<void* const*>(c.base + manager_rva);
    if (!mgr)
        return;
    LookupFn original = reinterpret_cast<LookupFn>(g_state->original.load(std::memory_order_acquire));
    if (!original)
        original = reinterpret_cast<LookupFn>(c.base + lookup_rva);
    c.already = original(mgr, c.hash) != nullptr;
    auto* info = static_cast<const uint8_t*>(original(mgr, c.template_hash));
    if (info) {
        std::memcpy(c.template_entry, info - 8u, entry_size);
        uint32_t key = 0u;
        std::memcpy(&key, c.template_entry, sizeof(key));
        c.found_template = key == c.template_hash;
    }
}

bool ensure_hook()
{
    State* s = g_state;
    if (s->hook.installed())
        return true;
    if (s->hook_tried)
        return false;
    s->hook_tried = true;
    std::string err;
    const bool ok = native_clothing::install_hook(s->hook, s->original, s->base, s->image_size, lookup_rva,
                                                  reinterpret_cast<void*>(&lookup_detour), lookup_bytes, 6u, err);
    if (!ok) {
        logf(true, "VISE::_ITEM_INFO_ADD: item lookup hook refused: %s", err.c_str());
        return false;
    }
    logf(false, "VISE::_ITEM_INFO_ADD: item lookup hook installed");
    ensure_unlock_hooks();
    return true;
}

// Registers `hash` as a copy of `template_hash`'s record. Caller holds
// add_mu. ui_now: queue the UI data for the next flush (script thread only);
// otherwise keep_native_items() finds it missing and queues it.
// 1 = ready (or the game has its own record), 0 = refused, -2 = template
// not loaded (yet).
int32_t add_item_locked(uint32_t hash, uint32_t template_hash, bool ui_now)
{
    State* s = g_state;
    if (s->disabled || s->stopping)
        return 0;
    if (find_mod_item(hash))
        return 1;
    try {
        if (!ensure_hook())
            return 0;
    } catch (...) {
        return 0;
    }
    InfoAddCall c{s->base, hash, template_hash, {}, false, false};
    const auto lookup_report = invoke_guarded(info_add_thunk, &c);
    if (lookup_report.faulted) {
        set_fault("VISE::_ITEM_INFO_ADD lookup", hash, lookup_report);
        return 0;
    }
    if (c.already)
        return 1; // the game has its own record: nothing to add
    if (!c.found_template)
        return -2;
    const uint32_t n = s->item_count.load(std::memory_order_relaxed);
    if (n >= max_items)
        return 0;
    auto* entry = static_cast<uint8_t*>(
        ::VirtualAlloc(nullptr, entry_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!entry)
        return 0;
    std::memcpy(entry, c.template_entry, entry_size);
    // entry+0 key, info+0x08 hash. For info+0x28 (outfit/wearable kit hash):
    // preserve the template's kit when `hash` is a synthetic item hash whose
    // own kit does not exist in the title's kit store (0x01A67880), while still
    // setting `hash` when a real kit exists for `hash` (e.g. streamed gloves) or
    // when the template had no kit at +0x28.
    std::memcpy(entry + 0x00u, &hash, 4u);
    std::memcpy(entry + 0x08u + 0x08u, &hash, 4u);
    uint32_t template_kit = 0u;
    std::memcpy(&template_kit, entry + 0x08u + 0x28u, 4u);
    bool hash_has_kit = true;
    constexpr uintptr_t kit_exists_rva = 0x01A67880u;
    constexpr std::array<uint8_t, 5> kit_exists_bytes{0x48, 0x83, 0xEC, 0x28, 0xE8};
    if (template_kit != 0u &&
        native_clothing::bytes_match(s->base, s->image_size, kit_exists_rva,
                                     kit_exists_bytes.data(), kit_exists_bytes.size())) {
        struct KitProbe {
            uintptr_t base;
            uint32_t kit;
            uint8_t exists;
        } kp{s->base, hash, 0u};
        const auto kr = invoke_guarded(
            [](void* u) {
                auto& p = *static_cast<KitProbe*>(u);
                using KitFn = uint8_t (*)(uint8_t, uint32_t);
                p.exists = reinterpret_cast<KitFn>(p.base + kit_exists_rva)(0u, p.kit);
            },
            &kp);
        if (!kr.faulted && kp.exists == 0u)
            hash_has_kit = false;
    }
    if (hash_has_kit)
        std::memcpy(entry + 0x08u + 0x28u, &hash, 4u);
    s->items[n].entry = entry;
    s->items[n].ui_source = template_hash;
    s->items[n].template_hash = template_hash;
    s->items[n].ui_seen = false;
    s->items[n].hash.store(hash, std::memory_order_relaxed);
    s->item_count.store(n + 1u, std::memory_order_release);
    if (ui_now) {
        s->items[n].ui_queued = true;
        logf(false, "VISE::_ITEM_INFO_ADD %08X from %08X ready (UI data queued)", hash, template_hash);
    } else {
        logf(false, "VISE item preload %08X from %08X registered (UI data on the next script tick)", hash,
             template_hash);
    }
    return 1;
}

vise_status_t info_add_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(0);
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t template_hash = static_cast<uint32_t>(ctx.arg_u64(1));
    if (hash == 0u || template_hash == 0u || !ready())
        return VISE_OK;
    if (find_mod_item(hash)) {
        // keep_native_items() puts its UI data back if a table reload drops it
        ctx.set_return_i32(1);
        return VISE_OK;
    }
    int32_t r = 0;
    try {
        std::lock_guard<std::mutex> lock(g_state->add_mu);
        r = add_item_locked(hash, template_hash, true);
    } catch (...) {
        return VISE_OK;
    }
    if (r == -2) {
        logf(true, "VISE::_ITEM_INFO_ADD %08X: template %08X unknown", hash, template_hash);
        return VISE_OK;
    }
    ctx.set_return_i32(r == 1 ? 1 : 0);
    return VISE_OK;
}

// ---- wardrobe ---------------------------------------------------------------

struct Wardrobe {
    void* inv = nullptr;
    uint8_t* ext4 = nullptr;
    uint8_t** items = nullptr;
    uint16_t count = 0u;
};

// Must run under invoke_guarded.
bool read_wardrobe(uintptr_t base, Wardrobe& w)
{
    w.inv = reinterpret_cast<LocalInventoryFn>(base + local_inventory_rva)();
    if (!w.inv)
        return false;
    std::memcpy(&w.ext4, static_cast<uint8_t*>(w.inv) + 0x90u, 8u);
    if (!w.ext4)
        return false;
    std::memcpy(&w.items, w.ext4 + 0x08u, 8u);
    std::memcpy(&w.count, w.ext4 + 0x10u, 2u);
    return w.count <= 4096u && (w.items != nullptr || w.count == 0u);
}

uint32_t item_hash(const uint8_t* item)
{
    const uint8_t* info = nullptr;
    std::memcpy(&info, item + 0x38u, 8u);
    if (!info)
        return 0u;
    uint32_t h = 0u;
    std::memcpy(&h, info + 0x08u, 4u);
    return h;
}

uint32_t item_category_from_info(const uint8_t* info) noexcept
{
    if (!info)
        return 0u;
    uint32_t cat = 0u;
    // In 1.0.2.1 ITEMDATABASE entries (stride 0x68), info = entry + 8;
    // entry + 0x14 (info + 0x0C) holds the item's category hash (e.g.
    // 0xE1452659 T-Shirts, 0x4A82D6BD Watches, 0x851EBBD3 Caps).
    std::memcpy(&cat, info + 0x0Cu, 4u);
    return cat;
}

uint32_t item_category(const uint8_t* item) noexcept
{
    const uint8_t* info = nullptr;
    std::memcpy(&info, item + 0x38u, 8u);
    return item_category_from_info(info);
}

const uint8_t* lookup_info_any(uintptr_t base, uint32_t hash) noexcept
{
    if (uint8_t* mod = find_mod_entry(hash))
        return mod + 8u;
    void* mgr = *reinterpret_cast<void* const*>(base + manager_rva);
    if (!mgr)
        return nullptr;
    LookupFn original = reinterpret_cast<LookupFn>(g_state->original.load(std::memory_order_acquire));
    if (!original)
        original = reinterpret_cast<LookupFn>(base + lookup_rva);
    return static_cast<const uint8_t*>(original(mgr, hash));
}

struct SlotCall {
    uintptr_t base;
    uint32_t hash;
    uint32_t slot; // out
};

void slot_thunk(void* user)
{
    auto& c = *static_cast<SlotCall*>(user);
    Wardrobe w;
    if (!read_wardrobe(c.base, w))
        return;
    for (uint16_t i = 0u; i < w.count; ++i) {
        if (w.items[i] && item_hash(w.items[i]) == c.hash) {
            std::memcpy(&c.slot, w.items[i] + 0x40u, 4u);
            return;
        }
    }
    // Category fallback: if the template/item isn't owned yet in the player's
    // wardrobe, resolve its ITEMDATABASE category (info + 0x0C) and borrow the
    // slot hash from any owned wardrobe item in the same clothing category.
    const uint8_t* info = lookup_info_any(c.base, c.hash);
    const uint32_t target_cat = item_category_from_info(info);
    if (target_cat == 0u)
        return;
    for (uint16_t i = 0u; i < w.count; ++i) {
        if (w.items[i] && item_category(w.items[i]) == target_cat) {
            std::memcpy(&c.slot, w.items[i] + 0x40u, 4u);
            if (c.slot != 0u)
                return;
        }
    }
}

vise_status_t slot_of_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 1u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(0u);
    if (!ready())
        return VISE_OK;
    SlotCall c{g_state->base, static_cast<uint32_t>(ctx.arg_u64(0)), 0u};
    const auto report = invoke_guarded(slot_thunk, &c);
    if (report.faulted)
        set_fault("VISE::_WARDROBE_SLOT_OF", c.hash, report);
    else
        ctx.set_return_u64(c.slot);
    return VISE_OK;
}

struct GrantCall {
    uintptr_t base;
    uint32_t hash;
    uint32_t slot;
    uint32_t mode;
    uint8_t* entry;
    int32_t result;
    const char* step;
    uint32_t template_hash = 0u;
    uint32_t variant = 0u; // 0 = copy the template item's pair as it is
    uint64_t owner = 0u;   // out: the key pair written (or kept)
};

// Items carry a key pair at +0x50 (a secondary base at +0x48: vtable, then two
// u32 of hash type 0xC2286F01, null when both are 0; 0x02EE3AF0 is its
// IsNull). Owned wardrobe items have it set (the watch: {0, 0x44E21C90}); a
// factory-made item has it null, and the wardrobe screen skips such items.
// The high word is the item's variant: the save keeps it per item (inventory
// clothing column 0x9DAC6294). With `variant` != 0 the pair becomes
// {template item's low word (0 when none), variant}; with 0 the template
// item's pair is copied as it is. keep: leave a pair that is already set
// (an item loaded from the save, or granted before) alone.
void set_owner(const Wardrobe& w, uint32_t template_hash, uint32_t variant, uint8_t* item, bool keep,
               uint64_t& owner) noexcept
{
    std::memcpy(&owner, item + 0x50u, 8u);
    if (keep && owner != 0u)
        return;
    uint64_t from = 0u;
    if (template_hash != 0u) {
        for (uint16_t i = 0u; i < w.count; ++i) {
            const uint8_t* t = w.items[i];
            if (t && t != item && item_hash(t) == template_hash) {
                std::memcpy(&from, t + 0x50u, 8u);
                break;
            }
        }
    }
    if (from == 0u) {
        const uint32_t target_cat = item_category(item);
        if (target_cat != 0u) {
            for (uint16_t i = 0u; i < w.count; ++i) {
                const uint8_t* t = w.items[i];
                if (t && t != item && item_category(t) == target_cat) {
                    uint64_t cand = 0u;
                    std::memcpy(&cand, t + 0x50u, 8u);
                    if (cand != 0u) {
                        from = cand;
                        break;
                    }
                }
            }
        }
    }
    if (variant != 0u)
        from = (from & 0xFFFFFFFFull) | (static_cast<uint64_t>(variant) << 32);
    if (from != 0u) {
        std::memcpy(item + 0x50u, &from, 8u);
        owner = from;
    }
}

// The inventory's GUID map (core + 0x60: u32 groups, u32 size, groups pointer;
// 16 slots of 0x18 bytes after a 0x10 control block per 0x190-byte group,
// slot +0x10 GUID, +0x20 item). The menu reads items through it. Registers
// `item` the way the game's own add (0x00CEE290) does. Must run under invoke_guarded.
// The inventory core whose GUID map holds the wardrobe container itself.
uint8_t* find_core(uintptr_t base, const Wardrobe& w)
{
    auto find = reinterpret_cast<GuidFindFn>(base + guid_find_rva);
    uint8_t* candidates[2] = {nullptr, static_cast<uint8_t*>(w.inv)};
    std::memcpy(&candidates[0], static_cast<uint8_t*>(w.inv) + 0x10u, 8u);
    for (uint8_t* cand : candidates) {
        if (cand && find(cand, w.ext4 + 0x20u) == w.ext4)
            return cand;
    }
    return nullptr;
}

int32_t register_guid(uintptr_t base, const Wardrobe& w, uint8_t* item)
{
    auto find = reinterpret_cast<GuidFindFn>(base + guid_find_rva);
    uint8_t* core = find_core(base, w);
    if (!core)
        return -8;
    if (void* existing = find(core, item + 0x20u))
        return existing == item ? 0 : -11;
    struct Out {
        uint8_t* groups;
        uint32_t cap;
        uint32_t idx;
        uint8_t inserted;
        uint8_t pad[7];
    } out{};
    reinterpret_cast<GuidInsertFn>(base + guid_insert_rva)(core + 0x60u, &out, item + 0x20u);
    if (!out.inserted || !out.groups || out.idx >= out.cap || out.cap > 0x1000000u)
        return -9;
    uint8_t* slot = out.groups + static_cast<std::size_t>(out.idx >> 4) * 0x190u +
                    static_cast<std::size_t>(out.idx & 0xFu) * 0x18u;
    std::memcpy(slot + 0x10u, item + 0x20u, 16u);
    std::memcpy(slot + 0x20u, &item, 8u);
    return find(core, item + 0x20u) == item ? 0 : -10;
}

void grant_thunk(void* user)
{
    auto& c = *static_cast<GrantCall*>(user);
    c.step = "wardrobe";
    Wardrobe w;
    if (!read_wardrobe(c.base, w)) {
        c.result = -2;
        return;
    }
    const uint64_t guid_hi = 0x8000000000000000ull;
    const uint64_t guid_lo = 0x5649534500000000ull | c.hash; // "VISE" + hash: stable per item
    // Already owned: an item of this hash in the wardrobe container (granted
    // earlier, loaded from the save, or the game's own), or our GUID already
    // in the inventory's GUID map (loaded from the save into some container).
    // Never a second copy; a pair already set (the save's variant) is kept.
    for (uint16_t i = 0u; i < w.count; ++i) {
        if (w.items[i] && item_hash(w.items[i]) == c.hash) {
            c.step = "owner";
            set_owner(w, c.template_hash, c.variant, w.items[i], true, c.owner);
            c.step = "register guid";
            const int32_t reg = register_guid(c.base, w, w.items[i]);
            c.result = reg == 0 ? 1 : reg;
            return;
        }
    }
    c.step = "guid lookup";
    uint8_t* core = find_core(c.base, w);
    if (!core) {
        c.result = -8;
        return;
    }
    {
        uint64_t guid[2] = {guid_hi, guid_lo};
        auto* known = static_cast<uint8_t*>(reinterpret_cast<GuidFindFn>(c.base + guid_find_rva)(core, guid));
        if (known) {
            if (item_hash(known) != c.hash) {
                c.result = -11; // our GUID on another item: leave it alone
                return;
            }
            c.step = "owner";
            set_owner(w, c.template_hash, c.variant, known, true, c.owner);
            c.result = 1;
            return;
        }
    }
    c.step = "factory";
    alignas(16) uint8_t desc[0x100];
    std::memset(desc, 0, sizeof(desc));
    std::memcpy(desc + 0x00u, &guid_hi, 8u);
    std::memcpy(desc + 0x08u, &guid_lo, 8u);
    std::memcpy(desc + 0x38u, &c.hash, 4u);
    std::memcpy(desc + 0x3Cu, &c.slot, 4u);
    uint8_t* info = c.entry + 8u;
    std::memcpy(desc + 0x60u, &info, 8u);
    auto* item = static_cast<uint8_t*>(reinterpret_cast<FactoryFn>(c.base + factory_rva)(desc));
    if (!item) {
        c.result = -4;
        return;
    }
    std::memcpy(item + 0x40u, &c.slot, 4u);
    void** vt = nullptr;
    std::memcpy(&vt, item, 8u);
    c.step = "set id";
    if (!vt || reinterpret_cast<uintptr_t>(vt[0x80 / 8]) != c.base + 0x02EBB700u ||
        !native_clothing::image_range(c.base, g_state->image_size,
            reinterpret_cast<uintptr_t>(vt[0x18 / 8]) - c.base, 1u)) {
        c.result = -4;
        return;
    }
    reinterpret_cast<VoidFn2>(vt[0x80 / 8])(item, 1u);
    c.step = "owner";
    set_owner(w, c.template_hash, c.variant, item, false, c.owner);
    c.step = "add child";
    void** pvt = nullptr;
    std::memcpy(&pvt, w.ext4, 8u);
    if (!pvt || reinterpret_cast<uintptr_t>(pvt[0x48 / 8]) != c.base + 0x02EBB590u) {
        reinterpret_cast<VoidFn2>(vt[0x18 / 8])(item, 1u);
        c.result = -5;
        return;
    }
    const uint8_t ok = reinterpret_cast<AddChildFn>(pvt[0x48 / 8])(w.ext4, item, c.slot);
    if (!ok) {
        reinterpret_cast<VoidFn2>(vt[0x18 / 8])(item, 1u);
        c.result = -5;
        return;
    }
    c.step = "register guid";
    c.result = register_guid(c.base, w, item);
}

vise_status_t grant_common(NativeCallContext& ctx, uint32_t variant) noexcept
{
    ctx.set_return_i32(-1);
    if (!ready())
        return VISE_OK;
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    uint8_t* entry = find_mod_entry(hash);
    if (!entry) {
        ctx.set_return_i32(-3);
        return VISE_OK;
    }
    GrantCall c{g_state->base, hash, static_cast<uint32_t>(ctx.arg_u64(1)),
                static_cast<uint32_t>(ctx.arg_u64(2)), entry, -1, ""};
    if (const ModItem* mi = find_mod_item(hash))
        c.template_hash = mi->template_hash;
    c.variant = variant;
    if (c.slot == 0u) { // callers pass the slot (see _WARDROBE_SLOT_OF)
        ctx.set_return_i32(-7);
        return VISE_OK;
    }
    const FaultReport r = invoke_guarded(grant_thunk, &c);
    if (r.faulted) {
        g_state->disabled = true;
        logf(true, "VISE::_WARDROBE_GRANT %08X faulted at %s (code %08X ip %llX addr %llX); item natives off",
             hash, c.step, r.exception_code, static_cast<unsigned long long>(r.fault_ip - g_state->base),
             static_cast<unsigned long long>(r.fault_addr));
        ctx.set_return_i32(-6);
        return VISE_OK;
    }
    logf(false, "VISE::_WARDROBE_GRANT %08X slot %08X mode %u variant %08X -> %d (owner pair %016llX, template %08X)",
         hash, c.slot, c.mode, variant, c.result, static_cast<unsigned long long>(c.owner), c.template_hash);
    ctx.set_return_i32(c.result);
    return VISE_OK;
}

// VISE::_WARDROBE_GRANT(hash, slot, mode): the template item's pair as it is.
vise_status_t grant_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 3u)
        return VISE_ERR_INVALID_ARG;
    return grant_common(ctx, 0u);
}

// VISE::_WARDROBE_GRANT_V(hash, slot, mode, variant): the item's own variant.
vise_status_t grant_v_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 4u)
        return VISE_ERR_INVALID_ARG;
    return grant_common(ctx, static_cast<uint32_t>(ctx.arg_u64(3)));
}

// ---- item sets ------------------------------------------------------------
//
// Set db = *(base + set_db_rva): records at +0x10 (stride 0x28), u16 count at +0x18.
// Record: +0 u32 set hash, +0x08 node pointer array, +0x10 u16 count.
// Node: +0 u32 key, +0x18 children pointer array, +0x20 u16 child count,
//       +0x28 entries, +0x30 u16 entry count, +0x32 u16 entry capacity.
// Entry (0x18 bytes): u32 item hash, u32 tag, 16 zero bytes.
// New arrays are built in full, then published pointer first, count second,
// so a reader on another thread sees either the old list or a valid prefix of
// the new one. Nothing is ever freed: the game may still hold the old arrays.

constexpr std::size_t set_record_stride = 0x28u;
constexpr std::size_t set_entry_size = 0x18u;
// Parser metadata identifies the node as a 0x38-byte structure.
constexpr std::size_t set_node_clone_size = 0x38u;
constexpr uint16_t max_set_count = 4096u;
constexpr int max_set_depth = 10;
constexpr std::size_t max_set_targets = 512u;

constexpr std::size_t node_key = 0x00u;
constexpr std::size_t node_children = 0x18u;
constexpr std::size_t node_child_count = 0x20u;
constexpr std::size_t node_child_cap = 0x22u; // assumed: kept in step only when it looks like one
constexpr std::size_t node_entries = 0x28u;
constexpr std::size_t node_entry_count = 0x30u;
constexpr std::size_t node_entry_cap = 0x32u;

template <typename T>
T rd(const uint8_t* p)
{
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

bool sane_ptr(const void* p) noexcept
{
    const auto v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x10000u && v < 0x00007FFFFFFF0000ull && (v & 7u) == 0u;
}

// Bump allocator over VirtualAlloc'd chunks; never freed. Script thread only.
struct SetArena {
    uint8_t* cur = nullptr;
    std::size_t left = 0u;
    std::size_t allocated = 0u;
};
SetArena g_set_arena;

uint8_t* set_alloc(std::size_t size) noexcept
{
    size = (size + 15u) & ~static_cast<std::size_t>(15u);
    if (size > g_set_arena.left) {
        const std::size_t chunk = size > 0x10000u ? size : 0x10000u;
        if (chunk > 16u * 1024u * 1024u - g_set_arena.allocated)
            return nullptr;
        auto* p = static_cast<uint8_t*>(::VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!p)
            return nullptr;
        g_set_arena.allocated += chunk;
        g_set_arena.cur = p;
        g_set_arena.left = chunk;
    }
    uint8_t* out = g_set_arena.cur;
    g_set_arena.cur += size;
    g_set_arena.left -= size;
    std::memset(out, 0, size);
    return out;
}

using NodeVisit = void (*)(uint8_t* node, void* user);
uint8_t* game_alloc(uintptr_t base, std::size_t size);

void walk_node(uint8_t* node, int depth, NodeVisit visit, void* user, std::size_t& budget)
{
    if (!sane_ptr(node) || depth >= max_set_depth || budget == 0u)
        return;
    --budget;
    visit(node, user);
    auto* kids = rd<uint8_t**>(node + node_children);
    const uint16_t nk = rd<uint16_t>(node + node_child_count);
    if (nk == 0u || nk >= max_set_count || !sane_ptr(kids))
        return;
    for (uint16_t i = 0u; i < nk && budget != 0u; ++i)
        walk_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(kids + i)), depth + 1, visit, user, budget);
}

// Must run under invoke_guarded. False when the db is not loaded yet.
bool walk_sets(uintptr_t base, NodeVisit visit, void* user, uint8_t*& owner, NodeVisit root_visit = nullptr)
{
    auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(base + set_db_rva));
    if (!sane_ptr(db))
        return false;
    auto* recs = rd<uint8_t*>(db + 0x10u);
    const uint16_t n = rd<uint16_t>(db + 0x18u);
    if (n == 0u || n >= max_set_count || !sane_ptr(recs))
        return false;
    owner = db;
    std::size_t budget = 65536u;
    for (uint16_t i = 0u; i < n && budget != 0u; ++i) {
        auto* rec = recs + static_cast<std::size_t>(i) * set_record_stride;
        if (root_visit)
            root_visit(rec, user);
        auto* list = rd<uint8_t**>(rec + 0x08u);
        const uint16_t nl = rd<uint16_t>(rec + 0x10u);
        if (nl == 0u || nl >= max_set_count || !sane_ptr(list))
            continue;
        for (uint16_t j = 0u; j < nl && budget != 0u; ++j)
            walk_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(list + j)), 1, visit, user, budget);
    }
    return budget != 0u;
}

struct SetTargets {
    uint32_t match_key = 0u; // ADD_SECTION: parent key; ADD_LIKE: template item hash
    uint32_t item = 0u;      // ADD_LIKE only
    std::array<uint8_t*, max_set_targets> nodes{};
    std::size_t count = 0u;
    uint32_t already = 0u;
    bool overflow = false;
};

void add_target(SetTargets& t, uint8_t* node)
{
    for (std::size_t i = 0u; i < t.count; ++i) {
        if (t.nodes[i] == node)
            return; // shared node, reached twice
    }
    if (t.count >= t.nodes.size()) {
        t.overflow = true;
        return;
    }
    t.nodes[t.count++] = node;
}

// ---- _ITEM_SET_ADD_LIKE ---------------------------------------------------

void like_entries(uint8_t* header, void* user)
{
    auto& t = *static_cast<SetTargets*>(user);
    const uint8_t* ents = rd<uint8_t*>(header);
    const uint16_t ne = rd<uint16_t>(header + 8u);
    if (ne == 0u || ne >= max_set_count || !sane_ptr(ents))
        return;
    bool has_template = false;
    bool has_item = false;
    for (uint16_t i = 0u; i < ne; ++i) {
        const uint32_t h = rd<uint32_t>(ents + static_cast<std::size_t>(i) * set_entry_size);
        has_template = has_template || h == t.match_key;
        has_item = has_item || h == t.item;
    }
    if (!has_template)
        return;
    if (has_item) {
        ++t.already;
        return;
    }
    add_target(t, header);
}

void like_visit(uint8_t* node, void* user) { like_entries(node + node_entries, user); }
void like_root(uint8_t* record, void* user) { like_entries(record + 0x18u, user); }

struct LikeCall {
    uintptr_t base;
    SetTargets* targets;
    bool loaded;
    int32_t added;
    uint32_t failed;
};

void like_thunk(void* user)
{
    auto& c = *static_cast<LikeCall*>(user);
    SetTargets& t = *c.targets;
    uint8_t* db = nullptr;
    c.loaded = walk_sets(c.base, &like_visit, &t, db, &like_root);
    if (!c.loaded)
        return;
    for (std::size_t k = 0u; k < t.count; ++k) {
        uint8_t* header = t.nodes[k];
        const uint8_t* old = rd<uint8_t*>(header);
        const uint16_t ne = rd<uint16_t>(header + 8u);
        if (ne == 0u || ne >= max_set_count || !sane_ptr(old)) {
            ++c.failed;
            continue;
        }
        uint16_t pos = ne;
        uint32_t tag = 0u;
        for (uint16_t i = 0u; i < ne; ++i) {
            const uint8_t* e = old + static_cast<std::size_t>(i) * set_entry_size;
            if (rd<uint32_t>(e) == t.match_key) {
                pos = static_cast<uint16_t>(i + 1u);
                tag = rd<uint32_t>(e + 4u);
                break;
            }
        }
        if (pos == ne && rd<uint32_t>(old + (static_cast<std::size_t>(ne) - 1u) * set_entry_size) != t.match_key) {
            ++c.failed;
            continue;
        }
        uint8_t* fresh = game_alloc(c.base, (static_cast<std::size_t>(ne) + 1u) * set_entry_size);
        if (!fresh) {
            ++c.failed;
            continue;
        }
        const std::size_t head = static_cast<std::size_t>(pos) * set_entry_size;
        std::memcpy(fresh, old, head);
        std::memcpy(fresh + head, &t.item, 4u);
        std::memcpy(fresh + head + 4u, &tag, 4u);
        std::memcpy(fresh + head + set_entry_size, old + head,
                    static_cast<std::size_t>(ne) * set_entry_size - head);
        if (native_clothing::publish_array(c.base + set_db_rva, db, header, fresh,
                                            static_cast<uint16_t>(ne + 1u), old, ne))
            ++c.added;
        else
            ++c.failed;
    }
}

void set_fault(const char* name, uint32_t a, const FaultReport& r)
{
    g_state->disabled = true;
    logf(true, "%s %08X faulted (code %08X ip %llX addr %llX); item natives off", name, a, r.exception_code,
         static_cast<unsigned long long>(r.fault_ip - g_state->base),
         static_cast<unsigned long long>(r.fault_addr));
}

vise_status_t set_add_like_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t item = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t templ = static_cast<uint32_t>(ctx.arg_u64(1));
    if (item == 0u || templ == 0u || item == templ || !ready() || !g_state->ui_ok)
        return VISE_OK;
    static SetTargets targets; // large; script thread only
    targets = SetTargets{};
    targets.match_key = templ;
    targets.item = item;
    LikeCall c{g_state->base, &targets, false, 0, 0u};
    const FaultReport r = invoke_guarded(like_thunk, &c);
    if (r.faulted) {
        set_fault("VISE::_ITEM_SET_ADD_LIKE", item, r);
        ctx.set_return_i32(-2);
        return VISE_OK;
    }
    if (!c.loaded)
        return VISE_OK; // item set db not loaded yet: -1
    logf(targets.overflow || c.failed ? true : false,
         "VISE::_ITEM_SET_ADD_LIKE %08X like %08X: added to %d node(s), %u already%s%s", item, templ, c.added,
         targets.already, targets.overflow ? ", too many nodes (some skipped)" : "",
         c.failed ? ", allocation failed" : "");
    ctx.set_return_i32(c.added);
    return VISE_OK;
}

// ---- _ITEM_SET_ADD_SECTION ------------------------------------------------

struct SectionScan {
    uint32_t parent_key;
    uint32_t new_key;
    uint8_t* parent = nullptr;
    bool exists = false;
};

void section_visit(uint8_t* node, void* user)
{
    auto& scan = *static_cast<SectionScan*>(user);
    const uint32_t key = rd<uint32_t>(node + node_key);
    if (!scan.parent && key == scan.parent_key)
        scan.parent = node;
    if (key == scan.new_key)
        scan.exists = true;
}

struct SectionCall {
    uintptr_t base;
    SetTargets* targets;
    uint32_t new_key;
    uint32_t template_key;
    uint32_t item;
    bool loaded;
    int32_t added;
    uint32_t already;
    uint32_t no_template;
    uint32_t failed;
};

void section_thunk(void* user)
{
    auto& c = *static_cast<SectionCall*>(user);
    SetTargets& t = *c.targets;
    auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(c.base + set_db_rva));
    if (!sane_ptr(db))
        return;
    auto* records = rd<uint8_t*>(db + 0x10u);
    const uint16_t count = rd<uint16_t>(db + 0x18u);
    if (count == 0u || count >= max_set_count || !sane_ptr(records))
        return;
    std::size_t budget = 65536u;
    for (uint16_t i = 0u; i < count && budget != 0u; ++i) {
        auto* record = records + static_cast<std::size_t>(i) * set_record_stride;
        auto* list = rd<uint8_t**>(record + 0x08u);
        const uint16_t n = rd<uint16_t>(record + 0x10u);
        if (n == 0u || n >= max_set_count || !sane_ptr(list))
            continue;
        SectionScan scan{t.match_key, c.new_key};
        for (uint16_t j = 0u; j < n && budget != 0u; ++j)
            walk_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(list + j)), 1, &section_visit, &scan, budget);
        if (scan.exists)
            ++c.already;
        else if (scan.parent)
            add_target(t, scan.parent);
    }
    c.loaded = budget != 0u;
    if (!c.loaded)
        return;
    for (std::size_t k = 0u; k < t.count; ++k) {
        uint8_t* parent = t.nodes[k];
        auto* kids = rd<uint8_t**>(parent + node_children);
        const uint16_t nk = rd<uint16_t>(parent + node_child_count);
        if (nk >= max_set_count || (nk != 0u && !sane_ptr(kids)))
            continue;
        const uint8_t* templ = nullptr;
        bool exists = false;
        for (uint16_t i = 0u; i < nk; ++i) {
            const uint8_t* kid = rd<uint8_t*>(reinterpret_cast<uint8_t*>(kids + i));
            if (!sane_ptr(kid))
                continue;
            const uint32_t key = rd<uint32_t>(kid + node_key);
            exists = exists || key == c.new_key;
            if (!templ && key == c.template_key)
                templ = kid;
        }
        if (exists) {
            ++c.already;
            continue;
        }
        if (!templ) {
            ++c.no_template;
            continue;
        }
        uint32_t tag = 0u;
        const uint8_t* tents = rd<uint8_t*>(templ + node_entries);
        const uint16_t tne = rd<uint16_t>(templ + node_entry_count);
        if (tne != 0u && tne < max_set_count && sane_ptr(tents))
            tag = rd<uint32_t>(tents + 4u);

        uint8_t* clone = game_alloc(c.base, set_node_clone_size);
        uint8_t* ents = game_alloc(c.base, set_entry_size);
        auto* list = reinterpret_cast<uint8_t**>(game_alloc(c.base, (static_cast<std::size_t>(nk) + 1u) * 8u));
        if (!clone || !ents || !list) {
            ++c.failed;
            continue;
        }
        std::memcpy(clone, templ, set_node_clone_size);
        std::memcpy(clone + node_key, &c.new_key, 4u);
        std::memset(clone + node_children, 0, 8u);
        std::memset(clone + node_child_count, 0, 4u); // count and the u16 after it
        std::memcpy(ents, &c.item, 4u);
        std::memcpy(ents + 4u, &tag, 4u);
        std::memcpy(clone + node_entries, &ents, 8u);
        const uint16_t one = 1u;
        std::memcpy(clone + node_entry_count, &one, 2u);
        std::memcpy(clone + node_entry_cap, &one, 2u);
        if (nk != 0u)
            std::memcpy(list, kids, static_cast<std::size_t>(nk) * 8u);
        list[nk] = clone;

        const uint16_t cap = rd<uint16_t>(parent + node_child_cap);
        if (native_clothing::publish_array(c.base + set_db_rva, db, parent + node_children,
                reinterpret_cast<uint8_t*>(list), static_cast<uint16_t>(nk + 1u),
                reinterpret_cast<uint8_t*>(kids), nk, cap >= nk && cap < max_set_count))
            ++c.added;
        else
            ++c.failed;
    }
}

vise_status_t set_add_section_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 4u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t parent_key = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t new_key = static_cast<uint32_t>(ctx.arg_u64(1));
    const uint32_t template_key = static_cast<uint32_t>(ctx.arg_u64(2));
    const uint32_t item = static_cast<uint32_t>(ctx.arg_u64(3));
    if (parent_key == 0u || new_key == 0u || template_key == 0u || item == 0u || new_key == template_key ||
        !ready() || !g_state->ui_ok)
        return VISE_OK;
    static SetTargets targets; // large; script thread only
    targets = SetTargets{};
    targets.match_key = parent_key;
    SectionCall c{g_state->base, &targets, new_key, template_key, item, false, 0, 0u, 0u, 0u};
    const FaultReport r = invoke_guarded(section_thunk, &c);
    if (r.faulted) {
        set_fault("VISE::_ITEM_SET_ADD_SECTION", new_key, r);
        ctx.set_return_i32(-2);
        return VISE_OK;
    }
    if (!c.loaded)
        return VISE_OK;
    logf(c.failed || targets.overflow ? true : false,
         "VISE::_ITEM_SET_ADD_SECTION %08X under %08X from %08X (item %08X): %d added, %u already, "
         "%u without template, %u failed%s",
         new_key, parent_key, template_key, item, c.added, c.already, c.no_template, c.failed,
         targets.overflow ? ", too many parents (some skipped)" : "");
    ctx.set_return_i32(c.added);
    return VISE_OK;
}

// ---- item UI data ---------------------------------------------------------
//
// FILLOUT_UI_DATA (0x01A87A70), the four ITEMDATABASE_LOCALIZATION_* natives
// (0x03E9AF60, 0x03E9B030, 0x03E9B0E0, 0x03E9B190) and about ten engine
// functions (item name lookups 0x03061EF0, 0x0308A310, 0x0369DD00, inspect
// text 0x03084A70, FILLOUT_ITEM_BY_NAME 0x01D1D9F0, ...) each binary-search
// one table inline, with no shared lookup function to hook:
//   mgr = *(base + manager_rva); entries [mgr+0x110], u16 count [mgr+0x118],
//   u16 capacity [mgr+0x11A] (assumed), stride 0x30, sorted by u32 key.
// Entry: +0x00 u32 item hash, +0x08 u32 (copied out as is), +0x10 labels with
//   u16 count +0x18 (+0x1A cap), +0x20 0x18-byte raw records with u16 count
//   +0x28 (+0x2A cap).
// Label (0x18): +0 u32 label type, +8 u32* text hashes, +0x10 u16 count
//   (+0x12 cap). 0x73186832 = joaat("LABEL_TYPE_LABEL") is the item name;
//   0x00DCA6E6 is a name some callers prefer over it.
// The per-item tint table (GET_ITEM_TINT_INDEX) is [mgr+0xC8], u16 count
// [mgr+0xD0], stride 0x0C (u32 hash, u32 tint).
//
// So the clone goes into the tables: a new array with the extra entry is
// published pointer first, count second. Memory comes from the game's own
// allocator, and every pointer inside the clone is a deep copy, so a teardown
// that frees the table element by element frees only blocks the game
// allocator handed out. The old array is never freed (the game may still be
// reading it). keep_native_items() puts clones back after a table reload.

constexpr uintptr_t game_alloc_rva = 0x04D9C140u; // (align, size) -> ptr, current allocator
constexpr std::array<uint8_t, 10> game_alloc_bytes{0x48, 0x89, 0xC8, 0x48, 0x89,
                                                   0xD1, 0x48, 0x89, 0xC2, 0xE9};
using GameAllocFn = void* (*)(uint64_t align, uint64_t size);

struct SortedTable {
    std::size_t ptr_off;
    std::size_t count_off;
    std::size_t cap_off;
    std::size_t stride;
};
constexpr SortedTable ui_table{0x110u, 0x118u, 0x11Au, 0x30u};
constexpr SortedTable tint_table{0xC8u, 0xD0u, 0xD2u, 0x0Cu};

constexpr uint32_t label_type_label = 0x73186832u; // joaat("LABEL_TYPE_LABEL")
constexpr uint32_t label_type_alt_name = 0x00DCA6E6u;
constexpr std::size_t ui_entry_size = 0x30u;
constexpr std::size_t ui_label_size = 0x18u;
constexpr std::size_t ui_record_size = 0x18u;
constexpr uint16_t max_ui_list = 512u;

bool sane_ptr4(const void* p) noexcept
{
    const auto v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x10000u && v < 0x00007FFFFFFF0000ull && (v & 3u) == 0u;
}

// Must run under invoke_guarded on the game script thread.
uint8_t* game_alloc(uintptr_t base, std::size_t size)
{
    auto* p = static_cast<uint8_t*>(reinterpret_cast<GameAllocFn>(base + game_alloc_rva)(16u, size));
    if (p)
        std::memset(p, 0, size);
    return p;
}

const uint8_t* table_find(const uint8_t* mgr, const SortedTable& t, uint32_t key)
{
    const uint8_t* arr = rd<uint8_t*>(mgr + t.ptr_off);
    const uint16_t n = rd<uint16_t>(mgr + t.count_off);
    if (n == 0u || !sane_ptr(arr))
        return nullptr;
    const uint32_t i = sorted_table::lower(arr, n, t.stride, key);
    const uint8_t* e = arr + static_cast<std::size_t>(i) * t.stride;
    return (i < n && rd<uint32_t>(e) == key) ? e : nullptr;
}

// Writes a count, and the capacity after it when that looks like one (at least
// the old count), so a capacity never claims room the new block lacks.
void set_count(uint8_t* count_at, std::size_t cap_delta, uint16_t old_count, uint16_t count)
{
    const uint16_t cap = rd<uint16_t>(count_at + cap_delta);
    std::memcpy(count_at, &count, 2u);
    if (cap >= old_count)
        std::memcpy(count_at + cap_delta, &count, 2u);
}

// Inserts or replaces `added_count` entries (t.stride bytes each, sorted by
// key, each key once) with one new copy of the table.
bool table_put(uintptr_t base, uint8_t* mgr, const SortedTable& t, const uint8_t* added, uint32_t added_count)
{
    if (added_count == 0u)
        return true;
    const uint8_t* arr = rd<uint8_t*>(mgr + t.ptr_off);
    const uint16_t n = rd<uint16_t>(mgr + t.count_off);
    if (n != 0u && !sane_ptr(arr))
        return false;
    const uint32_t count = sorted_table::merged_count(arr, n, added, added_count, t.stride);
    if (count > 0xFFFFu)
        return false;
    uint8_t* fresh = game_alloc(base, static_cast<std::size_t>(count) * t.stride);
    if (!fresh)
        return false;
    (void)sorted_table::merge(arr, n, added, added_count, t.stride, fresh);
    const uint16_t cap = rd<uint16_t>(mgr + t.cap_off);
    return native_clothing::publish_array(base + manager_rva, mgr, mgr + t.ptr_off, fresh,
                                          static_cast<uint16_t>(count), arr, n, cap >= n);
}

// Deep copy of UI entry `src` keyed `key` into `out`. name_text != 0 makes
// every name label hold exactly that text hash (adding a LABEL_TYPE_LABEL
// label when the source has none).
bool ui_clone(uintptr_t base, const uint8_t* src, uint32_t src_key, uint32_t key, uint32_t name_text,
              uint8_t* out, uint64_t icon_from, uint64_t icon_to, uint32_t& icon_swapped)
{
    std::memcpy(out, src, ui_entry_size);
    std::memcpy(out, &key, 4u);
    // Keep cloned UI identity distinct from template so shop cost & metadata
    // lookups resolve the cloned item rather than falling back to template price.
    if (rd<uint32_t>(out + 0x08u) == src_key)
        std::memcpy(out + 0x08u, &key, 4u);

    const uint8_t* labels = rd<uint8_t*>(src + 0x10u);
    const uint16_t nl = rd<uint16_t>(src + 0x18u);
    if (nl > max_ui_list || (nl != 0u && !sane_ptr(labels)))
        return false;
    bool has_label = false;
    for (uint16_t i = 0u; i < nl; ++i)
        has_label = has_label || rd<uint32_t>(labels + static_cast<std::size_t>(i) * ui_label_size) == label_type_label;
    const uint16_t total = static_cast<uint16_t>(nl + ((name_text != 0u && !has_label) ? 1u : 0u));
    uint8_t* fresh = nullptr;
    if (total != 0u) {
        fresh = game_alloc(base, static_cast<std::size_t>(total) * ui_label_size);
        if (!fresh)
            return false;
    }
    for (uint16_t i = 0u; i < total; ++i) {
        uint8_t* d = fresh + static_cast<std::size_t>(i) * ui_label_size;
        uint32_t type = label_type_label;
        const uint8_t* vals = nullptr;
        uint16_t nv = 0u;
        if (i < nl) {
            const uint8_t* sl = labels + static_cast<std::size_t>(i) * ui_label_size;
            std::memcpy(d, sl, ui_label_size);
            type = rd<uint32_t>(sl);
            vals = rd<uint8_t*>(sl + 0x08u);
            nv = rd<uint16_t>(sl + 0x10u);
            if (nv > max_ui_list || (nv != 0u && !sane_ptr4(vals)))
                return false;
        } else {
            std::memcpy(d, &type, 4u);
        }
        const bool is_name = name_text != 0u && (type == label_type_label || type == label_type_alt_name);
        const uint16_t keep = is_name ? 1u : nv;
        uint8_t* nvals = nullptr;
        if (keep != 0u) {
            nvals = game_alloc(base, static_cast<std::size_t>(keep) * 4u);
            if (!nvals)
                return false;
            if (is_name)
                std::memcpy(nvals, &name_text, 4u);
            else
                std::memcpy(nvals, vals, static_cast<std::size_t>(nv) * 4u);
        }
        std::memcpy(d + 0x08u, &nvals, 8u);
        set_count(d + 0x10u, 2u, nv, keep);
    }
    std::memcpy(out + 0x10u, &fresh, 8u);
    set_count(out + 0x18u, 2u, nl, total);

    const uint8_t* recs = rd<uint8_t*>(src + 0x20u);
    const uint16_t nr = rd<uint16_t>(src + 0x28u);
    if (nr > max_ui_list || (nr != 0u && !sane_ptr(recs)))
        return false;
    uint8_t* nrecs = nullptr;
    if (nr != 0u) {
        nrecs = game_alloc(base, static_cast<std::size_t>(nr) * ui_record_size);
        if (!nrecs)
            return false;
        std::memcpy(nrecs, recs, static_cast<std::size_t>(nr) * ui_record_size);
        if (icon_from != 0u && icon_to != 0u && icon_from != icon_to)
            icon_swapped = weapon_replace_u64(nrecs, static_cast<std::size_t>(nr) * ui_record_size,
                                              icon_from, icon_to);
    }
    std::memcpy(out + 0x20u, &nrecs, 8u);
    return true;
}

// The game's main memory, the heap game_alloc takes from: its size and what is
// still free (vtable +0xE0 / +0x88). Zero when the object isn't the expected one.
constexpr uintptr_t main_heap_rva = 0x071C1560u;
constexpr uintptr_t main_heap_vtable_rva = 0x062FC060u;
constexpr std::size_t main_heap_size_off = 0x1230u;
constexpr std::size_t main_heap_free_off = 0x1248u;

struct HeapInfo {
    uint64_t free = 0u;
    uint64_t size = 0u;
};

HeapInfo main_heap() noexcept
{
    HeapInfo h{};
    if (!native_clothing::image_range(g_state->base, g_state->image_size, main_heap_rva, main_heap_free_off + 8u))
        return h;
    const auto report = invoke_guarded(
        [](void* user) {
            auto& out = *static_cast<HeapInfo*>(user);
            const uintptr_t base = g_state->base;
            const auto* heap = reinterpret_cast<const uint8_t*>(base + main_heap_rva);
            if (rd<uintptr_t>(heap) != base + main_heap_vtable_rva)
                return;
            const auto size = rd<uint64_t>(heap + main_heap_size_off);
            const auto left = rd<uint64_t>(heap + main_heap_free_off);
            if (left <= size)
                out = {left, size};
        },
        &h);
    return report.faulted ? HeapInfo{} : h;
}

// VISE::_GAME_MEMORY() -> i32: MB of the game's main memory still free, -1
// when unknown. For logs: the game closes when an allocation finds none left.
vise_status_t game_memory_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 0u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    if (!ready())
        return VISE_OK;
    const HeapInfo h = main_heap();
    if (h.size != 0u)
        ctx.set_return_i32(static_cast<int32_t>(h.free >> 20u));
    return VISE_OK;
}

constexpr std::size_t tint_entry_size = 0x0Cu;

// Script thread only (static: too large for the stack).
struct UiBatch {
    uintptr_t base = 0u;
    bool force = false; // rebuild entries that are already there
    uint32_t count = 0u;
    std::array<ModItem*, max_items> items{};
    std::array<int32_t, max_items> result{};
    uint32_t put = 0u;           // out: UI entries put in
    uint32_t table_entries = 0u; // out
    std::array<uint8_t, max_items * ui_entry_size> ui{};
    std::array<uint8_t, max_items * tint_entry_size> tint{};
};
UiBatch ui_batch;

void sort_by_hash(UiBatch& b)
{
    std::sort(b.items.begin(), b.items.begin() + b.count, [](const ModItem* x, const ModItem* y) {
        return x->hash.load(std::memory_order_relaxed) < y->hash.load(std::memory_order_relaxed);
    });
}

// Result per item: 1 cloned, 2 the game's own UI data kept, -1 no manager,
// -3 no source entry, -4 copy failed, -5 publish failed. Items are sorted by
// hash, so the new entries are too.
void ui_thunk(void* user)
{
    auto& b = *static_cast<UiBatch*>(user);
    auto* mgr = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(b.base + manager_rva));
    if (!sane_ptr(mgr))
        return; // results stay -1
    std::array<bool, max_items> built{};
    uint32_t tints = 0u;
    for (uint32_t k = 0u; k < b.count; ++k) {
        ModItem& item = *b.items[k];
        const uint32_t hash = item.hash.load(std::memory_order_relaxed);
        const uint8_t* existing = table_find(mgr, ui_table, hash);
        if (!item.ui_seen && existing)
            item.ui_source = hash; // the game has UI data of its own for this hash
        if (existing && !b.force && !item.name_dirty) {
            b.result[k] = item.ui_source == hash && item.name_text == 0u ? 2 : 1;
        } else {
            const uint8_t* src = table_find(mgr, ui_table, item.ui_source);
            uint32_t source_key = item.ui_source;
            if (!src && item.ui_source == hash) {
                source_key = item.template_hash;
                src = table_find(mgr, ui_table, source_key);
            }
            if (!src) {
                b.result[k] = -3;
            } else {
                item.last_icon_swapped = 0u;
                if (ui_clone(b.base, src, source_key, hash, item.name_text,
                             b.ui.data() + static_cast<std::size_t>(b.put) * ui_entry_size, item.icon_from,
                             item.icon_to, item.last_icon_swapped)) {
                    built[k] = true;
                    ++b.put;
                    b.result[k] = 1;
                } else {
                    b.result[k] = -4;
                }
            }
        }
        if (item.template_hash != 0u && item.template_hash != hash && !table_find(mgr, tint_table, hash)) {
            if (const uint8_t* ts = table_find(mgr, tint_table, item.template_hash)) {
                uint8_t* te = b.tint.data() + static_cast<std::size_t>(tints++) * tint_entry_size;
                std::memcpy(te, ts, tint_entry_size);
                std::memcpy(te, &hash, 4u);
            }
        }
    }
    if (!table_put(b.base, mgr, ui_table, b.ui.data(), b.put)) {
        b.put = 0u;
        for (uint32_t k = 0u; k < b.count; ++k) {
            if (built[k])
                b.result[k] = -5;
        }
    }
    (void)table_put(b.base, mgr, tint_table, b.tint.data(), tints);
    b.table_entries = rd<uint16_t>(mgr + ui_table.count_off);
}

// Puts the UI data of ui_batch's items in. False on a fault.
bool run_ui_batch(bool force) noexcept
{
    UiBatch& b = ui_batch;
    b.base = g_state->base;
    b.force = force;
    b.put = 0u;
    b.table_entries = 0u;
    b.result.fill(-1);
    sort_by_hash(b);
    const FaultReport r = invoke_guarded(ui_thunk, &b);
    for (uint32_t k = 0u; k < b.count; ++k) {
        ModItem& item = *b.items[k];
        item.ui_queued = false; // keep_native_items() queues what is still missing
        if (!r.faulted && b.result[k] > 0) {
            item.ui_seen = true;
            item.name_dirty = false;
        }
    }
    if (r.faulted)
        set_fault("VISE item UI data", b.items[0]->hash.load(std::memory_order_relaxed), r);
    return !r.faulted;
}

// One item, now: for callers that need the result (weapon items).
int32_t ui_apply(ModItem& item, bool force) noexcept
{
    State* s = g_state;
    if (!s->ui_ok || s->disabled)
        return -6;
    ui_batch.items[0] = &item;
    ui_batch.count = 1u;
    return run_ui_batch(force) ? ui_batch.result[0] : -2;
}

// Every queued item, with one copy of the UI table.
void flush_ui() noexcept
{
    State* s = g_state;
    if (!s->ui_ok || s->disabled)
        return;
    UiBatch& b = ui_batch;
    b.count = 0u;
    for (uint32_t i = 0u, n = s->item_count.load(std::memory_order_acquire); i < n; ++i) {
        if (s->items[i].ui_queued)
            b.items[b.count++] = &s->items[i];
    }
    if (b.count == 0u || !run_ui_batch(false))
        return;
    uint32_t failed = 0u;
    for (uint32_t k = 0u; k < b.count; ++k) {
        if (b.result[k] > 0)
            continue;
        ++failed;
        logf(true, "VISE item UI data %08X: %d", b.items[k]->hash.load(std::memory_order_relaxed), b.result[k]);
    }
    const HeapInfo h = main_heap();
    logf(failed != 0u, "VISE item UI data: %u of %u item(s) put in with one table copy (%u entries), %u failed; "
                       "game memory free: %llu of %llu MB",
         b.put, b.count, b.table_entries, failed, static_cast<unsigned long long>(h.free >> 20u),
         static_cast<unsigned long long>(h.size >> 20u));
}

struct KeepCall {
    uintptr_t base;
    uint32_t missing[max_items];
    uint32_t count;
};

void keep_thunk(void* user)
{
    auto& c = *static_cast<KeepCall*>(user);
    State* s = g_state;
    auto* mgr = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(c.base + manager_rva));
    if (!sane_ptr(mgr))
        return;
    const uint32_t n = s->item_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        ModItem& it = s->items[i];
        const uint32_t h = it.hash.load(std::memory_order_relaxed);
        if (!it.ui_seen || it.name_dirty || !table_find(mgr, ui_table, h) ||
            (it.template_hash != h && !table_find(mgr, tint_table, h) &&
             table_find(mgr, tint_table, it.template_hash)))
            c.missing[c.count++] = i;
    }
}

// ---- mod texts --------------------------------------------------------------
//
// 0x0375D280(ctx, u32 hash, u8 raw) -> const char* (null when missing) is the
// one function every text lookup goes through (0x00B85CF0, 0x010FBF80,
// DOES_TEXT_LABEL_EXIST, ...). Prologue push rsi / push rdi / push rbx /
// sub rsp,0x40 (7 bytes, no RIP-relative operand; the call at +0x0C stays).
// The LocalizedText object path (0x00C3F5D0 -> 0x037580D0) does not pass here.

constexpr uintptr_t text_lookup_rva = 0x0375D280u;
constexpr std::array<uint8_t, 12> text_lookup_bytes{0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
                                                    0x40, 0x45, 0x31, 0xC9, 0x31, 0xF6};
using TextLookupFn = const char* (*)(void* ctx, uint32_t hash, uint8_t raw);

const char* text_detour(void* ctx, uint32_t hash, uint8_t raw)
{
    State* s = g_state;
    const uint32_t n = s->stopping ? 0u : s->text_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->texts[i].hash.load(std::memory_order_relaxed) == hash) {
            if (const char* w = s->texts[i].words.load(std::memory_order_acquire))
                return w;
        }
    }
    auto original = reinterpret_cast<TextLookupFn>(s->text_original.load(std::memory_order_acquire));
    return original ? original(ctx, hash, raw) : nullptr;
}

bool ensure_text_hook()
{
    State* s = g_state;
    if (s->text_hook.installed())
        return true;
    if (!s->text_ok || s->text_hook_tried)
        return false;
    s->text_hook_tried = true;
    std::string err;
    const bool ok = native_clothing::install_hook(s->text_hook, s->text_original, s->base, s->image_size,
        text_lookup_rva, reinterpret_cast<void*>(&text_detour), text_lookup_bytes, 7u, err);
    if (!ok) {
        logf(true, "VISE::_TEXT_SET: text lookup hook refused: %s", err.c_str());
        return false;
    }
    logf(false, "VISE::_TEXT_SET: text lookup hook installed");
    return true;
}

struct WordsRead {
    const char* src;
    char bytes[256];
    std::size_t length;
    bool ok;
};

// Reads 1 to 255 bytes of NUL-terminated text with no control characters.
bool read_words_arg(const void* p, WordsRead& w) noexcept
{
    w.src = static_cast<const char*>(p);
    w.length = 0u;
    w.ok = false;
    if (!p)
        return false;
    if (invoke_guarded([](void* u) {
            auto& r = *static_cast<WordsRead*>(u);
            for (std::size_t i = 0u; i < sizeof(r.bytes); ++i) {
                const auto ch = static_cast<unsigned char>(r.src[i]);
                r.bytes[i] = static_cast<char>(ch);
                if (ch == 0u) {
                    r.length = i;
                    r.ok = i != 0u;
                    return;
                }
                if (ch < 0x20u || ch == 0x7Fu)
                    return;
            }
        }, &w).faulted)
        return false;
    return w.ok;
}

// Script thread only (set_alloc). False when out of slots or memory.
bool text_put(uint32_t hash, const WordsRead& w)
{
    State* s = g_state;
    const uint32_t n = s->text_count.load(std::memory_order_relaxed);
    uint32_t index = n;
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->texts[i].hash.load(std::memory_order_relaxed) == hash) {
            index = i;
            const char* old = s->texts[i].words.load(std::memory_order_acquire);
            if (old && std::strcmp(old, w.bytes) == 0)
                return true;
            break;
        }
    }
    if (index >= max_texts)
        return false;
    auto* copy = reinterpret_cast<char*>(set_alloc(w.length + 1u));
    if (!copy)
        return false;
    std::memcpy(copy, w.bytes, w.length + 1u);
    s->texts[index].words.store(copy, std::memory_order_release);
    if (index == n) {
        s->texts[n].hash.store(hash, std::memory_order_relaxed);
        s->text_count.store(n + 1u, std::memory_order_release);
    }
    return true;
}

uint32_t joaat(const char* str)
{
    uint32_t h = 0u;
    for (; *str; ++str) {
        char ch = *str;
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
        h += static_cast<uint8_t>(ch);
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

// VISE::_TEXT_SET(text_hash, words buf) -> i32: 1 = every lookup of the hash
// through 0x0375D280 now answers words, 0 = refused.
vise_status_t text_set_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(0);
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    WordsRead w{};
    if (hash == 0u || !read_words_arg(ctx.arg_ptr(1), w))
        return VISE_ERR_INVALID_ARG;
    if (!ready())
        return VISE_OK;
    try {
        if (!ensure_text_hook())
            return VISE_OK;
    } catch (...) {
        return VISE_OK;
    }
    if (!text_put(hash, w))
        return VISE_OK;
    logf(false, "VISE::_TEXT_SET %08X = \"%s\"", hash, w.bytes);
    ctx.set_return_i32(1);
    return VISE_OK;
}

// VISE::_ITEM_SET_NAME(item_hash, words buf) -> i32: gives an item added with
// _ITEM_INFO_ADD the name `words` (text hash joaat("vise_item_<hex>") in its
// UI data's name labels, which are put in at the next flush). 1 = done, -1 not
// ready, -3 item not added, -4 text hook refused.
vise_status_t item_set_name_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    WordsRead w{};
    if (hash == 0u || !read_words_arg(ctx.arg_ptr(1), w))
        return VISE_ERR_INVALID_ARG;
    if (!ready())
        return VISE_OK;
    ModItem* item = find_mod_item(hash);
    if (!item) {
        ctx.set_return_i32(-3);
        return VISE_OK;
    }
    char label[32];
    std::snprintf(label, sizeof(label), "vise_item_%08x", hash);
    uint32_t text = joaat(label);
    if (text == 0u)
        text = 1u;
    try {
        if (!ensure_text_hook() || !text_put(text, w)) {
            ctx.set_return_i32(-4);
            return VISE_OK;
        }
    } catch (...) {
        ctx.set_return_i32(-4);
        return VISE_OK;
    }
    item->name_dirty = item->name_dirty || item->name_text != text;
    item->name_text = text;
    if (item->name_dirty)
        item->ui_queued = true;
    logf(false, "VISE::_ITEM_SET_NAME %08X = \"%s\" (text %08X)", hash, w.bytes, text);
    ctx.set_return_i32(1);
    return VISE_OK;
}

// ---- preload (save-load survival) ---------------------------------------------
//
// An item loaded from the story save whose hash the item info lookup doesn't
// know is dropped by the game's loader (0x00CEE290: lookup null -> error 8,
// no item). Scripts register their items only once they run, which can be
// after the save has loaded, so the save's copy of a granted item was lost
// and the script granted it again. _ITEM_INFO_PRELOAD keeps a small list
// (vise_item_preload.txt next to vise_core.dll, lines "HASH TEMPLATE" in hex);
// when the DLL starts with a non-empty list it:
//   1. installs the item lookup hook (and the unlock hooks) right away;
//   2. installs a hook on the item loader 0x00CEE290: when the save brings an
//      item whose hash is on the list and not registered yet, it is registered
//      there (the loader's own thread, before the loader looks it up);
//   3. starts a worker that registers every listed item as soon as the item
//      info manager knows its template (and the template record has stayed
//      the same for a moment: the manager may still be loading).
// Registration copies the template's info record only; the UI data is cloned
// by keep_native_items() on the script thread.

constexpr uintptr_t item_load_rva = 0x00CEE290u;
// push r15 / push r14 / push r13 / push r12 / push rsi / push rdi / push rbp /
// push rbx / sub rsp,0x68: no RIP-relative operand; 6 bytes (three pushes) move.
constexpr std::array<uint8_t, 16> item_load_bytes{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                                  0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x68};
using ItemLoadFn = uint64_t (*)(void* inv, void* a2, void* a3, void* desc);
constexpr std::size_t preload_file_max = 16384u;

PreloadEntry* find_preload(uint32_t hash) noexcept
{
    State* s = g_state;
    for (uint32_t i = 0u; i < s->preload_count; ++i) {
        if (s->preload[i].hash == hash)
            return &s->preload[i];
    }
    return nullptr;
}

// Registers one listed item. Returns true when it is done (registered, or
// the game knows the hash, or it was refused for good).
bool preload_one(PreloadEntry& e) noexcept
{
    if (e.done.load(std::memory_order_acquire))
        return true;
    try {
        std::lock_guard<std::mutex> lock(g_state->add_mu);
        if (e.done.load(std::memory_order_acquire))
            return true;
        if (g_state->stopping || g_state->disabled)
            return false;
        const int32_t result = add_item_locked(e.hash, e.template_hash, false);
        if (result == -2)
            return false;
        if (result != 1)
            logf(true, "VISE item preload %08X from %08X refused", e.hash, e.template_hash);
        e.done.store(true, std::memory_order_release);
        g_state->preload_pending.fetch_sub(1u, std::memory_order_acq_rel);
        return true;
    } catch (...) {
        return false;
    }
}

uint64_t item_load_detour(void* inv, void* a2, void* a3, void* desc)
{
    State* s = g_state;
    if (desc && !s->stopping && !s->disabled && s->preload_pending.load(std::memory_order_acquire) != 0u) {
        uint32_t hash = 0u;
        if (native_clothing::read_bytes(static_cast<const uint8_t*>(desc) + 0x38u, &hash, sizeof(hash))) {
            if (PreloadEntry* e = find_preload(hash))
                (void)preload_one(*e);
        }
    }
    auto original = reinterpret_cast<ItemLoadFn>(s->load_original.load(std::memory_order_acquire));
    return original ? original(inv, a2, a3, desc) : 0u;
}

std::wstring preload_file_path()
{
    HMODULE self = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(&preload_file_path), &self))
        return {};
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = ::GetModuleFileNameW(self, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0u || n >= std::size(buf))
        return {};
    std::wstring path(buf, n);
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return {};
    path.resize(slash + 1u);
    path += L"vise_item_preload.txt";
    return path;
}

std::string read_small_file(const std::wstring& path)
{
    std::string out;
    FILE* f = nullptr;
    const int error = ::_wfopen_s(&f, path.c_str(), L"rb");
    if (error == ENOENT)
        return out;
    if (error != 0 || !f)
        throw std::runtime_error("cannot read preload file");
    char buf[1024];
    std::size_t n = 0u;
    while (out.size() < preload_file_max &&
           (n = std::fread(buf, 1u, (std::min)(sizeof(buf), preload_file_max - out.size()), f)) > 0u)
        out.append(buf, n);
    if (std::ferror(f) || (out.size() == preload_file_max && std::fgetc(f) != EOF)) {
        std::fclose(f);
        throw std::runtime_error("invalid preload file size or read failure");
    }
    std::fclose(f);
    return out;
}

// Calls fn(hash, template) for every well-formed line.
template <typename Fn>
void parse_preload(const std::string& text, Fn&& fn)
{
    std::size_t pos = 0u;
    while (pos < text.size()) {
        std::size_t eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string_view line(text.data() + pos, eol - pos);
        pos = eol + 1u;
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string_view::npos)
            continue;
        line.remove_prefix(first);
        const auto split = line.find_first_of(" \t");
        if (split == std::string_view::npos)
            continue;
        uint32_t h = 0u, t = 0u;
        const auto hash = std::from_chars(line.data(), line.data() + split, h, 16);
        if (hash.ec != std::errc{} || hash.ptr != line.data() + split || h == 0u)
            continue;
        line.remove_prefix(split);
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string_view::npos)
            continue;
        line.remove_prefix(start);
        const auto end = line.find_last_not_of(" \t\r");
        line = line.substr(0u, end + 1u);
        const auto templ = std::from_chars(line.data(), line.data() + line.size(), t, 16);
        if (templ.ec == std::errc{} && templ.ptr == line.data() + line.size() && t != 0u)
            fn(h, t);
    }
}

void start_preload(State* s) noexcept
{
    try {
        s->preload_path = preload_file_path();
        if (s->preload_path.empty())
            return;
        const std::string text = read_small_file(s->preload_path);
        parse_preload(text, [s](uint32_t h, uint32_t t) {
            if (s->preload_count >= max_preload || find_preload(h))
                return;
            s->preload[s->preload_count].hash = h;
            s->preload[s->preload_count].template_hash = t;
            ++s->preload_count;
        });
    } catch (...) {
        return;
    }
    if (s->preload_count == 0u)
        return;
    s->preload_pending.store(s->preload_count, std::memory_order_release);
    bool lookup_ok = false;
    try {
        std::lock_guard<std::mutex> lock(s->add_mu);
        lookup_ok = ensure_hook();
        if (lookup_ok && s->load_ok) {
            std::string err;
            const bool ok = native_clothing::install_hook(s->load_hook, s->load_original, s->base, s->image_size,
                item_load_rva, reinterpret_cast<void*>(&item_load_detour), item_load_bytes, 6u, err);
            logf(!ok, "VISE item preload: item load hook %s%s", ok ? "installed" : "refused: ",
                 ok ? "" : err.c_str());
        } else if (!s->load_ok) {
            logf(true, "VISE item preload: item load hook not offered (code does not match 1.0.2.1)");
        }
    } catch (...) {
        lookup_ok = false;
    }
    if (!lookup_ok) {
        logf(true, "VISE item preload off: item lookup hook refused");
        s->preload_pending.store(0u, std::memory_order_release);
        return;
    }
    if (!s->load_hook.installed()) {
        s->preload_pending.store(0u, std::memory_order_release);
        logf(true, "VISE item preload off: save-load hook unavailable");
        return;
    }
    logf(false, "VISE item preload: %u item(s) listed (save-load hook)", s->preload_count);
}

// VISE::_ITEM_INFO_PRELOAD(hash, template_hash) -> i32
// Puts "hash template" in vise_item_preload.txt (replacing the line for that
// hash), so from the next game start the item is registered before the story
// save loads. template_hash 0 takes the hash off the list. 1 = done (or
// nothing to change), 0 = the file could not be written, -1 not ready.
vise_status_t info_preload_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t template_hash = static_cast<uint32_t>(ctx.arg_u64(1));
    if (hash == 0u || !ready())
        return VISE_OK;
    State* s = g_state;
    try {
        if (s->preload_path.empty())
            s->preload_path = preload_file_path();
        if (s->preload_path.empty()) {
            ctx.set_return_i32(0);
            return VISE_OK;
        }
        const std::string text = read_small_file(s->preload_path);
        std::string out;
        uint32_t lines = 0u;
        parse_preload(text, [&](uint32_t h, uint32_t t) {
            if (h == hash) {
                return;
            }
            char line[32];
            std::snprintf(line, sizeof(line), "%08X %08X\n", h, t);
            out += line;
            ++lines;
        });
        if (template_hash != 0u) {
            if (lines >= max_preload) {
                ctx.set_return_i32(0);
                return VISE_OK;
            }
            char line[32];
            std::snprintf(line, sizeof(line), "%08X %08X\n", hash, template_hash);
            out += line;
        }
        if (out == text) {
            ctx.set_return_i32(1); // already as asked
            return VISE_OK;
        }
        const std::wstring tmp = s->preload_path + L".tmp";
        FILE* f = nullptr;
        if (::_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) {
            ctx.set_return_i32(0);
            return VISE_OK;
        }
        const bool wrote = std::fwrite(out.data(), 1u, out.size(), f) == out.size();
        const bool closed = std::fclose(f) == 0;
        if (!wrote || !closed ||
            !::MoveFileExW(tmp.c_str(), s->preload_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            (void)::DeleteFileW(tmp.c_str());
            ctx.set_return_i32(0);
            return VISE_OK;
        }
    } catch (...) {
        ctx.set_return_i32(0);
        return VISE_OK;
    }
    logf(false, "VISE::_ITEM_INFO_PRELOAD %08X %s", hash, template_hash ? "listed" : "taken off the list");
    ctx.set_return_i32(1);
    return VISE_OK;
}

using native_clothing::bytes_match;

} // namespace

// Programmatic weapon-item setup: clone the template item record/UI data,
// swap the stock icon key in the cloned raw records, and serve the label on
// the item's name labels through joaat("vise_item_<hex>"). Script thread only.
int32_t native_item_register_labeled(uint32_t hash, uint32_t template_hash, const char* label,
                                     uint64_t template_icon_key, uint64_t icon_key,
                                     uint32_t* out_label_text, uint32_t* out_icon_swapped) noexcept
{
    if (out_label_text)
        *out_label_text = 0u;
    if (out_icon_swapped)
        *out_icon_swapped = 0u;
    if (hash == 0u || template_hash == 0u)
        return 0;
    State* s = g_state;
    if (!s || s->disabled || s->stopping || !ready())
        return -1;
    int32_t added = 0;
    try {
        std::lock_guard<std::mutex> lock(s->add_mu);
        added = add_item_locked(hash, template_hash, true);
    } catch (...) {
        return -1;
    }
    if (added == -2)
        return -2;
    if (added != 1) {
        // Already registered by an earlier call, or refused: only continue
        // when the mod item exists so retries can finish label/icon setup.
        if (!find_mod_item(hash))
            return added == 0 ? 0 : added;
    }
    ModItem* item = find_mod_item(hash);
    if (!item)
        return 0;
    item->icon_from = template_icon_key;
    item->icon_to = icon_key;
    item->last_icon_swapped = 0u;
    uint32_t text = 0u;
    const bool has_label = label != nullptr && label[0] != '\0';
    if (has_label) {
        WordsRead w{};
        if (!read_words_arg(label, w))
            return -4;
        char name[32];
        std::snprintf(name, sizeof(name), "vise_item_%08x", hash);
        text = joaat(name);
        if (text == 0u)
            text = 1u;
        try {
            if (!ensure_text_hook() || !text_put(text, w))
                return -4;
        } catch (...) {
            return -4;
        }
        item->name_dirty = item->name_dirty || item->name_text != text;
        item->name_text = text;
    }
    const int32_t ui = ui_apply(*item, true);
    if (out_label_text)
        *out_label_text = has_label ? text : item->name_text;
    if (out_icon_swapped)
        *out_icon_swapped = item->last_icon_swapped;
    logf(ui <= 0, "VISE weapon item %08X = \"%s\": UI data %d, icon swapped %u", hash,
         has_label ? label : "", ui, item->last_icon_swapped);
    return ui > 0 ? 1 : ui;
}

vise_status_t register_native_items(NativeRegistry& registry, uintptr_t image_base,
                                    uint32_t image_size, NativeItemsThreadReady thread_ready,
                                    NativeItemsLog log) noexcept
{
    if (!g_state && (!bytes_match(image_base, image_size, lookup_rva, lookup_bytes.data(), lookup_bytes.size()) ||
        !bytes_match(image_base, image_size, factory_rva, factory_bytes.data(), factory_bytes.size()) ||
        !bytes_match(image_base, image_size, guid_find_rva, guid_find_bytes.data(), guid_find_bytes.size()) ||
        !bytes_match(image_base, image_size, guid_insert_rva, guid_insert_bytes.data(), guid_insert_bytes.size()) ||
        !bytes_match(image_base, image_size, local_inventory_rva, inv_bytes_a.data(), inv_bytes_a.size()) ||
        !bytes_match(image_base, image_size, local_inventory_rva + 7u, inv_bytes_b.data(), inv_bytes_b.size()) ||
        !native_clothing::image_range(image_base, image_size, manager_rva, 8u) ||
        !native_clothing::image_range(image_base, image_size, set_db_rva, 8u))) {
        if (log)
            log(true, "VISE item / wardrobe / item set natives not offered: game code does not match 1.0.2.1");
        return VISE_ERR_INVALID_ARG;
    }
    State* s = g_state;
    const bool first = s == nullptr;
    if (first) {
    try {
        s = new State();
    } catch (...) {
        return VISE_ERR_INVALID_ARG;
    }
    s->base = image_base;
    s->image_size = image_size;
    s->thread_ready = thread_ready;
    s->log = log;
    s->ui_ok = bytes_match(image_base, image_size, game_alloc_rva, game_alloc_bytes.data(), game_alloc_bytes.size());
    s->text_ok =
        bytes_match(image_base, image_size, text_lookup_rva, text_lookup_bytes.data(), text_lookup_bytes.size());
    s->load_ok = bytes_match(image_base, image_size, item_load_rva, item_load_bytes.data(), item_load_bytes.size());
    if (log && !s->ui_ok)
        log(true, "VISE item UI data cloning off: game allocator does not match 1.0.2.1");
    g_state = s;
    start_preload(s);
    } else if (s->base != image_base || s->image_size != image_size) {
        return VISE_ERR_INVALID_ARG;
    } else if (s->stopping.exchange(false, std::memory_order_acq_rel)) {
        if (!s->disabled && (s->item_count.load() != 0u || s->preload_pending.load() != 0u)) {
            try {
                std::lock_guard<std::mutex> lock(s->add_mu);
                (void)ensure_hook();
                if (s->preload_pending.load() != 0u && s->load_ok) {
                    std::string error;
                    (void)native_clothing::install_hook(s->load_hook, s->load_original, s->base, s->image_size,
                        item_load_rva, reinterpret_cast<void*>(&item_load_detour), item_load_bytes, 6u, error);
                }
                if (s->text_count.load() != 0u)
                    (void)ensure_text_hook();
            } catch (...) { s->disabled = true; }
        }
    }

    const struct {
        uint64_t hash;
        NativeHandler handler;
        const char* name;
    } entries[] = {
        {0x5649534549494144ull, &info_add_native, "VISE::_ITEM_INFO_ADD"},   // "VISEIIAD"
        {0x5649534557475254ull, &grant_native, "VISE::_WARDROBE_GRANT"},     // "VISEWGRT"
        {0x5649534557475256ull, &grant_v_native, "VISE::_WARDROBE_GRANT_V"}, // "VISEWGRV"
        {0x5649534549505245ull, &info_preload_native, "VISE::_ITEM_INFO_PRELOAD"}, // "VISEIPRE"
        {0x5649534557534C54ull, &slot_of_native, "VISE::_WARDROBE_SLOT_OF"}, // "VISEWSLT"
        {0x564953455341444Cull, &set_add_like_native, "VISE::_ITEM_SET_ADD_LIKE"},      // "VISESADL"
        {0x5649534553414453ull, &set_add_section_native, "VISE::_ITEM_SET_ADD_SECTION"}, // "VISESADS"
        {0x5649534554585354ull, &text_set_native, "VISE::_TEXT_SET"},              // "VISETXST"
        {0x56495345494E414Dull, &item_set_name_native, "VISE::_ITEM_SET_NAME"},    // "VISEINAM"
        {0x564953454D454D47ull, &game_memory_native, "VISE::_GAME_MEMORY"},        // "VISEMEMG"
    };
    try {
    for (const auto& e : entries) {
        if (registry.contains(e.hash))
            continue;
        if (!s->text_ok && (e.handler == &text_set_native || e.handler == &item_set_name_native)) {
            if (log)
                log(true, "VISE::_TEXT_SET / _ITEM_SET_NAME not offered: text lookup does not match 1.0.2.1");
            continue;
        }
        const vise_status_t st = registry.register_native(e.hash, e.handler, nullptr, e.name);
        if (st != VISE_OK)
            return st;
    }
    } catch (...) { return VISE_ERR_INTERNAL; }
    return VISE_OK;
}

bool native_mod_item_known(uint32_t hash) noexcept
{
    return g_state && !g_state->disabled && !g_state->stopping && find_mod_entry(hash) != nullptr;
}

void restore_native_clothing_arrays(bool discard) noexcept
{
    native_clothing::restore_arrays(discard);
}

void shutdown_native_items() noexcept
{
    State* s = g_state;
    if (!s || s->stopping.exchange(true))
        return;
    std::lock_guard<std::mutex> lock(s->add_mu);
    bool ok = true;
    for (JumpHook* hook : {&s->load_hook, &s->acquire_hook, &s->flag_hook, &s->unlocked_hook, &s->visible_hook, &s->text_hook, &s->hook})
        ok = native_clothing::remove_hook(*hook) && ok;
    s->hook_tried = s->text_hook_tried = s->unlock_hooks_tried = false;
    for (uint32_t i = 0u; i < s->item_count.load(); ++i)
        s->items[i].name_dirty = s->items[i].name_text != 0u;
    if (!ok)
        logf(true, "VISE clothing: one or more item hooks could not be removed");
}

void keep_native_items() noexcept
{
    State* s = g_state;
    if (!s || !s->ui_ok || s->item_count.load(std::memory_order_acquire) == 0u || !ready())
        return;
    const uint64_t now = ::GetTickCount64();
    if (now - s->last_flush_ms >= 250u) {
        s->last_flush_ms = now;
        flush_ui();
    }
    if (now - s->last_keep_ms < 1000u)
        return;
    s->last_keep_ms = now;
    for (uint32_t i = 0u, n = s->item_count.load(std::memory_order_acquire); i < n; ++i) {
        ModItem& it = s->items[i];
        const uint8_t seen = it.flag_seen.load(std::memory_order_relaxed);
        if (seen != 0u && seen != it.flag_logged) {
            it.flag_logged = seen;
            logf(false, "VISE item %08X: UNLOCK_IS_UNLOCK_FLAG_SET was false (store: \"currently sold out\"); "
                        "answered yes",
                 it.hash.load(std::memory_order_relaxed));
        }
    }
    static KeepCall c; // script thread only
    c.base = s->base;
    c.count = 0u;
    const auto report = invoke_guarded(keep_thunk, &c);
    if (report.faulted) {
        set_fault("VISE item UI maintenance", 0u, report);
        return;
    }
    for (uint32_t i = 0u; i < c.count; ++i)
        s->items[c.missing[i]].ui_queued = true; // new, or dropped by a reload
    flush_ui();
}

} // namespace vise::core
#else
namespace vise::core {
vise_status_t register_native_items(NativeRegistry&, uintptr_t, uint32_t, NativeItemsThreadReady,
                                    NativeItemsLog) noexcept { return VISE_ERR_UNAVAILABLE; }
void keep_native_items() noexcept {}
void shutdown_native_items() noexcept {}
bool native_mod_item_known(uint32_t) noexcept { return false; }
int32_t native_item_register_labeled(uint32_t, uint32_t, const char*, uint64_t, uint64_t, uint32_t*, uint32_t*) noexcept { return 0; }
void restore_native_clothing_arrays(bool) noexcept {}
} // namespace vise::core
#endif
