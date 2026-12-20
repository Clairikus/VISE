# RE notes: the clothing store menu (build 1.0.2.1)

Static reading of the decompiled `shared` / `worldshops` programs (OpenRAGE 0.2.0, read-only,
decompiled into the scratchpad) and of `game_scarlett_master.exe` (image base 0x140000000; every
address is an RVA). Nothing here was run in game yet. Line numbers are lines of that `shared.cs`
decompile (`script decompile ... --entry shared --with-classes`), so they differ from the
wardrobe notes, which used a decompile without `--with-classes`.

## 1. How a clothing store menu opens

- `worldshops` makes one shop object per world shop by type (`func_005986`): `clothing`, `shoe`,
  0x2D628655, 0x5FEF989B, 0xDD94C23E, 0x6DDC7642, 0x3F50F40F all get `type_2CCF5B56286EEAA9`.
  Its `Method_4` wires the shop systems, among them the clothing shop owner
  `type_3F8F10A2FE2014E0` (built by `shared.func_78AAA7`, line 360064).
- Each store's parsed data (`clothing_<area>_<n>_sg<id>`, e.g. `clothing_sb_15_sg13879`) holds one
  point per rack: a position plus a category key (field 0x15906666). The keys are item-set node
  keys under the store root 0x44C6B5A1 and are text keys: 0x67ACB504 "Skinny Jeans", 0x28ABCF3B
  "T-Shirts", 0x9979DEB3 "Straight Jeans", 0x2A8C895A "Baseball Caps", ... There is no counter
  point in that file: every point is a rack with one category.
- Using a rack calls the owner's `Method_36(Cells4 p1, Cells6 p5)` (line 816183). p1 is copied to
  `owner.f_118..f_137` and then into the menu controller `type_8166D6F2160CA6B9` (line 890816) as
  `f_10..f_2F`: `f_10` = store rules key, `f_14` = **category node key of the rack**, `f_1C`/`f_20`
  = optional set override (male/female), `f_28` = flags.
- The item set (shop type) is picked in `owner.Method_29` (line 816466):
  `male ? (override ?: 0x39C5D33F) : (override ?: 0x9D28EA9C)`. Both sets have root 0x44C6B5A1
  with about 240 leaf lists (catalog_shop_sp). The wardrobe sets are 0x584369CB (Jason) /
  0xD1F7F979 (Lucia) with root 0x8B4AFEEF `menu_wardrobe`; 0xD1F7F979 is not a store set.
- Controller `Method_10` (line 891470): with `f_14 != 0` it calls tree `Method_9(f_14)` (navigate
  into that node, refused for "item list" kinds), so **a rack opens its own list directly**. With
  no children there are no tabs (`Method_9` -> `func_20F359`); with children, the children become
  tabs (`func_68DA3C` with predicate `func_6D2EB1`). At the root, children other than `f_14` are
  dropped (`p4 == 0x44C6B5A1 && f_14 != 0 && f_14 != p2`).

## 2. Which items a list shows (and which tabs)

`Method_7` (line 891766) walks the list entries; kind-0 entries go through
`func_77B02C(..., p9 = 1)` (line 356598). An entry stays when:
1. `_ITEMDATABASE_IS_KEY_VALID(h)` (or IS_BUNDLE_VALID) - our item-info hook covers mod items;
2. `_NETWORK_TRY_ACCESS_TUNABLE_BOOL_DEFAULT_CONTEXT(h, true)` - true by default;
3. `UNLOCK_IS_VISIBLE(h)` - hooked true for mod items (native_items.cpp);
4. **`_ITEMDATABASE_IS_SOURCE_LIST_ITEM(h, set, store rules key f_18, list node key, 0)`**
   (0xD790C2F4B1F419C5, handler 0x03E8E090, impl **0x03E9B220**).
A tab (child node) is kept by `func_6D2EB1` (line 323428) when at least one entry under it passes
the same four checks.

IS_SOURCE_LIST_ITEM impl 0x03E9B220 (`db = *(base+0x0ABB8E50)`):
- source list for the set: `0x03E9B3A0(db+0x20, u16 db+0x28, set)`, record stride 0x18, entries
  `{u32 item, u32 node key}` at +8, u16 count +0x10. With a node key the pair must match,
  without one the item alone.
- then the store rules record `0x03E9B3F0(db+0x30, u16 db+0x38, rules key)` (stride 0x28): if the
  item was listed, an exclude list at +0x18/+0x20 can drop it; if not, an include list at
  +0x08/+0x10 can add it. No rules record: the source-list answer stands.
