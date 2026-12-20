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
#if defined(_WIN32)
#include <vise/fault_guard.hpp>
#include <vise/jump_hook.hpp>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef exception_code

#include <array>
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
    // Set once ui_apply has looked for the game's own UI entry of the hash
    // (items registered from the preload list get their UI data later, on
    // the script thread).
    bool ui_seen = false;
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

struct PreloadEntry {
    uint32_t hash = 0u;
    uint32_t template_hash = 0u;
    std::atomic<bool> done{false};
};
constexpr std::size_t max_preload = 64u;

struct State {
    uintptr_t base = 0u;
    NativeItemsThreadReady thread_ready = nullptr;
    NativeItemsLog log = nullptr;
    JumpHook hook;
    std::atomic<void*> original{nullptr};
    bool hook_tried = false;
    bool disabled = false;
    std::array<ModItem, max_items> items{};
    std::atomic<uint32_t> item_count{0u};
    bool ui_ok = false; // the game allocator matched: UI data cloning offered
    uint64_t last_keep_ms = 0u;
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

void logf(bool warn, const char* fmt, ...)
{
    if (!g_state || !g_state->log)
        return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    g_state->log(warn, line);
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
int32_t ui_apply(ModItem& item, bool first) noexcept;

void* lookup_detour(void* mgr, uint32_t hash)
{
    auto original = reinterpret_cast<LookupFn>(g_state->original.load(std::memory_order_acquire));
    void* found = original(mgr, hash);
    if (found)
        return found;
    uint8_t* e = find_mod_entry(hash);
    return e ? e + 8u : nullptr;
}

bool visible_detour(uint32_t hash, uint32_t arg)
{
    if (find_mod_entry(hash))
        return true;
    auto original = reinterpret_cast<UnlockFn>(g_state->visible_original.load(std::memory_order_acquire));
    return original ? original(hash, arg) : false;
}

bool unlocked_detour(uint32_t hash, uint32_t arg)
{
    if (find_mod_entry(hash))
        return true;
    auto original = reinterpret_cast<UnlockFn>(g_state->unlocked_original.load(std::memory_order_acquire));
    return original ? original(hash, arg) : false;
}

bool flag_detour(uint32_t hash, uint32_t arg)
{
    auto original = reinterpret_cast<UnlockFn>(g_state->flag_original.load(std::memory_order_acquire));
    const bool r = original ? original(hash, arg) : false;
    if (r)
        return true;
    ModItem* it = find_mod_item(hash);
    if (!it)
        return false;
    uint8_t want = 0u;
    it->flag_seen.compare_exchange_strong(want, 1u, std::memory_order_relaxed);
    return true;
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
        const bool ok = h.hook->install(reinterpret_cast<void*>(s->base + h.rva), h.detour,
                                        std::span<const uint8_t>(unlock_bytes.data(), unlock_bytes.size()), 6u,
                                        std::nullopt, &err, h.original);
        logf(!ok, "VISE::_ITEM_INFO_ADD: %s hook %s%s", h.name, ok ? "installed" : "refused: ", ok ? "" : err.c_str());
    }
}

bool ready() noexcept
{
    return g_state && !g_state->disabled && (!g_state->thread_ready || g_state->thread_ready());
}

// ---- _ITEM_INFO_ADD -------------------------------------------------------

struct InfoAddCall {
    uintptr_t base;
    uint32_t hash;
    uint32_t template_hash;
    const uint8_t* template_entry; // out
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
    if (info)
        c.template_entry = info - 8u;
}

bool ensure_hook()
{
    State* s = g_state;
    if (s->original.load(std::memory_order_acquire))
        return true;
    if (s->hook_tried)
        return false;
    s->hook_tried = true;
    std::string err;
    const bool ok = s->hook.install(reinterpret_cast<void*>(s->base + lookup_rva),
                                    reinterpret_cast<void*>(&lookup_detour),
                                    std::span<const uint8_t>(lookup_bytes.data(), lookup_bytes.size()),
                                    6u, std::nullopt, &err, &s->original);
    if (!ok) {
        logf(true, "VISE::_ITEM_INFO_ADD: item lookup hook refused: %s", err.c_str());
        return false;
    }
    logf(false, "VISE::_ITEM_INFO_ADD: item lookup hook installed");
    ensure_unlock_hooks();
    return true;
}

// Registers `hash` as a copy of `template_hash`'s record. Caller holds
// add_mu. ui_now: clone the UI data now (script thread only); otherwise
// keep_native_items() does it on the script thread.
// 1 = ready (or the game has its own record), 0 = refused, -2 = template
// not loaded (yet).
int32_t add_item_locked(uint32_t hash, uint32_t template_hash, bool ui_now)
{
    State* s = g_state;
    if (find_mod_item(hash))
        return 1;
    try {
        if (!ensure_hook())
            return 0;
    } catch (...) {
        return 0;
    }
    InfoAddCall c{s->base, hash, template_hash, nullptr, false};
    if (invoke_guarded(info_add_thunk, &c).faulted) {
        logf(true, "VISE::_ITEM_INFO_ADD %08X: lookup faulted", hash);
        return 0;
    }
    if (c.already)
        return 1; // the game has its own record: nothing to add
    if (!c.template_entry)
        return -2;
    const uint32_t n = s->item_count.load(std::memory_order_relaxed);
    if (n >= max_items)
        return 0;
    auto* entry = static_cast<uint8_t*>(
        ::VirtualAlloc(nullptr, entry_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!entry)
        return 0;
    struct Copy {
        uint8_t* dst;
        const uint8_t* src;
    } cp{entry, c.template_entry};
    if (invoke_guarded([](void* u) {
            auto& k = *static_cast<Copy*>(u);
            std::memcpy(k.dst, k.src, entry_size);
        }, &cp).faulted) {
        ::VirtualFree(entry, 0, MEM_RELEASE);
        return 0;
    }
    // entry+0 key, info+0x08 hash, info+0x28 hash again
    std::memcpy(entry + 0x00u, &hash, 4u);
    std::memcpy(entry + 0x08u + 0x08u, &hash, 4u);
    std::memcpy(entry + 0x08u + 0x28u, &hash, 4u);
    s->items[n].entry = entry;
    s->items[n].ui_source = template_hash;
    s->items[n].template_hash = template_hash;
    s->items[n].ui_seen = false;
    s->items[n].hash.store(hash, std::memory_order_relaxed);
    s->item_count.store(n + 1u, std::memory_order_release);
    if (ui_now) {
        const int32_t ui = ui_apply(s->items[n], true);
        logf(false, "VISE::_ITEM_INFO_ADD %08X from %08X ready (UI data: %d)", hash, template_hash, ui);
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
    if (ModItem* known = find_mod_item(hash)) {
        (void)ui_apply(*known, false); // the UI table may have been reloaded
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
    return w.items != nullptr || w.count == 0u;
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
}

vise_status_t slot_of_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 1u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_u64(0u);
    if (!ready())
        return VISE_OK;
    SlotCall c{g_state->base, static_cast<uint32_t>(ctx.arg_u64(0)), 0u};
    if (!invoke_guarded(slot_thunk, &c).faulted)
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
    if (find(core, item + 0x20u) == item)
        return 0;
    struct Out {
        uint8_t* groups;
        uint32_t cap;
        uint32_t idx;
        uint8_t inserted;
        uint8_t pad[7];
    } out{};
    reinterpret_cast<GuidInsertFn>(base + guid_insert_rva)(core + 0x60u, &out, item + 0x20u);
    if (!out.groups || out.idx >= out.cap)
        return -9;
    uint8_t* slot = out.groups + static_cast<std::size_t>(out.idx >> 4) * 0x190u +
                    static_cast<std::size_t>(out.idx & 0xFu) * 0x18u;
    if (out.inserted)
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
    if (uint8_t* core = find_core(c.base, w)) {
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
    reinterpret_cast<VoidFn2>(vt[0x80 / 8])(item, 1u);
    c.step = "owner";
    set_owner(w, c.template_hash, c.variant, item, false, c.owner);
    c.step = "add child";
    void** pvt = nullptr;
    std::memcpy(&pvt, w.ext4, 8u);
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
// TODO: the real node size is being confirmed; fields are known up to +0x33.
constexpr std::size_t set_node_clone_size = 0x40u;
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

template <typename T>
void publish(uint8_t* p, T v)
{
    std::atomic_thread_fence(std::memory_order_release);
    *reinterpret_cast<volatile T*>(p) = v;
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
};
SetArena g_set_arena;

uint8_t* set_alloc(std::size_t size) noexcept
{
    size = (size + 15u) & ~static_cast<std::size_t>(15u);
    if (size > g_set_arena.left) {
        const std::size_t chunk = size > 0x10000u ? size : 0x10000u;
        auto* p = static_cast<uint8_t*>(::VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!p)
            return nullptr;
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

void walk_node(uint8_t* node, int depth, NodeVisit visit, void* user)
{
    if (!sane_ptr(node) || depth >= max_set_depth)
        return;
    visit(node, user);
    auto* kids = rd<uint8_t**>(node + node_children);
    const uint16_t nk = rd<uint16_t>(node + node_child_count);
    if (nk == 0u || nk >= max_set_count || !sane_ptr(kids))
        return;
    for (uint16_t i = 0u; i < nk; ++i)
        walk_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(kids + i)), depth + 1, visit, user);
}

// Must run under invoke_guarded. False when the db is not loaded yet.
bool walk_sets(uintptr_t base, NodeVisit visit, void* user)
{
    auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(base + set_db_rva));
    if (!sane_ptr(db))
        return false;
    auto* recs = rd<uint8_t*>(db + 0x10u);
    const uint16_t n = rd<uint16_t>(db + 0x18u);
    if (n == 0u || n >= max_set_count || !sane_ptr(recs))
        return false;
    for (uint16_t i = 0u; i < n; ++i) {
        const uint8_t* rec = recs + static_cast<std::size_t>(i) * set_record_stride;
        auto* list = rd<uint8_t**>(rec + 0x08u);
        const uint16_t nl = rd<uint16_t>(rec + 0x10u);
        if (nl == 0u || nl >= max_set_count || !sane_ptr(list))
            continue;
        for (uint16_t j = 0u; j < nl; ++j)
            walk_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(list + j)), 1, visit, user);
    }
    return true;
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

void like_visit(uint8_t* node, void* user)
{
    auto& t = *static_cast<SetTargets*>(user);
    const uint8_t* ents = rd<uint8_t*>(node + node_entries);
    const uint16_t ne = rd<uint16_t>(node + node_entry_count);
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
    add_target(t, node);
}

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
    c.loaded = walk_sets(c.base, &like_visit, &t);
    if (!c.loaded)
        return;
    for (std::size_t k = 0u; k < t.count; ++k) {
        uint8_t* node = t.nodes[k];
        const uint8_t* old = rd<uint8_t*>(node + node_entries);
        const uint16_t ne = rd<uint16_t>(node + node_entry_count);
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
        uint8_t* fresh = set_alloc((static_cast<std::size_t>(ne) + 1u) * set_entry_size);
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
        publish<uint8_t*>(node + node_entries, fresh);
        publish<uint16_t>(node + node_entry_count, static_cast<uint16_t>(ne + 1u));
        publish<uint16_t>(node + node_entry_cap, static_cast<uint16_t>(ne + 1u));
        ++c.added;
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
    if (item == 0u || templ == 0u || item == templ || !ready())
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

void key_visit(uint8_t* node, void* user)
{
    auto& t = *static_cast<SetTargets*>(user);
    if (rd<uint32_t>(node + node_key) == t.match_key)
        add_target(t, node);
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
    c.loaded = walk_sets(c.base, &key_visit, &t);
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

        uint8_t* clone = set_alloc(set_node_clone_size);
        uint8_t* ents = set_alloc(set_entry_size);
        auto* list = reinterpret_cast<uint8_t**>(set_alloc((static_cast<std::size_t>(nk) + 1u) * 8u));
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
        publish<uint8_t**>(parent + node_children, list);
        publish<uint16_t>(parent + node_child_count, static_cast<uint16_t>(nk + 1u));
        if (nk != 0u && cap >= nk && cap < max_set_count)
            publish<uint16_t>(parent + node_child_cap, static_cast<uint16_t>(nk + 1u));
        ++c.added;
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
        !ready())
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

uint32_t table_lower(const uint8_t* arr, uint32_t n, std::size_t stride, uint32_t key)
{
    uint32_t lo = 0u;
    uint32_t hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (rd<uint32_t>(arr + static_cast<std::size_t>(mid) * stride) < key)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

const uint8_t* table_find(const uint8_t* mgr, const SortedTable& t, uint32_t key)
{
    const uint8_t* arr = rd<uint8_t*>(mgr + t.ptr_off);
    const uint16_t n = rd<uint16_t>(mgr + t.count_off);
    if (n == 0u || !sane_ptr(arr))
        return nullptr;
    const uint32_t i = table_lower(arr, n, t.stride, key);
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

// Inserts `entry` (t.stride bytes, key first) or replaces the entry with its key.
bool table_put(uintptr_t base, uint8_t* mgr, const SortedTable& t, const uint8_t* entry)
{
    const uint8_t* arr = rd<uint8_t*>(mgr + t.ptr_off);
    const uint16_t n = rd<uint16_t>(mgr + t.count_off);
    if (n != 0u && !sane_ptr(arr))
        return false;
    const uint32_t key = rd<uint32_t>(entry);
    const uint32_t pos = n != 0u ? table_lower(arr, n, t.stride, key) : 0u;
    const bool replace = pos < n && rd<uint32_t>(arr + static_cast<std::size_t>(pos) * t.stride) == key;
    const uint32_t count = replace ? n : n + 1u;
    if (count > 0xFFFFu)
        return false;
    uint8_t* fresh = game_alloc(base, static_cast<std::size_t>(count) * t.stride);
    if (!fresh)
        return false;
    const std::size_t head = static_cast<std::size_t>(pos) * t.stride;
    const std::size_t tail = static_cast<std::size_t>(pos + (replace ? 1u : 0u)) * t.stride;
    const std::size_t total = static_cast<std::size_t>(n) * t.stride;
    if (head)
        std::memcpy(fresh, arr, head);
    std::memcpy(fresh + head, entry, t.stride);
    if (total > tail)
        std::memcpy(fresh + head + t.stride, arr + tail, total - tail);
    const uint16_t cap = rd<uint16_t>(mgr + t.cap_off);
    publish<uint8_t*>(mgr + t.ptr_off, fresh);
    publish<uint16_t>(mgr + t.count_off, static_cast<uint16_t>(count));
    if (cap >= n)
        publish<uint16_t>(mgr + t.cap_off, static_cast<uint16_t>(count));
    return true;
}

// Deep copy of UI entry `src` keyed `key` into `out`. name_text != 0 makes
// every name label hold exactly that text hash (adding a LABEL_TYPE_LABEL
// label when the source has none).
bool ui_clone(uintptr_t base, const uint8_t* src, uint32_t src_key, uint32_t key, uint32_t name_text,
              uint8_t* out)
{
    std::memcpy(out, src, ui_entry_size);
    std::memcpy(out, &key, 4u);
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
    }
    std::memcpy(out + 0x20u, &nrecs, 8u);
    return true;
}

struct UiCall {
    uintptr_t base;
    ModItem* item;
    bool first;
    int32_t result;
};

// Result: 1 cloned, 2 the game's own UI data kept, -1 no manager, -3 no
// source entry, -4 copy failed, -5 publish failed.
void ui_thunk(void* user)
{
    auto& c = *static_cast<UiCall*>(user);
    ModItem& item = *c.item;
    auto* mgr = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(c.base + manager_rva));
    if (!sane_ptr(mgr)) {
        c.result = -1;
        return;
    }
    const uint32_t hash = item.hash.load(std::memory_order_relaxed);
    if (c.first && table_find(mgr, ui_table, hash))
        item.ui_source = hash; // the game has UI data of its own for this hash
    if (item.ui_source == hash && item.name_text == 0u) {
        c.result = 2;
    } else if (const uint8_t* src = table_find(mgr, ui_table, item.ui_source)) {
        alignas(16) uint8_t e[ui_entry_size];
        if (!ui_clone(c.base, src, item.ui_source, hash, item.name_text, e))
            c.result = -4;
        else
            c.result = table_put(c.base, mgr, ui_table, e) ? 1 : -5;
    } else {
        c.result = -3;
    }
    if (item.template_hash != 0u && item.template_hash != hash && !table_find(mgr, tint_table, hash)) {
        if (const uint8_t* ts = table_find(mgr, tint_table, item.template_hash)) {
            uint8_t te[0x0Cu];
            std::memcpy(te, ts, sizeof(te));
            std::memcpy(te, &hash, 4u);
            (void)table_put(c.base, mgr, tint_table, te);
        }
    }
}

int32_t ui_apply(ModItem& item, bool first) noexcept
{
    State* s = g_state;
    if (!s->ui_ok || s->disabled)
        return -6;
    UiCall c{s->base, &item, first || !item.ui_seen, 0};
    const FaultReport r = invoke_guarded(ui_thunk, &c);
    if (r.faulted) {
        set_fault("VISE item UI data", item.hash.load(std::memory_order_relaxed), r);
        return -2;
    }
    if (c.result != -1)
        item.ui_seen = true; // the manager was there: the game's own entry was looked for
    return c.result;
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
        if ((it.ui_source != h || it.name_text != 0u) && !table_find(mgr, ui_table, h))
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
    const uint32_t n = s->text_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->texts[i].hash.load(std::memory_order_relaxed) == hash) {
            if (const char* w = s->texts[i].words.load(std::memory_order_acquire))
                return w;
        }
    }
    return reinterpret_cast<TextLookupFn>(s->text_original.load(std::memory_order_acquire))(ctx, hash, raw);
}

bool ensure_text_hook()
{
    State* s = g_state;
    if (s->text_original.load(std::memory_order_acquire))
        return true;
    if (!s->text_ok || s->text_hook_tried)
        return false;
    s->text_hook_tried = true;
    std::string err;
    const bool ok = s->text_hook.install(reinterpret_cast<void*>(s->base + text_lookup_rva),
                                         reinterpret_cast<void*>(&text_detour),
                                         std::span<const uint8_t>(text_lookup_bytes.data(), text_lookup_bytes.size()),
                                         7u, std::nullopt, &err, &s->text_original);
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
    auto* copy = reinterpret_cast<char*>(set_alloc(w.length + 1u));
    if (!copy)
        return false;
    std::memcpy(copy, w.bytes, w.length + 1u);
    const uint32_t n = s->text_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->texts[i].hash.load(std::memory_order_relaxed) == hash) {
            s->texts[i].words.store(copy, std::memory_order_release);
            return true;
        }
    }
    if (n >= max_texts)
        return false;
    s->texts[n].words.store(copy, std::memory_order_relaxed);
    s->texts[n].hash.store(hash, std::memory_order_relaxed);
    s->text_count.store(n + 1u, std::memory_order_release);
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
// UI data's name labels). 1 = done, -1 not ready, -3 item not added,
// -4 text hook refused, other values: the UI data result (see ui_thunk).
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
    item->name_text = text;
    const int32_t ui = ui_apply(*item, false);
    logf(ui != 1, "VISE::_ITEM_SET_NAME %08X = \"%s\" (text %08X, UI data %d)", hash, w.bytes, text, ui);
    ctx.set_return_i32(ui);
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
    int32_t r = 0;
    try {
        std::lock_guard<std::mutex> lock(g_state->add_mu);
        if (e.done.load(std::memory_order_acquire))
            return true;
        r = add_item_locked(e.hash, e.template_hash, false);
    } catch (...) {
        r = 0;
    }
    if (r == -2)
        return false; // template not loaded yet
    if (r != 1)
        logf(true, "VISE item preload %08X from %08X refused", e.hash, e.template_hash);
    e.done.store(true, std::memory_order_release);
    g_state->preload_pending.fetch_sub(1u, std::memory_order_acq_rel);
    return true;
}

