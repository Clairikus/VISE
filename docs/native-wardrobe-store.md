# Mod clothing in the game's own wardrobe and clothing stores

Natives that let a mod add **new clothing items to the game's own menus**: an item record for an
item hash the game has none for, a place in the wardrobe (next to an existing item, or in a new
section), a name, the item itself in the player's wardrobe, and a price on the racks of the
game's own clothing store menu (opened at a rack or from the store counter). The first mod that
uses them is Purchasable & Wearable Gloves, which puts gloves in **Wardrobe > Accessories > Gloves**
and sells them in clothing stores.

Code: `core/src/native_items.cpp`, `core/src/native_store.cpp`, `core/src/native_counter.cpp`
(headers in `core/include/vise/` describe every native in detail). Reverse-engineering notes:
[re-notes-wardrobe-sections.md](re-notes-wardrobe-sections.md),
[re-notes-wardrobe-tabs.md](re-notes-wardrobe-tabs.md),
[re-notes-store-menu.md](re-notes-store-menu.md).

## Safety and compatibility

- **No game files.** Everything happens in memory while the game runs: new item records, menu
  entries, price records and a few in-memory hooks (installed the first time a mod calls the
  native that needs them). Close the game and it is gone, with one exception:
- **The game may save what mods add.** An item given with `_WARDROBE_GRANT` is a real wardrobe
  item, so the game writes it into the save. `_ITEM_INFO_PRELOAD` lists such items in
  `vise_item_preload.txt` (next to `vise_core.dll`) so they are known again before the next
  save loads; without that, the game's loader drops saved items it has no record for.
- **Game build 1.0.2.1 only.** Every function these natives call or hook is checked byte for byte
  at start-up. On any other build, or if a byte differs, the natives are not offered and
  `vise.log` says which group was left out. Mods then see the natives as missing and can fall back.
- **Faults turn the natives off.** Every call that touches game memory runs under VISE's fault
  guard. A fault is logged with the step and address, and that group of natives answers "not
  ready" until the game restarts. The game keeps running.
- **Tables are copied, never edited in place.** Sorted game tables and item set arrays get a new
  array with the added entry; the pointer is published before the count and the old array is
  left alone, since the game may still hold it. New memory is never freed.
- **Item UI data goes in together.** The UI table has about 22,400 entries, so one copy is about
  1 MB. New items and names are gathered and put in with one copy about four times a second; an
  item's menu name and icon can therefore appear up to a quarter second after `_ITEM_INFO_ADD` or
  `_ITEM_SET_NAME` returns. `vise.log` shows each copy and the game memory left.

When the natives are there, `vise.log` says at start-up:

```text
VISE::_ITEM_INFO_ADD / _WARDROBE_GRANT / _WARDROBE_SLOT_OF / _ITEM_SET_ADD_LIKE / _ITEM_SET_ADD_SECTION / _TEXT_SET / _ITEM_SET_NAME ready
VISE::_STORE_ITEM_ADD / _ITEM_SET_ADD_TO_NODE / _STORE_ITEM_INFO ready
VISE::_STORE_RACKS_WATCH / _STORE_COUNTER_OPEN ready
```

### Living next to other VISE features

- **Text.** `VISE::_SET_TEXT_LABEL` (text_labels.hpp) changes the words of a label the game
  already has. `VISE::_TEXT_SET` also serves **new** label hashes (a new wardrobe section title,
  an item name), so it hooks the plain text lookup `0x0375D280`. That is a different function from
  the LocalizedText lookup `0x037580D0` that the game UI framework hooks; the two hooks do not
  overlap. A label given words by both answers `_TEXT_SET`'s words on the plain path.
- **Wheel items** (item_catalog.hpp) insert rows into the item records (`0x0ABB75A0 + 0x58`),
  looks (`+0x110`) and acquire-cost (`0x0ABB9AA8 + 0x30`) tables. `_ITEM_INFO_ADD` adds the
  item's UI entry to the same looks table and `_STORE_ITEM_ADD` adds a cost record to the same
  cost table, in the same copy-and-publish way, on the script thread. Each takes the table as it
  finds it, so rows added by the other stay. Item records are not inserted: `_ITEM_INFO_ADD`
  answers for its items from a hook on the record lookup `0x00B1ED80` only when the table has
  no record. `keep_native_items` / `keep_native_store` (about once a second) put entries back if
  the game reloaded a table. The wheel catalog's shutdown restore only touches a table whose
  current array is its own.