- Its only caller is the native handler, so a hook there affects scripts only.
Mod items are in no source list, so this is the check that hides them in stores.

## 3. Price

- The menu and the purchase read the item's acquire costs:
  `_ITEMDATABASE_GET_ACQUIRE_COSTS_COUNT` (handler 0x03E8D040, impl 0x020A0680) and
  `_ITEMDATABASE_GET_ACQUIRE_COST_BY_INDEX` (0x03E8CFD0 -> 0x01906B70 -> 0x01906B90, variant via
  0x01907320). Script side: `type_DC420016D7B8E81B.Method_12` (line 1550012) builds the list,
  `type_038FA463B2307109.Method_76` (line 518127) picks the cheapest cost the player can pay
  (currency `currency_cash` = 0x7C407083; cost ids 0x82F1E033 skipped, 0x3B79583B special).
- Table: `db = *(base+0x0ABB9AA8)`, records at db+0x30, u16 count db+0x38, stride 0x28, sorted by
  u32 item hash. Record: +0x18 variants, u16 count +0x20 (+0x22 cap). Every reader in the exe
  (0x01907320, 0x020A0680, 0x01D1D9F0, 0x01DF7560, 0x02ED2440, 0x02ED26F0, 0x02ED3F80,
  0x02ED4FA0, 0x02EE5D10, 0x02EE6090, 0x03339860, 0x03E9D090, 0x03E9DAD0) reads only +0 and
  +0x18/+0x20, binary-searching inline. The inventory transaction code (0x02ED....) finds the
  variant by cost id with 0x03339930 (linear, stride 0x30).
- Variant (0x30): +0 u32 cost id, +8 u32, +0x10 currencies `{u32 currency, u32 amount}` with u16
  count +0x18, +0x20 unlock requirements with u16 count +0x28 (all must be UNLOCK_IS_UNLOCKED).
- Since readers are inline, the price is added to the table itself (not hooked): a copy of a
  cash-only record with one variant of one cash entry, inserted into a fresh sorted array.

## 4. Purchase

- Buying goes through the clothing component `type_0A72FDD31C2E680C` (line 553240), `Method_17`:
  wardrobe GUID at slot 4, slot from `func_03747A(item)`, then the inventory transaction
  `f_8.f_30.Method_30(..., cost id, ..., 0x05A6C39D, ..., Hash("wardrobe"))`. The cost id comes
  from `Method_77` (cheapest payable cost, step 3). The engine side applies the transaction with
  the item factory 0x02EBAE30, which knows mod items through the item-info hook, and takes the
  cash by the cost record. After success the controller's callback `func_90EF61` (line 891540)
  equips it.
- Nothing in the purchase path was found that needs more than steps 2 and 3, but this is the part
  with the least certainty: if the transaction is refused, the log shows the glove listed and
  priced but not owned after buying.

## 5. Preview

Same preview code as the wardrobe (the controller puts the selected item on the ped through the
clothing component); the wardrobe already showed the real glove model for 0x20F4D4A8. The camera
zone comes from the item's category (the clone keeps the watch's 0x4A82D6BD -> wrist camera).

## 6. What VISE does (native_store.cpp)

- `VISE::_STORE_ITEM_ADD(item, cash_price, template)` (0x5649534553544941): JumpHook on
  0x03E9B220 (`41 56 56 57 55 53 48 83 EC 20`, move_len 6) answering yes for the item; price
  record cloned from `template`'s record when it is cash-only, else the first cash-only record,
  with +0x08..+0x17 zeroed, one variant (copy of the template variant, currencies = {cash, price},
  no unlocks), all from the game allocator 0x04D9C140; put back once a second if the table is
  rebuilt (`keep_native_store`).
- `VISE::_ITEM_SET_ADD_TO_NODE(node_key, item)` (0x564953455341544E): appends the item to every
  node with that key (the lists racks open).
- `VISE::_STORE_ITEM_INFO(item)` (0x5649534553544946): logs listing, price record and hook hits.
- With `_ITEM_SET_ADD_SECTION(0x44C6B5A1, 0x474C4F56, 0xD5605A54, glove)` a "Gloves" list also
  exists under the store root; it only shows where the menu opens at the root (no rack does).

## 7. Open points