uint64_t item_load_detour(void* inv, void* a2, void* a3, void* desc)
{
    State* s = g_state;
    if (desc && s->preload_pending.load(std::memory_order_acquire) != 0u) {
        uint32_t hash = 0u;
        std::memcpy(&hash, static_cast<const uint8_t*>(desc) + 0x38u, 4u); // the loader reads it too
        if (PreloadEntry* e = find_preload(hash))
            (void)preload_one(*e);
    }
    auto original = reinterpret_cast<ItemLoadFn>(s->load_original.load(std::memory_order_acquire));
    return original(inv, a2, a3, desc);
}

struct TemplateProbe {
    uintptr_t base;
    uint32_t hash;
    uint8_t snapshot[entry_size];
    bool found;
};

// Copies the template's record (null when the manager or record is missing).
void template_probe_thunk(void* user)
{
    auto& c = *static_cast<TemplateProbe*>(user);
    c.found = false;
    void* mgr = *reinterpret_cast<void* const*>(c.base + manager_rva);
    if (!mgr)
        return;
    LookupFn original = reinterpret_cast<LookupFn>(g_state->original.load(std::memory_order_acquire));
    if (!original)
        original = reinterpret_cast<LookupFn>(c.base + lookup_rva);
    auto* info = static_cast<const uint8_t*>(original(mgr, c.hash));
    if (!info)
        return;
    std::memcpy(c.snapshot, info - 8u, entry_size);
    c.found = true;
}

