# VISE Luau Modding Cookbook (GTA VI `1.0.2.1`)

Practical, copy-paste recipes for building hot-reloadable `.luau` mods on **VISE** (Vice Script Engine, C ABI `1.1`, Luau `0.748`) against the **6,829** binary-verified GTA VI `1.0.2.1` natives.

- Full API & C++20 reference: [docs/modding-guide.md](modding-guide.md)
- 5-minute scaffold & `vise.ini` overview: [docs/modder-quickstart.md](modder-quickstart.md)
- VS Code IntelliSense types: [`sdk/luau/vise.d.luau`](../sdk/luau/vise.d.luau)
- Ready-to-run showcase mods: [`scripts/examples/`](../scripts/examples/)

---

## 1. 30-Second Hot-Reload Setup

VISE's `vise-luau.asi` watches your `scripts/` folder and hot-reloads any `.luau` file live while GTA VI is running — no restart or compiler required.

### Step 1: Confirm `vise.ini`

Ensure `enable_luau_watch = true` in your runner folder's `vise.ini`:

```ini
[vise]
tick_hz = 60
log_level = info
enable_luau_watch = true

# Optional: raise defaults if you run many or larger scripts
max_scripts = 16
max_source_bytes = 524288
max_storage_bytes = 65536
```

### Step 2: Drop a `.luau` file into `scripts/`

Create `<runner-bin-dir>/scripts/my_first_mod.luau`:

```luau
if not vise.native.available() then
    vise.log("my_first_mod: offline mode")
end

vise.on_tick(function(_dt: number)
    if vise.input.just_pressed("F6") and vise.native.available() then
        local ok, ped = pcall(vise.native.call, "PLAYER::PLAYER_PED_ID", "->h")
        if ok and vise.native.handle_valid(ped) then
            local ok_pos, x, y, z = pcall(vise.native.call, "ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)
            if ok_pos then
                vise.log(string.format("my_first_mod: pos=(%.1f, %.1f, %.1f)", x, y, z))
            end
        end
    end
end)
```

Save the file. After a **250 ms** debounce (two matching snapshots), `vise-luau.asi` compiles and activates your script automatically.

### Automatic Last-Good Rollback

Every edit compiles and initializes inside a fresh, isolated candidate VM **before** replacing your running script:

- **Syntax or init error**: The broken edit is rejected and logged to `vise.log`. Your previously running VM, tick handlers, and timers keep running uninterrupted.
- **Undo preservation**: Reverting the file back to the exact last-good source keeps the active VM and in-flight timers alive without resetting state.
- **Per-handler isolation**: A runtime error inside one `vise.on_tick` handler retires only that handler; sibling handlers and other scripts continue normally.
- **Shared modules**: Save a helper under `scripts/lib/` to reload scripts that used it, including through nested `require()` calls. Fixing a missing or broken import retries initialization automatically. The watcher tracks up to 64 distinct module names per script. Beyond that, edit the entry script to force a reload.
- **File over the size limit**: A script that grows past `max_source_bytes` (default `256 KiB`) is treated like a broken edit. Its last working version keeps running and `vise.log` names the file and the limit once (`Luau script not reloaded: my_mod.luau is over the 262144-byte source limit; its last working version keeps running ...`). A new file that is already too large logs `Luau script not loaded: ...` instead. Raise `max_source_bytes` in `vise.ini` or move code into `require()` modules under `scripts/lib/`.

### Enable VS Code IntelliSense & Static Validation