## Natives

Call them from Luau with `vise.native.call("<name or hash>", "<sig>", ...)`. Item hashes are the
game's 32-bit item hashes; only the low 32 bits of each argument are used. Words are passed as a
buffer holding NUL-terminated UTF-8 text (1 to 255 bytes, no control characters).

### Items and wardrobe

| Native | Hash | Signature | Returns |
|---|---|---|---|
| `VISE::_ITEM_INFO_ADD` | `0x5649534549494144` | `u64 item, u64 template -> i32` | `1` the item has a record (cloned from the template, with its UI data and tint entries), `0` refused |
| `VISE::_ITEM_INFO_PRELOAD` | `0x5649534549505245` | `u64 item, u64 template -> i32` | lists the item for registration before the save loads from the next game start (`template` `0` takes it off); `1` done, `0` file not written, `-1` not ready |
| `VISE::_WARDROBE_SLOT_OF` | `0x5649534557534C54` | `u64 item -> u32` | slot hash of an owned wardrobe item with that hash, `0` when none |
| `VISE::_WARDROBE_GRANT` | `0x5649534557475254` | `u64 item, u64 slot, u64 mode -> i32` | puts the item in the player's wardrobe (`mode`: pass `1`); `0` added, `1` already owned, negative refused |
| `VISE::_WARDROBE_GRANT_V` | `0x5649534557475256` | `u64 item, u64 slot, u64 mode, u64 variant -> i32` | the same, with the item's saved variant |

`_WARDROBE_GRANT` errors: `-1` not ready, `-2` the player's wardrobe was not found, `-3` the item has
no `_ITEM_INFO_ADD` record, `-4` the item factory refused it, `-5` the wardrobe refused it,
`-6` faulted (item natives now off), `-7` slot `0`, `-8` / `-9` / `-10` the inventory GUID map
could not take it, `-11` the item's GUID belongs to an item of another hash. A granted item gets the
GUID `{0x8000000000000000, 0x56495345_<hash>}`, the same every time for one item.

### Menu lists (item sets)

| Native | Hash | Signature | Returns |
|---|---|---|---|
| `VISE::_ITEM_SET_ADD_LIKE` | `0x564953455341444C` | `u64 item, u64 template -> i32` | adds the item right after the template in every list holding it; lists changed, `-1` not loaded yet, `-2` faulted |
| `VISE::_ITEM_SET_ADD_SECTION` | `0x5649534553414453` | `u64 parent_key, u64 new_key, u64 template_key, u64 item -> i32` | under every node `parent_key`, a copy of section `template_key` keyed `new_key` holding only the item; sections made, `-1` / `-2` as above |
| `VISE::_ITEM_SET_ADD_TO_NODE` | `0x564953455341544E` | `u64 node_key, u64 item -> i32` | appends the item to every list keyed `node_key`; lists changed, `-1` / `-2` as above |

### Buying

The purchase transaction checks the unlock table itself (`0x02EC3CA0`), not through the
`UNLOCK_IS_*` natives. Mod items have no unlock record, so without an answer there a purchase fails
with `0xB1362542`. `_ITEM_INFO_ADD` hooks the check and answers yes for registered items only.

### Text

| Native | Hash | Signature | Returns |
|---|---|---|---|
| `VISE::_TEXT_SET` | `0x5649534554585354` | `u64 text_hash, buf words -> i32` | every plain text lookup of `text_hash` answers the words (new or existing hashes); `1` set |
| `VISE::_ITEM_SET_NAME` | `0x56495345494E414D` | `u64 item, buf words -> i32` | names an `_ITEM_INFO_ADD` item (its UI name labels point at `joaat("vise_item_<8 hex>")`); `1` done, `-3` item not added, `-4` text hook refused |

### Clothing store

