// Mod items sold through the game's own clothing store menu.
// See native_store.hpp for the natives and docs/re-notes-store-menu.md for how
// the store menu works. Game 1.0.2.1 addresses:
//   0x03E9B220  IS_SOURCE_LIST_ITEM impl (u32 item, u32 set, u32 rules, u32 node, u32) -> bool
//               (only caller: the native handler 0x03E8E090)
//   0x0ABB9AA8  per-item db slot; acquire-cost records at +0x30, u16 count +0x38,
//               stride 0x28, sorted by u32 item hash; +0x18 variants, u16 count +0x20
//   0x01907320  cost variant by index (checked only, not hooked: it reads the same table)
//   0x0ABB8E50  item set db slot (records +0x10, u16 count +0x18, stride 0x28)
//   0x04D9C140  game allocator (align, size)
#include <vise/native_store.hpp>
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
#include <cstring>
#include <string>

namespace vise::core {
namespace {

constexpr uintptr_t source_list_rva = 0x03E9B220u;
constexpr std::array<uint8_t, 10> source_list_bytes{0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20};
constexpr uintptr_t cost_db_rva = 0x0ABB9AA8u;
constexpr uintptr_t cost_variant_rva = 0x01907320u; // push rsi/rdi/rbx; test edx,edx; js; mov rax,[rip+d]
constexpr std::array<uint8_t, 14> cost_variant_bytes{0x56, 0x57, 0x53, 0x85, 0xD2, 0x0F, 0x88,
                                                     0xCE, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x05};
constexpr uintptr_t set_db_rva = 0x0ABB8E50u;
constexpr uintptr_t game_alloc_rva = 0x04D9C140u;
constexpr std::array<uint8_t, 10> game_alloc_bytes{0x48, 0x89, 0xC8, 0x48, 0x89, 0xD1, 0x48, 0x89, 0xC2, 0xE9};

constexpr uint32_t currency_cash = 0x7C407083u; // joaat("currency_cash")
constexpr uint32_t item_tag = 0xD3B360C4u;      // entry tag of store and wardrobe lists ("item")

// Cost record (0x28): +0 u32 item hash, +0x08..+0x17 not read by any reader
// of the table (zeroed in clones), +0x18 variants, u16 count +0x20 (+0x22 cap).
// Variant (0x30): +0 u32 cost id, +8 u32, +0x10 currencies {u32 hash, u32
// amount} with u16 count +0x18 (+0x1A cap), +0x20 unlock requirements (8 bytes
// each) with u16 count +0x28 (+0x2A cap).
constexpr std::size_t cost_table_ptr = 0x30u;
constexpr std::size_t cost_table_count = 0x38u;
constexpr std::size_t cost_table_cap = 0x3Au;
constexpr std::size_t cost_record_size = 0x28u;
constexpr std::size_t cost_variant_size = 0x30u;
// Cost ids the store skips or treats apart (shared.cs func_010DD7).
constexpr std::array<uint32_t, 4> special_cost_ids{0x82F1E033u, 0x3B79583Bu, 0x04867D25u, 0x0C4302CEu};

constexpr std::size_t max_items = 256u;
constexpr uint32_t store_root_key = 0x44C6B5A1u; // root node of the clothing store sets 0x39C5D33F / 0x9D28EA9C
constexpr std::size_t max_spread_keys = 512u;   // store lists a section was spread into (about 240 per set)
constexpr std::size_t max_home_keys = 64u;      // lists that show mod items always (sections, _ITEM_SET_ADD_TO_NODE)
constexpr uint64_t open_keep_ms = 20000u;       // a rack menu built from a spread list keeps the redirect this long
constexpr uint64_t open_max_seconds = 900u;

using SourceListFn = uint8_t (*)(uint32_t item, uint32_t set, uint32_t rules, uint32_t node, uint32_t extra);
using GameAllocFn = void* (*)(uint64_t align, uint64_t size);

struct StoreItem {
    std::atomic<uint32_t> hash{0u};
    std::atomic<uint32_t> hits{0u}; // source-list answers given for it
    uint32_t price = 0u;            // script thread only
    uint32_t template_hash = 0u;
    uint8_t* variant = nullptr;     // our variant, once priced
    bool own_price = false;         // the game has a record of its own
    uint8_t kit_logged = 0u;        // script thread only: 0 not yet, 1 kit loaded, 2 kit missing
};

struct State {
    uintptr_t base = 0u;
    NativeStoreThreadReady thread_ready = nullptr;
    NativeStoreLog log = nullptr;
    bool price_ok = false; // allocator and cost table reader matched
    bool disabled = false;
    JumpHook source_hook;
    std::atomic<void*> source_original{nullptr};
    bool source_hook_tried = false;
    std::array<StoreItem, max_items> items{};
    std::atomic<uint32_t> item_count{0u};
    uint64_t last_keep_ms = 0u;
    // _STORE_OPEN_SECTION: lists the open section was copied into (append only),
    // lists that show mod items at all times, and until when the redirect runs.
    std::array<std::atomic<uint32_t>, max_spread_keys> spread_keys{};
    std::atomic<uint32_t> spread_count{0u};
    std::array<std::atomic<uint32_t>, max_home_keys> home_keys{};
    std::atomic<uint32_t> home_count{0u};
    std::atomic<uint32_t> open_key{0u};
    std::atomic<uint64_t> open_until_ms{0u};
    std::atomic<uint32_t> open_hits{0u}; // source-list answers given while the redirect ran
    // store_redirect_only (counter, native_counter.cpp): while set, the redirect
    // applies to this one rack list only; other copies stay hidden.
    std::atomic<uint32_t> open_only_key{0u};
    std::atomic<bool> open_latch{false}; // the next redirected list asked for becomes open_only_key
    // Outfit fit check (see "outfit fit hook" below).
    JumpHook fit_hook;
    JumpHook fit_ov_hook;
    std::atomic<void*> fit_original{nullptr};
    std::atomic<void*> fit_ov_original{nullptr};
    bool fit_hooks_tried = false;
    std::atomic<uint32_t> fit_calls{0u};  // fit checks of a mod store item's kit
    std::atomic<uint32_t> fit_forced{0u}; // ... that the game refused and we answered yes
    std::atomic<uint64_t> fit_last{0u};   // last refused {kit, variant} pair
    std::atomic<uint32_t> fit_last_flags{0u};
    uint32_t fit_logged_calls = 0u;       // script thread only
    uint32_t fit_logged_forced = 0u;
};

State* g_state = nullptr; // never freed: the hook may run on any thread

void logf(bool warn, const char* fmt, ...)
{
    if (!g_state || !g_state->log)
        return;
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    g_state->log(warn, line);
}

bool ready() noexcept
{
    return g_state && !g_state->disabled && (!g_state->thread_ready || g_state->thread_ready());
}

StoreItem* find_item(uint32_t hash) noexcept
{
    State* s = g_state;
    const uint32_t n = s->item_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n; ++i) {
        if (s->items[i].hash.load(std::memory_order_relaxed) == hash)
            return &s->items[i];
    }
    return nullptr;
}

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

bool bytes_match(uintptr_t base, uint32_t image_size, uintptr_t rva, const uint8_t* bytes, std::size_t n)
{
    if (rva + n > image_size)
        return false;
    return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes, n) == 0;
}

