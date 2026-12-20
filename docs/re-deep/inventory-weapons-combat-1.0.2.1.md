<!-- SPDX-License-Identifier: MIT -->
# GTA VI 1.0.2.1 Deep Static Reverse Engineering: Inventory, Weapon Slot Limits, Money/Wallet & Combat Flags

**Target Binary:** `game_scarlett_master.exe` (Xbox Series / Scarlett, Build `1.0.2.1`)  
**PE64 Metadata:** `ImageBase = 0x140000000`, `SizeOfImage = 0x0B06D000`, `TimeDateStamp = 0x6AF783D4`, `SHA-256 = e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993`  
**Companion Machine Data:** [`inventory-weapons-combat-1.0.2.1.json`](./inventory-weapons-combat-1.0.2.1.json)  
**License:** MIT

---

## Executive Summary

Every claim below is backed by direct x64 disassembly, `.rdata` constant reads, and `.data`/`.pdata` cross-references in `game_scarlett_master.exe`. Uncracked 32-bit hashes are explicitly tagged `BINARY_HASH_ONLY`.

1. **Exact Default Weapon Carry Limits (`CWeaponInventory+0x230..+0x250`, initialized from `.rdata:0x0616ED20` by `0x00CDFDB0`):**
   - Protagonist (`0xC0xxxxxx`) and mission (`0xD0xxxxxx`) inventories enforce **2 Longarms** (carry class `3`), **2 Shortarms/Sidearms** (carry class `2`), and **1 non-exempt Class-1 weapon** (carry class `1`).
   - `INVENTORY::_SET_LONGARM_CARRY_LIMIT` (`0x04A90490` -> `0x01AAC8D0`) and internal `SetShortarmCarryLimit` (`0x01AACA00`) hard-clamp at **`50` (`0x32`)**.
   - **Why dumping 68 weapons in one tick overflows/freezes/crashes:** It breaches carry limits (triggering `OnNoWeaponSpace` `0x05D192E0` world drops/remove transactions), exhausts fixed-size `fwPool`s (weapon tx pool `0x07ED1608` stride `0x180`, weapon item pool `0x07ED5618` stride `0xB0`, `CObject` pool `0x0ABBE2E8` stride `0x110`), floods the async transaction queue (`0x00DAAE00`) + 18-point ped attach table + streaming queue, and risks stack pressure in `WEAPON::_GET_CARRIED_WEAPONS` (`0x04AB3AA9`, which uses `_alloca` sized by `[CInventory+0x3B4] * 40`).
2. **Inventory Natives Audit (`96/97` LIVE, `1` STUBBED):**
   - Only `INVENTORY::_APPLY_INVENTORY_UPDATES` (`0x1CBAF3CD83359F0E` @ `0x03E82AB0`) is stubbed (empty lock/unlock).
   - High-level mutation natives (`_INVENTORY_ADD_ITEM_BY_GUID`, `_INVENTORY_SPEND_ITEM`, `_INVENTORY_UNEQUIP_ITEM`, etc.) validate script-VM GC-managed object headers (`cmp qword ptr [rcx+0x10], typeHash`) and cannot accept raw C++ pointers. Plain-arg `INVENTORY::` query/equip/remove natives and `WEAPON::` natives are safe for native C++ trainers.
3. **Money / Wallet / Bank / Stash (`MONEY::` Namespace Removed):**
   - **`MONEY::` has `0` natives** in `1.0.2.1` and zero legacy GTA V / RDR2 `MONEY::` hashes exist in the binary.
   - All player currency is stored as `InventoryItem` entries with `itemHash = 0x7C407083` (`CURRENCY_CASH`, `int64_t` quantity at `InventoryItem+0x18`) across five `PATHSET_*` buckets: **`0x96F2DE61`** (`PATHSET_PLAYER_CURRENCY` — wallet), **`0x545AA73A`** (`PATHSET_PLAYER_CURRENCY_BANK`), **`0xA1768710`** (`PATHSET_PLAYER_CURRENCY_STASH`), plus two secondary `BINARY_HASH_ONLY` buckets (`0x3CC9BCDC`, `0x060676CB`).
   - `PED::GET_PED_MONEY` / `SET_PED_MONEY` touch ONLY NPC drop-cash (`uint16_t` at `CPedECS_C20+0x54`), and `ENTITY::_GET_LEFTOVER_LOOT_CASH_AMOUNT` / `_SET_LOOT_CASH_AMOUNT` touch ONLY `GlobalECS_G22+0x1F0`.
4. **Combat Toggles, Hidden Cheat Bitfield & Critical ABI/Direction Warnings:**
   - Legacy `MISC::SET_*_THIS_FRAME`, `WEAPON::REMOVE_ALL_PED_WEAPONS`, and `PLAYER::SET_PLAYER_*_DAMAGE_MODIFIER` natives are **removed** from `1.0.2.1`.
   - **All 4 classic player cheats are STILL LIVE in the engine** inside a 4-bit active-low `sysObfuscated<u8>` pair at `CPlayerInfo+0x108` (per-frame) and **`CPlayerInfo+0x10A` (persistent)**:
     - Bit 0 (`0x01`): **`CHEAT_EXPLOSIVE_AMMO`** — exposed by **`PLAYER::_SET_EXPLOSIVE_AMMO_CHEAT`** (`0xFC2FB742A0E6A6F3` @ `0x03E90510`), persistent!
     - Bit 1 (`0x02`): **`CHEAT_FIRE_AMMO`** — exposed by **`PLAYER::_SET_FORCE_PLAYER_CHEAT_FLAG`** (`0x080FFE81EDA3499E` @ `0x03E905E0`), persistent!
     - Bit 2 (`0x04`): **`CHEAT_EXPLOSIVE_MELEE`** — no script native; LIVE in engine (`0x0251C733`, `0x0379D150`)!
     - Bit 3 (`0x08`): **`CHEAT_SUPER_JUMP`** — no script native; LIVE in engine (14 callers via `0x00845A20`)!
   - **CRITICAL ABI BREAK:** `WEAPON::SET_AMMO_IN_CLIP` (`0x29A34B68232D56CB` @ `0x04A8E1C0`) takes **`(Ped[16B], Guid* weaponGuid, int ammo)`** — passing a `uint32_t` weapon hash dereferences it as a pointer and crashes!
   - **CRITICAL DIRECTION TRAP:** `PED::_SET_TOTAL_PED_DAMAGE_MODIFIER` (`CPedDamageModifier+0x20`) scales **INCOMING damage taken by the ped**, NOT outgoing damage! For true **One-Hit Kill**, use **`PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE(playerPed, 0..18, mult)`** (`+0xE0 + type*12`), `PED::_SET_DAMAGE_MODIFIER_FOR_WEAPON`, or `PED::_SET_DAMAGE_MODIFIER_FOR_WEAPON_GROUP`.

---

## 1. Native Namespace Audit (`profiles/natives.1.0.2.1.json`)

| Namespace | Native Count in `1.0.2.1` | Notes |
|---|---:|---|
| `INVENTORY` | 97 | 96 LIVE, 1 STUBBED (`_APPLY_INVENTORY_UPDATES`) |
| `MONEY` | **0** | Namespace completely removed; currency migrated to `INVENTORY::` + `PATHSET_PLAYER_CURRENCY*` |
| `WEAPON` | 169 | All Ped args are 16-byte handles; `SET_AMMO_IN_CLIP` takes `Guid*` |
| `PLAYER` | 460 | Player args are 1-byte `uint8_t playerIdx`; houses `_SET_EXPLOSIVE_AMMO_CHEAT` & `_SET_FORCE_PLAYER_CHEAT_FLAG` |
| `MISC` | 867 | All `SET_*_THIS_FRAME` combat/jump cheats removed |
| `PED` | 878 | Houses outgoing/incoming `CPedDamageModifier` natives & `CPedCombatComponent` flags |
| `ITEMDATABASE` | 85 | Catalog/item metadata queries |

---

## 2. Inventory Architecture & Exact Weapon Slot Limits

### 2.1 ECS Anchor & `CInventoryManager`