| Native | Hash | Signature | Returns |
|---|---|---|---|
| `VISE::_STORE_ITEM_ADD` | `0x5649534553544941` | `u64 item, u64 cash_price, u64 template -> i32` | puts the item on sale in every store list that holds it, with a cash price record; `1` priced, `2` priced once the cost table loads, `3` the game's own price kept, `4` on sale without a price, negative refused |
| `VISE::_STORE_OPEN_SECTION` | `0x564953454F50534E` | `u64 node_key, u64 seconds -> i32` | brings a store section to the racks for up to 900 s (`0` ends it); rack lists that show it, `0` ended, `-1` not ready, `-2` fault, `-3` no such section |
| `VISE::_STORE_RACKS_WATCH` | `0x56495345524B5754` | `-> i32` | starts recording clothing store racks as the shop script registers them; racks known now, `-1` hooks off |
| `VISE::_STORE_COUNTER_OPEN` | `0x56495345434E5452` | `f32 x, f32 y, f32 z, f32 max_dist -> i32` | opens the store menu of the nearest rack holding the running `_STORE_OPEN_SECTION` copies, as the game's own rack does; `1` sent, `0` no rack in reach, `-1` not ready, `-2` fault, `-4` no redirect running |
| `VISE::_STORE_ITEM_INFO` | `0x5649534553544946` | `u64 item -> i32` | diagnostics in `vise.log`; source-list answers given, `-1` not on sale |
| `VISE::_STORE_KIT_LOADED` | `0x56495345534B4954` | `u64 item -> i32` | `1` the item's clothing kit is loaded, `0` not (the store locks it), `-1` unknown |
| `VISE::_STORE_ITEM_SHOW` | `0x5649534553545348` | `u64 item, u64 on -> i32` | `on` `0` takes a `_STORE_ITEM_ADD` item out of every store list, `1` puts it back (it stays registered and priced), so each store can sell its own selection; `1` done, `0` not added, `-1` not ready |

The store menu shows an item only if the outfit fit check accepts its kit; for mod store items
`_STORE_ITEM_ADD` hooks that check (`0x03EB3960` / `0x03EB39E0`) and answers yes when the game
refuses only because the item is new to it.

### Read-only

| Native | Hash | Signature | Returns |
|---|---|---|---|
| `VISE::_ITEM_INFO_FIND` | `0x564953454954464E` | `u64 item -> u64` | address of the item's record, `0` when the game has none |
| `VISE::_ITEM_INFO_COUNT` | `0x5649534549544354` | `-> u32` | number of item records |
| `VISE::_ITEM_INFO_HASH_AT` | `0x5649534549544841` | `u32 index -> u32` | item hash at a sorted index |
| `VISE::_GAME_IMAGE_BASE` | `0x5649534547424153` | `-> u64` | load address of the game executable (for `vise.memory.read`) |
| `VISE::_GAME_MEMORY` | `0x564953454D454D47` | `-> i32` | MB of the game's main memory still free, `-1` unknown; for logs, the game closes when none is left |

## Typical use

[`scripts/lib/wardrobe_shop.luau`](../scripts/lib/wardrobe_shop.luau) wraps the calls below: register an item, put it in a section, price it, and open the store. See [Wardrobe and clothing store SDK](ui/wardrobe-shop-sdk.md).

As in the gloves mod, each session (records and menu entries last until the game closes):

1. `_ITEM_INFO_ADD(item, watch)`: the item gets a record cloned from a watch; `_ITEM_SET_NAME`
   gives it its name, `_ITEM_INFO_PRELOAD(item, watch)` keeps a saved copy loading next time.
2. `_ITEM_SET_ADD_SECTION(0x022D877B, 0x474C4F56, 0xDBE270F9, first_item)` makes a section
   (key `"GLOV"`) under Wardrobe > Accessories, copied from the Watches section, and
   `_TEXT_SET(0x474C4F56, "Gloves")` titles it; later items go in with
   `_ITEM_SET_ADD_LIKE(item, first_item)`.
3. `_STORE_ITEM_ADD(item, price, watch)` puts it on sale; `_STORE_RACKS_WATCH()` at start, then
   `_STORE_OPEN_SECTION(section, seconds)` and `_STORE_COUNTER_OPEN(x, y, z, 0)` at the counter
   open the game's own store menu on the section.
4. After the purchase, `_WARDROBE_GRANT(item, _WARDROBE_SLOT_OF(watch), 1)` puts it in the wardrobe.

## Credits

Item, wardrobe and store natives by Clairikus. Item hashes and wardrobe categories come from the
Kerosene wardrobe catalogue (MIT) already used by VISE Menu.