// ---- source-list hook -------------------------------------------------------
//
// The store lists an entry, and keeps a tab, only when
// IS_SOURCE_LIST_ITEM(item, shop set, store rules key, list node key) is true
// (shared.cs func_77B02C / func_6D2EB1). Mod items are in no source list.

template <std::size_t N>
bool key_in(const std::array<std::atomic<uint32_t>, N>& keys, const std::atomic<uint32_t>& count, uint32_t key) noexcept
{
    const uint32_t n = count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n && i < N; ++i) {
        if (keys[i].load(std::memory_order_relaxed) == key)
            return true;
    }
    return false;
}

template <std::size_t N>
void key_add(std::array<std::atomic<uint32_t>, N>& keys, std::atomic<uint32_t>& count, uint32_t key) noexcept
{
    if (key == 0u || key_in(keys, count, key))
        return;
    const uint32_t n = count.load(std::memory_order_relaxed);
    if (n >= N)
        return;
    keys[n].store(key, std::memory_order_relaxed);
    count.store(n + 1u, std::memory_order_release); // script thread is the only writer
}

// While _STORE_OPEN_SECTION runs, every store list the section was copied
// into shows the mod's store items only (the game's own items answer no);
// otherwise those copies stay hidden, and mod items show in their own lists.
uint8_t source_detour(uint32_t item, uint32_t set, uint32_t rules, uint32_t node, uint32_t extra)
{
    State* s = g_state;
    StoreItem* it = find_item(item);
    if (s->spread_count.load(std::memory_order_acquire) != 0u) {
        const bool spread = node == s->open_key.load(std::memory_order_relaxed) ||
                            key_in(s->spread_keys, s->spread_count, node);
        if (spread) {
            uint32_t only = s->open_only_key.load(std::memory_order_relaxed);
            if (only == 0u && s->open_latch.load(std::memory_order_relaxed)) {
                // the counter used a rack whose list isn't known: the first
                // redirected list the menu asks for is that rack's
                uint32_t expected = 0u;
                if (s->open_only_key.compare_exchange_strong(expected, node, std::memory_order_relaxed))
                    only = node;
                else
                    only = expected;
                s->open_latch.store(false, std::memory_order_relaxed);
            }
            const uint64_t until =
                only == 0u || node == only ? s->open_until_ms.load(std::memory_order_relaxed) : 0u;
            const uint64_t now = until != 0u ? ::GetTickCount64() : 0u;
            if (until != 0u && now < until) {
                // a menu is being built from a redirected list: keep the redirect a while
                if (until < now + open_keep_ms)
                    s->open_until_ms.store(now + open_keep_ms, std::memory_order_relaxed);
                s->open_hits.fetch_add(1u, std::memory_order_relaxed);
                if (it)
                    it->hits.fetch_add(1u, std::memory_order_relaxed);
                return it ? 1u : 0u;
            }
            if (it && !key_in(s->home_keys, s->home_count, node))
                return 0u; // a copy made for the redirect, not one of the item's own lists
        }
    }
    if (it) {
        it->hits.fetch_add(1u, std::memory_order_relaxed);
        return 1u;
    }
    auto original = reinterpret_cast<SourceListFn>(g_state->source_original.load(std::memory_order_acquire));
    return original ? original(item, set, rules, node, extra) : 0u;
}

bool ensure_source_hook()
{
    State* s = g_state;
    if (s->source_original.load(std::memory_order_acquire))
        return true;
    if (s->source_hook_tried)
        return false;
    s->source_hook_tried = true;
    std::string err;
    const bool ok = s->source_hook.install(
        reinterpret_cast<void*>(s->base + source_list_rva), reinterpret_cast<void*>(&source_detour),
        std::span<const uint8_t>(source_list_bytes.data(), source_list_bytes.size()), 6u, std::nullopt, &err,
        &s->source_original);
    logf(!ok, "VISE::_STORE_ITEM_ADD: source list hook %s%s", ok ? "installed" : "refused: ", ok ? "" : err.c_str());
    return ok;
}

// ---- outfit fit hook --------------------------------------------------------
//
// Every store row and the preview build an outfit collection "current outfit +
// this item" (shared.cs func_80C7FB -> func_75FB8C -> func_75FA62) and check it
// with MISC::_FORCE_APPLY_OUTFIT(_AND_OVERRIDES)_FROM_COLLECTION_TO_PED. A false
// answer makes func_80C7FB return -1: the row gets flag bit 1 (func_77B02C
// local_13 -> lock, not buyable) and the item panel shows text 0x155B2E97
// ("Can't wear with current outfit", func_865322 -> func_62B90F p5).
// The game refuses this for the mod's glove kits (it has no glove category in
// its stores), so for a mod store item's kit a refusal is answered yes; the
// purchase and the real dressing go through the wardrobe and the mod.
// Impl (handler 0x03E84630): u32 collection, u64 {u32 kit, u32 variant},
// ped handle* (16 bytes), u32 flags -> bool. Overrides impl (handler 0x03E845B0):
// the same plus two u64 override pairs before the flags.
constexpr uintptr_t fit_rva = 0x03EB3960u;
constexpr std::array<uint8_t, 9> fit_bytes{0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x89, 0xCE};
constexpr uintptr_t fit_ov_rva = 0x03EB39E0u;
constexpr std::array<uint8_t, 9> fit_ov_bytes{0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x89, 0xCE};
constexpr std::size_t fit_move_len = 7u; // push rsi; push rdi; push rbx; sub rsp,imm8