- **ECS Component:** `CPedECS_C26` (index `0x26`, component getter `0x004DD490`).
- **Entity ID -> `CInventory*`:** `0x004DD470(uint32_t ecsId)` fetches `CPedECS_C26` and returns `*(CInventory**)(comp + 0x18)`.
- **Local Player Inventory (`0x02EDE700`):** Reads `g_LocalPlayerPed` at `0x0AB56E38`, reads `entity->+0x9C` (ECS ID), and tail-jumps to `0x004DD470`.
- **`CInventoryManager` Singleton (`0x0A922BD8`, size `0x7C80`, init `0x02EDDC70`):**
  - Lookup by `inventoryId`: `0x00B44D50` probes a SIMD Swiss-table hash map at `+0x77C8` / `+0x77D0` guarded by lock at `+0x7800`.

### 2.2 Inventory ID Prefix Domains

Disassembly of `0x04FD5F10`, `0x04FD5F50`, `0x00B7CB40`, `0x00B7CBA0`, and `0x02EDE792` proves four 8-bit prefix domains (`id & 0xFF000000`):

| Prefix | Domain | Carry Limits Enforced (`0x04FD5F10`) | Proof RVAs & Notes |
|---|---|---:|---|
| `0xC0000000` | Character / Protagonist | **Yes** | `0xC0000002` (Lucia), `0xC0000003` (Jason), `0xC0000001` (special); `0x04FD5F10`, `0x04FD5F50`, `0x020A0CE0` |
| `0xD0000000` | Mission / Restricted | **Yes** | `_INVENTORY_IS_RESTRICTED_INVENTORY_ID` (`0x00B7CB40`); currency reads restricted to wallet (`0x96F2DE61`) |
| `0xB0000000` | Persistent Storage / Camp | No | `0x00B7CBA0` |
| `0xA3000000` | World Object | No | `0x02EDE792`, `0x020A0D90` |

### 2.3 `CInventory` & Embedded `CWeaponInventory` Layout

`CInventory` (`ctor 0x00CDF980`, `vtable 0x06393B60`, `dtor 0x010C2800`) embeds `CWeaponInventory` (`ctor 0x00CDFBB0`, `vtable 0x06396D00`) at `+0x190`:

| `CInventory` Offset | `CWeaponInv` Offset | Type | Field / Proof |
|---|---|---|---|
| `+0x08` | — | `int32_t` | `inventory_id` (init `-1`) |
| `+0x0C` | — | `uint32_t` | Default slot sentinel `0xA1212100` (`SLOTID_NONE`) |
| `+0x10` | — | `CInventoryData*` | Allocated from `0x07ED55F0` (stride `0xD8`); item lookup `0x05416470` / `0x00C59A70`, async tx queue `0x00DAAE00` |
| `+0x70..+0xD7` | — | `CInventoryItem*[13]` | 13 root containers (`0..12`, bounds-checked `cmp edi, 0xC; jg` in `0x03EABA6E`). Char root index byte at `0x098F78B4`; weapon root index byte at `0x08EFED94` |
| `+0xE8..+0x107` | — | `void*[4]` | Sub-handler pointers: `+0x138`, `+0x158`, `+0x190` (`CWeaponInventory`), `+0x4E0` |
| `+0x130` | — | `CEntity*` | Owning `CPed*` |
| **`+0x3C4`** | **`+0x234`** | `uint32_t` | **Active Longarm carry limit (default `2`, class `3`)** — written by `SetLongarmCarryLimit` (`0x01AAC8D0`) |
| **`+0x3C8`** | **`+0x238`** | `uint32_t` | **Active Shortarm carry limit (default `2`, class `2`)** — written by `SetShortarmCarryLimit` (`0x01AACA00`) |
| `+0x3CC` | `+0x23C` | `uint32_t` | Default Longarm carry limit (`2`) — read by `INVENTORY::_RESET_LONGARM_CARRY_LIMIT` (`0x04AA4B00`) |
| `+0x3D0` | `+0x240` | `uint32_t` | Default Shortarm carry limit (`2`) — read at `0x01AAC856` |
| **`+0x3D4`** | **`+0x244`** | `uint32_t` | **Active Class-1 carry-limited weapon limit (default `1`, class `1`)** — counted only when `0x01138050` returns `true` (lacks flag bit `0x81`) |
| `+0x3D8` | `+0x248` | `uint32_t` | Default Class-1 weapon carry limit (`1`) |
| **`+0x3DC`** | **`+0x24C`** | `uint32_t` | **Hard max Longarm clamp (`50` / `0x32`)** — loaded from `.rdata:0x0616ED20` |
| **`+0x3E0`** | **`+0x250`** | `uint32_t` | **Hard max Shortarm clamp (`50` / `0x32`)** — `mov dword ptr [rcx+0x20], 0x32` at `0x00CDFDBF` |
| `+0x420` | `+0x290` | `atArray<u32>` | Per-ammo-type infinite ammo list (`count` at `+0x298`, `cap` at `+0x29A`, mutated by `0x02EC8410`) |
| `+0x44C..+0x44D` | `+0x2BC..+0x2BD` | `sysObfuscated<bool>` | Infinite ammo (all weapons) — written by `0x01DB4130`, read by `0x014F2070` |
| `+0x44E` | `+0x2BE` | `uint8_t` (bit 0) | Infinite ammo clip (no reload) — written by `0x02EE5150`, read by `0x0213C7D0` |
| `+0x450` | `+0x2C0` | `uint32_t` | Inline 8-slot array count (`8`, entries at `+0x2E0..+0x33F` from `.rdata:0x05F43820`) |

Carry classes are read from **`[CWeaponInfo->+0x10 + 0x30]`** inside `HasSpaceForWeaponGuid` (`0x01614B50`) and `WEAPON::_REMOVE_ALL_PED_WEAPONS_OF_CATEGORY` (`0x02EE6E4C`):
- `1`: Class-1 carry-limited weapon (default cap `1`, exempt if item flag bit `0x81` is set)
- `2`: Shortarm / Sidearm (default cap `2`, hard clamp `50`)
- `3`: Longarm (default cap `2`, hard clamp `50`)

### 2.4 Slot Hashes & Physical Attach Points

From the weapon slot selector (`0x02EBDC40` -> `0x02EBDF10` -> `0x00B49290` -> `0x008F7750`):

| Hash | Name | Status | Proof RVAs | Role |
|---|---|---|---|---|
| `0xA1212100` | `SLOTID_NONE` | `JOAAT32_VERIFIED` | `0x00CDF980`, `0x02EE4920`, `0x02EBDC40` | Invalid / unspecified slot sentinel in `CInventory+0x0C` & `WeaponAcquireRequest+0x78` |
| `0xC4DE1C03` | `SLOTID_TOOL` | `JOAAT32_VERIFIED` | `0x02EBDE70`, `0x02EBDF10`, `0x01450340` | 1-slot tool container selector |
| `0x7A78C04D` | — | `BINARY_HASH_ONLY` | `0x02EBD1A0`, `0x02EBDC40` | 1-slot weapon selector list (`bpl == 1`) |
| `0x1D2757A5` | — | `BINARY_HASH_ONLY` | `0x02EBE080`, `0x02EBDC40` | Primary entry of 2-slot weapon selector list (`bpl == 0`) |
| `0x2AE8F328` | — | `BINARY_HASH_ONLY` | `0x02EBE080`, `0x02EBDC40` | Secondary entry of 2-slot weapon selector list (`bpl == 0`) |

Physical ped attachment uses `eWeaponAttachPoint` (`parEnumData` at `0x06DED5F0`, `MAX_WEAPON_ATTACH_POINTS = 18`, indices `0..17` including `WEAPON_ATTACH_POINT_WAISTBAND = 13`; see `explosions-radio-weapons-1.0.2.1.md`). `WEAPON::GET_CURRENT_PED_WEAPON` (`0x0213CCD0`) validates `attachPoint` against bitmask **`0x60F`** (`{0, 1, 2, 3, 9, 10}`) via lookup table `0x0670EC90` into `CPedWeaponComponent+0x88` (stride `40` bytes).

### 2.5 Root Cause: Why Dumping 68 Weapons at Once Overflows / Freezes / Crashes

Disassembly of `WeaponTxValidate` (`0x02EE4920`) and `WeaponTxSubmit` (`0x02EE4C60`) proves three compounding failure layers:

1. **Carry-Cap Rejection & Drop/Eviction Storm (`0x02EE4AFD..0x02EE4C40`):**
   Default limits allow only `2` longarms + `2` shortarms + `1` class-1 weapon. Even with `_SET_LONGARM_CARRY_LIMIT` maxed, it hard-clamps at **`50` (`0x32`)** — well below 68. Overflow either rejects (`req+0x7C == 0`) or invokes `OnNoWeaponSpace` (`0x05D192E0`), which spawns world weapon pickups (`0x05BB2730`) or cascading remove transactions (`0x02EC0C50`).