DWORD WINAPI preload_worker(void*)
{
    State* s = g_state;
    constexpr DWORD poll_ms = 100u;
    constexpr int steady_polls = 20;     // the template record unchanged for 2 s
    constexpr int max_polls = 20 * 600;  // give up after 20 minutes
    static TemplateProbe probe[max_preload];
    int steady[max_preload] = {};
    for (int poll = 0; poll < max_polls; ++poll) {
        if (s->disabled || s->preload_pending.load(std::memory_order_acquire) == 0u)
            return 0u;
        for (uint32_t i = 0u; i < s->preload_count; ++i) {
            PreloadEntry& e = s->preload[i];
            if (e.done.load(std::memory_order_acquire))
                continue;
            TemplateProbe now{};
            now.base = s->base;
            now.hash = e.template_hash;
            if (invoke_guarded(template_probe_thunk, &now).faulted || !now.found) {
                steady[i] = 0;
                continue;
            }
            if (steady[i] > 0 && std::memcmp(now.snapshot, probe[i].snapshot, entry_size) == 0) {
                if (++steady[i] > steady_polls)
                    (void)preload_one(e);
            } else {
                probe[i] = now;
                steady[i] = 1;
            }
        }
        ::Sleep(poll_ms);
    }
    logf(true, "VISE item preload: %u item(s) never registered (template not loaded)",
         s->preload_pending.load(std::memory_order_acquire));
    return 0u;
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
    if (::_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
        return out;
    char buf[1024];
    std::size_t n = 0u;
    while ((n = std::fread(buf, 1u, sizeof(buf), f)) > 0u && out.size() < preload_file_max)
        out.append(buf, n);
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
        const std::string line = text.substr(pos, eol - pos);
        pos = eol + 1u;
        const char* p = line.c_str();
        char* after = nullptr;
        const unsigned long h = std::strtoul(p, &after, 16);
        if (after == p || (*after != ' ' && *after != '\t'))
            continue;
        p = after;
        const unsigned long t = std::strtoul(p, &after, 16);
        if (after == p || h == 0u || t == 0u || h > 0xFFFFFFFFul || t > 0xFFFFFFFFul)
            continue;
        fn(static_cast<uint32_t>(h), static_cast<uint32_t>(t));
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
            const bool ok = s->load_hook.install(reinterpret_cast<void*>(s->base + item_load_rva),
                                                 reinterpret_cast<void*>(&item_load_detour),
                                                 std::span<const uint8_t>(item_load_bytes.data(),
                                                                          item_load_bytes.size()),
                                                 6u, std::nullopt, &err, &s->load_original);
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
    // The background worker would register items from its own thread while the
    // game may still be loading its item data; the load hook registers them on
    // the game's own load path instead, so the worker stays off for now.
    constexpr bool use_worker = false;
    HANDLE t = use_worker ? ::CreateThread(nullptr, 0u, &preload_worker, nullptr, 0u, nullptr) : nullptr;
    if (t)
        ::CloseHandle(t);
    logf(false, "VISE item preload: %u item(s) listed, waiting for the item info manager%s", s->preload_count,
         t ? "" : " (worker refused: load hook only)");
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
        bool same = false;
        uint32_t lines = 0u;
        parse_preload(text, [&](uint32_t h, uint32_t t) {
            if (h == hash) {
                same = same || t == template_hash;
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
        if ((template_hash != 0u && same) || (template_hash == 0u && out.size() == text.size() &&
                                             out == text)) {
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

bool bytes_match(uintptr_t base, uint32_t image_size, uintptr_t rva, const uint8_t* bytes,
                 std::size_t n) noexcept
{
    if (rva + n > image_size)
        return false;
    return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes, n) == 0;
}

} // namespace

vise_status_t register_native_items(NativeRegistry& registry, uintptr_t image_base,
                                    uint32_t image_size, NativeItemsThreadReady thread_ready,
                                    NativeItemsLog log) noexcept
{
    if (g_state)
        return VISE_OK;
    if (!bytes_match(image_base, image_size, lookup_rva, lookup_bytes.data(), lookup_bytes.size()) ||
        !bytes_match(image_base, image_size, factory_rva, factory_bytes.data(), factory_bytes.size()) ||
        !bytes_match(image_base, image_size, guid_find_rva, guid_find_bytes.data(), guid_find_bytes.size()) ||
        !bytes_match(image_base, image_size, guid_insert_rva, guid_insert_bytes.data(), guid_insert_bytes.size()) ||
        !bytes_match(image_base, image_size, local_inventory_rva, inv_bytes_a.data(), inv_bytes_a.size()) ||
        !bytes_match(image_base, image_size, local_inventory_rva + 7u, inv_bytes_b.data(), inv_bytes_b.size()) ||
        manager_rva + 8u > image_size || set_db_rva + 8u > image_size) {
        if (log)
            log(true, "VISE item / wardrobe / item set natives not offered: game code does not match 1.0.2.1");
        return VISE_ERR_INVALID_ARG;
    }
    State* s = nullptr;
    try {
        s = new State();
    } catch (...) {
        return VISE_ERR_INVALID_ARG;
    }
    s->base = image_base;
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
    };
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
    return VISE_OK;
}

void keep_native_items() noexcept
{
    State* s = g_state;
    if (!s || !s->ui_ok || s->item_count.load(std::memory_order_acquire) == 0u || !ready())
        return;
    const uint64_t now = ::GetTickCount64();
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
    if (invoke_guarded(keep_thunk, &c).faulted)
        return;
    for (uint32_t i = 0u; i < c.count; ++i) {
        ModItem& it = s->items[c.missing[i]];
        const int32_t r = ui_apply(it, false);
        logf(r != 1 && r != 2, "VISE item UI data %08X put in (new or after a reload): %d",
             it.hash.load(std::memory_order_relaxed), r);
    }
}

} // namespace vise::core
#endif // _WIN32