- No rack has a "counter" category, so "at the counter" is not available as data: today the glove
  shows at the racks whose list it was added to (Watches 0xD5605A54, Jewelry 0xFAF3C3BD, Baseball
  Caps 0x2A8C895A, Hats 0x48C6D7C5 in the probe). A "Gloves" rack of its own needs a new rack
  point (game data) or a way to open the menu with `f_14 = 0x474C4F56` from a mod prompt.
- Persistence of the bought item across save/load (hash unknown to the game before the mod runs).
- The store rules key `f_10` and set overrides were not mapped per store.

## 8. Test (one session)

1. Install a build with the store natives and a test script that calls them (the development probe `store_test.luau` is not part of VISE).
2. Load a save as Jason; wait for `store_test: rack ... -> N` lines (N >= 1) and `store add -> 1`
   (2 = cost table not loaded yet, priced within a second by the tick keeper).
3. Go into any clothing store, use the Watches, Jewelry, Baseball Caps or Hats rack: "Work Gloves",
   $45, should be in the list and preview on the hands. Buy it.
4. Log every 10 s: `_STORE_ITEM_INFO` (record present, currency 7C407083 amount 45, source-list
   hits) and `owned true` after buying; the glove then shows in the wardrobe Gloves tab.
Offline: `vise-mod-test <folder with store_test.luau + tests/store_test.test.luau> --lib scripts/lib
--natives profiles/natives.1.0.2.1.json` (the VISE natives are not in the offline host, so the test
checks loading and the retry path only).

## 9. Opening the menu on demand (2026-12-19, static reading only)

Decompiled program 0xE47A9882 (`hash_23eb42804f0887fa` in story000_script.rpf; it holds the
world-shop classes worldshops imports):
- Each rack is a script object `type_05176D361A674C1E` (f_8 position, f_18 data, **f_20 category
  key**, f_24 gender filter 0xB7272037/0x294A7B74, f_28 flags), deserialized from the store data.
- `func_08DA16(shop, rack)` registers the rack with the shop's interaction manager
  (`type_9ED95A417C267AAA.Method_7`: a script area sphere `_CREATE_SCRIPT_AREA`, radius 4/7/8 m + 1,
  event trigger 0x7D8F4882) with callback closure `func_08288D(ped, action)`.
- `func_08288D` -> closure `func_01B401` builds `Cells4 {f_0 set override, f_4 = rack.f_20
  (category), f_8, f_C, f_10, f_18 flags, f_1C}` and calls the clothing owner's
  `Method_36(Cells4, Cells6)` (interface type_5FE0777DE2B10709). Category 0 would open the root.
- The menu tree `type_2E1A20DF6390F3AF` is created anew each time a menu opens
  (owner `Method_29`: `new type_2E1A20DF6390F3AF(set, ...)`); its constructor walks the item set
  with native 0xFFE079C8E451C6C2 and keys nodes by the key read from the engine node (+0).
Conclusion: the store menu is opened only by script code with a script-side category; no native
or engine data path opens it, and VISE cannot run script functions. What VISE can change is the
item set data the menu reads when it is built and the IS_SOURCE_LIST_ITEM answer.

`VISE::_STORE_OPEN_SECTION(node_key, seconds)` (0x564953454F50534E, "VISEOPSN") uses that: it copies
the section's entries into every item list under the store root (tag 0xD3B360C4 lists, no children;
arrays replaced via the game allocator, like _ITEM_SET_ADD_TO_NODE) and, while it runs, the
source-list hook answers yes for mod store items and no for every other item in those lists. Any
rack then opens a list of the section's items in the game's own menu (header = the rack's own
category name). Outside the redirect the copies answer no. The time is stretched by 20 s on every
answer given while it runs (a menu being built), capped by the caller's seconds (max 900).
Untested in game.

## 10. Lock / "Can't wear with current outfit" (2026-12-19, static reading)

- Row builder `func_77B02C` (shared.cs 356598, p9 = 0 pass): row flag bit 1 = `local_6 | local_13`
  (`func_1FFBCA(&f_8, 1, ...)`, line 357034). `local_6` = row f_98 or item kit/outfit missing
  (`func_378981`); `local_13` = 1 when `type_4A3179E2EC3F1911.Method_5(item, 0, 0, owned ? 8 : 0)` is -1.
  That interface call is the preview ped `type_1037076E8972316D.Method_54` -> `func_80C7FB` (382237):
  kit path -> `func_75FB8C` (349143) -> `func_75FA62` -> `MISC::_FORCE_APPLY_OUTFIT(_AND_OVERRIDES)_FROM_COLLECTION_TO_PED`
  (handlers 0x03E84630 / 0x03E845B0, impls 0x03EB3960 / 0x03EB39E0); false -> -1.