2. **Fixed-Size `fwPool` Exhaustion (`0x02EDDCBD..0x02EDDD2B`):**
   Every `WeaponTxSubmit` allocates a `0x180`-byte transaction from the fixed-size `fwPool` at **`0x07ED1608`** (`PoolHash 0xA9CC1A47`, allocator `0x02EC2484`, returning `NULL` when `free_head == 0x1FFFE`), weapon items from **`0x07ED5618`** (`PoolHash 0x4DD307D3`, stride `0xB0`), and physical weapon objects from `CObject` pool **`0x0ABBE2E8`** (stride `0x110`).
3. **Async Queue Saturation & Stack `_alloca` Risk (`0x00DAAE00`, `0x04AB3AA9`):**
   Transactions execute asynchronously via `CInventoryTransactionQueue` (`0x00DAAE00`). Flooding 68 requests in a single frame saturates transaction/item/object pools, the 18-point ped attach table, and streaming slots. In addition, `WEAPON::_GET_CARRIED_WEAPONS` (`0x04AB3AA9`) uses `_alloca` (`0x05647140`) sized by `[CInventory+0x3B4] * 40` bytes on the script/main thread stack.

**Trainer Safe Pattern:** Never bulk-give 68 weapons in a single tick. Raise longarm limit via `INVENTORY::_SET_LONGARM_CARRY_LIMIT` (or directly raise `CWeaponInv+0x234/+0x238`), throttle grants to 1–2 per tick (or swap/remove prior weapon by GUID first), and respect the 18 physical attach points.

### 2.6 Complete Table of All 23 `CInventoryManager` Pool Initializers (`0x02EDDCBD..0x02EDDD2B`)

All 23 pools query `fwConfigManager` (`0x0ABBEEF0` -> `0x050CEF40`) by `PoolHash` with fallback cap `1`:

| Init RVA | Pool Hash | Stride | Global Pool Ptr RVA | Identified Role |
|---|---|---:|---|---|
| `0x05D18D40` | `0xDF261E39` | `0x0048` | `0x07ED55E8` | Inventory item/node pool |
| `0x05D18DC0` | `0x4DD307D3` | `0x00B0` | `0x07ED5618` | **Weapon inventory item pool** |
| `0x05D18E40` | `0x26A8A803` | `0x0048` | `0x07ED55D0` | Inventory item/node pool |
| `0x05D18EC0` | `0x4FB9004E` | `0x0058` | `0x07ED55E0` | Inventory item/node pool |
| `0x05D18F40` | `0x01ACA70E` | `0x0050` | `0x07ED5620` | Inventory item/node pool |
| `0x05D18FC0` | `0xA422A6CF` | `0x0090` | `0x07ED55D8` | Inventory item/node pool |
| `0x05D19040` | `0xC5CAFB2C` | `0x0088` | `0x07ED5610` | Inventory item/node pool |
| `0x05D18300` | `0x46EC9CB9` | `0x0188` | `0x07ED15A0` | Inventory transaction pool |
| `0x05D18380` | `0x34D4637E` | `0x0AF0` | `0x07ED15A8` | Inventory transaction pool (large) |
| `0x05D18400` | `0x61E068DF` | `0x0320` | `0x07ED15B0` | Inventory transaction pool |
| `0x05D18480` | `0x76529583` | `0x0190` | `0x07ED15B8` | Inventory transaction pool |
| `0x05D18500` | `0xC2ED5A52` | `0x0190` | `0x07ED15C0` | Inventory transaction pool |
| `0x05D18580` | `0x0C35DA6E` | `0x0190` | `0x07ED15C8` | Inventory transaction pool |
| `0x05D18600` | `0x33535186` | `0x0200` | `0x07ED15D0` | Inventory transaction pool |
| `0x05D18680` | `0x97039A97` | `0x01F0` | `0x07ED15D8` | Inventory transaction pool |
| `0x05D18700` | `0xB5AE6C17` | `0x0198` | `0x07ED15E0` | Inventory transaction pool |
| `0x05D18780` | `0x8ACFDFCA` | `0x0188` | `0x07ED15E8` | Inventory transaction pool |
| `0x05D18900` | `0x1D458290` | `0x01B8` | `0x07ED1600` | Inventory transaction pool |
| `0x05D18800` | `0xF42D568A` | `0x0178` | `0x07ED15F0` | Inventory transaction pool |
| `0x05D18880` | `0x55565CD5` | `0x0170` | `0x07ED15F8` | Inventory transaction pool |
| `0x05D18980` | `0xA9CC1A47` | `0x0180` | `0x07ED1608` | **Weapon acquire tx pool (`WeaponTxSubmit` `0x02EE4C60` -> `0x02EC2484`)** |
| `0x05D18A00` | `0x37B232D5` | `0x0248` | `0x07ED1610` | Inventory transaction pool |
| `0x05D18A80` | `0x0AD3BD82` | `0x0178` | `0x07ED1618` | Inventory transaction pool |

### 2.7 Safe vs Script-GC `INVENTORY::` Natives

- **Stubbed (`1/97`):** `INVENTORY::_APPLY_INVENTORY_UPDATES` (`0x1CBAF3CD83359F0E` @ `0x03E82AB0`) — acquires/releases lock `0x0AAD44E0` only.
- **Safe plain-argument natives (verified LIVE for native C++ trainers):**
  - `_INVENTORY_GET_INVENTORY_ID_FROM_PED` (`0x03E8A2D0` -> `0x03EA8150`) — `int32_t(Ped[16B])`
  - `_INVENTORY_GET_CHARACTER_INVENTORY_ID` (`0x03E8A020` -> `0x03EA84F0`) — `int32_t(int32_t charIdx)`
  - `_INVENTORY_GET_ITEM_QUANTITY_IN_PATHSET` (`0x03E8A700` -> `0x03EA7A00`) — `int64_t(int32_t invId, u32 itemHash, u32 pathsetHash)`
  - `_INVENTORY_GET_ITEM_QUANTITY_WITH_ITEMID` (`0x03E8A820` -> `0x03EA75E0`) — `int64_t(int32_t invId, u32 itemHash, bool includeDisabled)`
  - `_INVENTORY_GET_ITEM_QUANTITY_WITH_GUID` (`0x03E8A760` -> `0x03EA7960`) — `int64_t(int32_t invId, Guid*, bool includeDisabled)`
  - `INVENTORY_GET_GUID_FROM_ITEMID` (`0x03E8A200` -> `0x03EA81B0`) — `bool(int32_t invId, Guid* parent, u32 itemHash, u32 slotHash, Guid* outGuid)`
  - `_INVENTORY_FIND_GUID_FROM_ITEMID` (`0x03E89E90` -> `0x03EABA00`) — `Guid[16B](int32_t invId, u32 itemHash)`
  - `_INVENTORY_FIND_GUID_AT_SLOT` (`0x03E89E30` -> `0x03EABA50`) — `bool(int32_t invId, int32_t rootSlotIdx[0..12], Guid* outGuid)`
  - `INVENTORY_GET_CHILDREN_IN_SLOT_COUNT` (`0x03E8A0D0` -> `0x03EA83F0`) & `_INVENTORY_GET_CHILDREN_IN_SLOT_ITEM` (`0x03E8A130` -> `0x03EA8280`)
  - `_INVENTORY_EQUIP_ITEM_WITH_GUID` (`0x03E89DC0` -> `0x03EABAB0`) — `bool(int32_t invId, Guid*, bool equip, u32 slotHash)`
  - `_REMOVE_INVENTORY_ITEM_BY_GUID` (`0x04A8BFA0` -> `0x04AA6030`) — `int32_t(int32_t invId, Guid*)`
  - `_SET_LONGARM_CARRY_LIMIT` (`0x04A90490` -> `0x04AA1460`) & `_RESET_LONGARM_CARRY_LIMIT` (`0x04A8D840` -> `0x04AA4B00`)
  - `_ADD_INVENTORY_ITEM_TO_PED` (`0x03E829C0` -> `0x03EB9110`) — `bool(Ped[16B], u32 itemHash, u32 slotHash, u32 reason)`