using FitFn = uint8_t (*)(uint32_t coll, uint64_t kit, const uint8_t* ped, uint32_t flags);
using FitOvFn = uint8_t (*)(uint32_t coll, uint64_t kit, const uint8_t* ped, uint64_t ov1, uint64_t ov2,
                            uint32_t flags);

// The original's own preconditions (valid collection, a ped handle) must hold.
uint8_t fit_answer(uint8_t original, uint32_t coll, uint64_t kit, const uint8_t* ped, uint32_t flags) noexcept
{
    State* s = g_state;
    if (!find_item(static_cast<uint32_t>(kit)))
        return original;
    s->fit_calls.fetch_add(1u, std::memory_order_relaxed);
    if (original != 0u || (coll & 0xFFFFu) == 0xFFFFu || !ped || rd<uint64_t>(ped) == 0u)
        return original;
    s->fit_forced.fetch_add(1u, std::memory_order_relaxed);
    s->fit_last.store(kit, std::memory_order_relaxed);
    s->fit_last_flags.store(flags, std::memory_order_relaxed);
    return 1u;
}

uint8_t fit_detour(uint32_t coll, uint64_t kit, const uint8_t* ped, uint32_t flags)
{
    auto original = reinterpret_cast<FitFn>(g_state->fit_original.load(std::memory_order_acquire));
    const uint8_t r = original ? original(coll, kit, ped, flags) : 0u;
    return fit_answer(r, coll, kit, ped, flags);
}

uint8_t fit_ov_detour(uint32_t coll, uint64_t kit, const uint8_t* ped, uint64_t ov1, uint64_t ov2, uint32_t flags)
{
    auto original = reinterpret_cast<FitOvFn>(g_state->fit_ov_original.load(std::memory_order_acquire));
    const uint8_t r = original ? original(coll, kit, ped, ov1, ov2, flags) : 0u;
    return fit_answer(r, coll, kit, ped, flags);
}

// ---- kit loaded? ------------------------------------------------------------
//
// Store rows and the preview first need MISC::_DOES_KIT_EXIST(0, kit) (kit =
// the item hash, FILLOUT_ITEM_INFO +0x18 = info+0x28): shared.cs func_378981
// (row flag bit 1 via local_6) and func_5E5D5D (func_80C7FB returns -1, so the
// row's local_13 and the panel's text 0x155B2E97 "Can't wear with current
// outfit"). Kits of NPC gloves exist only while their model outfit is streamed
// in (the mod streams it with VISE::_REQUEST_MODEL_OUTFIT before dressing), so
// a glove nobody streamed is locked; fit checks are never reached for it.
// Impl of the native (handler 0x03E83CF0): 0x01A67880(u8 kit set, u32 kit) ->
// bool = "sub rsp,0x28; call 0x00065FB0" (kit store lookup, not null).
constexpr uintptr_t kit_exists_rva = 0x01A67880u;
constexpr std::array<uint8_t, 5> kit_exists_bytes{0x48, 0x83, 0xEC, 0x28, 0xE8};
constexpr uintptr_t kit_lookup_rva = 0x00065FB0u;
using KitExistsFn = uint8_t (*)(uint8_t set, uint32_t kit);

// 1 loaded, 0 not loaded, -1 unknown (code does not match or the call faulted).
int32_t kit_loaded(uint32_t kit) noexcept
{
    State* s = g_state;
    const auto* p = reinterpret_cast<const uint8_t*>(s->base + kit_exists_rva);
    if (std::memcmp(p, kit_exists_bytes.data(), kit_exists_bytes.size()) != 0)
        return -1;
    int32_t rel = 0;
    std::memcpy(&rel, p + 5u, 4u);
    if (kit_exists_rva + 9u + static_cast<int64_t>(rel) != kit_lookup_rva)
        return -1;
    struct KitCall {
        uintptr_t fn;
        uint32_t kit;
        uint8_t result;
    } c{s->base + kit_exists_rva, kit, 0u};
    if (invoke_guarded(
            [](void* u) {
                auto& k = *static_cast<KitCall*>(u);
                k.result = reinterpret_cast<KitExistsFn>(k.fn)(0u, k.kit);
            },
            &c)
            .faulted)
        return -1;
    return c.result != 0u ? 1 : 0;
}

// VISE::_STORE_KIT_LOADED(item) -> 1 kit loaded, 0 not loaded (the store locks
// it), -1 unknown. Script thread.
vise_status_t store_kit_loaded_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 1u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    if (!ready())
        return VISE_OK;
    ctx.set_return_i32(kit_loaded(static_cast<uint32_t>(ctx.arg_u64(0))));
    return VISE_OK;
}

// Optional: the store still lists and prices mod items without it.
void ensure_fit_hooks()
{
    State* s = g_state;
    if (s->fit_hooks_tried)
        return;
    s->fit_hooks_tried = true;
    const struct {
        JumpHook* hook;
        uintptr_t rva;
        const std::array<uint8_t, 9>* bytes;
        void* detour;
        std::atomic<void*>* original;
        const char* name;
    } hooks[] = {
        {&s->fit_hook, fit_rva, &fit_bytes, reinterpret_cast<void*>(&fit_detour), &s->fit_original, "outfit fit"},
        {&s->fit_ov_hook, fit_ov_rva, &fit_ov_bytes, reinterpret_cast<void*>(&fit_ov_detour), &s->fit_ov_original,
         "outfit fit (overrides)"},
    };
    for (const auto& h : hooks) {
        std::string err;
        const bool ok = h.hook->install(reinterpret_cast<void*>(s->base + h.rva), h.detour,
                                        std::span<const uint8_t>(h.bytes->data(), h.bytes->size()), fit_move_len,
                                        std::nullopt, &err, h.original);
        logf(!ok, "VISE::_STORE_ITEM_ADD: %s hook %s%s", h.name, ok ? "installed" : "refused: ",
             ok ? "" : err.c_str());
    }
}

// ---- price records ----------------------------------------------------------

uint8_t* game_alloc(uintptr_t base, std::size_t size)
{
    auto* p = static_cast<uint8_t*>(reinterpret_cast<GameAllocFn>(base + game_alloc_rva)(16u, size));
    if (p)
        std::memset(p, 0, size);
    return p;
}

