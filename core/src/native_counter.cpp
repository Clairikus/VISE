// Opening the game's own clothing store menu from the store counter.
// See native_counter.hpp. Game 1.0.2.1 addresses (native handlers, each
// void(ctx*) with ctx = {u64* args, u64* result, i32 arg_count}):
//   0x04504DD0  PLAYER::_REGISTER_INTERACTION_GROUP     args: u32 name, vec3 pos (args[1..2]), ...; result id
//   0x044FBFC0  PLAYER::_ADD_INTERACTION_OPTION         args: group, action; result option id
//   0x04507870  PLAYER::_SET_PLAYER_ACTION_PROMPT_LABEL args: option, label
//   0x0450A780  PLAYER::_UNREGISTER_INTERACTION_GROUP   args: group
//   0x04465310  SCRIPT::_SUBMIT_SCRIPT_EVENT            args: data*, script type object* (+0x10 type info:
//               +0x18 u32 type name hash, +0x70 u16 size); queues the event through 0x012CB120.
#include <vise/native_counter.hpp>
#if defined(_WIN32)
#include <vise/fault_guard.hpp>
#include <vise/jump_hook.hpp>
#include <vise/native_store.hpp>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef exception_code

#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <span>
#include <string>

namespace vise::core {
namespace {

struct GameCtx {
    uint64_t* args;
    uint64_t* result;
    int32_t arg_count;
    int32_t reserved;
};
using HandlerFn = void (*)(GameCtx*);

constexpr uint32_t rack_group_name = 0xAF7C55A7u; // shopsys type_70D17EEFCE4EA991.func_020118
constexpr uint32_t rack_browse_action = 0x86466347u; // worldshops func_08DA16 option action
constexpr uint32_t rack_event_type = 0x1F998B4Du;    // type_2AAE2E492612D4BA subscription hash
constexpr uint16_t rack_event_size = 0x30u;          // Cells6 {handle, vec3, action}
constexpr float default_reach = 15.0f;

constexpr uintptr_t reg_group_rva = 0x04504DD0u;
constexpr std::array<uint8_t, 17> reg_group_bytes{0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC,
                                                  0x80, 0x00, 0x00, 0x00, 0x83, 0x79, 0x10, 0x00};
constexpr uintptr_t add_option_rva = 0x044FBFC0u;
constexpr uintptr_t set_label_rva = 0x04507870u;
constexpr uintptr_t unreg_group_rva = 0x0450A780u;
// push rsi; push rdi; sub rsp,28h; cmp dword ptr [rcx+10h],0
constexpr std::array<uint8_t, 10> small_handler_bytes{0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79, 0x10, 0x00};
constexpr std::size_t move_len = 6u; // whole pushes / sub rsp,imm8 only
constexpr uintptr_t submit_event_rva = 0x04465310u;
// push rsi; sub rsp,30h; cmp dword ptr [rcx+10h],0
constexpr std::array<uint8_t, 9> submit_event_bytes{0x56, 0x48, 0x83, 0xEC, 0x30, 0x83, 0x79, 0x10, 0x00};

constexpr std::size_t max_racks = 64u;
constexpr std::size_t max_logged = 128u;

struct Rack {
    int64_t group = 0;
    int64_t option = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    uint32_t category = 0u;
    bool live = false;
};

struct HookSlot {
    JumpHook hook;
    std::atomic<void*> original{nullptr};
};

struct State {
    uintptr_t base = 0u;
    uint32_t image_size = 0u;
    NativeCounterThreadReady thread_ready = nullptr;
    NativeCounterLog log = nullptr;
    bool code_ok = false;
    bool hooks_tried = false;
    bool hooks_ok = false;
    bool disabled = false;
    HookSlot reg_group, add_option, set_label, unreg_group;
    SRWLOCK lock = SRWLOCK_INIT;
    std::array<Rack, max_racks> racks{};
    std::array<uint64_t, max_logged> logged{}; // category << 32 | rounded position
    std::size_t logged_count = 0u;
    std::atomic<uint32_t> captured{0u};
};

State* g_state = nullptr; // never freed: the hooks may run on any script thread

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

bool bytes_match(uintptr_t base, uint32_t image_size, uintptr_t rva, const uint8_t* bytes, std::size_t n)
{
    if (rva + n > image_size)
        return false;
    return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes, n) == 0;
}

float bits_f32(uint64_t cell, bool high)
{
    const uint32_t v = static_cast<uint32_t>(high ? cell >> 32 : cell);
    float f;
    std::memcpy(&f, &v, 4u);
    return f;
}

void call_original(HookSlot& slot, GameCtx* ctx)
{
    auto fn = reinterpret_cast<HandlerFn>(slot.original.load(std::memory_order_acquire));
    if (fn)
        fn(ctx);
}

bool ctx_ok(const GameCtx* ctx, int32_t args) noexcept
{
    return ctx && ctx->arg_count >= args && ctx->args;
}

// ---- capture ----------------------------------------------------------------

void reg_group_detour(GameCtx* ctx)
{
    State* s = g_state;
    call_original(s->reg_group, ctx);
    if (!ctx_ok(ctx, 3) || !ctx->result || static_cast<uint32_t>(ctx->args[0]) != rack_group_name)
        return;
    Rack r{};
    r.group = static_cast<int64_t>(ctx->result[0]);
    r.x = bits_f32(ctx->args[1], false);
    r.y = bits_f32(ctx->args[1], true);
    r.z = bits_f32(ctx->args[2], false);
    r.live = r.group != 0;
    if (!r.live || !std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z))
        return;
    AcquireSRWLockExclusive(&s->lock);
    Rack* slot = nullptr;
    for (auto& e : s->racks) {
        if (e.live && e.group == r.group) {
            slot = &e;
            break;
        }
    }
    for (std::size_t i = 0u; !slot && i < s->racks.size(); ++i) {
        if (!s->racks[i].live)
            slot = &s->racks[i];
    }
    if (slot)
        *slot = r;
    ReleaseSRWLockExclusive(&s->lock);
    if (s->captured.fetch_add(1u, std::memory_order_relaxed) < 64u)
        logf(false, "VISE store rack registered: group %lld at %.2f %.2f %.2f (raw %016llX %016llX)",
             static_cast<long long>(r.group), r.x, r.y, r.z, static_cast<unsigned long long>(ctx->args[1]),
             static_cast<unsigned long long>(ctx->args[2]));
}