- **Script-GC Object Warning:** `_INVENTORY_ADD_ITEM_BY_GUID`, `_INVENTORY_UNEQUIP_ITEM`, `_INVENTORY_SPEND_ITEM`, `_INVENTORY_SELL_ITEM`, `_INVENTORY_MOVE_INVENTORY_ITEM`, `_INVENTORY_SWAP_INVENTORY_ITEM`, and `_INVENTORY_COMMIT_*` validate a script-VM GC descriptor header (`cmp qword ptr [rcx+0x10], typeHash`). Do not pass raw C++ structs to them.

---

## 3. Money / Wallet / Bank / Stash System

### 3.1 Removal of `MONEY::` & Inventory Currency Storage

- **Zero `MONEY::` natives** exist in `profiles/natives.1.0.2.1.json`, and a binary scan confirms **zero** legacy GTA V / RDR2 `MONEY::` native hashes exist anywhere in `game_scarlett_master.exe`.
- All player money balances are stored in `CInventory` as `InventoryItem` entries with `itemHash = 0x7C407083` (**`CURRENCY_CASH`**, `JOAAT32_VERIFIED`) and **`int64_t quantity` at `InventoryItem + 0x18`**.
- The internal query pipeline `0x00B1EF00(CInventory*, 0x7C407083, pathsetHash)` resolves the pathset via `0x03338D40` (`CItemInfoManager` at `0x0ABB75A0+0xB0/+0xB8` binary search) and sums matching items via `InventoryForEach` (`0x02EB7360`). This is exposed to script directly as **`INVENTORY::_INVENTORY_GET_ITEM_QUANTITY_IN_PATHSET`** (`0xF130826A5222E183` @ `0x03E8A700` -> `0x03EA7A00`).

### 3.2 Currency Pathset Buckets (`0x00B7C940..0x00B7CB40`, `0x02ECAD00`)

| Pathset Hash | Name | Status | Role & Proof |
|---|---|---|---|
| `0x96F2DE61` | `PATHSET_PLAYER_CURRENCY` | `JOAAT32_VERIFIED` | **Wallet / On-Hand Cash** (sole bucket queried for mission inventories `0xD0xxxxxx` when `0x00B7CB40` returns `true`; matches `scarlett_runtime.cpp`!) |
| `0x545AA73A` | `PATHSET_PLAYER_CURRENCY_BANK` | `JOAAT32_VERIFIED` | **Bank Account Cash** (`0x00B7C950`, `0x02ECAE7C`) |
| `0xA1768710` | `PATHSET_PLAYER_CURRENCY_STASH` | `JOAAT32_VERIFIED` | **Stash / Safehouse Cash** (`0x00B7C9CA`, `0x02ECAEAA`) |
| `0x3CC9BCDC` | — | `BINARY_HASH_ONLY` | Secondary bank sub-bucket summed with `PATHSET_PLAYER_CURRENCY_BANK` in `0x00B7C940` |
| `0x060676CB` | — | `BINARY_HASH_ONLY` | Secondary balance bucket summed with `PATHSET_PLAYER_CURRENCY_BANK` in `0x02ECAE9D` and total cash in `0x00B7CAA0` |

### 3.3 Legacy Ped/Entity Money Natives (NOT Player Wallet!)

| Native | Hash | Stub -> Impl RVA | Actual Target (Disassembly Proof) |
|---|---|---|---|
| `PED::GET_PED_MONEY` | `0x45784518C096EBA4` | `0x04BCD440` -> `0x04BE9680` | Reads **NPC drop-cash `uint16_t` at `CPedECS_C20 + 0x54`** |
| `PED::SET_PED_MONEY` | `0x797B3E4A563769F1` | `0x04BDA140` -> `0x04BE03F0` | Writes **`uint16_t` at `CPedECS_C20 + 0x54`** and `byte[+0x56] = 1` |
| `ENTITY::_GET_LEFTOVER_LOOT_CASH_AMOUNT` | `0xFAEE8DE190FD4A1A` | `0x03E866B0` -> `0x05EFF4F0` | Reads **`int32_t` at `GlobalECS_G22 + 0x1F0`** (world loot container) |
| `ENTITY::_SET_LOOT_CASH_AMOUNT` | `0xBBBABB267446647A` | `0x03E90AC0` -> `0x0582A390` | Writes **`int32_t` at `GlobalECS_G22 + 0x1F0`** (returns `bool`) |

---

## 4. Combat & Weapon Toggles

### 4.1 Removed Legacy GTA V / RDR2 Natives (Binary Scan Verified Absent)

| Legacy Native | Legacy Hash | In `1.0.2.1` | `1.0.2.1` Replacement |
|---|---|:---:|---|
| `WEAPON::REMOVE_ALL_PED_WEAPONS` | `0xF25DF915FA38C5F3` | No | `WEAPON::_REMOVE_ALL_PED_WEAPONS_OF_CATEGORY` (`1, 2, 3`) or `_REMOVE_WEAPON_FROM_PED_BY_GUID` |
| `PLAYER::SET_PLAYER_WEAPON_DAMAGE_MODIFIER` | `0xCE07B9F7817AADA3` | No | `PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE(playerPed, 0..18, mult)` or `_FOR_WEAPON` / `_FOR_WEAPON_GROUP` |
| `PLAYER::SET_PLAYER_MELEE_WEAPON_DAMAGE_MODIFIER` | `0x4A3DC7ECCC321032` | No | `PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE(playerPed, 2 /*MELEE*/, mult)` |
| `MISC::SET_EXPLOSIVE_AMMO_THIS_FRAME` | `0xA66C71C98D5F2CFB` | No | `PLAYER::_SET_EXPLOSIVE_AMMO_CHEAT(playerIdx, true)` (persistent Bit 0!) |
| `MISC::SET_FIRE_AMMO_THIS_FRAME` | `0x11879CDD803D30F4` | No | `PLAYER::_SET_FORCE_PLAYER_CHEAT_FLAG(playerIdx, true)` (persistent Bit 1!) |
| `MISC::SET_EXPLOSIVE_MELEE_THIS_FRAME` | `0xFF1BED81BFDC0FE0` | No | Direct write of Bit 2 (`0x04`) in `CPlayerInfo+0x10A` (LIVE in engine!) |
| `MISC::SET_SUPER_JUMP_THIS_FRAME` | `0x57FFF03E423A4C0B` | No | Direct write of Bit 3 (`0x08`) in `CPlayerInfo+0x10A` (LIVE in engine!) |

### 4.2 Obfuscated 4-Bit `PlayerCheatFlags` (`CPlayerInfo + 0x108..+0x10B`)

Chain: `GetPlayerPedByIndex(0x004B0330)` -> `entity+0x9C` -> `CPedECS_Cxx(0x04DA6540)` -> **`CPlayerInfo* = *(void**)(comp + 0x1080)`**.

At `CPlayerInfo + 0x108`, two 2-byte `sysObfuscated<u8>` fields store active-low cheat flags (top nibble MUST remain `0xF`, checked by `ValidateObfByte` at `0x00845B10` -> `cmp al, 0xF0; setae al`, otherwise `int3` traps at `0x00845B07` / `0x00845BB8`!):
- `+0x108` (`val`), `+0x109` (`key`): Per-frame cheat flags (read by `0x00845A80`)
- `+0x10A` (`val`), `+0x10B` (`key`): **Persistent cheat flags** (read by `0x00845B30`, written by `0x03E96530` & `0x03E96430`)

| Bit | Mask | Cheat Name | Script Native (`1.0.2.1`) | Persistent? | Engine Proof |
|---:|---|---|---|:---:|---|
| 0 | `0x01` | `CHEAT_EXPLOSIVE_AMMO` | `PLAYER::_SET_EXPLOSIVE_AMMO_CHEAT` (`0xFC2FB742A0E6A6F3` @ `0x03E90510` -> `0x03E96530`) | **Yes** | `0x0251C4C2`/`0x0251C4D3` in bullet impact `0x0251C140` -> spawns explosion tag `0x0C` (`0x01C58180` / `0x0251C902`) |
| 1 | `0x02` | `CHEAT_FIRE_AMMO` | `PLAYER::_SET_FORCE_PLAYER_CHEAT_FLAG` (`0x080FFE81EDA3499E` @ `0x03E905E0` -> `0x03E96430`) | **Yes** | `0x01401E4E` (world/entity hit) & `0x02520D9C` (ped bone hit) -> ignites target via `0x01B27E30` / `0x03A10830` / `0x03A10980` |
| 2 | `0x04` | `CHEAT_EXPLOSIVE_MELEE` | *None (engine-only)* | **Yes** | `0x0251C733` (melee hit on Vehicle/Ped/Object `CEntity+0x30 in {2,3,4}` -> explosion tag `0x0C`) & `0x0379D150` |
| 3 | `0x08` | `CHEAT_SUPER_JUMP` | *None (engine-only)* | **Yes** | `0x00845A20` (14 callers: `0x028383E8`, `0x0296601D` jump scalar `[rsi+0xCB8]`, `0x02FDD07E` & `0x02FE3DCD` fall-damage bypass, `0x040D8D88`, `0x040D996E`) |