uint32_t lower_bound(const uint8_t* arr, uint32_t n, uint32_t key)
{
    uint32_t lo = 0u;
    uint32_t hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (rd<uint32_t>(arr + static_cast<std::size_t>(mid) * cost_record_size) < key)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

const uint8_t* find_record(const uint8_t* db, uint32_t key)
{
    const uint8_t* arr = rd<uint8_t*>(db + cost_table_ptr);
    const uint16_t n = rd<uint16_t>(db + cost_table_count);
    if (n == 0u || !sane_ptr(arr))
        return nullptr;
    const uint32_t i = lower_bound(arr, n, key);
    const uint8_t* e = arr + static_cast<std::size_t>(i) * cost_record_size;
    return (i < n && rd<uint32_t>(e) == key) ? e : nullptr;
}

// A record whose first variant is one plain cash price with no unlock needed.
bool cash_only(const uint8_t* rec)
{
    const uint8_t* vars = rd<uint8_t*>(rec + 0x18u);
    const uint16_t nv = rd<uint16_t>(rec + 0x20u);
    if (nv == 0u || nv > 64u || !sane_ptr(vars))
        return false;
    const uint32_t id = rd<uint32_t>(vars);
    for (uint32_t sid : special_cost_ids) {
        if (id == sid)
            return false;
    }
    const uint8_t* cur = rd<uint8_t*>(vars + 0x10u);
    if (rd<uint16_t>(vars + 0x18u) != 1u || rd<uint16_t>(vars + 0x28u) != 0u || !sane_ptr(cur))
        return false;
    return rd<uint32_t>(cur) == currency_cash;
}

struct PriceCall {
    uintptr_t base;
    StoreItem* item;
    int32_t result;          // 1 priced, 2 table not loaded, 3 game's own record, negative refused
    uint32_t template_used;
    uint32_t cost_id;
};

void price_thunk(void* user)
{
    auto& c = *static_cast<PriceCall*>(user);
    StoreItem& it = *c.item;
    auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(c.base + cost_db_rva));
    if (!sane_ptr(db) || rd<uint16_t>(db + cost_table_count) == 0u) {
        c.result = 2;
        return;
    }
    const uint32_t hash = it.hash.load(std::memory_order_relaxed);
    if (const uint8_t* mine = find_record(db, hash)) {
        if (it.variant && rd<uint8_t*>(mine + 0x18u) == it.variant) {
            c.result = 1; // already in, and ours
        } else if (!it.variant) {
            it.own_price = true;
            c.result = 3;
        } else {
            c.result = 1; // ours, in a reloaded table already (should not happen): leave it
        }
        return;
    }
    const uint8_t* templ = nullptr;
    if (it.template_hash != 0u) {
        templ = find_record(db, it.template_hash);
        if (templ && !cash_only(templ))
            templ = nullptr;
    }
    if (!templ) {
        const uint8_t* arr = rd<uint8_t*>(db + cost_table_ptr);
        const uint16_t n = rd<uint16_t>(db + cost_table_count);
        if (!sane_ptr(arr)) {
            c.result = -3;
            return;
        }
        for (uint16_t i = 0u; i < n && !templ; ++i) {
            const uint8_t* r = arr + static_cast<std::size_t>(i) * cost_record_size;
            if (cash_only(r))
                templ = r;
        }
    }
    if (!templ) {
        c.result = -4; // no cash-only record to copy
        return;
    }
    c.template_used = rd<uint32_t>(templ);
    const uint8_t* tv = rd<uint8_t*>(templ + 0x18u);
    c.cost_id = rd<uint32_t>(tv);

    // No record for the item: first time, or the game rebuilt the table, in
    // which case its teardown may have freed our old variant. Always build a
    // fresh one.
    it.variant = nullptr;
    uint8_t* var = nullptr;
    {
        var = game_alloc(c.base, cost_variant_size);
        uint8_t* cur = game_alloc(c.base, 8u);
        if (!var || !cur) {
            c.result = -5;
            return;
        }
        std::memcpy(var, tv, cost_variant_size);
        std::memcpy(cur, &currency_cash, 4u);
        std::memcpy(cur + 4u, &it.price, 4u);
        std::memcpy(var + 0x10u, &cur, 8u);
        const uint16_t one = 1u;
        std::memcpy(var + 0x18u, &one, 2u);
        std::memcpy(var + 0x1Au, &one, 2u);
        std::memset(var + 0x20u, 0, 0x10u); // no unlock requirements
        it.variant = var;
    }
    alignas(16) uint8_t rec[cost_record_size];
    std::memcpy(rec, templ, cost_record_size);
    std::memcpy(rec, &hash, 4u);
    std::memset(rec + 0x08u, 0, 0x10u);
    std::memcpy(rec + 0x18u, &var, 8u);
    const uint16_t one = 1u;
    std::memcpy(rec + 0x20u, &one, 2u);
    std::memcpy(rec + 0x22u, &one, 2u);

    // Insert into a fresh sorted array; publish pointer first, count second.
    // The old array is never freed (the game may still be reading it).
    const uint8_t* arr = rd<uint8_t*>(db + cost_table_ptr);
    const uint16_t n = rd<uint16_t>(db + cost_table_count);
    if (n == 0xFFFFu) {
        c.result = -6;
        return;
    }
    uint8_t* fresh = game_alloc(c.base, (static_cast<std::size_t>(n) + 1u) * cost_record_size);
    if (!fresh) {
        c.result = -5;
        return;
    }
    const uint32_t pos = lower_bound(arr, n, hash);
    const std::size_t head = static_cast<std::size_t>(pos) * cost_record_size;
    const std::size_t total = static_cast<std::size_t>(n) * cost_record_size;
    if (head)
        std::memcpy(fresh, arr, head);
    std::memcpy(fresh + head, rec, cost_record_size);
    if (total > head)
        std::memcpy(fresh + head + cost_record_size, arr + head, total - head);
    const uint16_t cap = rd<uint16_t>(db + cost_table_cap);
    publish<uint8_t*>(db + cost_table_ptr, fresh);
    publish<uint16_t>(db + cost_table_count, static_cast<uint16_t>(n + 1u));
    if (cap >= n)
        publish<uint16_t>(db + cost_table_cap, static_cast<uint16_t>(n + 1u));
    c.result = 1;
}