- Item panel `func_865322` (401747): `f_18 = 1` when `Method_15` (= class `Method_64`, current preview
  collection via `func_5E2E28`) is -1; text callback `func_62B90F`: p5 -> text **0x155B2E97** (the
  "can't wear with current outfit" line), bit 1 without it -> 0x6C2DAE3F.
- Status hash `func_62BDC4` (289568): owned -> 0 / 0x69E7F78F (worn); not owned and no wardrobe record
  -> 0x291EAB0E (normal "for sale"); wardrobe record with out+0x28 == 0 -> 0xF4CA9D83.
- Watch-category items (0x4A82D6BD, the clone's category) get flag 65536 (`func_5E48F7`): the preview
  builds the outfit with and without stripping items whose kit "pedappearance" has 0x5CD925A4
  (`func_5E7685`), and the panel needs the unstripped build to succeed (`func_5E2E28`).
- Fork: native_store.cpp hooks the two impls (prologue `56 57 53 48 83 EC 40|50 89 CE`, 7 bytes moved)
  and answers yes when the kit (low 32 bits of arg 2) is a mod store item and the game said no; the
  tick logs "VISE store outfit fit: N checks of mod kits, M refused by the game and allowed (last kit,
  variant, flags)". Untested in game.

## 10. Opening a rack's menu from the counter (2026-12-19, static reading only)

- A rack, while the player is inside its script area, is an engine interaction group
  `_REGISTER_INTERACTION_GROUP(0xAF7C55A7, rack position, ...)` with a browse option
  `_ADD_INTERACTION_OPTION(group, 0x86466347)` labelled with the rack's category
  (shopsys `type_70D17EEFCE4EA991.func_020118` / Method_14); Method_23 unregisters it on leaving.
- The same rack object also listens (func_0573E4) for the script event type with subscription hash
  0x1F998B4D (`type_2AAE2E492612D4BA`): `func_01FB1B` takes `{entity handle, vec3, action}` and, when the
  position is within 0.5 m of the rack and the action matches the option (or is 0), calls the rack's
  "used" callback `f_58(this, action)` = worldshops `func_08288D`, the same path as the button press.
- The game's own gun shop tutorial opens a shop menu this way: `gunshoptutorial func_003C44` builds that
  Cells6 and calls `SCRIPT::_SUBMIT_SCRIPT_EVENT(&data, typeof(type_2AAE2E492612D4BA), &player mask)`.
- `_SUBMIT_SCRIPT_EVENT` handler 0x04465310 ignores the mask; it passes data and the type object's
  type info (+0x10) to 0x012CB0F0, which reads the type id at info+0x18 and the size at info+0x70 and
  queues the event (0x012CB120 -> 0x01F9FBE0 copies up to 0x1B0 bytes into a zeroed buffer).
- Not proven: that info+0x18 holds 0x1F998B4D (the subscription key; script event types subscribe with
  `Hash("EVENT_NAME")`, so this is the type's name hash). If it is wrong the event reaches nobody.

`VISE::_STORE_RACKS_WATCH` / `VISE::_STORE_COUNTER_OPEN` (native_counter.cpp) use this: hooks on the
group/option/label/unregister handlers record live racks (logged once each: group, position, category);
the counter native narrows a running `_STORE_OPEN_SECTION` to the nearest rack's list
(`store_redirect_only`) and submits the event through the handler with a built type info
{+0x18 = 0x1F998B4D, +0x70 = 0x30}. Untested in game.
- nativeui.17 test: the fit hook saw only owned gloves (0 refused), so the lock comes earlier: kit existence.
  `func_378981` and `func_5E5D5D` need `MISC::_DOES_KIT_EXIST(0, kit)` (impl 0x01A67880 -> kit store lookup
  0x00065FB0). Kits of NPC gloves exist only while their model outfit is streamed in (the mod streams it with
  `VISE::_REQUEST_MODEL_OUTFIT` before dressing). Gloves from Jason's own model (player_story000_01) and gloves
  already streamed work; the rest are locked. New: `VISE::_STORE_KIT_LOADED(item)` (0x56495345534B4954,
  "VISESKIT") -> 1/0/-1, and a log line per item while the store shows mod items
  ("VISE store kit X: loaded / NOT loaded").