**Verified C++ Helper for Bits 2 & 3 (`Explosive Melee` & `Super Jump` on `CPlayerInfo+0x10A`):**

```cpp
static inline uint8_t rol8(uint8_t v, unsigned n) { n &= 7u; return (uint8_t)((v << n) | (v >> (8u - n))); }
static inline uint8_t ror8(uint8_t v, unsigned n) { n &= 7u; return (uint8_t)((v >> n) | (v << (8u - n))); }

// CPlayerInfo* info = *(CPlayerInfo**)(CPedECS_04DA6540(ped->ecsId) + 0x1080);
// bitMask: 0x01=ExplosiveAmmo, 0x02=FireAmmo, 0x04=ExplosiveMelee, 0x08=SuperJump
static inline void SetPersistentCheatBit(uint8_t* playerInfo, uint8_t bitMask, bool enable) {
    uint8_t& raw = playerInfo[0x10A];
    uint8_t  key = playerInfo[0x10B];
    uint8_t  k   = ror8(key, 1);
    unsigned sh  = (k & 3u) + 1u;
    uint8_t  dec = rol8(rol8((uint8_t)(raw ^ k), 4), sh); // active-low; top nibble MUST stay 0xF0
    if (enable) dec = (uint8_t)((dec & ~bitMask) | 0xF0u);
    else        dec = (uint8_t)((dec |  bitMask) | 0xF0u);
    raw = (uint8_t)(rol8(ror8(dec, sh), 4) ^ k);
}
```

### 4.3 `WEAPON::` Ammo, Reload, Equip & Remove Natives (Exact Verified ABIs)

Every `WEAPON::` native taking a `Ped` reads a **16-byte handle** (`[args+0x00..+0x0F]`), so arg1 always starts at `+0x10`.

| Native | Hash | Stub -> Impl RVA | Exact Verified ABI | Implementation Proof |
|---|---|---|---|---|
| `WEAPON::SET_PED_INFINITE_AMMO` | `0x293DE5FCF74F740B` | `0x04A90B70` -> `0x04AA08E0` | `void(Ped[16B], bool toggle, u32 weaponHash)` | If `[CWeaponInfo->+0x10 + 0x208] != 0`, sets all-weapons flag (`0x01DB4130`); else resolves ammo type (`0x05A8C920`) and updates `CWeaponInv+0x290` via `0x02EC8410` |
| `WEAPON::_SET_PED_INFINITE_AMMO_ALL` | `0xB97496400434A90C` | `0x04A90BD0` -> `0x04AA0880` | `void(Ped[16B], bool toggle)` | Writes obfuscated bool `CWeaponInv+0x2BC/+0x2BD` (`0x01DB4130`) |
| `WEAPON::_SET_PED_INFINITE_AMMO_CLIP` | `0x494358BE0455E1F9` | `0x04A90C30` -> `0x04AA0800` | `void(Ped[16B], bool toggle)` | Sets `CWeaponInv+0x2BE` bit 0 (`0x02EE5150`) **AND** `CPedCombatComponent+0x15D4` bit 11 (`0x800` = CombatAttr `0x6B`) — **True No-Reload** |
| `WEAPON::_GET_PED_UNLIMITED_AMMO_ALL_WEAPONS` | `0xBA8D5AFA8221D032` | `0x04A851E0` -> `0x04AAE8A0` | `bool(Ped[16B])` | Reads `CWeaponInv+0x2BC/+0x2BD` (`0x014F2070`) |
| `WEAPON::_GET_PED_UNLIMITED_AMMO_CLIP` | `0xA4B340BDB0255DE6` | `0x04A85240` -> `0x0213C7D0` | `bool(Ped[16B])` | True if `(CInv+0x44E & 1)` OR `(CPedCombatComponent+0x15D5 & 8)` |
| `WEAPON::SET_AMMO_IN_CLIP` | `0x29A34B68232D56CB` | `0x04A8E1C0` -> `0x04AA3F50` | **`bool(Ped[16B], Guid* weaponGuid[8B], i32 ammo)`** | **BREAKING ABI:** Arg1 at `+0x10` is `Guid*` (unpacked via `0x010FF7B0`), NOT `u32 weaponHash`! |
| `WEAPON::_REFILL_AMMO_IN_CURRENT_PED_WEAPON` | `0x543FAA0BF5D54848` | `0x04A8CA20` -> `0x04AA5560` | `bool(Ped[16B])` | Calls `0x0254ABA0` -> refills active clip via `0x012E1F80` |
| `WEAPON::MAKE_PED_RELOAD` | `0x008104EC861E1AEE` | `0x04A8BDA0` -> `0x04AA6150` | `bool(Ped[16B])` | Checks `0x050AA7C0` and sets bit 3 (`0x08`) at `[CPedECS+0x44]` |
| `WEAPON::GET_CURRENT_PED_WEAPON` | `0x465FE2ABC5781BB4` | `0x04A82950` -> `0x0213CCD0` | `bool(Ped[16B], u32* outHash, i32 attachPt, bool secondary)` | Valid `attachPt` bitmask `0x60F` (`0,1,2,3,9,10`) via `0x0670EC90` |
| `WEAPON::_GET_CURRENT_PED_WEAPON_GUID` | `0xC498B5E24B6DE1D7` | `0x04A828E0` -> `0x05E8C0F0` | `bool(Ped[16B], Guid* outGuid)` | Outputs 16B primary weapon GUID (`CPedWeaponComponent+0x88`) |
| `WEAPON::GET_SELECTED_PED_WEAPON` | `0xA8FED2547BDA3A0F` | `0x04A85C40` -> `0x0213C790` | `u32(Ped[16B])` | Reads `[CPedWeaponComponent+0x90] + 0x28` |
| `WEAPON::_GET_WIELDED_PED_WEAPON` | `0x16960EE3286DA07D` | `0x04A87D80` -> `0x04AA9850` | `u32(Ped[16B], bool b1)` | Queries via `0x02565FB0` -> `[item+0x78]+0x20` |
| `WEAPON::SET_CURRENT_PED_WEAPON` | `0xAB6883F352096D4D` | `0x04A8ECA0` -> `0x04AA2E50` | `void(Ped[16B], u32 hash, bool forceInHand, i32 attachPt, bool b4, bool b5, i32 i6)` | 7 args (`+0x00..+0x3B`); resolves hash via `0x01AEEA70` -> `0x04AA2F10` |
| `WEAPON::SET_CURRENT_PED_WEAPON_BY_GUID` | `0xC2A86DC7ED046A01` | `0x04A8EBE0` -> `0x04AA3160` | `void(Ped[16B], Guid* guid, bool forceInHand, i32 attachPt, bool b4, bool b5, i32 i6)` | 7 args (`+0x00..+0x3B`); unpacks `Guid*` via `0x010FF7B0` -> `0x04AA2F10` |
| `WEAPON::_REMOVE_ALL_PED_WEAPONS_OF_CATEGORY` | `0xB6BD7F776A5B4AEC` | `0x04A8BE80` -> `0x05F33DC0` | `void(Ped[16B], i32 carryClass)` | Removes all weapons matching `[CWeaponInfo->+0x10 + 0x30] == carryClass` (`1, 2, 3`) |
| `WEAPON::_REMOVE_PED_WEAPONS_OF_TYPE` | `0xEA2BB98924C11E6C` | `0x04A8C060` -> `0x04AA5F00` | `void(Ped[16B], i32 carryClass)` | Same carry-class filter + requires `item+0x38 != NULL` |
| `WEAPON::_REMOVE_WEAPON_FROM_PED_BY_GUID` | `0x6E7EEB7AAE3C48EA` | `0x04A8D3D0` -> `0x04AA4F90` | `i32(Ped[16B], Guid* guid, u32 reason)` | Submits remove tx via `0x0114A4C0` -> `0x0114A590` |
| `WEAPON::_MAKE_PED_DROP_ALL_WEAPONS` | `0x1ACCEB7BC3D619F5` | `0x04A8BBB0` -> `0x04AA64F0` | `void(Ped[16B], bool b1, bool b2)` | Drops carried weapons via `0x02556890` |