int32_t price_apply(StoreItem& it) noexcept
{
    State* s = g_state;
    if (!s->price_ok)
        return -7;
    PriceCall c{s->base, &it, 0, 0u, 0u};
    const FaultReport r = invoke_guarded(price_thunk, &c);
    if (r.faulted) {
        s->disabled = true;
        logf(true, "VISE::_STORE_ITEM_ADD %08X: price faulted (code %08X ip %llX addr %llX); store natives off",
             it.hash.load(std::memory_order_relaxed), r.exception_code,
             static_cast<unsigned long long>(r.fault_ip - s->base), static_cast<unsigned long long>(r.fault_addr));
        return -2;
    }
    if (c.result == 1 && c.template_used != 0u)
        logf(false, "VISE::_STORE_ITEM_ADD %08X: price $%u (cost id %08X, record copied from %08X)",
             it.hash.load(std::memory_order_relaxed), it.price, c.cost_id, c.template_used);
    return c.result;
}

vise_status_t store_item_add_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 3u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t price = static_cast<uint32_t>(ctx.arg_u64(1));
    const uint32_t templ = static_cast<uint32_t>(ctx.arg_u64(2));
    if (hash == 0u || price > 10000000u || !ready())
        return VISE_OK;
    try {
        if (!ensure_source_hook())
            return VISE_OK;
        ensure_fit_hooks();
    } catch (...) {
        return VISE_OK;
    }
    State* s = g_state;
    StoreItem* it = find_item(hash);
    if (!it) {
        const uint32_t n = s->item_count.load(std::memory_order_relaxed);
        if (n >= max_items)
            return VISE_OK;
        it = &s->items[n];
        it->price = price;
        it->template_hash = templ;
        it->hash.store(hash, std::memory_order_relaxed);
        s->item_count.store(n + 1u, std::memory_order_release);
    } else if (it->price != price && it->variant) {
        // new price: write it into our own currency entry
        uint8_t* cur = rd<uint8_t*>(it->variant + 0x10u);
        if (sane_ptr(cur))
            std::memcpy(cur + 4u, &price, 4u);
        it->price = price;
    }
    int32_t r = price_apply(*it);
    if (r == -7)
        r = 4; // on sale, but prices are off for this build
    logf(r < 0 || r == 4, "VISE::_STORE_ITEM_ADD %08X $%u -> %d", hash, price, r);
    ctx.set_return_i32(r);
    return VISE_OK;
}

vise_status_t store_item_info_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 1u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    if (!g_state)
        return VISE_OK;
    const uint32_t hash = static_cast<uint32_t>(ctx.arg_u64(0));
    StoreItem* it = find_item(hash);
    if (!it)
        return VISE_OK;
    struct InfoCall {
        uintptr_t base;
        uint32_t hash;
        bool loaded;
        bool has_record;
        uint16_t variants;
        uint32_t cost_id;
        uint32_t currency;
        uint32_t amount;
    } c{g_state->base, hash, false, false, 0u, 0u, 0u, 0u};
    const FaultReport r = invoke_guarded(
        [](void* u) {
            auto& k = *static_cast<InfoCall*>(u);
            auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(k.base + cost_db_rva));
            if (!sane_ptr(db))
                return;
            k.loaded = true;
            const uint8_t* rec = find_record(db, k.hash);
            if (!rec)
                return;
            k.has_record = true;
            k.variants = rd<uint16_t>(rec + 0x20u);
            const uint8_t* v = rd<uint8_t*>(rec + 0x18u);
            if (k.variants == 0u || !sane_ptr(v))
                return;
            k.cost_id = rd<uint32_t>(v);
            const uint8_t* cur = rd<uint8_t*>(v + 0x10u);
            if (rd<uint16_t>(v + 0x18u) != 0u && sane_ptr(cur)) {
                k.currency = rd<uint32_t>(cur);
                k.amount = rd<uint32_t>(cur + 4u);
            }
        },
        &c);
    const uint32_t hits = it->hits.load(std::memory_order_relaxed);
    if (r.faulted) {
        logf(true, "VISE::_STORE_ITEM_INFO %08X: read faulted", hash);
    } else {
        logf(false,
             "VISE::_STORE_ITEM_INFO %08X: on sale, $%u, source-list yes x%u, cost table %s, record %s "
             "(variants %u, cost id %08X, currency %08X amount %u)%s",
             hash, it->price, hits, c.loaded ? "loaded" : "not loaded", c.has_record ? "present" : "missing",
             c.variants, c.cost_id, c.currency, c.amount, it->own_price ? ", the game's own record" : "");
    }
    ctx.set_return_i32(static_cast<int32_t>(hits & 0x7FFFFFFFu));
    return VISE_OK;
}

// ---- _ITEM_SET_ADD_TO_NODE --------------------------------------------------
//
// Set db = *(base + set_db_rva): records at +0x10 (stride 0x28), u16 count +0x18.
// Record: +0x08 node pointer array, +0x10 u16 count. Node: +0 u32 key,
// +0x18 children, +0x20 u16 child count, +0x28 entries (0x18 bytes: u32 item
// hash, u32 tag, 16 zero bytes), +0x30 u16 entry count, +0x32 u16 capacity.
// The same layout native_items.cpp edits; arrays are replaced, never edited in
// place, and never freed.

constexpr std::size_t set_record_stride = 0x28u;
constexpr std::size_t set_entry_size = 0x18u;
constexpr uint16_t max_set_count = 4096u;
constexpr int max_set_depth = 10;
constexpr std::size_t max_targets = 256u;

struct NodeTargets {
    uint32_t key = 0u;
    uint32_t item = 0u;
    std::array<uint8_t*, max_targets> nodes{};
    std::size_t count = 0u;
    uint32_t already = 0u;
    bool overflow = false;
};

void visit_node(uint8_t* node, int depth, NodeTargets& t)
{
    if (!sane_ptr(node) || depth >= max_set_depth)
        return;
    if (rd<uint32_t>(node) == t.key) {
        const uint8_t* ents = rd<uint8_t*>(node + 0x28u);
        const uint16_t ne = rd<uint16_t>(node + 0x30u);
        bool has = false;
        if (ne != 0u && ne < max_set_count && sane_ptr(ents)) {
            for (uint16_t i = 0u; i < ne && !has; ++i)
                has = rd<uint32_t>(ents + static_cast<std::size_t>(i) * set_entry_size) == t.item;
        }
        bool dup = false;
        for (std::size_t i = 0u; i < t.count; ++i)
            dup = dup || t.nodes[i] == node;
        if (has)
            ++t.already;
        else if (!dup && t.count < t.nodes.size())
            t.nodes[t.count++] = node;
        else if (!dup)
            t.overflow = true;
    }
    auto* kids = rd<uint8_t**>(node + 0x18u);
    const uint16_t nk = rd<uint16_t>(node + 0x20u);
    if (nk == 0u || nk >= max_set_count || !sane_ptr(kids))
        return;
    for (uint16_t i = 0u; i < nk; ++i)
        visit_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(kids + i)), depth + 1, t);
}