void add_option_detour(GameCtx* ctx)
{
    State* s = g_state;
    call_original(s->add_option, ctx);
    if (!ctx_ok(ctx, 2) || !ctx->result || static_cast<uint32_t>(ctx->args[1]) != rack_browse_action)
        return;
    const auto group = static_cast<int64_t>(static_cast<int32_t>(ctx->args[0]));
    const auto option = static_cast<int64_t>(ctx->result[0]);
    AcquireSRWLockExclusive(&s->lock);
    for (auto& e : s->racks) {
        if (e.live && static_cast<int32_t>(e.group) == static_cast<int32_t>(group)) {
            e.option = option;
            break;
        }
    }
    ReleaseSRWLockExclusive(&s->lock);
}

void set_label_detour(GameCtx* ctx)
{
    State* s = g_state;
    call_original(s->set_label, ctx);
    if (!ctx_ok(ctx, 2))
        return;
    const auto option = static_cast<int32_t>(ctx->args[0]);
    const auto label = static_cast<uint32_t>(ctx->args[1]);
    if (option == 0 || label == 0u)
        return;
    Rack found{};
    bool log_it = false;
    AcquireSRWLockExclusive(&s->lock);
    for (auto& e : s->racks) {
        if (e.live && e.option != 0 && static_cast<int32_t>(e.option) == option) {
            e.category = label;
            found = e;
            const uint64_t key = (static_cast<uint64_t>(label) << 32) ^
                                 static_cast<uint64_t>(static_cast<int64_t>(std::lround(e.x * 4.0f)) * 73856093) ^
                                 static_cast<uint64_t>(static_cast<int64_t>(std::lround(e.y * 4.0f)) * 19349663);
            bool seen = false;
            for (std::size_t i = 0u; i < s->logged_count && !seen; ++i)
                seen = s->logged[i] == key;
            if (!seen) {
                if (s->logged_count >= s->logged.size())
                    s->logged_count = 0u; // a new store visit long after: log again
                s->logged[s->logged_count++] = key;
                log_it = true;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&s->lock);
    if (log_it)
        logf(false, "VISE store rack: group %lld option %lld at %.2f %.2f %.2f category %08X",
             static_cast<long long>(found.group), static_cast<long long>(found.option), found.x, found.y, found.z,
             found.category);
}

void unreg_group_detour(GameCtx* ctx)
{
    State* s = g_state;
    if (ctx_ok(ctx, 1)) {
        const auto group = static_cast<int32_t>(ctx->args[0]);
        AcquireSRWLockExclusive(&s->lock);
        for (auto& e : s->racks) {
            if (e.live && static_cast<int32_t>(e.group) == group)
                e = Rack{};
        }
        ReleaseSRWLockExclusive(&s->lock);
    }
    call_original(s->unreg_group, ctx);
}

bool install_one(HookSlot& slot, uintptr_t rva, const uint8_t* bytes, std::size_t n, void* detour, const char* name)
{
    State* s = g_state;
    std::string err;
    const bool ok = slot.hook.install(reinterpret_cast<void*>(s->base + rva), detour,
                                      std::span<const uint8_t>(bytes, n), move_len, std::nullopt, &err,
                                      &slot.original);
    if (!ok)
        logf(true, "VISE::_STORE_RACKS_WATCH: %s hook refused: %s", name, err.c_str());
    return ok;
}

bool ensure_hooks()
{
    State* s = g_state;
    if (s->hooks_tried)
        return s->hooks_ok;
    s->hooks_tried = true;
    if (!s->code_ok)
        return false;
    try {
        // label and option first: a group is only recorded once all four are live
        bool ok = install_one(s->unreg_group, unreg_group_rva, small_handler_bytes.data(), small_handler_bytes.size(),
                              reinterpret_cast<void*>(&unreg_group_detour), "_UNREGISTER_INTERACTION_GROUP");
        ok = ok && install_one(s->set_label, set_label_rva, small_handler_bytes.data(), small_handler_bytes.size(),
                               reinterpret_cast<void*>(&set_label_detour), "_SET_PLAYER_ACTION_PROMPT_LABEL");
        ok = ok && install_one(s->add_option, add_option_rva, small_handler_bytes.data(), small_handler_bytes.size(),
                               reinterpret_cast<void*>(&add_option_detour), "_ADD_INTERACTION_OPTION");
        ok = ok && install_one(s->reg_group, reg_group_rva, reg_group_bytes.data(), reg_group_bytes.size(),
                               reinterpret_cast<void*>(&reg_group_detour), "_REGISTER_INTERACTION_GROUP");
        s->hooks_ok = ok;
    } catch (...) {
        s->hooks_ok = false;
    }
    logf(!s->hooks_ok, "VISE::_STORE_RACKS_WATCH: rack hooks %s", s->hooks_ok ? "installed" : "off");
    return s->hooks_ok;
}

bool ready() noexcept
{
    return g_state && !g_state->disabled && (!g_state->thread_ready || g_state->thread_ready());
}

uint32_t live_racks()
{
    State* s = g_state;
    uint32_t n = 0u;
    AcquireSRWLockShared(&s->lock);
    for (const auto& e : s->racks)
        n += e.live ? 1u : 0u;
    ReleaseSRWLockShared(&s->lock);
    return n;
}

// ---- natives ----------------------------------------------------------------

vise_status_t racks_watch_native(void*, NativeCallContext& ctx) noexcept
{
    ctx.set_return_i32(-1);
    if (!ready() || !ensure_hooks())
        return VISE_OK;
    ctx.set_return_i32(static_cast<int32_t>(live_racks()));
    return VISE_OK;
}

struct SubmitCall {
    uintptr_t handler;
    uint64_t data[6];
    uint8_t type_info[0x80];
    uint64_t type_object[4];
    uint64_t mask;
    uint64_t args[4];
    uint64_t result[4];
};

void submit_thunk(void* user)
{
    auto& c = *static_cast<SubmitCall*>(user);
    GameCtx ctx{c.args, c.result, 3, 0};
    reinterpret_cast<HandlerFn>(c.handler)(&ctx);
}

vise_status_t counter_open_native(void*, NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count < 4u)
        return VISE_ERR_INVALID_ARG;
    ctx.set_return_i32(-1);
    State* s = g_state;
    if (!ready() || !ensure_hooks())
        return VISE_OK;
    const float px = ctx.arg_f32(0), py = ctx.arg_f32(1), pz = ctx.arg_f32(2);
    float reach = ctx.arg_f32(3);
    if (!(reach > 0.0f) || !std::isfinite(reach))
        reach = default_reach;
    // racks in reach, nearest first
    std::array<Rack, max_racks> cand{};
    std::array<float, max_racks> dist{};
    std::size_t nc = 0u;
    AcquireSRWLockShared(&s->lock);
    for (const auto& e : s->racks) {
        // racks with no seen option/label still count: the listener needs only
        // the position and the action (category 0 = keep the whole redirect)
        if (!e.live || (e.x == 0.0f && e.y == 0.0f))
            continue;
        const float dx = e.x - px, dy = e.y - py;
        const float d = std::sqrt(dx * dx + dy * dy);
        if (!(d <= reach))
            continue;
        std::size_t i = nc++;
        while (i > 0u && dist[i - 1u] > d) {
            cand[i] = cand[i - 1u];
            dist[i] = dist[i - 1u];
            --i;
        }
        cand[i] = e;
        dist[i] = d;
    }
    ReleaseSRWLockShared(&s->lock);
    if (nc == 0u) {
        logf(true, "VISE::_STORE_COUNTER_OPEN: no registered rack within %.1f m of %.2f %.2f %.2f (%u racks live)",
             reach, px, py, pz, live_racks());
        AcquireSRWLockShared(&s->lock);
        for (const auto& e : s->racks) {
            if (e.live)
                logf(false, "VISE store rack live: group %lld option %lld at %.2f %.2f %.2f category %08X",
                     static_cast<long long>(e.group), static_cast<long long>(e.option), e.x, e.y, e.z, e.category);
        }
        ReleaseSRWLockShared(&s->lock);
        ctx.set_return_i32(0);
        return VISE_OK;
    }
    const Rack* pick = nullptr;
    float pick_d = 0.0f;
    for (std::size_t i = 0u; i < nc && !pick; ++i) {
        if (store_redirect_only(cand[i].category)) {
            pick = &cand[i];
            pick_d = dist[i];
        }
    }
    if (!pick) {
        logf(true, "VISE::_STORE_COUNTER_OPEN: %u rack(s) in reach, none holds a running _STORE_OPEN_SECTION "
                   "redirect (nearest category %08X)",
             static_cast<unsigned>(nc), cand[0].category);
        ctx.set_return_i32(-4);
        return VISE_OK;
    }
    // The rack's own listener: {entity handle (unused), rack position, action}
    // (gunshoptutorial func_003C44 builds the same Cells6 for its shop).
    auto* c = new (std::nothrow) SubmitCall{};
    if (!c)
        return VISE_OK;
    c->handler = s->base + submit_event_rva;
    uint32_t xb, yb, zb;
    std::memcpy(&xb, &pick->x, 4u);
    std::memcpy(&yb, &pick->y, 4u);
    std::memcpy(&zb, &pick->z, 4u);
    c->data[2] = static_cast<uint64_t>(xb) | (static_cast<uint64_t>(yb) << 32);
    c->data[3] = zb;
    c->data[4] = rack_browse_action;
    std::memcpy(c->type_info + 0x18u, &rack_event_type, 4u);
    std::memcpy(c->type_info + 0x70u, &rack_event_size, 2u);
    c->type_object[2] = reinterpret_cast<uint64_t>(c->type_info); // +0x10, untagged pointer
    c->mask = 1u;
    c->args[0] = reinterpret_cast<uint64_t>(c->data);
    c->args[1] = reinterpret_cast<uint64_t>(c->type_object);
    c->args[2] = reinterpret_cast<uint64_t>(&c->mask);
    const FaultReport r = invoke_guarded(submit_thunk, c);
    delete c; // the event queue copies the data (0x01F9FBE0)
    if (r.faulted) {
        s->disabled = true;
        logf(true, "VISE::_STORE_COUNTER_OPEN faulted (code %08X ip %llX addr %llX); counter natives off",
             r.exception_code, static_cast<unsigned long long>(r.fault_ip - s->base),
             static_cast<unsigned long long>(r.fault_addr));
        ctx.set_return_i32(-2);
        return VISE_OK;
    }
    logf(false, "VISE::_STORE_COUNTER_OPEN: rack %08X at %.2f %.2f %.2f (%.1f m) used; %s",
         pick->category, pick->x, pick->y, pick->z, pick_d,
         pick->category ? "redirect on that list only" : "redirect narrows to the list the menu opens");
    ctx.set_return_i32(1);
    return VISE_OK;
}

} // namespace