### 4.4 `CPedDamageModifier` (`CPedECS_C20 + 0x110`) & One-Hit Kill Proof

`CPedDamageModifier` (`ctor 0x0578F9F0`, lazily allocated on `CPedECS_C20+0x110` by `0x04BDD5B0` -> `0x0578F8A0`) stores **BOTH** outgoing attack multipliers and incoming defense multipliers. Disassembly of the master damage pipeline **`0x03BA5340(float* pDamage, CPed* attacker, CPed* victim, ...)`**, victim defense **`0x03BA5860`**, and victim total-damage **`0x01A40880` -> `0x01A40BF0`** proves the exact direction of every field:

| Offset | Type | Direction | Default | Native / Pipeline Proof |
|---|---|---|---|---|
| `+0x00` | `float` | **INCOMING** | `1.0f` | `PLAYER::_SET_AI_PLAYER_DEFENSE_MODIFIER_AGAINST_AI` (`0x04505F10`), read on victim at `0x03BA552C` |
| `+0x04` | `float` | **INCOMING** | `1.0f` | Victim incoming multiplier vs Player attacker (`0x03BA553D`) |
| `+0x08` | `float` | **OUTGOING** | `1.0f` | `PED::SET_PED_TO_PLAYER_WEAPON_DAMAGE_MODIFIER` (`0x04BDD460`), read on attacker vs Player victim at `0x03BA5425` |
| `+0x0C` | `float` | **OUTGOING** | `1.0f` | Attacker outgoing multiplier vs NPC victim (`0x03BA5431`) |
| **`+0x20`** | `float` | **INCOMING!** | `1.0f` | **`PED::_SET_TOTAL_PED_DAMAGE_MODIFIER`** (`0x04BDBBF0`) — read ONLY on victim in `0x01A40880 -> 0x01A40BF0`! **Setting `100.0f` on player causes instant self-death!** |
| `+0x2C` | `float` | **INCOMING** | `1.0f` | `PLAYER::SET_PLAYER_VEHICLE_DEFENSE_MODIFIER` (`0x045085D0`) |
| `+0x44` | `uint32_t` | Profile | `0` | `PED::_SET_PED_DAMAGE_MODIFIER_PROFILE` (`0x04BDD3E0`) |
| `+0xA0` | `atArray<16B>` | `+0x04` **OUT** / `+0x08` **IN** | empty | `PED::_SET_DAMAGE_MODIFIER_FOR_WEAPON` (`0x04BD60D0`) writes `+0x04`, multiplied on attacker at `0x03BA5453` |
| `+0xB8` | `atArray<16B>` | `+0x04` **OUT** / `+0x08` **IN** | empty | `PED::_SET_DAMAGE_MODIFIER_FOR_WEAPON_GROUP` (`0x04BD6040`) writes `+0x04`, multiplied on attacker at `0x03BA5477` |
| **`+0xE0`** | `Entry12B[19]` | `+0x00` **OUT** / `+0x04` **IN** | `1.0f` | 19 damage types (`0..18`, `cmp edx, 0x12`). **`PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE`** (`0x04BD5FB0`) writes `+0x00` (**OUTGOING**, read at `0x03BA5400`). `PLAYER::_SET_PLAYER_DEFENSE_TYPE_MODIFIER` (`0x04507DB0`) & `PED::_SET_PED_DAMAGE_TYPE_MODIFIER` (`0x04BD62E0`) write `+0x04` (**INCOMING**, read at `0x03BA5947`) |
| `+0x1C8` | `bool` | Flag | `false` | `PED::_SET_ALLOW_PED_DAMAGE_MODIFIER_OVERRIDE` (`0x04BDD250`) |

**Additional Global Multipliers & Invincibility:**
- **`0x076D2040`** (returned by `0x01A8D7D0`, applied at `0x03BA55E2` / `0x03BA5607`): `+0x00` = AI-to-Player multiplier, `+0x04` = Player-to-AI multiplier.
- **`0x06DD58B8`** (`default 1.0f`): `PED::SET_AI_MELEE_WEAPON_DAMAGE_MODIFIER` (`0x04BDD200`) / `RESET_AI_MELEE_WEAPON_DAMAGE_MODIFIER` (`0x04BDD150`) — applied only when attacker is AI and weapon damage type == `2` (`MELEE`, `0x03BA551B`).
- **`0x06D31B54`** (`default 1.0f`): `PLAYER::_SET_MODIFIER_FOR_AI_WEAPON_DAMAGE` (`0x04506CE0` -> `0x03B6E460`, silently ignores values outside `[0.0f, 1.0f]`).
- **`PLAYER::SET_PLAYER_INVINCIBLE`** (`0x7FB384F8DD8F14DF` @ `0x04508020` -> `0x045109E0`): `void(u8 playerIdx, bool toggle)` -> writes `byte [*(void**)(CPedECS_04DA6540 + 0x1078) + 0x14C] = toggle`.

**Recommended Trainer Implementation for One-Hit Kill (100% Native, Zero Memory Patching):**
```cpp
// Scales ALL outgoing damage dealt by player (bullets, melee, explosives, fire, etc.)
for (int dmgType = 0; dmgType <= 18; ++dmgType) {
    PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE(playerPed, dmgType, oneHitKill ? 100.0f : 1.0f);
}
```

### 4.5 `CPedCombatComponent` (`0x052DA260(CPed*)` / `0x04EDB7B0(ecsId)`)

| Offset | Type | Valid Range | Native | Notes |
|---|---|---|---|---|
| `+0x15B0` | `int32_t` | — | `PED::SET_PED_COMBAT_MOVEMENT` (`0x03CD7CC0`) | Combat movement mode |
| `+0x15C8` | `uint32_t[6]` | `0..162` (`0xA2`) | `PED::SET_PED_COMBAT_ATTRIBUTES` (`0x03CD7A40`) | Bit `0x6B` (`107` -> `+0x15D4` bit `11` / `0x800`) = `CA_INFINITE_AMMO_CLIP`, synchronized with `WEAPON::_SET_PED_INFINITE_AMMO_CLIP`! Attributes `0x88`/`0x89` set `[CPedECS+0x180C] = 1` |
| `+0x15E4` | `int32_t` | — | `PED::SET_PED_COMBAT_ABILITY` (`0x03CD79C0`) | Combat ability level |
| `+0x15E8` | `int32_t` | — | `PED::SET_PED_COMBAT_RANGE` (`0x03CD7D40`) | Combat engagement range |
| `+0x1628` | `float[85]` | `0..84` (`0x54`) | `PED::SET_COMBAT_FLOAT` (`0x03CD6A00`) | Combat tuning floats |

---

## 5. Wardrobe Clothing Inventory (`Ext4`), Shop Catalog, MetaPed Cull Masks & Photo Manager