struct AddCall {
    uintptr_t base;
    NodeTargets* t;
    bool loaded;
    int32_t added;
    uint32_t failed;
};

void add_thunk(void* user)
{
    auto& c = *static_cast<AddCall*>(user);
    NodeTargets& t = *c.t;
    auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(c.base + set_db_rva));
    if (!sane_ptr(db))
        return;
    auto* recs = rd<uint8_t*>(db + 0x10u);
    const uint16_t n = rd<uint16_t>(db + 0x18u);
    if (n == 0u || n >= max_set_count || !sane_ptr(recs))
        return;
    c.loaded = true;
    for (uint16_t i = 0u; i < n; ++i) {
        const uint8_t* rec = recs + static_cast<std::size_t>(i) * set_record_stride;
        auto* list = rd<uint8_t**>(rec + 0x08u);
        const uint16_t nl = rd<uint16_t>(rec + 0x10u);
        if (nl == 0u || nl >= max_set_count || !sane_ptr(list))
            continue;
        for (uint16_t j = 0u; j < nl; ++j)
            visit_node(rd<uint8_t*>(reinterpret_cast<uint8_t*>(list + j)), 1, t);
    }
    for (std::size_t k = 0u; k < t.count; ++k) {
        uint8_t* node = t.nodes[k];
        const uint8_t* old = rd<uint8_t*>(node + 0x28u);
        uint16_t ne = rd<uint16_t>(node + 0x30u);
        if (ne >= max_set_count || (ne != 0u && !sane_ptr(old)))
            ne = 0u;
        const uint32_t tag = ne != 0u ? rd<uint32_t>(old + 4u) : item_tag;
        uint8_t* fresh = game_alloc(c.base, (static_cast<std::size_t>(ne) + 1u) * set_entry_size);
        if (!fresh) {
            ++c.failed;
            continue;
        }
        if (ne != 0u)
            std::memcpy(fresh, old, static_cast<std::size_t>(ne) * set_entry_size);
        uint8_t* e = fresh + static_cast<std::size_t>(ne) * set_entry_size;
        std::memcpy(e, &t.item, 4u);
        std::memcpy(e + 4u, &tag, 4u);
        publish<uint8_t*>(node + 0x28u, fresh);
        publish<uint16_t>(node + 0x30u, static_cast<uint16_t>(ne + 1u));
        publish<uint16_t>(node + 0x32u, static_cast<uint16_t>(ne + 1u));
        ++c.added;
    }
}

vise_status_t add_to_node_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t key = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t item = static_cast<uint32_t>(ctx.arg_u64(1));
    if (key == 0u || item == 0u || !ready() || !g_state->price_ok)
        return VISE_OK;
    static NodeTargets targets; // script thread only
    targets = NodeTargets{};
    targets.key = key;
    targets.item = item;
    AddCall c{g_state->base, &targets, false, 0, 0u};
    const FaultReport r = invoke_guarded(add_thunk, &c);
    if (r.faulted) {
        g_state->disabled = true;
        logf(true, "VISE::_ITEM_SET_ADD_TO_NODE %08X/%08X faulted (code %08X ip %llX); store natives off", key, item,
             r.exception_code, static_cast<unsigned long long>(r.fault_ip - g_state->base));
        ctx.set_return_i32(-2);
        return VISE_OK;
    }
    if (!c.loaded)
        return VISE_OK;
    key_add(g_state->home_keys, g_state->home_count, key); // the item's own list: shown even when spread
    logf(c.failed != 0u || targets.overflow,
         "VISE::_ITEM_SET_ADD_TO_NODE %08X += %08X: %d node(s) changed, %u already%s%s", key, item, c.added,
         targets.already, targets.overflow ? ", too many nodes" : "", c.failed ? ", allocation failed" : "");
    ctx.set_return_i32(c.added);
    return VISE_OK;
}

// ---- _STORE_OPEN_SECTION ----------------------------------------------------
//
// A rack opens the store menu straight into its own list: the rack's category
// key is script data (worldshops / program 0xE47A9882 func_08DA16 ->
// func_08288D -> owner.Method_36(Cells4 {set, category, ...})), and the menu
// tree is rebuilt from the item set db each time a menu opens (shared.cs
// owner.Method_29 -> new type_2E1A20DF6390F3AF(set, ...)), reading node keys
// and entries through natives. Nothing in the engine opens that menu without
// running script code, so the section is brought to the racks instead: its
// entries are appended to every other list under the store root (tagged like
// that list's first entry, item lists only), and while the redirect runs the
// source-list hook answers yes for mod store items and no for everything else
// in those lists. Any rack then opens a list holding only the section's items.
// Outside the redirect the copies answer no, so the lists look as before.

constexpr std::size_t max_section_items = 256u;

struct SpreadCall {
    uintptr_t base;
    uint32_t section_key;
    bool loaded;
    uint32_t sections;   // store roots that have the section
    uint32_t lists;      // lists that now show the section
    uint32_t changed;    // lists that got new entries this call
    uint32_t skipped;    // lists of other kinds (bundles, ...)
    uint32_t failed;
    uint32_t section_items;
};