vise_status_t register_native_counter(NativeRegistry& registry, uintptr_t image_base, uint32_t image_size,
                                      NativeCounterThreadReady thread_ready, NativeCounterLog log) noexcept
{
    if (g_state)
        return VISE_OK;
    State* s = nullptr;
    try {
        s = new State();
    } catch (...) {
        return VISE_ERR_INVALID_ARG;
    }
    s->base = image_base;
    s->image_size = image_size;
    s->thread_ready = thread_ready;
    s->log = log;
    s->code_ok =
        bytes_match(image_base, image_size, reg_group_rva, reg_group_bytes.data(), reg_group_bytes.size()) &&
        bytes_match(image_base, image_size, add_option_rva, small_handler_bytes.data(), small_handler_bytes.size()) &&
        bytes_match(image_base, image_size, set_label_rva, small_handler_bytes.data(), small_handler_bytes.size()) &&
        bytes_match(image_base, image_size, unreg_group_rva, small_handler_bytes.data(), small_handler_bytes.size()) &&
        bytes_match(image_base, image_size, submit_event_rva, submit_event_bytes.data(), submit_event_bytes.size());
    if (log && !s->code_ok)
        log(true, "VISE store counter natives off: game code does not match 1.0.2.1");
    g_state = s;
    const struct {
        uint64_t hash;
        NativeHandler handler;
        const char* name;
    } entries[] = {
        {0x56495345524B5754ull, &racks_watch_native, "VISE::_STORE_RACKS_WATCH"}, // "VISERKWT"
        {0x56495345434E5452ull, &counter_open_native, "VISE::_STORE_COUNTER_OPEN"}, // "VISECNTR"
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

} // namespace vise::core
#endif // _WIN32