This section consolidates binary-verified `1.0.2.1` findings and companion RE notes (Issue #279) covering the wardrobe clothing array, save-persistent clothing grant pipeline, `HUD_SHOP_MENU` / `YscArray<u32>` catalog helpers, `CPedMetaPedDrawData` cull masks, and `CPhotoManager`'s 32-slot `.bss` gallery layout. Every RVA marked **Binary-Verified** was checked directly against `game_scarlett_master.exe` x64 disassembly; items marked **RE Note** record structural observations from runtime/static analysis not yet re-proved end-to-end in this file.

### 5.1 `CInventory::Ext4` (`*(inv + 0x90)`) Wardrobe Clothing Container (Binary-Verified)

`CInventory + 0x70..+0xD7` holds 13 root `CInventoryItem*` container pointers (indices `0..12`, bounds-checked via `cmp edi, 0xC; jg` in `INVENTORY::_INVENTORY_FIND_GUID_AT_SLOT` @ `0x03EABA50`). Root slot `4` (`0x70 + 4 * 8 = 0x90`) — **`ext4 = *(CInventoryItem**)(inv + 0x90)`** — is the protagonist's wardrobe clothing container.

Disassembly of `0x00C163DF..0x00C16471`, `0x03EA8300..0x03EA837C`, `0x03EA845C..0x03EA8489`, `0x02ED7029..0x02ED7067`, and `0x02EE68A7..0x02EE68DF` proves the exact pointer-array layout (note: `Ext4` stores an array of `CInventoryItem*` pointers with stride `8`, not inline fixed-size records):

| Struct / Base | Offset | Type | Field & Disassembly Proof |
|---|---|---|---|
| `CInventory` | `+0x90` | `CInventoryItem*` | `Ext4` wardrobe root container (`roots[4]` of `+0x70..+0xD7`, `0x03EABA7B`) |
| `Ext4` (`CInventoryItem`) | `+0x08` | `CInventoryItem**` | Contiguous pointer array of child clothing items, **stride `8` bytes** (`shl ecx, 3` / `add rdx, 8` at `0x03EA8465..0x03EA847F`) |
| `Ext4` (`CInventoryItem`) | `+0x10` | `uint16_t` | Child item count (`movzx ecx, word ptr [rax + 0x10]` at `0x03EA845C`, `0x00C163DF`) |
| `Ext4` (`CInventoryItem`) | `+0x20` | `uint8_t[16]` | 16-byte GUID of the `Ext4` root container (`0x03EABA85..0x03EABA89`) |
| Child `CInventoryItem` | `+0x20` | `uint8_t[16]` | Item's own 16-byte GUID (`vmovups xmm0, xmmword ptr [r14 + 0x20]` at `0x02ED7061`) |
| Child `CInventoryItem` | `+0x30` | `CInventoryItem*` | Parent container pointer (`parent + 0x20` = `parent_guid[16]`, `0x02EE68A7..0x02EE68BF`) |
| Child `CInventoryItem` | `+0x38` | `const CItemInfo*` | Item metadata pointer; **`item_hash = *(uint32_t*)(p_info + 0x08)`** (`0x02ED7029..0x02ED703F`, `0x02EE68AB..0x02EE68DF`; fallback `*(u32*)0x0671A1D0 == 0` when null) |
| Child `CInventoryItem` | `+0x40` | `uint32_t` | `slot_hash` (`0x03EA8321`, `0x00C1646D`; fallback sentinel `0xA1212100` = `SLOTID_NONE`) |
| Child `CInventoryItem` | `+0x44` | `uint32_t` (low byte) | Equipped flags (`0x03EABB33`, `0x017549BB` — do not copy when mirroring across inventories) |

Clothing item instances are typed with `0x01ACA70E` (checked via `item->vtable[0](item, 0x01ACA70E)` in `0x02F202D7`) and allocated from the `0x50`-byte `fwPool` at `0x07ED5620` (initialized at `0x05D18F40`).

### 5.2 Verified `CreateInvItem`, `EnqueueAddItem` & `MirrorAdd` RVAs, Prologues & Rate Limit (Binary-Verified)

| Function | RVA | Status | Verified Prologue (16 Bytes) | Verified ABI & Disassembly Notes |
|---|---|---|---|---|
| `GetLocalPlayerInventory` | `0x02EDE700` | Binary-Verified | `48 8B 05 31 87 C7 07 48 85 C0 74 0B 8B 88 9C 00` | `CInventory* ()` — reads `g_LocalPlayerPed` (`0x0AB56E38`), `ped+0x9C`, tail-jumps to `0x004DD470` |
| `GetInventoryFromEcsId` | `0x004DD470` | Binary-Verified | `48 83 EC 28 E8 17 00 00 00 48 85 C0 74 09 48 8B` | `CInventory* (uint32_t ecs_id)` — returns `*(CInventory**)(CPedECS_C26 + 0x18)` |
| `GetPedFromHandle` | `0x0526E340` | Binary-Verified | `56 48 83 EC 20 E8 86 8F 1C FB 48 85 C0 74 1E 48` | `CPed* (const uint64_t handle[2])` — resolves 16-byte entity handle via `0x004372D0` + RTTI `0x94821659` |
| `CInventoryManager::GetById` | `0x00B44D50` | Binary-Verified | `56 57 53 48 83 EC 20 48 8D B1 00 78 00 00 48 89` | `CInventory* (void* mgr, uint32_t inv_id)` — manager singleton at `0x0A922BD8` |
| `CreateInvItem` | `0x00D302C0` | Binary-Verified | `48 83 EC 38 89 D0 48 89 CA 48 8B 49 10 44 89 4C` | `void* (void* dst_inv, u32 item_hash, const void* parent_guid_16b, u32 slot_hash)` — forwards `(dst_inv+0x10, dst_inv, &dst_inv+0x0C, item_hash, parent_guid, slot_hash)` to `0x00C16380`. **`parent_guid` MUST be a valid non-null 16-byte pointer** (`0x00C163B4` dereferences `[r8]` unconditionally; fallback `0x0ABB6900` is 16 zero bytes). Disassembly of `0x00C16380` searches `parent->children` when `parent_guid != 0` or walks `for_each` (`0x02EB7360`) / `0x02EB7410` when zero. |
| `EnqueueAddItem` | `0x02ED7000` | Binary-Verified | `41 57 41 56 56 57 55 53 48 83 EC 58 49 8B 00 44` | `void (void* dst_inv, u32* out_err, void* item, bool notify, u32 reason)` — submits via `0x00D30530 -> 0x02EC06B0 -> 0x02EC0770` (allocating a `0x188`-byte tx from `fwPool` `0x07ED15E8`, `PoolHash 0x8ACFDFCA`) into `CInventoryTransactionQueue` (`0x00DAAC10`). Writes tx ID to `*out_err` or `*0x0AB3CD80` (`no_transaction_id`) on pool exhaustion. Also invoked by `INVENTORY::_INVENTORY_EQUIP_ITEM_WITH_GUID` (`0x03EABAB0` @ `0x03EABB55`). Note: script-GC `INVENTORY::_INVENTORY_ADD_ITEM_BY_GUID` (`0x03EAE9C0`) routes through a separate `AddItemTx` path (`0x0583D700 -> 0x01B111B0 -> 0x010C5E10`, pool `0x07ED15A8` stride `0x0AF0`). |
| `MirrorAdd` | `0x02EE6830` | Binary-Verified | `41 56 56 57 53 48 83 EC 38 48 89 D3 48 89 CA 48` | `void (u32* out_err, void* src_inv, void* src_item, u32 reason)` — calls `0x02ED7000` on `src_inv`, resolves mirrored inventory (`src_inv->vt[1]()` -> `0x013F4AB0` -> `0x001036C0` -> `0x00B44D50`), calls `0x00D302C0(dst_inv, item_hash, parent_guid, 0xA1212100)`, then `0x02ED7000` on `dst_inv`. |

**Fixed Pool Exhaustion & Rate-Limit Rule:**
- `0x02EC0770` allocates transactions from fixed-size `fwPool` `0x07ED15E8` (returning `NULL` when `free_head == 0x1FFFE`) alongside the fixed `CInventoryClothingItem` pool (`0x07ED5620`, `0x01ACA70E`). Flooding grants in a single tick overflows the 64-entry queue/pool budget and silently drops or stalls subsequent inventory operations.
- **VISE enforces a hard cap of `6` grants per tick (`wardrobe_max_grants_per_tick = 6`)**, skips duplicate grants via an `Ext4` ownership scan (`has_item`), and defaults `slot_hash == 0` to `0xA1212100` (`SLOTID_NONE`).

### 5.3 VISE Built-In Wardrobe Natives (`core/include/vise/clothing_inventory.hpp`)

All four natives are offered on `1.0.2.1` only after byte-for-byte prologue verification of `local_inventory`, `CreateInvItem`, `EnqueueAddItem`, and `MirrorAdd`, and run under SEH fault guards (`invoke_guarded`) with automatic disable-on-fault latching. Each accepts either a single-cell `ped` (`0` = local player, inventory ID in `0xC0/0xD0/0xB0/0xA3` prefix domain, or handle) or a 16-byte `Ped` handle as `(ped_lo, ped_hi)`:

| Built-In Native | Hash | Signature | Behavior |
|---|---|---|---|
| `VISE::_WARDROBE_ITEM_COUNT` | `0x5649534557524443` (`"VISEWRDC"`) | `(ped) -> u32` | Returns `*(u16*)(ext4 + 0x10)` (capped at `4096`); `0` if invalid/null |
| `VISE::_WARDROBE_GET_ITEM` | `0x5649534557524447` (`"VISEWRDG"`) | `(ped, index) -> u32` | Returns `*(u32*)(*(arr[index] + 0x38) + 0x08)`; `0` if out of bounds or null |
| `VISE::_WARDROBE_HAS_ITEM` | `0x5649534557524448` (`"VISEWRDH"`) | `(ped, item_hash) -> bool` | Linear scan of `Ext4` for `item_hash` (`false` if `item_hash == 0`) |
| `VISE::_WARDROBE_ADD_ITEM` | `0x5649534557524441` (`"VISEWRDA"`) | `(ped, item_hash, slot_hash) -> bool` | Rejects `item_hash == 0`; maps `slot_hash == 0` -> `0xA1212100`; short-circuits to `true` if already owned without consuming a rate slot; caps at `6` grants/tick (logging on throttle); calls `CreateInvItem` + `EnqueueAddItem` under SEH guards |

### 5.3.1 Mod Item and Item-Set Natives (`core/include/vise/native_items.hpp`)

`1.0.2.1` only, offered after byte checks of the item lookup, item factory, GUID map and local inventory functions. Every call runs under `invoke_guarded`; a fault turns them off until restart. Arguments are read as `u64` cells, hashes use the low 32 bits.

| Built-In Native | Hash | Signature | Behavior |
|---|---|---|---|
| `VISE::_ITEM_INFO_ADD` | `0x5649534549494144` (`"VISEIIAD"`) | `(item_hash, template_hash) -> i32` | Hooks the item info lookup (`0x00B1ED80`) so `item_hash` answers with a copy of the template's `0x68`-byte record when the game has none. `1` ready, `0` refused |
| `VISE::_WARDROBE_GRANT` | `0x5649534557475254` (`"VISEWGRT"`) | `(item_hash, slot_hash, mode) -> i32` | Creates the item with the factory (`0x02EBAE30`), inserts it as a wardrobe child and registers it in the inventory GUID map. `slot_hash` required (see below); `mode` reserved, pass `1`. `0` added, `1` already owned, negative refused |
| `VISE::_WARDROBE_SLOT_OF` | `0x5649534557534C54` (`"VISEWSLT"`) | `(item_hash) -> u32` | Slot hash of an owned wardrobe item with that hash, `0` when none |
| `VISE::_ITEM_SET_ADD_LIKE` | `0x564953455341444C` (`"VISESADL"`) | `(item_hash, template_hash) -> i32` | Walks every set and node of the item set db (`*0x0ABB8E50`) and, in each node whose entries list `template_hash` but not `item_hash`, publishes a new entries array with `{item_hash, template tag, 0...}` right after the template. Returns nodes changed by this call (`0` when already done), `-1` not ready / db not loaded, `-2` fault |
| `VISE::_ITEM_SET_ADD_SECTION` | `0x5649534553414453` (`"VISESADS"`) | `(parent_key, new_key, template_key, item_hash) -> i32` | Under every node keyed `parent_key` with no child keyed `new_key`, appends a clone (`0x40` bytes, real node size unconfirmed) of the child keyed `template_key`, rekeyed, with no children and a one-entry list holding `item_hash` (tag from the template's first entry). Returns sections added, `-1` / `-2` as above |

Item set node layout used: `+0x00` u32 key, `+0x18` children pointer array, `+0x20` u16 child count, `+0x28` entries (`0x18` bytes each: u32 item hash, u32 tag, 16 zero bytes), `+0x30` u16 entry count, `+0x32` u16 entry capacity. `+0x22` is assumed to be the child capacity and is raised with the count only when its old value is at least the old count. Arrays are replaced, never edited in place (pointer published before count), and the new memory comes from `VirtualAlloc` and is never freed. Bounds: counts below `4096`, depth below `10`.

### 5.4 `HUD_SHOP_MENU` & `YscArray<u32>` Shop Catalog Helpers

| Function / Item | RVA / Hash | Status | Details |
|---|---|---|---|
| `YscArrayAlloc` | `0x00AEB590` | Binary-Verified (prologue `56 57 48 83 EC 20 85 D2 89`) | Allocates script `YscArray<u32>` buffer |
| `YscArrayCopy` | `0x010752F0` | Binary-Verified (prologue `53 48 83 EC 30 48 85 D2`) | Copies `YscArray<u32>` contents |
| `YscArrayPushU32` | `0x00E5EEE0` | Binary-Verified (prologue `8B 41 08 44 8D 40 01 44`) | Appends a `uint32_t` element (`[rcx+0x08]` length) |
| `YscArraySetElem` | `0x053C7F30` | Binary-Verified (prologue `F6 41 14 01 75 24 4C 8B`) | Sets an element in a script array |
| `YscArrayCommit` | `0x014A2360` | Binary-Verified (prologue `48 89 11 48 8B 05 0E BE`) | Commits array pointer with GC write-barrier update |
| `HUD_SHOP_MENU` catalog/purchase path | `0x4CE02008`; natives `0x04A84980`, `0x03E8B110`, `0x03E8B970`; `CText` RTTI `0x559D2541`, `0xD03E9C7E` | RE Note | Active `HUD_SHOP_MENU` catalog/purchase native paths (see also `sweep-veh-obj-systems-1.0.2.1.md`) |

### 5.5 `CPedMetaPedDrawData` 256-Bit Cull Masks & `0DRP` Pack Pinning

| Function / Layout | RVA / Offset | Status | Details |
|---|---|---|---|
| `CPedMetaPedDrawData::Build` | `0x027BFB60` | Binary-Verified (prologue `41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 28`) | Rebuilds MetaPed draw state (`[rcx+0x3A3] = 3`) |
| `CPedMetaPedDrawData::BuildCullMasks` | `0x027B0490` | Binary-Verified (prologue `55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 38`) | Evaluates cross-layer region cull bitmasks |
| `CPedMetaPedDrawData::BuildSkinMatrices` | `0x0534D620` | Binary-Verified (prologue `41 57 41 56 41 54 56 57`) | Builds skinning matrices for active MetaPed layers |
| `HasKitItem` / `Is0drpMounted` / `Pin0drp` | `0x01A67880` / `0x03E4C5C0` / `0x03E4C840` | Binary-Verified (prologues `48 83 EC 28 E8 27 E7 5F`, `56 48 83 EC 20 89 CE 48`, `41 57 41 56 41 55 41 54`) | `0DRP` pack mount/pinning helpers for `pack_hash != 0` items (`RequestMetaPedAsset` `type_byte = 0x04`) |
| Live cross-layer cull masks | `draw_data = *(*(CPed + 0x28) + 0x150)` -> `cross_arr = *(draw_data + 0x78)`, `cross_cnt = *(u16*)(draw_data + 0x80)`, stride `0xA8` | RE Note | Per entry: `+0x00` `layer_hash` (`0x1`/`0x2`), `+0x0C` `lod_cnt`, `+0x10` `lod_ptr` (stride `0x24`), `+0x04` 256-bit `[u8; 32]` 1-based `_REGION` bitmask |

### 5.6 `CPhotoManager` Fixed 32-Slot `.bss` Layout & `RequestDeleteLocalPhoto`

| Symbol / Area | RVA | Status | Details |
|---|---|---|---|
| `CPhotoManager::RequestDeleteLocalPhoto` | `0x028C0DB0` | Binary-Verified (prologue `56 57 53 48 83 EC 40 89 CF 48 8D 5C 24 30 45 31`) | `bool (uint32_t photo_id)` — resolves both primary (`r8b=0`) and companion (`r8b=1`) descriptors via `0x028BE600` and queues async delete via `0x02895D00`, returning `true` iff both return handle `!= -1` |
| `SAVE_HIGH_QUALITY_PHOTO` | `0x028C0AB0` | Binary-Verified (prologue `56 48 83 EC 40 8B 05 71`) | Enforces the 32-slot local photo cap (`cmp eax, 0x1F; ja`) |
| `GET_MAX_NUMBER_OF_LOCAL_PHOTOS` | `0x03C0B9E0` | Binary-Verified (prologue `56 57 48 83 EC 28 83 79`) | Script native returning `0x20` (`32`) |
| Static 32-entry `.bss` tables | `0x078CCE70..0x078CF180` | RE Note | Fixed 32-slot arrays (`g_PhotoDirectory` `0x078CCE70` stride `0x08`, `g_PhotoDirectoryCount` `0x078CDB80`, gallery tables `0x078CDA80`, `0x078CDDC0`, `0x078CE560`). **Warning:** patching `0x20` upward overflows static `.bss`; use a rolling-headroom pattern that archives `GA411_*`/`GA412_*` files (embedded JPEG starts around offset `~396`) and frees oldest slots via `RequestDeleteLocalPhoto` (`0x028C0DB0`). |