void spread_root(SpreadCall& c, uint8_t* root)
{
    State* s = g_state;
    auto* kids = rd<uint8_t**>(root + 0x18u);
    const uint16_t nk = rd<uint16_t>(root + 0x20u);
    if (nk == 0u || nk >= max_set_count || !sane_ptr(kids))
        return;
    const uint8_t* section = nullptr;
    for (uint16_t i = 0u; i < nk && !section; ++i) {
        const uint8_t* kid = rd<uint8_t*>(reinterpret_cast<uint8_t*>(kids + i));
        if (sane_ptr(kid) && rd<uint32_t>(kid) == c.section_key)
            section = kid;
    }
    if (!section)
        return;
    const uint8_t* sents = rd<uint8_t*>(section + 0x28u);
    const uint16_t sne = rd<uint16_t>(section + 0x30u);
    if (sne == 0u || sne >= max_set_count || !sane_ptr(sents))
        return;
    ++c.sections;
    std::array<uint32_t, max_section_items> items{};
    std::size_t ni = 0u;
    for (uint16_t i = 0u; i < sne && ni < items.size(); ++i) {
        const uint32_t h = rd<uint32_t>(sents + static_cast<std::size_t>(i) * set_entry_size);
        if (h != 0u)
            items[ni++] = h;
    }
    if (c.section_items < ni)
        c.section_items = static_cast<uint32_t>(ni);
    for (uint16_t k = 0u; k < nk; ++k) {
        uint8_t* node = rd<uint8_t*>(reinterpret_cast<uint8_t*>(kids + k));
        if (!sane_ptr(node) || node == section)
            continue;
        const uint32_t key = rd<uint32_t>(node);
        const uint8_t* old = rd<uint8_t*>(node + 0x28u);
        const uint16_t ne = rd<uint16_t>(node + 0x30u);
        const uint16_t nkk = rd<uint16_t>(node + 0x20u);
        // item lists only: entries tagged "item", no children
        if (key == 0u || nkk != 0u || ne == 0u || ne >= max_set_count || !sane_ptr(old) ||
            rd<uint32_t>(old + 4u) != item_tag) {
            ++c.skipped;
            continue;
        }
        std::array<uint32_t, max_section_items> missing{};
        std::size_t nm = 0u;
        for (std::size_t j = 0u; j < ni; ++j) {
            bool has = false;
            for (uint16_t i = 0u; i < ne && !has; ++i)
                has = rd<uint32_t>(old + static_cast<std::size_t>(i) * set_entry_size) == items[j];
            if (!has)
                missing[nm++] = items[j];
        }
        if (nm != 0u) {
            if (static_cast<std::size_t>(ne) + nm >= max_set_count) {
                ++c.failed;
                continue;
            }
            uint8_t* fresh = game_alloc(c.base, (static_cast<std::size_t>(ne) + nm) * set_entry_size);
            if (!fresh) {
                ++c.failed;
                continue;
            }
            std::memcpy(fresh, old, static_cast<std::size_t>(ne) * set_entry_size);
            for (std::size_t j = 0u; j < nm; ++j) {
                uint8_t* e = fresh + (static_cast<std::size_t>(ne) + j) * set_entry_size;
                std::memcpy(e, &missing[j], 4u);
                std::memcpy(e + 4u, &item_tag, 4u);
            }
            // the hook must know the list before the new entries can be seen
            key_add(s->spread_keys, s->spread_count, key);
            publish<uint8_t*>(node + 0x28u, fresh);
            publish<uint16_t>(node + 0x30u, static_cast<uint16_t>(ne + nm));
            publish<uint16_t>(node + 0x32u, static_cast<uint16_t>(ne + nm));
            ++c.changed;
        }
        key_add(s->spread_keys, s->spread_count, key);
        if (key_in(s->spread_keys, s->spread_count, key))
            ++c.lists;
        else
            ++c.failed; // more lists than the hook can track
    }
}

void spread_thunk(void* user)
{
    auto& c = *static_cast<SpreadCall*>(user);
    auto* db = rd<uint8_t*>(reinterpret_cast<const uint8_t*>(c.base + set_db_rva));
    if (!sane_ptr(db))
        return;
    auto* recs = rd<uint8_t*>(db + 0x10u);
    const uint16_t n = rd<uint16_t>(db + 0x18u);
    if (n == 0u || n >= max_set_count || !sane_ptr(recs))
        return;
    c.loaded = true;
    for (uint16_t i = 0u; i < n; ++i) {
        const uint8_t* rec = recs + static_cast<std::size_t>(i) * set_record_stride;
        auto* list = rd<uint8_t**>(rec + 0x08u);
        const uint16_t nl = rd<uint16_t>(rec + 0x10u);
        if (nl == 0u || nl >= max_set_count || !sane_ptr(list))
            continue;
        for (uint16_t j = 0u; j < nl; ++j) {
            uint8_t* root = rd<uint8_t*>(reinterpret_cast<uint8_t*>(list + j));
            if (sane_ptr(root) && rd<uint32_t>(root) == store_root_key)
                spread_root(c, root);
        }
    }
}

vise_status_t store_open_section_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    const uint32_t key = static_cast<uint32_t>(ctx.arg_u64(0));
    uint64_t seconds = ctx.arg_u64(1);
    if (!g_state)
        return VISE_OK;
    State* s = g_state;
    if (key == 0u || seconds == 0u) {
        const bool was = s->open_until_ms.exchange(0u, std::memory_order_relaxed) != 0u;
        if (was)
            logf(false, "VISE::_STORE_OPEN_SECTION: redirect off (%u answers given)",
                 s->open_hits.load(std::memory_order_relaxed));
        ctx.set_return_i32(0);
        return VISE_OK;
    }
    if (!ready() || !s->price_ok)
        return VISE_OK;
    try {
        if (!ensure_source_hook())
            return VISE_OK;
    } catch (...) {
        return VISE_OK;
    }
    if (seconds > open_max_seconds)
        seconds = open_max_seconds;
    // stop answering for an older redirect while the lists change
    s->open_until_ms.store(0u, std::memory_order_relaxed);
    s->open_only_key.store(0u, std::memory_order_relaxed); // all racks until store_redirect_only narrows it
    s->open_latch.store(false, std::memory_order_relaxed);
    key_add(s->home_keys, s->home_count, key);
    SpreadCall c{s->base, key, false, 0u, 0u, 0u, 0u, 0u, 0u};
    const FaultReport r = invoke_guarded(spread_thunk, &c);
    if (r.faulted) {
        s->disabled = true;
        logf(true, "VISE::_STORE_OPEN_SECTION %08X faulted (code %08X ip %llX addr %llX); store natives off", key,
             r.exception_code, static_cast<unsigned long long>(r.fault_ip - s->base),
             static_cast<unsigned long long>(r.fault_addr));
        ctx.set_return_i32(-2);
        return VISE_OK;
    }
    if (!c.loaded)
        return VISE_OK; // item sets not loaded yet: -1
    if (c.sections == 0u || c.lists == 0u) {
        logf(true, "VISE::_STORE_OPEN_SECTION %08X: no store section with items (%u roots); nothing to open", key,
             c.sections);
        ctx.set_return_i32(-3);
        return VISE_OK;
    }
    s->open_key.store(key, std::memory_order_relaxed);
    s->open_hits.store(0u, std::memory_order_relaxed);
    s->open_until_ms.store(::GetTickCount64() + seconds * 1000u, std::memory_order_release);
    logf(c.failed != 0u,
         "VISE::_STORE_OPEN_SECTION %08X for %llus: %u items on %u rack lists (%u changed, %u other kinds, %u "
         "failed) in %u store set(s)",
         key, static_cast<unsigned long long>(seconds), c.section_items, c.lists, c.changed, c.skipped, c.failed,
         c.sections);
    ctx.set_return_i32(static_cast<int32_t>(c.lists));
    return VISE_OK;
}

} // namespace