Point [Luau Language Server](https://marketplace.visualstudio.com/items?itemName=JohnnyMorganz.luau-lsp) at `sdk/luau/vise.d.luau` in `.vscode/settings.json`:

```json
{
  "luau-lsp.types.definitionFiles": ["sdk/luau/vise.d.luau"]
}
```

Validate scripts statically before launching GTA VI (catches unknown 64-bit hashes, ABI hazards, radian-vs-degree mistakes, UI-thread native calls, invalid key names, and files exceeding the 256 KiB cap):

```bash
python scripts/validate-luau-scripts.py scripts/ --strict --check
```

The validator checks file sizes against the default limit. If your `vise.ini` sets `max_source_bytes`, pass the same number: `--max-source-bytes 524288`.

You can also test scripts offline with zero game launch using `vise-offline-demo.exe --watch ./scripts` (press **Enter** to step 500 ms of host time; type `quit` to stop).

---

## 2. Calling Verified `1.0.2.1` Natives Safely

### Threading & `pcall` Rules

1. **Script-tick thread only**: Call `vise.native.call` **exclusively** inside `vise.on_tick` (never at top-level script init and never inside `vise.ui.on_menu` or `vise.ui.on_hud` render callbacks).
2. **Offline-safe guard**: Gate native paths on `vise.native.available()` so your script loads cleanly in offline hosts and test runners.
3. **Always wrap in `pcall`**: Any non-`VISE_OK` status (unresolved native, signature mismatch, fault containment) raises a catchable Luau error.

```luau
local ok, ped = pcall(vise.native.call, "PLAYER::PLAYER_PED_ID", "->h")
if not ok or not vise.native.handle_valid(ped) then
    return
end
```

### ABI `1.1` Signature Tokens (`"<args>-><rets>"`)

| Token | Native Stack Cells | Luau Values | Notes |
| :--- | :--- | :--- | :--- |
| `i32` / `u32` | `1` (8 B) | `1` number | Signed / unsigned 32-bit integer (also `JOAAT32` hashes) |
| `b` / `bool` | `1` (8 B) | `1` boolean | Game `BOOL` slot |
| `f32` | `1` (8 B) | `1` number | 32-bit float |
| `i64` / `u64` | `1` (8 B) | `1` number or `"0x%016llX"` string | `u64` returns an exact 16-hex-digit string to avoid double truncation |
| `h` / `handle` | `2` (16 B: `lo`, `hi`) | `1` opaque 16-byte string | GTA VI `1.0.2.1` 128-bit `(lo, hi)` entity handle; validate with `vise.native.handle_valid(h)` |
| `v3` / `vec3` | `2` (16 B packed) | `3` numbers (`x, y, z`) | Packed `Vector3` (`x, y` in cell 0, `z` in cell 1) |
| `buf` / `buffer` | `1` (8 B pointer) | `1` non-empty `buffer` | Arguments only. The slot is a 16-byte aligned address of the buffer's bytes, valid for the call |
| `sbuf` | `1` (8 B pointer) | `1` non-empty `buffer` | Arguments only. A script struct: like `buf`, but the address is 8 bytes past a 16-byte boundary (see *Script Structs*) |

### 16-Byte `(lo, hi)` Entity Handles

Unlike GTA V's 32-bit integer handles, GTA VI `1.0.2.1` entity handles (`Ped`, `Vehicle`, `Object`, `Entity`, `PersChar`) occupy **two 64-bit cells (`lo`, `hi`) = 16 bytes**. VISE marshals `"h"` as an opaque 16-byte Luau string:

- **Never** convert a handle to a Lua number or compare it to `0`.
- **Always** validate with `vise.native.handle_valid(handle)` (checks 16-byte length and at least one non-zero byte) and `ENTITY::DOES_ENTITY_EXIST` before mutating an entity.
- Note: Scripted camera handles (`CAMERA::CREATE_CAMERA`, `CAMERA::SET_CAM_COORD`) and blip handles are **4-byte `i32`**, not 16-byte `"h"`.

### Packed `Vec3` (`v3`) vs Unpacked `f32`

Most vector natives use packed `v3` (2 native cells, 3 Luau numbers):

```luau
-- Reading a packed Vec3 return (returns ok, x, y, z)
local ok, x, y, z = pcall(vise.native.call, "ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)

-- Passing a packed Vec3 argument (x, y, z are passed as 3 separate numbers)
pcall(vise.native.call, "STREAMING::REQUEST_COLLISION_AT_COORD", "v3->", x, y, z)
pcall(
    vise.native.call,
    "ENTITY::SET_ENTITY_COORDS_NO_OFFSET",
    "h,v3,b,b,b,f32->",
    ped, x, y, z + 1.0, false, false, false, 0.0
)
```

> **Critical `1.0.2.1` exception:** `HUD::_SET_NEW_WAYPOINT_AT_COORD` takes **3 unpacked `f32` cells** (`"f32,f32,f32,i32->"`), NOT `"v3,i32->"`.

### Pointer Buffers (`buf` / `buffer`)

`vise.native.call` and `vise.native.interface_call` share one signature parser. `buf` and `buffer` are the same token: one native cell, one Luau value. The cell is the address of a non-empty Luau `buffer`'s bytes (`buffer.create`, then `buffer.writei32` / `buffer.writef32` / `buffer.writestring` for data the native reads, or a zeroed buffer for an out-pointer). The `buffer` library is open in the sandbox. The buffer object stays on the call stack, so the VM does not collect or move those bytes until the native returns.

`WEAPON::SET_AMMO_IN_CLIP` (`0x29A34B68232D56CB`, verified `"h,u64,i32->b"`) takes a `Guid*` as arg2, not a weapon hash. The equipped weapon's inventory GUID is 16 bytes (`WEAPON::_GET_CURRENT_PED_WEAPON_GUID`, `CPedWeaponComponent+0x88`). Passing that GUID through `buf` is accepted by `validate-luau-scripts.py`; `u32` / `i32` there is the `set-ammo-in-clip-guid-ptr-abi` warning.

```luau
-- Script tick only. `guid` is the 16-byte out-GUID, then the in-pointer for the clip write.
local guid = buffer.create(16)
local ok_guid, got = pcall(
    vise.native.call,
    "WEAPON::_GET_CURRENT_PED_WEAPON_GUID",
    "h,buf->b",
    ped,
    guid
)
if ok_guid and got then
    pcall(vise.native.call, "WEAPON::SET_AMMO_IN_CLIP", "h,buf,i32->b", ped, guid, 30)
end
```

`interface_call` uses the same tokens after `type_id` and `method_slot`: `vise.native.interface_call(type_id, slot, "buf,buffer,i32->i32", name, out, 8)`.

> **Gotchas**
>
> - Empty buffers are rejected before the native runs (`buffer.create(0)` -> `"buf argument must not be empty"`). A string or other non-buffer is a type error. Both are catchable with `pcall`.
> - `buf` / `buffer` returns are rejected at signature parse (`"buf is only allowed as a native argument"`). `"->buf"` and `"buf->buffer"` never reach the native. The static checker reports `unsupported-signature-token`.
> - The pointer is live only for that call. Read results with `buffer.read*` after it returns. Do not store the address.
> - The address is always 16-byte aligned. Game code reads and writes vector arguments with aligned 16-byte moves, which fault on anything less, and a Luau buffer's bytes are only 8-byte aligned. So a buffer whose bytes are not 16-byte aligned reaches the native as an aligned copy, and whatever the native wrote is copied back into your buffer before `vise.native.call` returns. The same buffer passed twice in one call is one copy, so both arguments still point at the same bytes. You don't have to do anything: a `buffer.create(16)` works as a vector out-pointer.
> - Buffer storage counts toward the per-script VM memory budget (**16 MiB** unless `vise.ini` sets `max_memory_bytes`, 8..32 MiB; `buffer.create` fails when the budget is exhausted).
> - `buf` counts as one Lua argument in arity checks. `u64` is still valid when you already have a pointer; `buf` is how you own the bytes in Luau.

### Script Structs (`sbuf`)

Some natives take a pointer to a struct the way the game's scripts lay it out: an 8-byte header, then the fields, each 16-byte aligned after it. `TASK::TASK_FOLLOW_NAV_MESH_TO_COORD` is one: it reads its target vector at `+0x08` with an aligned 16-byte move. Through `buf` that address is 16-byte aligned, so the field at `+0x08` is not, and the game faults. `sbuf` passes the buffer so that its byte `0` sits 8 bytes past a 16-byte boundary, which puts `+0x08`, `+0x18`, `+0x28` ... on 16-byte boundaries.

Write the fields at their offsets from the start of the buffer (`buffer.writef32(params, 0x08, x)`), as the game's scripts fill them. Everything else works as for `buf`: arguments only, never empty, copied back after the call when a copy was needed. One buffer cannot be passed as `buf` and as `sbuf` in the same call (the two alignments exclude each other), which is a Luau error before the native runs.

### Text (`str` / `string`)

`str` and `string` are the same token: one native cell, one Luau value, and unlike `buf` it works on both sides of the arrow.

```luau
-- Script tick only.
-- In: a Luau string. The native gets the address of its own NUL-terminated copy.
vise.native.call("VISE::_SET_TEXT_LABEL", "u32,str->b", vise.joaat("MY_LABEL"), "Open crate")

-- Out: a native that returns a `const char*`. `TEXT_NATIVE` stands for its name or hash.
local text = vise.native.call(TEXT_NATIVE, "i32->str", 3)
if text then
    vise.log("the game says: " .. text)
end
```

| Side | Luau value | What the native cell holds |
| :--- | :--- | :--- |
| Argument | a string (numbers are not converted) | The address of a private, NUL-terminated copy, valid until the native returns. |
| Return | a string, or `nil` | Read as a `const char*`. `nil` when the cell is null, is not an address, or points at memory that stops being readable before the text ends. Text with no NUL in its first `4096` bytes is not `nil`: it comes back cut to those `4096` bytes. |

> **Gotchas**
>
> - Before `str` the only way to pass text was a hand-built buffer (`buffer.create(#text + 1)` plus `buffer.writestring`). That still works and is still what you need for text at an offset inside a struct.
> - A string with a NUL byte in it is rejected before the native runs (`"str argument must not contain a NUL byte"`): the native would stop reading there.
> - A returned string is copied at once, so it stays valid after the game frees or reuses its own. At most 4096 bytes are read; longer text is cut there.
> - A wrong `str` return cannot crash the game: the read is checked, and anything unreadable is `nil`. A wrong `str` **argument** still can, like any wrong argument. Most GTA VI `1.0.2.1` natives that took a name in earlier games take a hash now (`vise.joaat(...)` as `u32`, `vise.mm3_64(...)` as `u64`); the static checker warns about the known ones.
> - On an unknown platform (not Windows or Linux) every `str` return is `nil`.

### Reading What a Native Points At (`vise.memory`)

Some natives do not return a value but the address of one: a record the game keeps, or a list and its length. Ask for that cell as `u64` and read behind it with `vise.memory`.

```luau
-- Script tick only. `RECORD_NATIVE` stands for the name or hash of a native that returns
-- a pointer to a record; here the record holds a u32 at +0x08 and a float at +0x0C.
local at = vise.native.call(RECORD_NATIVE, "u32->u64", key)   -- "0x000001A2B3C4D5E0"
local bytes = vise.memory.read(at, 16)
if bytes then
    local id = buffer.readu32(bytes, 0x08)
    local scale = buffer.readf32(bytes, 0x0C)
    vise.log(("record %08X scale %.2f"):format(id, scale))
end

-- A `const char*` stored inside a record (a pointer field, not a `str` return):
local name = vise.memory.read_string(at_of_the_text)
```

| Function | Gives | When it gives `nil` |
| :--- | :--- | :--- |
| `vise.memory.read(address, size)` | A new `buffer` with a copy of `size` bytes (`1` to `4096`). | Any of the bytes is not readable. |
| `vise.memory.read_string(address)` | The NUL-terminated text at `address`. Text with no NUL in its first `4096` bytes comes back cut to those `4096` bytes. | The memory is not readable, or stops being readable before the text ends. |

> **Gotchas**
>
> - `address` is the `"0x..."` string a `u64` return gives, or a number (`tonumber(at) + 0x28` for a field; addresses fit a Luau number exactly). A `0x0000000000000000` return reads as `nil`, so one `if` covers "not found".
> - You get a **copy**. It does not change when the game changes its data, and writing to the buffer changes nothing in the game. There is no write function.
> - The read is checked: an address with nothing readable behind it (null, unmapped, or simply wrong) gives `nil` instead of crashing the game. That is all it checks. A stale address whose memory is still mapped reads whatever is there now, and a wrong layout reads the wrong bytes, so compare a value you know (an id, a hash) before trusting the rest.
> - A record the game moves or frees (most are rebuilt when a save loads) must be asked for again; keep the key, not the address.
> - For a 64-bit field read two halves: `buffer.readu32(bytes, off)` and `buffer.readu32(bytes, off + 4)`.
> - On an unknown platform (not Windows or Linux) both functions always give `nil`.

### Hashing: `vise.mm3_64` vs `vise.joaat` vs `vise.joaat_lit`

| Hash Family | Function | Return | Used For |
| :--- | :--- | :--- | :--- |
| 64-bit MurmurHash3 (`seed = 0`, low64) | `vise.mm3_64("banshee")` | `"0x4892BE1F9E76DE37"` (`u64`) | Vehicle, ped, and object model names (`STREAMING::REQUEST_MODEL`), IPLs |
| 32-bit case-insensitive JOAAT | `vise.joaat("EXTRASUNNY")` | `u32` number | Weather names, camera names, weapon/audio/mod keys |
| 32-bit case-sensitive JOAAT | `vise.joaat_lit("CPlateData")` | `u32` number | Literal `parEnumData` / plate style keys |

### Critical GTA VI `1.0.2.1` Pitfalls

| Pitfall | Safe `1.0.2.1` Pattern |
| :--- | :--- |
| `ENTITY::GET_ENTITY_HEADING` & `CAMERA::GET_GAMEPLAY_CAM_ROT` return **radians** | Convert with `math.deg(rad)` for display; never call `math.rad()` on their output |
| `MISC::SET_TIME_SCALE(0.0)` triggers `g_TimeScaleLocked` | Clamp time scale to **`[0.05, 1.0]`** (never pass `0.0`) |
| Extra trailing `BOOL` cell on `1.0.2.1` setters | `CLOCK::SET_CLOCK_TIME` -> `"i32,i32,i32,b->"`; `CAMERA::SET_CAM_COORD` -> `"i32,v3,b->"`; `CAMERA::SET_CAM_ROT` -> `"i32,v3,i32,b->"`; `VEHICLE::SET_VEHICLE_FORWARD_SPEED` -> `"h,f32,b->"` |
| Wanted natives take a **16-byte Ped handle**, not player index `0` | `PLAYER::SET_PLAYER_WANTED_LEVEL` -> `"h,i32->"` with `PLAYER::PLAYER_PED_ID()` |
| Vehicle health & dirt are normalized **`[0.0, 1.0]`** | Pass `1.0` for full engine health, `0.0` for clean body (never `1000.0` or `15.0`) |
| `16 MiB` per-script VM memory budget (counts Luau's object pages, not only live data; `max_memory_bytes` in `vise.ini`, 8..32 MiB) | Keep each script focused; avoid `require()`-ing multiple large libraries in one VM; pack large data tables into strings or buffers |

---

## 3. Registering a Submenu in `vise-menu` (`Extensions & Custom Menus`)

Menu IDs must be unique across all scripts in the runtime. Action and toggle
IDs must be unique within their page. The builder keeps up to 64 ASCII letters,
digits, underscores, dots or hyphens and rejects duplicates after filtering.
For example, `run!` and `run` resolve to the same ID.

You can mount native-looking submenus, toggles, and 1-click actions directly inside `vise-menu`'s **Extensions & Custom Menus** page using [`scripts/lib/menu_bridge.luau`](../scripts/lib/menu_bridge.luau).

Each `vise.menu.sync(json)` replaces the calling script?s pages. Pass
`{"menus":[]}` to clear them. The runtime combines up to 64 pages within
**32 KiB** and the JSON parser?s node limit. A collision or an oversized
update returns `false` and leaves the published menu intact. During initialization,
`true` means the pages are staged. Publication follows successful initialization.
A failed reload keeps the previous pages. Removing a script removes its pages.
Once a running script has called sync, it receives commands only for pages
it owns. Read-only listeners can still poll the shared mailbox.

The runtime atomically writes the combined menu to `%LOCALAPPDATA%\VISE\custom_menu.json`, and `vise-menu` dispatches user clicks back through `%LOCALAPPDATA%\VISE\custom_menu_cmd.json` (`{ "session", "seq", "menu_id", "item_id", "type", "value" }`). `MenuBridge.new()` ignores the click already on disk. `bridge:poll()` reads the latest click and deduplicates by sequence within each menu session, including after a plugin restart. Poll every tick because a later click replaces the previous one.

```luau
local MenuBridge = require("menu_bridge")

local bridge = MenuBridge.new()
local page = bridge:add_menu(
    "my_photo_tools",
    "My Photo Tools",
    "Custom time-of-day and slow-motion controls."
)

local freeze_clock = false
local pending_freeze = false
local pending_sunset = false
local sync_accum_s = 0.0

page:add_toggle("freeze_clock", "Freeze Clock", "Pause the sun and world clock.", false, function(on: boolean)
    freeze_clock = on
    pending_freeze = true
end)

page:add_action("golden_hour", "Preset: Golden Hour (18:45)", "Jump to sunset lighting.", function()
    pending_sunset = true
end)

-- Initial sync on script load
bridge:sync(true)

vise.on_tick(function(dt: number)
    -- 1. Poll incoming clicks/toggles from vise-menu
    bridge:poll()

    -- 2. Re-sync dirty state at most 4 Hz to avoid unnecessary disk writes
    sync_accum_s += if dt > 0.0 and dt < 0.25 then dt else (1.0 / 60.0)
    if bridge:is_dirty() and sync_accum_s >= 0.25 then
        sync_accum_s = 0.0
        bridge:sync(false)
    end

    if not vise.native.available() then
        return
    end

    -- 3. Execute queued native mutations safely on the tick thread
    if pending_freeze then
        pending_freeze = false
        pcall(vise.native.call, "CLOCK::PAUSE_CLOCK", "b->", freeze_clock)
    end
    if pending_sunset then
        pending_sunset = false
        pcall(vise.native.call, "CLOCK::SET_CLOCK_TIME", "i32,i32,i32,b->", 18, 45, 0, true)
    end
end)
```

Open **F4 (VISE Menu) -> Extensions & Custom Menus** to see your submenu immediately. You can also update toggle states or dynamic labels at runtime via `page:set_toggle(id, bool)` and `page:set_label(id, new_label)` — both mark the bridge dirty for the next throttled `bridge:sync(false)`.

See [`scripts/examples/photo_mode_director.luau`](../scripts/examples/photo_mode_director.luau) for a full end-to-end Photo Mode submenu with Time-of-Day presets, Slow-Motion steps, Clean Hide HUD, and Camera Reset.

---

## 4. Timers, Persistent Storage, Input Polling & Clean Restoration

### Timers (`vise.timer.*` and `WAIT`)

Use `vise.timer.after` for one-shot callbacks (like HUD toast dismissal) and `vise.timer.every` for periodic work (like 2 Hz telemetry polling) so you do not call natives every single frame:

```luau
local toast_text: string? = nil
local toast_timer: number? = nil

local function show_toast(msg: string, duration_ms: number)
    toast_text = msg
    if toast_timer ~= nil then
        vise.timer.cancel(toast_timer)
    end
    toast_timer = vise.timer.after(duration_ms, function()
        toast_text = nil
        toast_timer = nil
    end)
end

-- Run a lightweight 2 Hz flag instead of polling clock natives at 60 FPS
local clock_poll_due = true
local poll_timer = vise.timer.every(500, function()
    clock_poll_due = true
end)
```

All timers created by a script are **automatically cancelled** by `vise-luau` when the script hot-reloads or unloads. For sequential multi-step coroutines inside a `vise.on_tick` handler, you can also yield with `WAIT(ms)` / `vise.wait(ms)` (`0..60000` ms).

### Persistent JSON Config & Storage (`vise.storage`)

Each script receives an isolated, atomic JSON key-value store at `<scripts_dir>/.data/<script_stem>.json` (default `64 KiB` cap, strict path-traversal protection):

```luau
-- Read with type-safe defaults
local function load_bool(key: string, fallback: boolean): boolean
    local v = vise.storage.get(key)
    return if type(v) == "boolean" then v else fallback
end

local show_hud = load_bool("show_hud", true)

-- Persist scalars or JSON-serializable tables
vise.storage.set("show_hud", show_hud)
vise.storage.set("last_spot", { x = 120.5, y = -440.0, z = 14.2 })

-- Housekeeping
local all_keys = vise.storage.keys() -- sorted { string }
vise.storage.remove("last_spot")
```

Initialization writes, including writes from imported modules, are staged.
You can read them back immediately. A successful load saves the batch once.
If initialization fails or the save cannot be committed, the previous version
keeps running with its original data. Writes made later during ticks persist
immediately.

### Input Polling & Modifier Hotkeys (`vise.input` & `MenuBridge.bind_key`)

Use friendly key names (`"F6"`, `"SPACE"`, `"NUMPAD5"`, `"SEMICOLON"`, etc. — all 89 named keys and 11 punctuation symbols are typed in `ViseKeyCode`) or `MenuBridge.bind_key(key, { ctrl, shift, alt })` for conflict-free modifier chords:

```luau
local MenuBridge = require("menu_bridge")

-- Fires once per press only when exact modifiers match
local key_golden_hour = MenuBridge.bind_key("G", { alt = true })
local key_reset_world = MenuBridge.bind_key("R", { alt = true })

vise.on_tick(function(_dt: number)
    if key_reset_world() then
        -- queue clean restore
    elseif key_golden_hour() then
        -- queue preset
    end
end)
```

### Gamepad (`vise.input.pad_*`)

`vise.input` also reads the controller, by name, without going through the game's control actions (which the game switches off in some HUD states):

```luau
vise.on_tick(function(_dt: number)
    if not vise.input.pad_connected() then
        return
    end

    -- Chord: hold LB, tap D-pad up. `pad_just_pressed` is true for one tick per press.
    if vise.input.pad_is_down("LB") and vise.input.pad_just_pressed("DPAD_UP") then
        vise.log("LB + D-pad up")
    end

    -- Sticks are -1..1 with the dead zone removed (up and right positive); triggers are 0..1.
    local turn = vise.input.pad_axis("RX")
    local throttle = vise.input.pad_axis("RT")
    if turn ~= 0 or throttle > 0.5 then
        -- steer something
    end

    -- Show PlayStation or Xbox button prompts automatically (DualSense / DualShock / Xbox / Switch).
    local kind = vise.input.pad_type() -- "dualsense" | "dualshock" | "xbox" | "nintendo" | "generic" | "none"
    local accept_prompt = if kind == "dualsense" or kind == "dualshock" then "Cross" else "A"
    if vise.input.pad_just_pressed("TOUCHPAD") then
        vise.log("DualSense touchpad pressed on " .. (vise.input.pad_name() or "controller"))
    end
end)
```

- **Buttons:** `"A"`, `"B"`, `"X"`, `"Y"`, `"LB"`, `"RB"`, `"LT"`, `"RT"`, `"LS"`, `"RS"`, `"START"`, `"BACK"`, `"GUIDE"`, `"TOUCHPAD"`, `"DPAD_UP"`, `"DPAD_DOWN"`, `"DPAD_LEFT"`, `"DPAD_RIGHT"`. The PlayStation names for the same positions work interchangeably (`"CROSS"`, `"CIRCLE"`, `"SQUARE"`, `"TRIANGLE"`, `"L1"`, `"R1"`, `"L2"`, `"R2"`, `"L3"`, `"R3"`, `"OPTIONS"`, `"SHARE"`, `"CREATE"`, `"PS"`, `"TOUCHPAD"`). Names are case-insensitive and typed as `VisePadButton`.
- **Axes:** `"LX"`, `"LY"`, `"RX"`, `"RY"`, `"LT"`, `"RT"` (`VisePadAxis`).
- **Controller metadata:** `vise.input.pad_type()` returns `"dualsense"`, `"dualshock"`, `"xbox"`, `"nintendo"`, `"generic"`, or `"none"`; `vise.input.pad_name()` returns the controller display name (e.g. `"DualSense Wireless Controller"`) or `nil` when disconnected; `vise.input.pad_backend()` returns `"sdl3"`, `"xinput"`, `"evdev"`, or `"none"`.
- **Native PlayStation / SDL3 & XInput support:** VISE dynamically attaches to the runner's in-process SDL3 runtime (LarpCity, Vodka, MiniXs, Jaxe, Dilih, and Linux) with zero static SDL3 dependency, reading DualSense, DualShock, and Nintendo Switch controllers directly without falling back to keyboard prompts. When no SDL3 PlayStation/Switch pad is active and XInput is loaded on Windows, VISE reads through `xinput1_4.dll` (including `vise-mnk` virtual pads and `vise-menu` button masking).
- **When there is nothing to read** (offline hosts, no controller connected, or an unknown name) `pad_connected` / `pad_is_down` / `pad_just_pressed` answer `false`, `pad_axis` answers `0`, `pad_type` / `pad_backend` answer `"none"`, and `pad_name` answers `nil` — never an error.

### Clean Cleanup & World Restoration

Always leave the player's game in a clean, playable state. Whenever your mod alters **time scale**, **clock pause**, **HUD/minimap visibility**, **scripted cameras**, **streaming focus**, or **entity freeze/visibility**, build a single `restore_all()` function and wire it to:

1. **The cross-script restore bus** (`vise.events.on("vise.mods.restore_all", ...)`), which sets a flag executed safely on the next `vise.on_tick` (remember: native calls are only permitted during `vise.on_tick`, and `vise.events` listeners + `vise.timer.*` timers are automatically unregistered when a script reloads or unloads).
2. **A 1-click menu action** (`Reset Camera & Restore All`) and a dedicated hotkey (`Alt+R`).

```luau
local HASH_SET_HUD_ENABLED = "0xE51744387071BD00"
local cam_handle: number? = nil
local pending_restore = false

local function restore_world_state()
    if not vise.native.available() then
        return
    end

    -- 1. Release scripted cameras & reset gameplay camera
    pcall(vise.native.call, "CAMERA::RENDER_SCRIPT_CAMS", "b,b,i32,b,b,i32->", false, true, 250, true, false, 0)
    if cam_handle ~= nil then
        local ok_ex, exists = pcall(vise.native.call, "CAMERA::DOES_CAM_EXIST", "i32->b", cam_handle)
        if ok_ex and exists then
            pcall(vise.native.call, "CAMERA::SET_CAM_ACTIVE", "i32,b->", cam_handle, false)
            pcall(vise.native.call, "CAMERA::DESTROY_CAM", "i32,b->", cam_handle, false)
        end
        cam_handle = nil
    end
    pcall(vise.native.call, "CAMERA::_RESET_GAMEPLAY_CAM_HEADING_AND_PITCH", "->")
    pcall(vise.native.call, "STREAMING::CLEAR_FOCUS", "->")

    -- 2. Restore HUD & minimap visibility
    pcall(vise.native.call, HASH_SET_HUD_ENABLED, "b->", true)
    pcall(vise.native.call, "MAP::_SET_SHOW_MINIMAP_OVERRIDE", "b->", true)

    -- 3. Restore real-time simulation, clock, and dynamic weather
    pcall(vise.native.call, "MISC::SET_TIME_SCALE", "f32->", 1.0)
    pcall(vise.native.call, "CLOCK::PAUSE_CLOCK", "b->", false)
    pcall(vise.native.call, "MISC::CLEAR_OVERRIDE_WEATHER", "->")
    pcall(vise.native.call, "MISC::CLEAR_WEATHER_TYPE_PERSIST", "->")
    pcall(vise.native.call, "MISC::_SET_WEATHER_TYPE_FROZEN", "b->", false)

    -- 4. Unfreeze & show player ped if your mod touched it
    local ok_ped, ped = pcall(vise.native.call, "PLAYER::PLAYER_PED_ID", "->h")
    if ok_ped and vise.native.handle_valid(ped) then
        pcall(vise.native.call, "ENTITY::FREEZE_ENTITY_POSITION", "h,b->", ped, false)
        pcall(vise.native.call, "ENTITY::SET_ENTITY_VISIBLE", "h,b->", ped, true)
    end
end

vise.events.on("vise.mods.restore_all", function()
    pending_restore = true
end)

vise.on_tick(function(_dt: number)
    if pending_restore then
        pending_restore = false
        restore_world_state()
    end
end)
```

### Calling Another Script's Functions (`vise.exports`)

`vise.events` broadcasts: the sender does not know who listened or what they answered. When one mod needs an answer from another (is the player on a job, how much is in the stash, add this item), the other mod can offer a function by name:

```luau
-- inventory.luau
local items: { [string]: number } = {}

vise.exports.provide("inventory.add", function(item: string, count: number)
    items[item] = (items[item] or 0) + count
    return items[item]
end)

vise.exports.provide("inventory.count", function(item: string)
    return items[item] or 0
end)
```

```luau
-- shop.luau
vise.on_tick(function()
    if vise.exports.has("inventory.add") then
        local total = vise.exports.call("inventory.add", "water", 2)
        vise.log("water: " .. total)
    end
    vise.wait(5000)
end)
```

- **Names** are 1..128 bytes; prefix them with your mod's name. A name belongs to one script: providing a name another script holds raises `vise.exports.provide: 'inventory.add' is already provided by inventory.luau`. Providing your own name again replaces the function, and `revoke(name)` removes it.
- **Reloads:** a new version of a file may provide the names its running version holds. Callers keep reaching the old version until the new one has loaded, then the new one, with no gap. An edit that fails to load changes nothing. When the file leaves the scripts folder, its names go with it.
- **Values** are copied between the two scripts' VMs with the same rules as `vise.events` payloads: `nil`, booleans, numbers, strings (entity handles included) and plain tables (string keys or a `1..N` array): up to 16 arguments and 16 results, and 1,024 values in all for the arguments and again for the results (a table passed twice counts twice; strings up to 16 KiB each). Tables arrive as copies, so changing one does not change the caller's.
- **Errors:** if the function errors, `call` raises `vise.exports.call('inventory.add') failed: inventory.luau:4: <message>`, so wrap calls to optional mods in `pcall`. Raise a string: `error({code = 7})` arrives as `it raised a table instead of a message`. Calling a name nobody provides raises `vise.exports.call: no script provides 'inventory.add'`.
- **Execution:** the call runs at once, on the caller's tick, under the providing script's own execution budget. Natives work in the provided function when they would work for the caller. Calls may nest (a provided function may call other exports) up to 8 deep. A provided function cannot `WAIT`: it must return its results right away (start later work with `vise.timer.after`).
- During its own top-level init a script can already call the names it provides; other scripts see them once it has finished loading. Use `has(name)` or `pcall` when the other mod may not be installed or may load after yours.

### Cleaning Up on Reload (`vise.on_unload`)

Saving a script replaces the running version, and until now nothing told the old version it was going away: whatever it had spawned or switched off stayed that way. Register a cleanup handler with `vise.on_unload` and it runs once, right before the version is released:

```luau
local spawned: { ViseHandle } = {}

vise.on_unload(function(reason: string)
    if reason == "shutdown" then
        return -- not a script tick: natives are unavailable, and the game is closing anyway
    end
    for _, entity in spawned do
        pcall(vise.native.call, "ENTITY::DELETE_ENTITY", "h->", entity)
    end
    restore_world_state()
end)
```

| `reason` | When | Natives |
| :--- | :--- | :--- |
| `"reload"` | A new version of the file initialized and is taking over. | Yes |
| `"removed"` | The file left the scripts folder. | Yes |
| `"shutdown"` | The Luau plugin is stopping. | No (`unavailable`) |

- Register at any time, up to eight handlers per script; they run newest first, so a handler can rely on what earlier ones still hold.
- A handler cannot `WAIT`. An error in one handler is logged as `Luau unload failed` and the rest still run.
- An edit that fails to load runs no handlers at all: the running version keeps going untouched.
- A script still hears `vise.events` while its own handlers run. Once they are done it hears nothing more, so another script's cleanup cannot wake it up again.
- On `"reload"` the new version has already initialized and owns the storage file, so `vise.storage.set` / `remove` / `clear` return `false` inside the handler. Write values to `vise.storage` as they change if the next version should read them.

### Keeping State Across a Reload (`vise.hot`)

Saving a script starts the new version from scratch: counters reset, menus close, and the list of what it spawned is gone. `vise.hot` hands a copy of the old version's state to the new one, so an edit picks up where the game was:

```luau
local state = vise.hot.take() or {
    score = 0,
    spawned = {} :: { ViseHandle },
}
vise.hot.keep(function()
    return state
end)
```

On the first load `take()` returns `nil` and the script starts fresh. When an edit is saved, VISE calls the running version's `keep` function **before** the new version's top level runs, copies what it returns, and the new version's `take()` gets that copy.

- What is copied: `nil`, booleans, numbers, strings (any bytes, so entity handles too), buffers, and tables of them with any of those as keys. Tables and buffers shared between fields stay shared (a buffer used as a key still finds itself) and cycles stay cycles. Metatables are not copied. Functions, threads and userdata are refused.
- The whole copy is at most 4 MiB, 262,144 values and 64 tables deep. Anything else is logged as `Luau hot state not kept` with the reason and where it was (`cannot keep a function (at state.ui.on_click)`), and the new version starts with `nil`.
- `keep` runs once for every edit, including edits that then fail to load, so keep it free of side effects. Natives are unavailable inside it.
- `take()` works only during top-level init and returns the state once. `vise.hot.keep(nil)` stops handing state over.
- The old version's `vise.on_unload` handlers still run after the new version has loaded. Skip cleanup there for what the new version took over:

```luau
vise.on_unload(function(reason: string)
    if reason == "reload" then
        return -- the next version owns state.spawned now
    end
    for _, entity in state.spawned do
        pcall(vise.native.call, "ENTITY::DELETE_ENTITY", "h->", entity)
    end
end)
```

`vise.hot` only lives in memory: nothing is kept across a game restart. Use `vise.storage` for that.

---

## Seeing What Your Mod Is Doing (`debug_draw`)

[`scripts/lib/debug_draw.luau`](../scripts/lib/debug_draw.luau) draws lines, boxes, spheres, points and labels in the game world, and keeps a panel of live values in the top-left corner. Each is one line, so it is quick to add while you work on something and quick to take out again:

```luau
local Debug = require("debug_draw") -- at the top of the script, not inside a callback

vise.on_tick(function()
    Debug.sphere(drop_off, 3.0)                                 -- this frame only
    Debug.line(car, drop_off, { color = "yellow" })             -- a handle follows the entity
    Debug.box(gate, { 4, 1, 3 }, { heading = 90, seconds = 5 }) -- stays for 5 seconds
    Debug.text(suspect, "fleeing", { lift = 1.2 })
    Debug.watch("speed", speed)                                 -- a row in the values panel
    Debug.watch("target", target_pos)                           -- { x, y, z } reads as (x, y, z)
end)
```

| Function | Draws |
| :--- | :--- |
| `Debug.line(from, to, opts?)` | A line. Long lines are split into 2 m pieces, so a line that leaves the screen or passes the camera is drawn up to the edge. |
| `Debug.box(center, size, opts?)` | A wire box; `size` is one number (a cube) or `{ x, y, z }` in metres, `opts.heading` turns it in degrees. |
| `Debug.sphere(center, radius, opts?)` | Three wire circles. |
| `Debug.point(at, opts?)` | A three-axis cross, `opts.size` metres across (0.5). |
| `Debug.text(at, text, opts?)` | Words centred on a place, on a dark box. Over a handle it sits `opts.lift` metres up (1). |
| `Debug.watch(name, value)` / `Debug.unwatch(name)` | A panel row. Numbers, text, `true`/`false` and `{ x, y, z }` are shown as values; a row not updated for two seconds turns grey. The panel holds 32 rows: a new name when it is full replaces the row updated longest ago, so watching one name per entity cannot grow it without end. Names and values past 48 characters are cut. |
| `Debug.clear()` / `Debug.set_enabled(on)` / `Debug.enabled()` | Remove everything, or hide everything (for a hotkey) and drop what is queued meanwhile. |

A position is `{ x, y, z }`, `{ x = .., y = .., z = .. }`, or an entity handle. Options are `color` (`{ r, g, b, a }` from 0 to 1, or `"red"`, `"green"`, `"blue"`, `"yellow"`, `"white"`, `"cyan"`, `"magenta"`, `"orange"`), `seconds` (0, the default, is this frame only) and `thickness` in pixels (2).

How it works and what to know:

- Requiring it registers the library's own `vise.on_tick` and `vise.ui.on_hud` handlers. Each tick it turns what was queued since the last tick into screen lines with `GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD`, and the HUD draws them, so a shape appears one tick after you queue it.
- A shape with `seconds = 0` is drawn once. Code that runs with `vise.wait()` between frames should pass `seconds` or call it every tick.
- It projects at most 4096 points a tick. A one-frame shape over that is left out (its frame is over, so drawing it later would show an old place); a shape with `seconds` waits for the next tick. It keeps at most 2048 shapes at once. The panel shows how many shapes are waiting and how many were not drawn.
- It needs the VISE overlay. Without the game (offline tests) nothing is drawn in the world, while the values panel still works.
- A position that is NaN or infinite raises an error at the call. Other numbers (`thickness`, colour parts, `seconds`, sizes) that are not finite fall back to their defaults, and colour parts are clamped to `0..1`: a bad value never reaches the overlay, where one error would stop the library drawing until the script reloads.
- Everything is the script's own: it disappears when the script unloads or reloads.

---

## Testing Your Mod Without the Game

`vise-manage test <mod folder>` runs the mod's `tests/*.test.luau` files against a fake game, where natives answer with zeros unless a test fakes them and every call the mod makes can be checked:

```luau
local T = require("vise_test")

T.test("greets by name", function()
    vise.events.emit("greeter:hello", { name = "Lucia" })
    T.logged("hello Lucia")
end)
```

See [Testing a Luau Mod Offline](mod-testing.md) for the whole API and the ready-made GitHub check.

---

## Images on the Overlay

Inside `vise.ui.on_hud` / `vise.ui.on_menu` callbacks, `vise.ui.draw_image` loads a PNG, JPEG, BMP or GIF once, caches the texture, and draws it into the HUD foreground:

```luau
vise.ui.on_hud(function()
    vise.ui.draw_image("earnedit_icons/1.png", 24, 24, 32, 32, 1, 1, 1, 1)
end)
```

The path is relative to the runner's `scripts` directory and must stay inside it, so `"earnedit_icons/1.png"` means `<scripts>/earnedit_icons/1.png`. It returns `true` when drawn, `false` when the file, overlay, or texture is unavailable.

## Custom fonts

`vise.ui.load_font(path, size_px)` reads a `.ttf` or `.otf` under `scripts/` and returns a handle. `size_px` is from 6 to 128. Calling it again with the same file and size returns the same handle, including every HUD frame. It returns nil when the overlay is not bound, the path escapes `scripts`, or the extension is not a font.

The atlas rebuilds on the next frame. `push_font` stays false until that rebuild finishes, then widgets, `text`, and `draw_text` use the font. `pop_font` restores the previous one. A push left on the stack is popped when the callback returns or errors.

```luau
local title_font = vise.ui.load_font("fonts/Roboto.ttf", 28)

vise.ui.on_hud(function()
    local font = title_font or vise.ui.load_font("fonts/Roboto.ttf", 28)
    if not font then
        return
    end
    local label = "Achievement unlocked"
    local w, h = vise.ui.measure_text(label, font)
    vise.ui.draw_text(24, 24, label, 1, 1, 1, 1, font)
    if vise.ui.push_font(font) then
        vise.ui.text(label)
        vise.ui.pop_font()
    end
    vise.log(string.format("%dx%d", w, h))
end)
```

`measure_text` without a handle uses the font that is active after `push_font`. `draw_text` without a handle does the same.

## Sounds

`vise.audio.play(path)` plays a WAV or Ogg Opus file, relative to
`<scripts_dir>`, through Windows WinMM. It is asynchronous and callable from
`vise.on_tick` or a UI callback; a second call replaces the first. Keep sounds
short and mono for a small package.

```luau
vise.audio.play("earnedit_sounds/steam.wav")
```

The path is sandboxed like images; only `.wav` and `.opus` are accepted. It
returns `false` for a missing file, a path outside `scripts`, any other file
type, on Linux, or when Windows rejects the file.

The same call takes an Ogg Opus file:

```luau
vise.audio.play("earnedit_sounds/steam.opus")
```

An `.opus` file is far smaller than a WAV of the same sound: speech at
12 kbit/s is about a sixtieth of 48 kHz 16-bit PCM. It is decoded in full, with
the Opus decoder that ships with Windows 10 and 11, when `play` is called,
then played from memory, so nothing extra has to be installed (an N edition
of Windows needs its Media Feature Pack). Limits: one mono or stereo stream,
at most 4 MiB and three minutes. Decoding takes a millisecond or two per
second of sound on the calling thread; for a long sound from a tick, a WAV
avoids that.

### Sounds at a place in the world

`vise.audio.play` sounds the same wherever the player is. For a voice or a
noise that should come from someone, play it with `vise.audio.play_at`: it is
panned left or right from where the script's ears are, gets quieter and
duller with distance, and a little duller behind them. Several sounds play at
once (32 over every script), and `vise.audio.play` does not stop them.

Tell VISE where the ears are each tick, usually the camera, then start the
sound where the speaker is and move it with them:

```luau
local voice: number? = nil
local speaker = 0 -- a ped handle

vise.on_tick(function()
    local ok, x, y, z = pcall(vise.native.call, "CAMERA::GET_FINAL_RENDERED_CAM_COORD", "->v3")
    -- rotation order 2; the third number is the heading, in radians
    local ok_r, _, _, heading = pcall(vise.native.call, "CAMERA::GET_FINAL_RENDERED_CAM_ROT", "i32->v3", 2)
    if ok and ok_r then
        vise.audio.listener(x, y, z, heading)
    end
    if voice ~= nil and vise.audio.playing(voice) then
        local ok_p, px, py, pz = pcall(vise.native.call, "ENTITY::GET_ENTITY_COORDS", "h,b->v3", speaker, false)
        if ok_p then
            vise.audio.move(voice, px, py, pz + 0.6)
        end
    end
end)

-- later, when they speak: start it at the speaker's mouth
local function say(file: string)
    local ok_p, px, py, pz = pcall(vise.native.call, "ENTITY::GET_ENTITY_COORDS", "h,b->v3", speaker, false)
    if ok_p then
        voice = vise.audio.play_at(file, px, py, pz + 0.6, { near = 2, far = 30 })
    end
end
say("my_mod/voices/hello.opus")
```

The heading is in radians, as the game gives it (the camera rotation's z,
`ENTITY::GET_ENTITY_HEADING`): 0 faces +Y and pi/2 faces -X. Until a script has
called `listener`, its sounds play centred at their volume. Options: `near`
(metres at full volume, default 2), `far` (silent from here, default 40,
more than `near`) and `volume` (0 to 4, default 1). `play_at` returns the
sound's id, or `nil` when it cannot play: a missing or bad file, no sound
device, 32 sounds already playing, or Linux. `move`, `stop` and `playing`
take that id and work only on the script's own sounds; a script's sounds stop
when it unloads.

Playback is Windows' XAudio2 (`xaudio2_9.dll`, part of Windows 10 and 11),
loaded by name from System32 when the first sound starts; the sound goes to
the default output device. Files are read and, for `.opus`, decoded when
`play_at` is called, like `play`; a `.wav` may be up to 32 MiB (8- or 16-bit
or 32-bit float PCM, mono or stereo; stereo is heard as one voice).

| File | `play` returns `false` when |
|------|-----------------------------|
| `.wav` | Windows cannot play its format |
| `.opus` | it is not one complete, valid Ogg Opus stream, it is over the limits, or the system has no Opus decoder |

---

## 5. Custom Interaction Prompts

The game's own world prompt (the "**Y**  BUY GUMBALL ($1)" kind) can carry your own words, at a world position or on any entity (an object, vehicle or ped), with [`scripts/lib/prompt_helpers.luau`](../scripts/lib/prompt_helpers.luau). Every call goes inside `vise.on_tick`.

```luau
local Prompt = require("prompt_helpers")

local crate_id: number? = nil

vise.on_tick(function(_dt)
    if crate_id == nil then
        -- At a world position:
        crate_id = Prompt.at(120.5, -440.0, 14.2, "OPEN CRATE")
        -- Or on an entity (16-byte handle), 1 m above it; it moves with the entity:
        -- crate_id = Prompt.on(crate_entity, "OPEN CRATE", 0, 0, 1)
        return
    end
    if Prompt.pressed(crate_id) then      -- true once per press of the interact button
        Prompt.set_text(crate_id, "EMPTY") -- change the words any time ("" = just the button)
    end
end)
```

- `Prompt.at` / `Prompt.on` return the prompt's id, or `nil` and a reason. An id with a second result means the prompt was made but its words were not set: the words come from `VISE::_SET_INTERACTION_PROMPT_TEXT`, which VISE offers when the game's profile has `hooks.interaction_text` (`profiles/1.0.2.1.json` does). Text is UTF-8, at most 255 bytes, no control characters.
- Call `Prompt.pressed(id)` every tick for each prompt you want presses from.
- A prompt belongs to the game script VISE was ticking in when you made it and goes when that script ends (for example on a save load): check `Prompt.exists(id)` and make it again if it should stay.
- Remove prompts with `Prompt.remove(id)` or `Prompt.remove_all()` when disabling your feature. The helper also tries to remove remaining prompts on script reload and removal. Native calls are unavailable during shutdown.
- Underneath: `PLAYER::_REGISTER_STANDALONE_INTERACTION` (plain press definition `0x86466347`), `VISE::_SET_INTERACTION_PROMPT_TEXT`, `PLAYER::_GRANT_INTERACTION`, `PLAYER::_GET_HAS_INTERACTION_BEEN_COMPLETED`, `PLAYER::_UNREGISTER_STANDALONE_INTERACTION`. With an entity, the register native ignores x, y, z; a zero second vector puts the prompt on the entity, and with the first bool after it `true` that vector is an offset from the entity.

A runnable version is [`scripts/examples/interaction_prompt.luau`](../scripts/examples/interaction_prompt.luau).

---

## 6. Game Text Labels

Any of the game's text labels can show your own words: everywhere the game shows that label (prompts, menus, help text), it shows yours instead, until you clear it. A label is the joaat hash of its name (`vise.joaat("INTERACT_GREET")`).

```luau
local LABEL = vise.joaat("INTERACT_GREET") -- the lock-on prompt's "Greet"

local function words_buffer(text: string): buffer
    local b = buffer.create(#text + 1) -- zero-filled, so the last byte is the NUL
    buffer.writestring(b, 0, text)
    return b
end

-- Like every native, these only work inside a tick.
local started = false
vise.on_tick(function(_dt: number)
    if not started then
        started = true
        -- start clean, so a hot reload never leaves words behind
        vise.native.call("VISE::_CLEAR_TEXT_LABEL", "u32->b", LABEL)
    end
    if vise.input.just_pressed("NUMPAD4") then
        -- true when the label exists and now shows the words; setting again replaces them
        local shown = vise.native.call("VISE::_SET_TEXT_LABEL", "u32,buf->b", LABEL, words_buffer("Say hi"))
        vise.log("shown: " .. tostring(shown))
    elseif vise.input.just_pressed("NUMPAD5") then
        -- the game's own words again (true when the label had words set)
        local had = vise.native.call("VISE::_CLEAR_TEXT_LABEL", "u32->b", LABEL)
        vise.log("had words: " .. tostring(had))
    end
end)
```

- Words are UTF-8, 1 to 255 bytes, no control characters, in a buffer that ends with a NUL byte (the call gets no length). Anything else is refused with an error.
- Label overrides are shared across scripts. Clear your own labels when disabling the feature and in `vise.on_unload` for `"reload"` and `"removed"`. Native calls are unavailable at load and shutdown. Clear them once on your script's first tick too, in case an earlier run never got to unload.
- When the game reloads its text tables, VISE points the label at your words again within about a second. A label the game no longer has is dropped (clear then returns false).
- To show the game's own words in your mod, in the player's language, read a label with `VISE::_GET_TEXT_LABEL` (`"u32,buf,i32->i32"`: the label, an out buffer, its size). It writes the words with a NUL and returns their length in bytes; words a mod set on that label are left out, so you always get the game's. It returns 0 when the label is not loaded, is no plain text entry, or its words do not fit (at most 255 bytes); Pass a writable Luau buffer and a size from 1 to `buffer.len(out)`. For example, `local out = buffer.create(256); local n = vise.native.call("VISE::_GET_TEXT_LABEL", "u32,buf,i32->i32", LABEL, out, 256); local words = n > 0 and buffer.readstring(out, 0, n) or nil`.
- VISE keeps every set of words it is given for as long as the game runs (the game may still read one after it changes); the same words reuse one copy. By default, VISE stores up to 256 KiB of words and allows 256 active overrides across all scripts. Set returns false when a new override or new words would exceed either limit. The `[vise]` keys `text_label_max_overrides` and `text_label_store_kib` configure these limits.
- Offered when the game's profile has `hooks.text_labels` (`profiles/1.0.2.1.json` does). Calling it on a VISE without it raises an error, so wrap the call in `pcall` if your mod should run there too.

A runnable version is [`scripts/examples/text_label.luau`](../scripts/examples/text_label.luau).

---

## 7. The Game's List Menu

The game's own vertical list menu (the kind a fridge or a cupboard opens: **(A)** on the highlighted row, dots on the others, **BACK (B)** at the bottom right) can show your own rows and tell you which one the player picked, with [`scripts/lib/list_menu_helpers.luau`](../scripts/lib/list_menu_helpers.luau). Every call goes inside `vise.on_tick`.

```luau
local ListMenu = require("list_menu_helpers")

vise.on_tick(function(_dt)
    if vise.input.just_pressed("ADD") then
        -- Your own words, or a game text label (a joaat hash) shown with the game's words;
        -- a table with enabled = false makes a greyed row:
        ListMenu.open({ "Wave", { text = "Sit down", enabled = false }, vise.joaat("INTERACT_OPEN") })
    end
    local event, row = ListMenu.update() -- every tick, open or not
    if event == "picked" then
        vise.log("picked row " .. row) -- 1-based; the list has closed
    elseif event == "blocked" then
        vise.log("row " .. row .. " is greyed") -- A on a greyed row; the list stays open
    elseif event == "back" then
        vise.log("closed with B")
    end
end)
```

- `ListMenu.open(rows, options)` returns `true`, or `false` and a reason. Options: `highlight = n` starts on row `n`, `stay_open = true` reports a pick without closing the list (B still closes it), and `x, y, z` pin the list to a world position. At `0, 0, 0` (the default) it is a plain list in mid-screen; pinned, the list scrolls so the highlighted row sits on that point's place on screen, which can put rows off screen.
- Call `ListMenu.update()` once every tick, whether or not the list is open. While the list is open, gameplay input is off, and the module reads the list's buttons (`INPUT_GAME_MENU_UP` / `_DOWN` / `_ACCEPT` / `_CANCEL`): a press is a button down on this tick and up on the last, so a quick tap between two script ticks still counts, and a button already down when the list opens (the A that opened it) counts only once it is let go and pressed again. The game never closes the list by itself; the module closes it on a pick (unless `stay_open`) and on B. `ListMenu.close()` closes it any time, `ListMenu.is_open()` and `ListMenu.highlighted()` tell you where it stands.
- A row's text must come from one of the game's text labels. For a row of your own words, the module lends a label from `ListMenu.LABEL_POOL` your words with `VISE::_SET_TEXT_LABEL` (see [Game Text Labels](#6-game-text-labels)) while the list is open, one label per row, and gives it back when the list closes. While lent, a label shows your words everywhere the game shows it, so the pool holds labels the game rarely shows; give `ListMenu.LABEL_POOL` your own list of label names if one clashes with your mod, and don't set words on the pool's labels yourself. Rows of your own words need the profile's `hooks.text_labels` (`profiles/1.0.2.1.json` has it); game label rows work without it. Up to 12 rows; the game shows them in capitals, and about three at a time around the highlight (longer lists scroll). Keep row words fixed: VISE keeps every distinct set of words for as long as the game runs (256 KiB by default).
- Greyed rows: give a row as `{ text = words or label, enabled = false }`, or call `ListMenu.set_enabled(row, false)` while the list is open (`true` makes it white again); `ListMenu.is_enabled(row)` tells you which. The game draws a greyed row in grey (a grey **(A)** when highlighted, a grey dot when not), but the highlight still stops on it and A on it still reaches the script, so the module reports that A as `"blocked"` with the row and leaves the list open. The game's own read-back, `HUD::_GET_IS_UI_LIST_MENU_ITEM_ENABLED`, reads row `n` (0-based) at index `n + 2`; the module keeps its own record instead.
- No native reads the highlight back. The game moves it on each d-pad press and wraps at both ends, so the module follows the presses. Setting the highlight on the tick of a press moves it twice, so the module sets it again only when the buttons are quiet (about 15 ticks after a press, 5 after opening, 10 after a pick that keeps the list open), which also puts the game back in step if it ever missed a press.
- The game has one list: opening one replaces any list on screen, and the module can't see a list closed or replaced by something else (another script, a save load), so call `ListMenu.close()` when the reason for your list goes away. The game's idle camera (after about 30 s without input) hides the list until the player presses a button.
- The helper closes its open list and returns borrowed labels on script reload or removal. Use `ListMenu.close()` when disabling the feature while the script stays loaded, so gameplay input resumes immediately.
- Underneath: `TASK::_TASK_CLEAR_LIST_MENU_ITEMS`, then per row `HUD::_CREATE_LOCALIZED_TEXT(0, label, 0)` and `HUD::_INSERT_LIST_MENU_ITEM(text, true, enabled, true, -1)`, then `HUD::_SET_ENTITY_LIST_MENU_HIGHLIGHT(row - 1)` and `HUD::_OPEN_LIST_MENU_AT_COORDS(x, y, z, 0, 0)`; `HUD::_UPDATE_LIST_MENU_ITEM_STATE(enabled, row - 1)` greys a row of the open list or makes it white again; `PAD::IS_CONTROL_PRESSED(0, action)` for the buttons and `HUD::_CLOSE_LIST_MENU` to close.

A runnable version is [`scripts/examples/list_menu.luau`](../scripts/examples/list_menu.luau).

---

## Phone Text Messages

One of the game's text messages can be delivered to the phone: `VISE::_ADD_TEXT_MESSAGE` puts it at the end of the thread it belongs to. A message is named by its hash in the game's text message tables. A thread the player has no messages in yet is started with it: it shows up as a new conversation at the top of the Messages list, holding just that message.

```luau
local MESSAGE = 0xF26D2F0F -- a message of the "Lucia" thread on Jason's phone

-- Like every native, this only works inside a tick.
vise.on_tick(function(_dt: number)
    if vise.input.just_pressed("DECIMAL") then
        -- your own words for it, if you like (see Game Text Labels); in pcall,
        -- so the message still comes, with the game's words, on a VISE
        -- without text labels
        pcall(vise.native.call, "VISE::_SET_TEXT_LABEL", "u32,str->b", MESSAGE, "Meet me at the pier.")
        -- true when the thread now ends with the message
        local added = vise.native.call("VISE::_ADD_TEXT_MESSAGE", "u32->b", MESSAGE)
        vise.log("added: " .. tostring(added))
    end
end)
```

- The phone reads a thread when it is opened and the Messages list when the app is opened: a screen that is already open does not change. No notification or sound comes with the message.
- It returns `false`, and nothing the phone shows or the game saves has changed, when the hash is not one of the game's messages, when the thread already shows the message, when the thread's saved messages are not exactly the ones it shows, or when the phone's message lists and saved messages cannot be found for certain (no save is loaded, or the game has just loaded one and still holds the old ones). A thread the player has no messages in yet is refused too when it cannot be started for certain: it already has a place in the saved order of conversations, a saved message or a row on a phone, the phone's tables of threads are full, no other thread is there to copy the shape of the game's per-thread state from, or the game's tables do not say who takes part in the thread, none of them has a phone, one has a phone with no list of conversations yet, or two phones share one list. A start refused after some of its objects were made leaves them where the game does not look, and a phone's list of conversations that was given more room keeps it, with the same conversations.
- **Starting a thread** makes what the game's own save loader makes for it: the thread's message list and its per-thread state, each added to the phone's table of threads, the message in the thread's first saved slot and the thread first in the saved order. Last, the thread goes first in the list of conversations of each phone one of its people has (a thread between Jason and Lucia is on both phones), which is what the Messages app shows: the conversation is there the next time the app opens, no save has to be loaded. It shows the name and picture the game gives that thread's other side; its name is a text label too.
- **The message is delivered for good.** It is written into the game's saved messages as well (the phone reads the two together), so from the game's next save on, autosaves included, it is in that thread whenever the save is loaded, as a message that was read. No native takes it out again: keep a copy of your save while you try things out.
- What the game does when its story later sends a message that is already in the thread has not been tried. A message of a thread the story is done with is the careful choice.
- A message's words are a text label, so `VISE::_SET_TEXT_LABEL` can give it your own. For most messages the label is the message's own hash.
- After a fault in the game's code the native turns itself off until the game restarts; calls then raise an error. A fault while a message is being written can leave its saved slot written without the thread's list (the slot is written first), which a refusal never does.
- Offered when the game's profile has `hooks.text_messages` (`profiles/1.0.2.1.json` does). Calling it on a VISE without it raises an error, so wrap the call in `pcall` if your mod should run there too.

A runnable version is [`scripts/examples/text_message.luau`](../scripts/examples/text_message.luau).

## Dressing a Ped From an Outfit Collection

The game keeps clothes in outfit collections. `MISC::_REQUEST_OUTFIT_COLLECTION` makes an empty one, and natives such as `MISC::_COPY_PED_OUTFIT_TO_COLLECTION` fill it with what a ped wears. To put a collection on a ped, the game has to load its look first. Its own scripts do that through a script task a mod can't wait on, so `MISC::_GET_APPEARANCE_OF_OUTFIT_COLLECTION` only gives the empty default. `VISE::_LOAD_OUTFIT_COLLECTION` asks the game to load it. After that the game's natives finish the job: read the collection's request, wait until it has streamed in, apply it.

This example keeps a copy of the player's clothes on `F6` and puts it back on them on `F7`, for example after changing in a store. A copy of any other ped's outfit works the same way: pass that ped's handle to the copy.

```luau
local function player(): string
    return vise.native.call("PLAYER::PLAYER_PED_ID", "->h")
end

local function release(coll: number)
    vise.native.call("MISC::_RELEASE_OUTFIT_COLLECTION", "i32->", coll)
end

type Loading = { coll: number, req: string?, waited: number }

local GIVE_UP_S = 5 -- seconds a load may take before the copy is let go
local kept: number? = nil -- the copy: an outfit collection
local loading: Loading? = nil

-- One look at a load: true once the copy is on the player.
local function poll(l: Loading): boolean
    -- The request: 12 bytes, carried as a 16-byte "h" value.
    local req = l.req or vise.native.call("MISC::_GET_APPEARANCE_OF_OUTFIT_COLLECTION", "i32->h", l.coll)
    l.req = req
    if not vise.native.call("MISC::_HAS_OUTFIT_REQUEST_LOADED", "h->b", req) then
        return false
    end
    vise.native.call("INVENTORY::_APPLY_INVENTORY_ITEM_TO_PED", "h,h,b->b", player(), req, false)
    return true
end

-- A reload or removal drops these variables, so let the copy go with them.
vise.on_unload(function(reason: string)
    if reason == "shutdown" then
        return -- natives are unavailable, and the game is closing anyway
    end
    local coll = kept or (if loading then loading.coll else nil)
    if coll ~= nil then
        release(coll)
    end
end)

vise.on_tick(function(dt: number)
    if not vise.native.available() then
        return
    end
    if vise.input.just_pressed("F6") and kept == nil and loading == nil then
        local coll = vise.native.call("MISC::_REQUEST_OUTFIT_COLLECTION", "->i32")
        -- The collection is alive now: let it go if the copy fails, even by an error.
        local ok, copied = pcall(function(): boolean
            return vise.native.call("MISC::_COPY_PED_OUTFIT_TO_COLLECTION", "h,i32->b", player(), coll)
        end)
        if ok and copied then
            kept = coll
        else
            if not ok then
                vise.log("the copy failed: " .. tostring(copied))
            end
            release(coll)
        end
    end
    if vise.input.just_pressed("F7") and kept ~= nil and loading == nil then
        local ok, taken = pcall(vise.native.call, "VISE::_LOAD_OUTFIT_COLLECTION", "i32->b", kept)
        if ok and taken then
            loading = { coll = kept, waited = 0 }
        else
            -- no loader on this VISE, or the game refused the load: say so and
            -- let the copy go, so F6 can make a new one
            vise.log("the copy could not be loaded: " .. (if ok then "the game refused it" else tostring(taken)))
            release(kept)
        end
        kept = nil
    end

    local l = loading
    if l == nil then
        return
    end
    l.waited += dt
    -- An error in a tick handler turns the handler off for good, so the load is
    -- polled under pcall: on an error the copy is let go and the keys keep working.
    local ok, done = pcall(poll, l)
    if ok and not done and l.waited <= GIVE_UP_S then
        return -- still loading
    end
    if not ok then
        vise.log("the copy could not be put on: " .. tostring(done))
    elseif not done then
        vise.log("the copy did not load in time")
    end
    pcall(release, l.coll)
    loading = nil
end)
```

- It returns `true` when the game took the load, and `false` for a handle that is not a live collection with something in it.
- In game 1.0.2.1 the request was ready on the same tick and streamed in within one to four ticks. The example gives up after five seconds and releases the collection, so a load that never finishes doesn't block the keys.
- VISE turns a tick handler off for good when it raises, so the example polls under `pcall`: when a native call fails, it logs why, releases the collection and keeps listening for the keys.
- A collection you made stays alive until you release it, even when the script that made it reloads, so the example releases its copy in `vise.on_unload` as well.
- `INVENTORY::_APPLY_INVENTORY_ITEM_TO_PED` is the apply native's name in VISE's native map (other tools call it `APPLY_OUTFIT_REQUEST_TO_PED`). Its last argument was `false` in every test.
- Release a collection you made only after the ped is dressed: releasing it drops its request.
- A collection the game owns, such as the handle `PERSCHAR::_GET_HANDLE_OF_PERSCHAR_OUTFIT` gives for one of a story character's stored outfits, can be loaded and applied the same way. Don't release it.
- Tested in game 1.0.2.1: the player put on the full outfit of a ped nearby (cap, shirt, belt and all), copied from that ped, then their own clothes from a copy made beforehand, and an outfit stored in the character's record.
- After a fault in the game's code the native turns itself off until the game restarts; calls then raise an error.
- Offered when the game's profile has `hooks.outfit_collections` (`profiles/1.0.2.1.json` does). Calling it on a VISE without it raises an error, so wrap the call in `pcall` if your mod should run there too.

## Dressing a Ped in a Model's Outfit

An outfit collection only takes clothes the game has loaded: `MISC::_INSERT_OUTFIT_COLLECTION_ITEM` returns `false` for the others. The clothes of a ped model's outfits, such as a police model's uniform, are loaded while a ped of that model is near, and the game's own way to ask for them, `MISC::_REQUEST_OUTFIT_FROM_MODEL`, is a script task a mod can't wait on. `VISE::_REQUEST_MODEL_OUTFIT` asks the game to load one of a model's outfits and hands back the outfit request; once it has streamed in, the outfit's clothes go into a collection and onto a ped as in [Dressing a Ped From an Outfit Collection](#dressing-a-ped-from-an-outfit-collection).

This example puts a police uniform over the player's own clothes on `F8`. The clothes are the mod's own data: the item and variant hashes of the pieces it wants, here those of the street uniform of one police model.

```luau
local MODEL = "0x9A48388B0AD1E29F" -- vise-validate: model-hash (s_m_x_pg_policeambient_00)
local OUTFIT = 0xDC7E739B -- one of that model's outfits
-- The pieces, each as "0x<variant><item>", the form MISC::_INSERT_OUTFIT_COLLECTION_ITEM takes.
local PIECES = {
    "0x44E21C9003B49E0F", "0x1E2F08344EFA7DCE", "0x44E21C90B324B7E8", -- vise-validate: ignore
    "0x8B3A54BCB7591832", "0x44E21C909774A3AB", "0x44E21C9004E13C86", -- vise-validate: ignore
}
local NONE = string.rep("\0", 16) -- what a refused request comes back as
local GIVE_UP_S = 15

local function player(): string
    return vise.native.call("PLAYER::PLAYER_PED_ID", "->h")
end

type Step = "idle" | "streaming" | "loading"
local step: Step = "idle"
local outfit: string? = nil -- the model outfit request
local coll: number? = nil -- own clothes plus the uniform
local look: string? = nil -- the collection's request
local waited = 0

-- Releases everything this example holds.
local function let_go()
    if coll ~= nil then
        pcall(vise.native.call, "MISC::_RELEASE_OUTFIT_COLLECTION", "i32->", coll)
    end
    if outfit ~= nil then
        pcall(vise.native.call, "MISC::_RELEASE_OUTFIT_REQUEST", "h->", outfit)
    end
    coll, outfit, look, step = nil, nil, nil, "idle"
end

vise.on_unload(function(reason: string)
    if reason ~= "shutdown" then
        let_go()
    end
end)

-- The player's clothes with the uniform's pieces over them, loading. False when
-- a piece was refused or the load was not taken.
local function dress(): boolean
    local c = vise.native.call("MISC::_REQUEST_OUTFIT_COLLECTION", "->i32")
    coll = c
    vise.native.call("MISC::_COPY_PED_OUTFIT_TO_COLLECTION", "h,i32->b", player(), c)
    for _, piece in PIECES do
        if not vise.native.call("MISC::_INSERT_OUTFIT_COLLECTION_ITEM", "i32,u64->b", c, piece) then
            return false
        end
    end
    return vise.native.call("VISE::_LOAD_OUTFIT_COLLECTION", "i32->b", c)
end

local function tick(dt: number)
    if step == "idle" then
        if vise.input.just_pressed("F8") then
            local req = vise.native.call("VISE::_REQUEST_MODEL_OUTFIT", "u64,u32->h", MODEL, OUTFIT)
            if req == NONE then
                vise.log("the game refused the model's outfit")
                return
            end
            outfit, waited, step = req, 0, "streaming"
        end
        return
    end
    waited += dt
    if waited > GIVE_UP_S then
        vise.log("the uniform did not load in time")
        let_go()
    elseif step == "streaming" then
        if vise.native.call("MISC::_HAS_OUTFIT_REQUEST_LOADED", "h->b", outfit) then
            if dress() then
                step, waited = "loading", 0
            else
                vise.log("a piece of the uniform was refused")
                let_go()
            end
        end
    else
        look = look or vise.native.call("MISC::_GET_APPEARANCE_OF_OUTFIT_COLLECTION", "i32->h", coll)
        if vise.native.call("MISC::_HAS_OUTFIT_REQUEST_LOADED", "h->b", look) then
            vise.native.call("INVENTORY::_APPLY_INVENTORY_ITEM_TO_PED", "h,h,b->b", player(), look, false)
            let_go() -- the player is dressed: both requests can go
        end
    end
end

vise.on_tick(function(dt: number)
    if not vise.native.available() then
        return
    end
    -- An error in a tick handler turns the handler off for good, so the steps run under pcall.
    local ok, err = pcall(tick, dt)
    if not ok then
        vise.log("uniform: " .. tostring(err))
        pcall(let_go)
    end
end)
```

- It returns the request as a 16-byte `"h"` value, or 16 zero bytes when the model is not known, the outfit is not one of its own, or the game refused the request. Do not pass a refused request to any other native.
- The outfit is one of the model's own: `PED::_GET_EQUIPPED_OUTFIT_FOR_PED` gives it for a ped of that model. Outfit hashes are names many models share, each with its own clothes for it, so the model decides which clothes load. VISE checks the model's list of outfits first, as the game's own `MISC::_REQUEST_OUTFIT_FROM_MODEL` does.
- Release every request that was not refused with `MISC::_RELEASE_OUTFIT_REQUEST`: until then the game keeps that outfit's clothes in memory. A ped that is already dressed keeps its clothes when the request goes; keep the request while your mod may still put pieces of the outfit into a collection.
- VISE gives the game no callbacks for the request, the same as `MISC::_REQUEST_OUTFIT_PRELOAD` does for the game's preset outfits: poll `MISC::_HAS_OUTFIT_REQUEST_LOADED`.
- Tested in game 1.0.2.1 with no police officer anywhere near: a collection took two to four of the six pieces above before the request and all six once it had streamed in (0.3 to 0.5 s later); the player then wore the whole uniform, cap, sunglasses and belt included, and got their own clothes back from a copy made beforehand. A made-up outfit hash and an unknown model came back as 16 zero bytes.
- After a fault in the game's code the native turns itself off until the game restarts; calls then raise an error.
- Offered when the game's profile has `hooks.model_outfits` (`profiles/1.0.2.1.json` does). Calling it on a VISE without it raises an error, so wrap the call in `pcall` if your mod should run there too.

## Reading an Outfit Collection's Items

The game's natives add items to an outfit collection, remove them and filter them by tag, but none lists them: a script can copy a ped's look into a collection and still not know what is in it. `VISE::_GET_OUTFIT_COLLECTION_ITEM` reads one item of a collection by its index, in the form `MISC::_INSERT_OUTFIT_COLLECTION_ITEM` takes back.

This example logs what the player wears on `F7` and marks the items that carry the tag `skin`.

```luau
local NONE = "0x0000000000000000" -- past the last item

-- Every item of a collection, each as "0x<variant><item>".
local function items_of(c: number): { string }
    local out = {}
    for i = 0, 1023 do
        local item = vise.native.call("VISE::_GET_OUTFIT_COLLECTION_ITEM", "i32,i32->u64", c, i)
        if item == NONE then
            break
        end
        table.insert(out, item)
    end
    return out
end

-- True when the item carries the tag. No native lists an item's tags, so the
-- item gets a collection of its own and the tag filter says whether it took it out.
local function has_tag(item: string, tag: number): boolean
    local c = vise.native.call("MISC::_REQUEST_OUTFIT_COLLECTION", "->i32")
    local has = vise.native.call("MISC::_INSERT_OUTFIT_COLLECTION_ITEM", "i32,u64->b", c, item)
        and vise.native.call("MISC::_REMOVE_OUTFIT_COLLECTION_ITEMS_WITH_TAG", "i32,u32->b", c, tag)
    vise.native.call("MISC::_RELEASE_OUTFIT_COLLECTION", "i32->", c)
    return has
end

local SKIN = vise.joaat("skin")

vise.on_tick(function()
    if not vise.native.available() or not vise.input.just_pressed("F7") then
        return
    end
    local me = vise.native.call("PLAYER::PLAYER_PED_ID", "->h")
    local c = vise.native.call("MISC::_REQUEST_OUTFIT_COLLECTION", "->i32")
    vise.native.call("MISC::_COPY_PED_OUTFIT_TO_COLLECTION", "h,i32->b", me, c)
    for _, item in items_of(c) do
        vise.log(item .. (if has_tag(item, SKIN) then "  skin" else ""))
    end
    vise.native.call("MISC::_RELEASE_OUTFIT_COLLECTION", "i32->", c)
end)
```

- It returns `"0x0000000000000000"` past the last item, for a negative index, and for a handle that is not a live collection. Like every `u64` return this is a string, not `nil`, so compare with it.
- A copied look holds the ped's body as well as its clothes: head, skin, hair and teeth are items too. Put a copy with its body taken out on a ped and the ped loses its head. Tell the two apart by tag before you move items from one look to another.
- `MISC::_REMOVE_OUTFIT_COLLECTION_ITEMS_WITH_TAG` takes out one item per call and returns `false` once none is left: call it until then to take out every item with a tag.
- Tags seen on the protagonists' items in game 1.0.2.1 (`vise.joaat` of the name): body `head`, `heads`, `hair`, `hairstyles`, `eyes`, `skin`, `teeth`, `stubble`; clothes `tops`, `tshirts`, `bras`, `bikini`, `bottoms`, `shorts`, `skirts`, `shoes`, `footwear`, `accessories`, `necklaces`, `bracelets`, `watches`, `piercings`. One item often carries several. Some items carry none of these names.
- VISE reads the game's record of the collection while it holds the lock the game itself takes for these records, and only on the game's script thread. It never changes a collection.
- Tested in game 1.0.2.1: the 38 items of Lucia's own look, read in one tick; 12 of them carry a body tag and 10 a clothes tag.
- After a fault in the game's code the native releases the lock and turns itself off until the game restarts; calls then raise an error.
- Offered when the game's profile has `hooks.outfit_items` (`profiles/1.0.2.1.json` does). Calling it on a VISE without it raises an error, so wrap the call in `pcall` if your mod should run there too.

## Putting a Vehicle in the World

`VISE::_CREATE_VEHICLE` puts a vehicle of any model in the world. The game's own create native, `VEHICLE::_CREATE_VEHICLE_FROM_SETUP_ASYNC`, hands back a script task that a mod has no way to make or wait on, so VISE hands the same request to the game's vehicle create queue directly. The model has to be loaded first, and the vehicle appears a tick or two later.

This example puts a sedan six metres in front of the player on `F6`, facing their way:

```luau
local MODEL = "0xBF0A70C52349C98F" -- vise-validate: model-hash (a four-door sedan)
local GIVE_UP_S = 5 -- seconds the model may take to load
local KEEP_S = 3 -- seconds the model stays loaded after the game took the request

local order: { phase: string, waited: number }? = nil

local function release()
    vise.native.call("STREAMING::SET_MODEL_AS_NO_LONGER_NEEDED", "u64->", MODEL)
end

vise.on_tick(function(dt: number)
    if not vise.native.available() then
        return
    end
    if vise.input.just_pressed("F6") and order == nil then
        vise.native.call("STREAMING::REQUEST_MODEL", "u64->", MODEL)
        order = { phase = "load", waited = 0 }
    end
    local o = order
    if o == nil then
        return
    end
    o.waited += dt
    if o.phase == "made" then
        -- keep the model until the vehicle is surely there, then let it go
        if o.waited > KEEP_S then
            release()
            order = nil
        end
        return
    end
    if not vise.native.call("STREAMING::HAS_MODEL_LOADED", "u64->b", MODEL) then
        if o.waited > GIVE_UP_S then
            vise.log("the model did not load in time")
            release()
            order = nil
        end
        return
    end
    local me = vise.native.call("PLAYER::PLAYER_PED_ID", "->h")
    local x, y, z = vise.native.call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", me, true)
    local fx, fy = vise.native.call("ENTITY::GET_ENTITY_FORWARD_VECTOR", "h->v3", me)
    -- the heading is in radians: this one faces the player's way
    local ok, taken = pcall(vise.native.call, "VISE::_CREATE_VEHICLE", "u64,v3,f32->i32",
        MODEL, x + fx * 6, y + fy * 6, z + 0.5, math.atan2(-fx, fy))
    if ok and taken == 0 then
        return -- the queue is busy: ask again on the next tick
    end
    if ok and taken == 1 then
        order = { phase = "made", waited = 0 }
        return
    end
    vise.log("no vehicle: " .. (if ok then "the game refused the request" else tostring(taken)))
    release()
    order = nil
end)
```

- It returns `1` when the game took the request, `0` when its queue was busy (ask again on a later tick) and `-1` when it refused it, for example for a model that isn't a vehicle.
- It gives no handle. In game 1.0.2.1 the vehicle was there within a second, at the position asked for. To find it, look near that position for a vehicle of the model that wasn't there before: `ENTITY::_GET_ENTITIES_NEAR_POINT` (`"v3,f32,i32,i32->i32"`, type `2` for vehicles) into an item set, then `MISC::_GET_VEHICLE_FROM_INDEXED_ITEM` and `ENTITY::GET_ENTITY_MODEL` for each.
- The heading is in radians, like the game's own entity headings.
- Pick a spot clear of walls, steps and other vehicles: the vehicle goes where it is asked, whatever is there. Half a metre above the ground worked in every test.
- The model must be loaded (`STREAMING::REQUEST_MODEL`, then `STREAMING::HAS_MODEL_LOADED`) before the call. Release it with `STREAMING::SET_MODEL_AS_NO_LONGER_NEEDED` once the vehicle is there.
- After a fault in the game's code the native turns itself off until the game restarts; calls then raise an error.
- Offered when the game's profile has `hooks.vehicle_create` (`profiles/1.0.2.1.json` does). Calling it on a VISE without it raises an error, so wrap the call in `pcall` if your mod should run there too.

## Keeping a Vehicle's Pieces On

`VISE::_SET_ENTITY_CAN_BREAK` (`"h,b->i32"`) decides whether an entity's breakable pieces can break off. With `false`, a police car keeps its light bar in a crash. The game's own switches (`PHYSICS::SET_DISABLE_BREAKING`, `PHYSICS::SET_DISABLE_FRAG_DAMAGE`, `OBJECT::_SET_OBJECT_FRAG_BREAK_SCALE`) work on objects only, and `VEHICLE::SET_VEHICLE_CAN_BREAK` leaves out the parts fitted to a vehicle, which break by switches of their own.

```luau
local kept: string? = nil

vise.on_tick(function()
    if not vise.native.available() then
        return
    end
    local me = vise.native.call("PLAYER::PLAYER_PED_ID", "->h")
    if not vise.native.call("PED::IS_PED_IN_ANY_VEHICLE", "h,b->b", me, false) then
        kept = nil
        return
    end
    local car = vise.native.call("PED::GET_VEHICLE_PED_IS_USING", "h,b->h", me, false)
    if car ~= kept then
        kept = car
        local ok, set = pcall(vise.native.call, "VISE::_SET_ENTITY_CAN_BREAK", "h,b->i32", car, false)
        vise.log("pieces kept on: " .. tostring(ok and set))
    end
end)
```

- It returns how many breakable instances it set: the entity's own and one for each fitted part that has its own. `0` means the entity has none, or that an unusual break scale could not be remembered.
- It covers the pieces that break off, bumpers included. A break scale other than 1 is remembered for 64 instances; any further unusual piece is left as the game had it.
- A part fitted later is not covered. Call it again after a vehicle changes, or every second or so.
- `true` gives the entity and its parts back to the game.
- Registered only on build `1.0.2.1`, after the code it uses is checked byte for byte; else absent. After a fault in the game's code it turns itself off until the game restarts.

## Holding a Timecycle Variable

The game's timecycle gives every frame a set of values: the strength of the vignette, of the weather's colour grade, of bloom, fog, exposure and many more. Each frame it copies the weather's values into one array, then applies its timecycle modifiers on top (the scripts' `GRAPHICS::SET_TIMECYCLE_MODIFIER` among them). `VISE::_SET_TIMECYCLE_VAR_OVERRIDE` holds one of those values at your own: VISE writes it into the array each frame, after the game's modifiers, until you clear it.

A variable is named by the `vise.joaat` hash of its name, spelled as the game's timecycle files spell it (`postfx_vignette_intensity`, for example).

This example turns the picture black and white on `F7` (`postfx_desaturation` at 0), gives the colours back on the next press, and logs the value the game had:

```luau
local SATURATION = vise.joaat("postfx_desaturation")
local held = false

local function hold(on: boolean)
    local ok, result
    if on then
        ok, result = pcall(vise.native.call, "VISE::_SET_TIMECYCLE_VAR_OVERRIDE", "u32,f32->b",
            SATURATION, 0)
    else
        ok, result = pcall(vise.native.call, "VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE", "u32->b",
            SATURATION)
    end
    if not ok then
        vise.log("black and white: " .. tostring(result))
        return
    end
    held = on and result
end

vise.on_tick(function()
    if not vise.native.available() then
        return
    end
    if vise.input.just_pressed("F7") then
        local ok, game = pcall(vise.native.call, "VISE::_GET_TIMECYCLE_VAR", "u32->f32", SATURATION)
        if ok then
            vise.log(string.format("the game's saturation: %.2f", game))
        end
        hold(not held)
    end
end)

vise.on_unload(function(reason: string)
    if reason ~= "shutdown" and held then
        hold(false)
    end
end)
```

- `VISE::_SET_TIMECYCLE_VAR_OVERRIDE` (`"u32,f32->b"`) returns `true` when the variable exists and holds the value from the next frame on. Setting it again replaces the value. It returns `false` for a name the game doesn't have, and when 64 variables already have an override.
- `VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE` (`"u32->b"`) gives the variable back to the game from the next frame on; `true` when it had an override. Its override slot is free from the next frame on.
- `VISE::_GET_TIMECYCLE_VAR` (`"u32->f32"`) is the value the game gave the variable in the last frame, before any override (also just after a clear, while the frame still has the override), so a mod can scale the game's own value (half of it: set it to half of what this returns, each tick). It returns NaN for a name the game doesn't have.
- Much of the game's look comes from its own timecycle modifiers, not from the weather files. On 1.0.2.1 in normal play, for example, `postfx_vignette_intensity` is often already 0: the darker top and sides of the screen come from the `postfx_grad_*` screen gradient (its `*_col_mult` and `*_dynamic_mult` values), and a warm tint from `color_temperature_target` and `color_temperature_tint`. Read the values with `VISE::_GET_TIMECYCLE_VAR` before choosing which to hold.
- An override stays until a script clears it or the game exits, whichever script set it: clear your own, in `vise.on_unload` too.
- The variable names are the element names in the game's timecycle files (`common:/data/timecycle/*.xml`).
- VISE hooks the game function that applies the timecycle modifiers each frame and writes the overrides once it returns. With no override set, the hook writes nothing.
- After a fault while reading the game's name table the natives turn themselves off until the game restarts; calls then raise an error.
- Offered when the game's profile has `hooks.timecycle_vars` (`profiles/1.0.2.1.json` does). Calling them on a VISE without it raises an error, so wrap the calls in `pcall` if your mod should run there too.

## 8. Packaging a Luau Mod ZIP for Ignition / VISE

Package your mod so users or launchers (Ignition, CNF-Larp, `vise-manage.py`) can extract it directly into `<runner-bin-dir>/` without overwriting VISE core files or user configs.

### Recommended ZIP Layout

```text
PhotoModeDirector-1.0.0.zip
├── mods.json                             # Mod metadata manifest for launchers
├── README.md                             # Controls, install notes, and changelog
└── scripts/
    ├── photo_mode_director.luau          # Watched script (<= 262,144 bytes!)
    └── lib/                              # Optional: only custom helper modules you own
        └── my_photo_math.luau            # Do NOT overwrite VISE's bundled scripts/lib/*
```

### `mods.json` Metadata Manifest

Include a clean UTF-8 `mods.json` at the ZIP root so launchers can display author/version info, detect hotkeys, and uninstall cleanly:

```json
{
  "schema": "vise.mod_package.v1",
  "id": "photo-mode-director",
  "name": "Photo Mode Director",
  "version": "1.0.0",
  "author": "YourName",
  "description": "Time-of-day presets, freeze time, slow-motion, clean HUD toggle, and camera reset inside vise-menu.",
  "type": "luau",
  "target_build": "1.0.2.1",
  "vise_abi": "1.1",
  "files": [
    "scripts/photo_mode_director.luau"
  ],
  "requires_libs": [
    "menu_bridge"
  ],
  "hotkeys": {
    "Alt+G": "Cycle Time-of-Day preset",
    "Alt+T": "Toggle Freeze Time",
    "Alt+M": "Cycle Slow-Motion (1.00x / 0.50x / 0.25x / 0.10x)",
    "Alt+H": "Toggle Clean Hide HUD",
    "Alt+R": "Reset Camera & Restore All"
  }
}
```

### Pre-Release Checklist

Before shipping your mod ZIP:

1. **Static validation (0 errors, 0 warnings):**
   ```bash
   python scripts/validate-luau-scripts.py scripts/photo_mode_director.luau --strict --check
   ```
2. **Watcher size cap:** Confirm every `.luau` file is strictly `<= 262,144` bytes (`256 KiB`, default `VISE_LUAU_MAX_SOURCE_BYTES`).
3. **Offline runtime & VM memory budget smoke test:** Load your script (plus any `scripts/lib/` dependencies) in `vise-offline-demo.exe --watch ./scripts` and step a few ticks to confirm zero load errors and zero `Luau VM memory budget exceeded` rejections.
4. **Never bundle VISE binaries or user configs:** Do not ship `xinput1_4.dll`, `vise_core.dll`, `vise.ini`, or `plugins/vise-menu-settings.json` inside a mod ZIP.

---

## 9. GameUI Framework

[`scripts/lib/game_ui.luau`](../scripts/lib/game_ui.luau) puts the title's own hint box, HUD notices (tip, toast, banner, big banner, feed card, choice), interaction prompts, interaction groups, alert pages, list menu, pause/Settings rows, radio stations, text labels, minimap blips, and map points of interest behind one unified API, backed by the native `vise.gameui` bridge on `1.0.2.1`.

```luau
local GameUI = require("game_ui")

vise.on_tick(function(_dt)
    GameUI.update() -- prompts, list menu, and native-bridge objects
end)

GameUI.hint("CRATE", "Press A to open it.")

GameUI.ask({
    title = "CRATE",
    body = "What do you want to do?",
    options = { "Open", { text = "Locked", enabled = false }, "Leave" },
    on_select = function(index, label)
        GameUI.hint("CRATE", string.format("Picked %d: %s", index, tostring(label)))
    end,
})

GameUI.prompt_at(120.5, -440.0, 14.2, "OPEN CRATE", function(handle)
    handle:set_text("OPENED")
end)

-- A saved point of interest in a built-in category (shops, services,
-- activities, collectibles, custom).
local poi, poi_err = GameUI.map.poi("Crate", { x = 120.5, y = -440.0, z = 14.2 }, "activities")
if poi == nil then
    vise.log("map poi: " .. tostring(poi_err))
end
```

`GameUI.capabilities` reports each surface as `"luau"`, `"native"`, or `false`.
See [docs/game-ui-framework.md](game-ui-framework.md) and [docs/ui/README.md](ui/README.md) for the full API, provider contract, and surface status, [`scripts/examples/game_ui_tour.luau`](../scripts/examples/game_ui_tour.luau) for a compact F7 tour, and [`scripts/examples/game_ui_demo.luau`](../scripts/examples/game_ui_demo.luau) ([docs/game-ui-demo.md](game-ui-demo.md)) for the full capability demo.

---

## 10. Creating a Ped

`VISE::_CREATE_PED` asks the game to create one ped at a point. It is for the few people a mod needs to show, not for filling the map: spawn what the player can reach, and let the rest live in your own records.

```luau
local model = "0x..." -- a 64-bit model hash from ENTITY::GET_ENTITY_MODEL
local ok = vise.native.call("VISE::_CREATE_PED", "u64,v3,f32->i32",
                            model, x, y, z, heading)
-- 1 = the game accepted the request; 0 / an error = it did not
```

- The call does not block and does not return the ped. The game queues the spawn; poll `PED::GET_CLOSEST_PED` at the same point, then compare `ENTITY::GET_ENTITY_MODEL` with the model you asked for.
- `STREAMING::REQUEST_MODEL` is called for you. A model that is still loading arrives later, so keep polling for a few seconds.
- The ped is a normal ambient ped. Bind it to your own record, make it a mission entity if it must survive streaming, and `ENTITY::DELETE_ENTITY` it when the player leaves.
- The native is registered only on build `1.0.2.1`, where `PED::_CREATE_PED_OUTFIT` (`0x04BC8DC0`) and `STREAMING::REQUEST_MODEL` (`0x04461060`) are verified. On another build it is absent; check `vise.native.resolve("VISE::_CREATE_PED")`.

A small loop that keeps three people alive near the player:

```luau
vise.on_tick(function(dt)
    spawn_acc = spawn_acc + dt
    if spawn_acc < 2.0 then return end
    spawn_acc = 0.0
    local px, py, pz = player_pos()
    -- drop peds farther than 200 m
    for handle, rec in pairs(live) do
        local x, y, z = entity_coords(handle)
        if x and (x - px) ^ 2 + (y - py) ^ 2 + (z - pz) ^ 2 > 200 ^ 2 then
            vise.native.call("ENTITY::DELETE_ENTITY", "buf->", handle_buffer(handle))
            live[handle] = nil
        end
    end
    -- ask for one more, behind the player
    local h = player_heading()
    local x, y = px + math.sin(h) * 30.0, py - math.cos(h) * 30.0
    vise.native.call("VISE::_CREATE_PED", "u64,v3,f32->i32", model, x, y, pz, h)
end)
```

Living World does exactly this: the records and the simulation cover the whole city, and only the three nemeses nearest the player are peds. When the player leaves, the ped is deleted and the record keeps its last position. That is enough for a world that feels alive without simulating a hundred actors at once.

### Creating an Object

`VISE::_CREATE_OBJECT` asks the game to spawn one prop/object at a world position through `OBJECT::CREATE_OBJECT_NO_OFFSET` with the active script's object task token and a pinned async task holder:

```luau
local model = vise.mm3_64("prop_barrel_02a")
-- 4-cell canonical signature (dynamic = true for physics prop, false for static):
local ok = vise.native.call("VISE::_CREATE_OBJECT", "u64,v3,b->i32",
                            model, x, y, z, true)
-- Or 3-cell shorthand (defaults dynamic = true):
-- local ok = vise.native.call("VISE::_CREATE_OBJECT", "u64,v3->i32", model, x, y, z)
-- 1 = the game accepted the request; 0 / an error = it did not
```

- The call does not block and does not return the object handle. `STREAMING::REQUEST_MODEL` is called for you; a model that is still loading arrives asynchronously.
- Coordinates must satisfy `|x| < 32768`, `|y| < 32768`, and `|z| < 2700`; out-of-range coordinates return `0`.
- Offered only on build `1.0.2.1`, where `OBJECT::CREATE_OBJECT_NO_OFFSET` (`0x04C129C0`), `STREAMING::REQUEST_MODEL` (`0x04461060`), and the task pin helpers are verified. On another build it is absent; check `vise.native.resolve("VISE::_CREATE_OBJECT")`.

### Giving a Ped an Item

`VISE::_GIVE_ITEM_TO_PED` gives one inventory item, such as a weapon, to any ped: the player or one a script created. It goes through `WEAPON::_GIVE_WEAPON_TO_PED_WITH_OPTIONS` (the title's own give-item task) with the active script's vehicle task token and a pinned async task holder, which a script cannot supply itself:

```luau
local PISTOL = 0x5875B5DC -- the Klose K17 (vise-menu's weapon catalog)
local ok = vise.native.call("VISE::_GIVE_ITEM_TO_PED", "h,u32,i32->i32", ped, PISTOL, 1)
-- 1 = the game took the request; 0 / an error = it did not

-- Optional fit (cell 4): 0 equip only if that carry slot has room, 1 swap and drop
-- the replaced item, 2 swap and remove it (the default), 3 store without equipping.
-- vise.native.call("VISE::_GIVE_ITEM_TO_PED", "h,u32,i32,i32->i32", ped, PISTOL, 1, 3)
```

- The call does not block. The game gives the item a few frames later: read it back on a later tick with `WEAPON::HAS_PED_GOT_WEAPON`, not in the tick of the call. `WEAPON::GET_BEST_PED_WEAPON` can still return 0 for an item given this way, even when the ped owns it and draws it in combat.
- `count` is 1 to 65535; an item hash of 0, a count out of range or a fit above 3 is an invalid argument.
- Offered only on build `1.0.2.1`, where the task pin helpers are verified. On another build it is absent; check `vise.native.resolve("VISE::_GIVE_ITEM_TO_PED")`.

---

## Subtitles, wardrobe, and story-flow inspection

These built-ins are registered on build `1.0.2.1`. Call them with `vise.native.call` on a script tick. Resolve first when the host might be offline.

Bottom-center subtitles go through the game's `SubtitleData` renderer. The built-in and the `vise.subtitle` helper take the same text and duration:

```luau
local handle = vise.native.call("VISE::_SHOW_SUBTITLE", "buf,i32->u32", text, duration_ms)
local cleared = vise.native.call("VISE::_CLEAR_SUBTITLE", "u32->b", handle)

-- vise.subtitle.show(text: string, duration_ms: number?) -> (number?, string?)
-- vise.subtitle.clear(handle: number?) -> (boolean?, string?)
local handle2, show_err = vise.subtitle.show(text, duration_ms)
local cleared2, clear_err = vise.subtitle.clear(handle2)
```

`duration_ms <= 0` (or omitted on `vise.subtitle.show`) becomes 4000 ms and values above 30000 ms clamp to 30000. Text is printable UTF-8, at most 512 bytes. Both calls require a script tick. `vise.subtitle.show` returns the handle, or `0` when the text was refused. `vise.subtitle.clear` with an omitted handle, `nil`, or `0` clears the latest handle this script showed. Handle `0` on `_CLEAR_SUBTITLE` clears the last handle VISE tracked. C++ plugins use `vise::subtitle::show` / `vise::subtitle::clear`.

Wardrobe clothing is the protagonist's `CInventory::Ext4` container. Grants persist with the save. Pass ped `0` for the local protagonist. A 16-byte ped handle is two cells (`ped_lo`, `ped_hi`) before the other arguments on the built-in. The helper also accepts a `u32`, a hex string, or a 16-byte handle.

```luau
local n = vise.native.call("VISE::_WARDROBE_ITEM_COUNT", "u32->u32", 0)
local hash = vise.native.call("VISE::_WARDROBE_GET_ITEM", "u32,u32->u32", 0, 0)
local owned = vise.native.call("VISE::_WARDROBE_HAS_ITEM", "u32,u32->b", 0, item_hash)
local added = vise.native.call("VISE::_WARDROBE_ADD_ITEM", "u32,u32,u32->b", 0, item_hash, 0)

-- vise.wardrobe.count(ped: (number | string)?) -> (number?, string?)
-- vise.wardrobe.get(ped_or_index: number | string, index: number?) -> (number?, string?)
-- vise.wardrobe.has(item_hash: number, ped: (number | string)?) -> (boolean?, string?)
-- vise.wardrobe.add(item_hash: number, slot_hash: number?, ped: (number | string)?) -> (boolean?, string?)
local n2, count_err = vise.wardrobe.count()
local hash2, get_err = vise.wardrobe.get(0)
local owned2, has_err = vise.wardrobe.has(item_hash)
local added2, add_err = vise.wardrobe.add(item_hash, 0, 0)
```

`vise.wardrobe.count` with no ped, or ped `0`, reads the local inventory. `vise.wardrobe.get` with one argument reads the local inventory at a 0-based index; two arguments read `ped` at `index`. `slot_hash` `0` means `0xA1212100` (`SLOTID_NONE`); pass `0` explicitly to name a ped without a slot. At most 6 new grants run per tick. Every wardrobe call requires a script tick. C++ plugins use `vise::wardrobe::item_count` / `get_item` / `has_item` / `add_item`.

Mod-defined clothing on `1.0.2.1` (see [native-wardrobe-store.md](native-wardrobe-store.md)): register a new item hash as a copy of an existing item, list it in the store's item sets, then grant it. See [re-deep/inventory-weapons-combat-1.0.2.1.md](re-deep/inventory-weapons-combat-1.0.2.1.md) section 5.3.1 for return codes.

```luau
local ready = vise.native.call("0x5649534549494144", "u64,u64->i32", item_hash, template_hash) -- _ITEM_INFO_ADD, 1 = ready
local nodes = vise.native.call("0x564953455341444C", "u64,u64->i32", item_hash, template_hash) -- _ITEM_SET_ADD_LIKE
local sections = vise.native.call("0x5649534553414453", "u64,u64,u64,u64->i32",
    parent_key, new_key, template_key, item_hash) -- _ITEM_SET_ADD_SECTION
local slot = vise.native.call("0x5649534557534C54", "u64->u32", template_hash) -- _WARDROBE_SLOT_OF
local granted = vise.native.call("0x5649534557475254", "u64,u64,u64->i32", item_hash, slot, 1) -- _WARDROBE_GRANT
```

`_ITEM_SET_ADD_LIKE` and `_ITEM_SET_ADD_SECTION` return `-1` until the item set database is loaded; both are safe to call again (nodes and sections already there are skipped).

Active story nodes (see [story-flow.md](story-flow.md)). The `vise.story.flow_*` helpers wrap the same built-ins and require a script tick. A failure returns `nil` or `false` plus a reason string.

```luau
local running = vise.native.call("VISE::_FLOW_IS_RUNNING", "->b")
local count = vise.native.call("VISE::_FLOW_ACTIVE_COUNT", "->u32")
local node = vise.native.call("VISE::_FLOW_ACTIVE_NODE", "u32->u32", 0)
vise.native.call("VISE::_FLOW_REFRESH", "->b")
local passed = vise.native.call("VISE::_FLOW_PASS_NODE", "u32,i32->b", node, 0)

-- vise.story.flow_status() -> (ViseStoryFlowStatus?, number?, string?)
-- vise.story.flow_is_running() -> (boolean?, string?)
-- vise.story.flow_active_count() -> (number?, string?)
-- vise.story.flow_active_node(index: number) -> (number?, string?)
-- vise.story.flow_refresh() -> (boolean?, string?)
-- vise.story.flow_pass_node(node_hash: number, result_code: number?) -> (boolean?, string?)
local status, status_node, status_err = vise.story.flow_status()
local running2, run_err = vise.story.flow_is_running()
local count2, count_err = vise.story.flow_active_count()
local node2, node_err = vise.story.flow_active_node(0)
local refreshed, refresh_err = vise.story.flow_refresh()
local passed2, pass_err = vise.story.flow_pass_node(node2, 0)
```

`flow_active_node` takes a 0-based index and returns `0` when the index is past the end. `flow_pass_node` / `_FLOW_PASS_NODE` queues result code `0..4` (`0` = completed, the default when the code is omitted) for an active waiting content node. `flow_status` returns the latest request's state and node.

## Money

1.0.2.1 has no `MONEY::` natives. `VISE::_ADD_CASH` adds to one of the player's money buckets, or takes from it, and returns the new balance:

```luau
local WALLET = 0x96F2DE61 -- PATHSET_PLAYER_CURRENCY
local BANK = 0x545AA73A   -- PATHSET_PLAYER_CURRENCY_BANK
local STASH = 0xA1768710  -- PATHSET_PLAYER_CURRENCY_STASH

local paid = false

vise.on_tick(function()
    if paid then return end
    local balance = vise.native.call("VISE::_ADD_CASH", "u32,i64->i64", WALLET, 250)
    if balance >= 0 then
        paid = true
        vise.log("wallet: $" .. balance)
    end
end)
```

- `delta` may be negative; a balance never goes below 0 or above 999,999,999. A `delta` of 0 only reads the balance.
- Reading or taking from an empty bucket returns 0. The native returns -1 if it cannot complete the operation, such as when the player's inventory is still loading.
- The money on the HUD, the map and the wheel menu is the HUD script's own copy of the wallet and bank totals. After a booking VISE puts the new totals there too, when the display still shows the totals from before it; otherwise the display catches up at the game's next own booking or save load.
- Registered only on build `1.0.2.1`, after the inventory code it calls is checked byte for byte; else absent. Check `vise.native.resolve("VISE::_ADD_CASH")`.

`VISE::_GET_BANK_BALANCE` reads the combined BuckMe bank balance from the
local player's inventory on verified build `1.0.2.1`. The two inventory
buckets contribute to this display total. Use `_ADD_CASH` with the bank
pathset and a zero delta to read the spendable stack when validating a debit.

```lua
local total = vise.native.call("VISE::_GET_BANK_BALANCE", "u32->i64", 0)
```

The last argument is zero for a read or nonzero to also refresh the HUD and its
script state when available. The read returns `-1` when the inventory cannot
be read. `VISE::_LX_BANK` accepts the same signature and remains available to
existing Leonida Exchange scripts.

## Data in the Player's Saves

`vise.storage` keeps one file for every playthrough. Data that belongs to one playthrough, such as a career's totals, goes into the player's story saves instead: `vise.gameui.save_get` and `save_set` keep up to 4096 bytes under a name of your own in every story save the player makes, and give them back when that save loads.

```luau
local NAME = "My Mod Stats" -- your own name, 1 to 64 printable ASCII characters
local seen = -1
local stats = { trips = 0 }

local function encode(t) return tostring(t.trips) end
local function decode(s) return { trips = tonumber(s) or 0 } end

vise.on_tick(function()
    local gen, payload = vise.gameui.save_get(NAME)
    if type(gen) ~= "number" then return end -- false, reason: not available
    if gen ~= seen then
        -- a story save was loaded (or this is the first look): take its data
        seen = gen
        stats = if payload ~= nil then decode(payload) else { trips = 0 }
    end
end)

local function add_trip()
    stats.trips += 1
    -- false, "not_found" when a load came between: the loaded data wins
    vise.gameui.save_set(NAME, seen, encode(stats))
end
```

- The generation starts at 0 and goes up each time the player loads a story save. `save_set` takes effect only while the generation you pass is current, so data from before a load never overwrites the loaded save's.
- The payload you set goes into every story save the player makes from then on, autosaves included. A loaded save without your name gives nil, and the next save then holds none of it either until you set it.
- The game loads the first save before scripts start. A name first asked for after a load is read then, at its first `save_get` (or `save_set`), from the save that load came from (a short file read on the script thread). Whether a name is read stays the same for the whole generation. When that read fails, `save_get` returns `generation, nil, "not_read"` (the nil does not mean the save has none) and `save_set` answers `false, "not_found"` until the next load. While the game reads a story save `save_set` answers `false, "not_found"` too, and a name first asked for then is `"not_read"` for that load.
- Call `save_set` from a tick: it raises while the script loads (top-level code and module initializers), so a reload that is rejected cannot change a save.
- A blob VISE cannot read at a load (a read error, not a save without it) leaves your name unknown for that load: the save keeps that blob untouched. A blob write that fails leaves the save with the blob it had; the game's own save goes on, and VISE logs a warning.
- At most 16 names, 4096 bytes each. The game ignores and keeps blobs it does not know. Windows only; elsewhere both answer `false, "game ui bridge unavailable"` or `"unavailable"`.