// Counter support (native_counter.cpp): narrow a running _STORE_OPEN_SECTION
// redirect to the one rack list node_key. Script thread only.
bool store_redirect_only(uint32_t node_key) noexcept
{
    State* s = g_state;
    if (!s || s->disabled)
        return false;
    if (s->open_until_ms.load(std::memory_order_relaxed) <= ::GetTickCount64())
        return false; // no redirect running
    if (node_key == 0u) {
        // list not known: narrow to the first redirected list the menu asks for
        s->open_only_key.store(0u, std::memory_order_relaxed);
        s->open_latch.store(true, std::memory_order_relaxed);
        return true;
    }
    if (!key_in(s->spread_keys, s->spread_count, node_key))
        return false; // not a rack list holding the section's copies
    s->open_only_key.store(node_key, std::memory_order_relaxed);
    return true;
}

vise_status_t register_native_store(NativeRegistry& registry, uintptr_t image_base, uint32_t image_size,
                                    NativeStoreThreadReady thread_ready, NativeStoreLog log) noexcept
{
    if (g_state)
        return VISE_OK;
    if (!bytes_match(image_base, image_size, source_list_rva, source_list_bytes.data(), source_list_bytes.size()) ||
        cost_db_rva + 8u > image_size || set_db_rva + 8u > image_size) {
        if (log)
            log(true, "VISE store natives not offered: game code does not match 1.0.2.1");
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
    // The cost-variant reader must read the table at the slot we write:
    // mov rax,[rip+disp32] at +0x0B, next instruction at +0x12.
    bool cost_ok = bytes_match(image_base, image_size, cost_variant_rva, cost_variant_bytes.data(),
                               cost_variant_bytes.size());
    if (cost_ok) {
        int32_t disp = 0;
        std::memcpy(&disp, reinterpret_cast<const void*>(image_base + cost_variant_rva + 0x0Eu), 4u);
        cost_ok = cost_variant_rva + 0x12u + static_cast<int64_t>(disp) == cost_db_rva;
    }
    s->price_ok =
        cost_ok && bytes_match(image_base, image_size, game_alloc_rva, game_alloc_bytes.data(), game_alloc_bytes.size());
    if (log && !s->price_ok)
        log(true, "VISE store prices and list edits off: cost table or allocator does not match 1.0.2.1");
    g_state = s;

    const struct {
        uint64_t hash;
        NativeHandler handler;
        const char* name;
    } entries[] = {
        {0x5649534553544941ull, &store_item_add_native, "VISE::_STORE_ITEM_ADD"},     // "VISESTIA"
        {0x564953455341544Eull, &add_to_node_native, "VISE::_ITEM_SET_ADD_TO_NODE"}, // "VISESATN"
        {0x5649534553544946ull, &store_item_info_native, "VISE::_STORE_ITEM_INFO"},  // "VISESTIF"
        {0x564953454F50534Eull, &store_open_section_native, "VISE::_STORE_OPEN_SECTION"}, // "VISEOPSN"
        {0x56495345534B4954ull, &store_kit_loaded_native, "VISE::_STORE_KIT_LOADED"}, // "VISESKIT"
    };
    for (const auto& e : entries) {
        if (registry.contains(e.hash))
            continue;
        const vise_status_t st = registry.register_native(e.hash, e.handler, nullptr, e.name);
        if (st != VISE_OK)
            return st;
    }
    return VISE_OK;
}

void keep_native_store() noexcept
{
    State* s = g_state;
    if (!s || !s->price_ok || s->item_count.load(std::memory_order_acquire) == 0u || !ready())
        return;
    const uint64_t now = ::GetTickCount64();
    if (now - s->last_keep_ms < 1000u)
        return;
    s->last_keep_ms = now;
    const uint32_t fit_calls = s->fit_calls.load(std::memory_order_relaxed);
    const uint32_t fit_forced = s->fit_forced.load(std::memory_order_relaxed);
    if (fit_forced != s->fit_logged_forced || (fit_calls != 0u && s->fit_logged_calls == 0u)) {
        const uint64_t last = s->fit_last.load(std::memory_order_relaxed);
        logf(false, "VISE store outfit fit: %u checks of mod kits, %u refused by the game and allowed (last %08X "
                    "variant %08X flags %08X)",
             fit_calls, fit_forced, static_cast<uint32_t>(last), static_cast<uint32_t>(last >> 32),
             s->fit_last_flags.load(std::memory_order_relaxed));
        s->fit_logged_calls = fit_calls;
        s->fit_logged_forced = fit_forced;
    }
    if (s->open_until_ms.load(std::memory_order_relaxed) > now) {
        // while the store shows mod items: say once per item (and on change) whether its kit is loaded
        const uint32_t m = s->item_count.load(std::memory_order_acquire);
        for (uint32_t i = 0u; i < m; ++i) {
            StoreItem& it = s->items[i];
            const uint32_t h = it.hash.load(std::memory_order_relaxed);
            const int32_t k = kit_loaded(h);
            if (k < 0)
                break;
            const uint8_t state = k == 1 ? 1u : 2u;
            if (state == it.kit_logged)
                continue;
            it.kit_logged = state;
            logf(state == 2u, "VISE store kit %08X: %s", h,
                 state == 1u ? "loaded" : "NOT loaded (the store locks it: \"can't wear with current outfit\")");
        }
    }
    const uint32_t n = s->item_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < n && !s->disabled; ++i) {
        StoreItem& it = s->items[i];
        if (it.own_price)
            continue;
        const bool was_priced = it.variant != nullptr;
        const int32_t r = price_apply(it);
        // price_apply logs a fresh insert itself; say why when it was a put-back.
        if (r == 1 && was_priced)
            continue;
        if (r < 0)
            logf(true, "VISE store price %08X: %d", it.hash.load(std::memory_order_relaxed), r);
    }
}

} // namespace vise::core
#endif // _WIN32
