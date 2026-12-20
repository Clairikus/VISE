# RE notes: wardrobe sections, item UI data, text lookup (build 1.0.2.1)

Static analysis of `game_scarlett_master.exe`. Image base 0x140000000; every address is an RVA.
Nothing here was verified at runtime. Check the bytes before you patch anything.

Script native calling convention, as seen in every handler: `rcx = ctx`. `[ctx]` is the args pointer,
with 8-byte slots. `[ctx+8]` is the return pointer and `[ctx+0x10]` is the arg count. Each handler takes
lock 0x4b40 and tail-jumps to unlock 0x04D9DAB0.

## 1. Item set database (wardrobe tree)

`db = *(base+0x0ABB8E50)`. Item sets are at db+0x10 (ptr) with a u16 count at db+0x18, stride 0x28,
and are found with a binary search, `0x05EBBD30(ptr, count, setHash)`.
The same db object also holds:
- db+0x20/+0x28: the source-list table, searched by 0x03E9B3A0 (GET_ITEM_SOURCE_LIST, IS_SOURCE_LIST_ITEM).
- db+0x30/+0x38: the pathset table, searched by 0x03E9B3F0 (GET_ITEM_SOURCE_RULES).

Bundles use a different db, `*(base+0x0ABB9AA8)`, looked up by 0x033397F0. IS_BUNDLE_VALID (0x03E9B4A0)
only tests that lookup for != null. It reads nothing from the set tree.

Set record (0x28 bytes):
| off | type | meaning |
|---|---|---|
| +0x00 | u32 | set hash |
| +0x08 | Node** + u16 count (+0x10) | root children (atArray pattern: ptr, u16 count, u16 cap?) |
| +0x18 | Entry* + u16 count (+0x20) | entries of the set root |

Node (fields the game code reads):
| off | type | read by |
|---|---|---|
| +0x00 | u32 key | every lookup |
| +0x04 | u32 ? | GET_ITEM_SUBSETS: copied out as part of the qword at +0 |
| +0x08 | qword ? | GET_ITEM_SUBSETS: copied out |
| +0x10 | u8 ? | GET_ITEM_SUBSETS: copied out |
| +0x18 | Node** | children array |
| +0x20 | u16 | children count (+0x22 is probably the u16 capacity; no code reads it) |
| +0x28 | Entry* | entries (0x18 bytes each: u32 item hash, u32 tag, 16 zero bytes) |
| +0x30 | u16 | entry count (+0x32 is the capacity) |

No native reads anything else in the node. +0x04, +0x08 and +0x10 are not interpreted in C. They go
straight to the script, so they are probably the section label hash, icon or sort data.
To check: dump the Watches node (key DBE270F9) and its siblings at runtime, and compare +4/+8/+0x10 with
known text hashes (use the text hook below) and with the Watches slot hash 01ADD2EE.

### _ITEMDATABASE_GET_ITEM_SUBSETS (0xFFE079C8E451C6C2)
- Handler 0x03E8DD30 calls `0x03E9B500(u32 setHash, ScriptArray* path, u32 unused)` and returns an array handle (qword).
- `path` is a script array of u32 keys: count is u32 at +8, stride is u32 at +0x10, element i is at
  `path+0x28+i*stride`. A null or empty path returns the set root's children.
- Node walk is 0x03E9B730(&record+8, path). For each key it does a linear search of the current children
  array `{Node** at +0, u16 count at +8}` for `node->key == path[i]`, then moves on to `&node+0x18`.
  It returns a pointer to the last node's children atArray. Any miss returns 0, and the native then returns 0.
- Output: a new array (0x00AEB590(0, count, type)) with element type hash 0x2EDD09A5759E9250. For each
  child node, it allocates an element (0x007CD470) and sets:
  `elem+8 = *(u64*)(node+0)`, `elem+0x10 = *(u64*)(node+8)`, `elem+0x18 = *(u8*)(node+0x10)`.
  It then appends the element (0x00E5EEE0). The order is the order of the children array.

### _ITEMDATABASE_GET_ITEM_SET_ENTRIES (0x5A40EA054C33F259)
- Handler 0x03E8DA00 calls `0x03E9BF10(out16, u32 setHash, u32 nodeKey, u32 unused)` and copies 16 bytes to the return.
- Return value is a span `{Entry* ptr, u32 count, u32 stride = 0x18}`.
- nodeKey == 0 returns the record's own entries (+0x18/+0x20).
- Otherwise it does a recursive depth-first search (0x0333A7E0(node, key)) over every root child and its
  children for the first node with that key, and returns `node+0x28` and `u16 node+0x30`. **A new node
  key must be unique in the whole set.** The path is not involved.

### _ITEMDATABASE_GET_ITEM_SUBSET_ENTRIES (0xD6970931B37304B3)
- Handler 0x03E8DCC0 calls `0x03E9B7A0(out16, setHash, ScriptArray* path, u32)` and returns the same span.
- The path walk is 0x03E9B820. It follows the path from the root and returns `&lastNode+0x28`. An empty
  path returns the record entries.

### Adding a "Gloves" node under Accessories (022D877B)
1. Allocate 0x40 bytes or more and copy the Watches node into it. Set +0 to the new unique key.
   Point +0x18/+0x20 at an empty children array (ptr 0, count 0). Point +0x28 at a new entry array with one
   entry `{gloveHash, tag copied from a watch entry, 0...}`, with count 1 and cap 1.
   Change +4/+8/+0x10 only after you know what they mean (label or icon hash).
2. The Accessories children array cannot grow in place, because no game code ever reallocates it.
   Allocate a new Node* array of count+1, copy the old pointers, append the new node, then swap the ptr
   and write the u16 count (+ cap at +0x22). Keep the old array; do not free it.
3. Teardown: 0x03338AB0/0x03338930 destroy the db objects with the game allocator. To survive a db
   unload or reload, allocate with the game allocator: `0x04D9C140(align, size)` (it becomes
   0x04D9C160(size, align); seen called as align 8). Free is `0x04D9C130(ptr, ...)`. You can also restore the
   original pointer, count and cap before a teardown. The script reads the tree live on every call, so the
   change shows up the next time the wardrobe is opened.

## 2. Text lookup (label hash to string)

Chain:
- `0x010FBF80(u32 hash, bool emptyIfMissing) -> const char*`. This is the common entry point with 70+
  callers. It builds ctx `{0, 0xFFFFFFFF}` (the default text store) and calls:
- `0x00B85CF0(ctx*, u32 hash, bool emptyIfMissing) -> const char*`. It takes lock 0x4b40 and calls
  0x0375D280(ctx, hash, 0). On null it returns "" (rva 0x0678D1BB) if the flag is set, otherwise null.
- **`0x0375D280(ctx*, u32 hash, u8 rawHash) -> const char*` (null if missing)**. Every string lookup
  goes through this function, including DOES_TEXT_LABEL_EXIST (0x044BDC40 -> 0x01CD5270, which passes
  rawHash = 1), 0x012B7D00 and 0x0375E5F0.
  It calls 0x037580D0(ctx, hash, rawHash, 0) to get a localized-text object, then calls that object's
  vtable +8 with a 0x20-byte builder (0x00C3F620 init). It returns the builder's `char*` at +0x18.
  - If rawHash is 0, the hash is first remapped through 0x037582F0 (an alias/variant table).
  - The strings are UTF-8/char: callers count spaces byte by byte (0x01D02B80).
- Lower layers: 0x037580D0 is the text-store find. It walks the loaded text blocks through 0x03758400,
  and per block 0x004FFE10(blockHandle, hash) does a Swiss-table lookup that returns a text object, not a
  string. 0x037580D0 also has a separate caller, 0x00C3F5D0 (formatted/LocalizedText path, HUD::_CREATE_LOCALIZED_TEXT*).

JumpHook target: **0x0375D280**
- First 16 bytes: `56 57 53 48 83 EC 40 45 31 C9 31 F6 E8 3F AE FF`
- Prologue: `push rsi; push rdi; push rbx; sub rsp,0x40`, with no RIP-relative instruction.
  **Safe move_len = 7.** (The next instructions are `xor r9d,r9d` (3) and `xor esi,esi` (2); the call
  at +0x0C must not be moved.)
- Signature: Win64, `const char* __fastcall(void* ctx, uint32_t hash, uint8_t rawHash)`. Return your
  own static UTF-8 `char*` for mod hashes, and call the trampoline for everything else.
- This hook does not cover the 0x00C3F5D0 LocalizedText object path. If some UI only uses that path,
  hook 0x037580D0 as well. It returns a text object, so you would need a fake object. Prologue
  `41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 78`; move_len 8.
- Alternative with fewer callers: 0x00B85CF0 (`41 57 41 56 56 57 53 48 83 EC 20 4C 8D 35 ..`). Its
  move_len is 7; the `lea r14,[rip+..]` at +0x0B must not be moved. It misses DOES_TEXT_LABEL_EXIST.

## 2b. FILLOUT_ITEM_INFO and FILLOUT_UI_DATA

### ITEMDATABASE_FILLOUT_ITEM_INFO (0x4023EC4D016F5443)
Handler 0x03E8CF10 calls `0x020A0750(u32 hash, out*, u32 unused) -> bool` (`info = 0x00B1ED80(mgr, hash)`).
Only the low 32 bits of arg0 are used. The script passing `hash | 1<<32` makes no difference.
| out | src (info = entry+8) |
|---|---|
| +0x00 u64 | info+0x08 (u32 item hash, then u32 info+0x0C: this is the "1" the script carries in the high dword) |
| +0x08 u32 | info+0x10 (category hash, e.g. C2286F01) |
| +0x0C u32 | info+0x18 (flags dword; byte +0x18 bit6 becomes item+0x44 bit2) |
| +0x10 u64 | info+0x20 |
| +0x18 u64 | info+0x28 (hash again, plus +0x2C) |
| +0x20 u32 | info+0x14 |
There are no text or icon fields here. A clone returned by a 0x00B1ED80 hook satisfies this native.

### _ITEMDATABASE_FILLOUT_UI_DATA (0x2398539F4790833D)
Handler 0x03E8CF70 calls `0x01A87A70(u32 hash, out*)`. The native always returns 1.
- It uses its **own** table, not the 0x00B1ED80 lookup: `mgr = *(base+0x0ABB75A0)`, entries at
  `[mgr+0x110]`, u16 count `[mgr+0x118]`, stride 0x30, sorted u32 key at +0, data at entry+8.
  It binary-searches inline.
- Not found, or the hash is 86C4F67D, 06210773 or 38586BE1 under an online-mode check: it clears out
  (0x01D1E760).
- Found: `0x01A87D70(out, data, typeA, typeB)`:
  - `out+0 = data+0` (u32)
  - `out+8 = array A` (type hash 0x4B3C1AEB57DA9ADA), u16 count `data+0x20`. Each element at
    elem+0x28 is a raw 0x18-byte copy of `data+0x18`[i].
  - `out+0x10 = array B` (type hash 0xE6F2B4C0960923A6), u16 count `data+0x10`. Its source is
    `data+8`[i] (0x18 bytes: u32 key at +0, ptr at +8, u16 n at +0x10). Each element gets
    `elem+0x28 = n ? *ptr : 0` and `elem+0x2C = key`, a key/value pair list.
  - These pairs most likely hold the name/description label hashes and the texture dictionary and texture
    name hashes. To confirm, read the owned watch 8459F6C8 at runtime and pass each value through
    0x0375D280.
- **A cloned item has no UI-data entry, so the wardrobe gets an empty name and icon.** Two fixes:
  (a) Build a new sorted array with a cloned 0x30 entry (key = mod hash) and swap ptr+count at
      mgr+0x110/0x118 (the u16 at +0x11A is probably the cap), or
  (b) JumpHook 0x01A87A70 (`41 57 41 56 41 54 56 57 55 53 48 83 EC 50 4C 8D ..`; push r15, r14, r12 =
      **move_len 6**). For a mod hash, call the trampoline with the template hash, then patch the
      array-B values that hold the name label (and the icon, if wanted) to mod hashes. The text hook
      then supplies the string.

## 2c. Per-item tables a cloned item needs (VISE-A, static, 2026-12-18)

Audit of every ITEMDATABASE_* handler (impl called after lock 0x4b40) for what it reads per item hash:
- **Item info lookup 0x00B1ED80** (mgr+0x58, already answered for clones by the _ITEM_INFO_ADD hook):
  FILLOUT_ITEM_INFO, FILLOUT_ITEM_BY_NAME (also reads the UI table), DOES_ITEM_HAVE_TAG / _ANY_TAG,
  GET_ITEM_PATHSET (then mgr+8 table keyed by info+0x0C, a per-type key the clone inherits),
  CAN_EQUIP_ITEM_ON_CATEGORY, GET_ITEM_COMPATIBLE_SLOTS, GET_ITEM_FITS_SLOTS, GET_ITEM_MAX_COUNT_IN_SLOT,
  IS_INTRINSIC_ITEM, IS_KEY_VALID, FILLOUT_ITEM_EFFECT_IDS.
- **UI table mgr+0x110** (own inline binary search, no shared function): FILLOUT_UI_DATA 0x01A87A70 and
  the four LOCALIZATION natives: GET_NUM_LABEL_TYPES 0x03E9B190 (u16 entry+0x18), GET_TYPE 0x03E9B030
  (label[i].type), GET_NUM_VALUES 0x03E9B0E0, GET_VALUE 0x03E9AF60 (label(type).values[i]). Engine readers
  of the same table: 0x01819A70, 0x01D1D9F0, 0x02EC8730, 0x03061EF0 (item name), 0x0308A310 (name),
  0x0369DD00 (name), 0x03084A70 (inspect text), 0x03325530.
- **Tint table mgr+0xC8** (u16 count +0xD0, stride 0x0C: hash, tint): GET_ITEM_TINT_INDEX via 0x03339BA0.
- Not per item: FITS/HAS_SLOT_COUNT/INFO (mgr+8 table, stride 0x38, keyed by a type/slot key);
  GET_DEFAULT_ITEM_SLOT (*0x0ABB6920); bundles/awards/acquire costs (*0x0ABB9AA8, *0x0ABB81F8); item sets
  (*0x0ABB8E50); catalog/model natives (*0x0AB83EC0: _GET_MODEL_ITEMS etc., keyed by the real game hash,
  which the glove already has).

UI entry (0x30, sorted by u32 key at +0): +0x08 u32 (copied to out+0), +0x10 labels ptr, u16 count +0x18,
+0x20 records ptr (0x18-byte raw, FILLOUT array A), u16 count +0x28. Label (0x18): +0 u32 type,
+8 u32* text hashes, +0x10 u16 count. Label types are joaat of "LABEL_TYPE_*" strings:
**0x73186832 = joaat("LABEL_TYPE_LABEL") = the item name** (0x03084A70 falls back to text ED3C2F32 when it
is missing); 0x00DCA6E6 is an alternative name that 0x03061EF0 / 0x0369DD00 / 0x0308A310 prefer when a flag
is set; inspect text uses LABEL_TYPE_INSPECTTEXT_HEADER_%d / _BODY_%d / _BODY_BACK_%d.

What VISE now does (native_items.cpp): _ITEM_INFO_ADD also deep-copies the template's UI entry (and tint
entry) into new arrays from the game allocator 0x04D9C140 (bytes `48 89 C8 48 89 D1 48 89 C2 E9`), published
pointer first, count second, cap updated when it looks like one. If the game already has a UI entry for the
new hash it is kept. _ITEM_SET_NAME points the LABEL and 0x00DCA6E6 labels at text hash
joaat("vise_item_<hex>") and _TEXT_SET's hook on 0x0375D280 answers it. keep_native_items() re-inserts
clones once a second if the table was reloaded. Not covered: the LocalizedText object path
(0x00C3F5D0 -> 0x037580D0) and any UI layer that reads text without 0x0375D280. Description/inspect labels
and the icon records stay the template's. Runtime check to do: dump the watch entry (labels, records) and
FILLOUT_UI_DATA output for the glove.

## 3. Owned item skipped by the wardrobe

### INVENTORY_GET_INVENTORY_ITEM (0x3B546F7668FF1710)
Handler 0x03E8A4B0 calls `0x03EA7E90(u32 inventoryId, guid*, out*) -> bool`. It writes the out struct
only when the item is found:
| out | src | meaning |
|---|---|---|
| +0x00 | item+0x20/+0x28 | GUID (0x01079700 copy) |
| +0x10 u32 | `item+0x38 ? info+8 : default` | item hash |
| +0x14 | parent(item+0x30)+0x20/+0x28 | parent GUID (left untouched if there is no parent) |
| +0x24 u32 | item+0x40 | slot/section hash (watch: 01ADD2EE) |
| +0x28 u8 | item+0x44 & 1 | instance flag bit0 (0x04DA4370 is just `and al,1`) |
| +0x30 u64 | item+0x18 | **quantity** (set only by item vt[0x80] = 0x02EBB700; negative values are ignored) |
| +0x38 u32 | u16 item+0x10 | child count (the item's own children atArray at +8/+0x10/+0x12) |
| +0x3C u8 | 0x010A1AD0(inv+0x148 count, inv+0x150 arr, &guid) | 1 if the GUID is in the inventory's timed list and its unix time is at or before now. The sentinel 0x3AFFF4417F (9999-12-31) means "never" |

+0x3C is a time gate: an unlock, expiry, or "new until" timestamp. It is 0 for an item with no entry,
and it is probably also 0 for the watch, so it is unlikely to be the cause.

### What a factory-made item has (base ctor 0x00C20410, clothing ctor 0x00C202E0)
- +0x08/+0x10/+0x18 = 0. **Quantity is 0** until `vt[0x80](item, qty)` runs. Apply 0x00CEE290 does this
  with desc+0x20.
- +0x30 parent = 0, until parent `vt[0x48]` (0x02EBB590 add child) sets +0x30 = parent and
  +0x40 = slot.
- +0x40 = **0xA1212100** (default) until apply writes desc+0x3C or add-child writes its slot argument.
- +0x44: bit3 is cleared under a TLS condition, and bit2 comes from info+0x18 bit6 (0x02EBB4D0). Bit0 is
  never set by the ctor. Setters seen: 0x02EBB650 (bit1), 0x02EBB720 (bit4, inverted).
- +0x48: catalog pointer (clothing only), null if the info hash is not in the catalog `*(base+0x0AB83EC0)` table.

Most likely reasons for the skip (no other native runs between GET_INVENTORY_ITEM and the decision,
so the script decides from the out struct):
1. **Quantity is 0** (out+0x30). Call `item->vt[0x80](item, 1)` (rva 0x02EBB700), or set
   `*(u64*)(item+0x18) = 1`, before or after inserting.
2. **Slot is wrong** (out+0x24). It must match the section the script lists. For the Watches node it is
   01ADD2EE. Pass the slot to parent vt[0x48] (third argument), or set item+0x40.
   For a new Gloves node, check at runtime whether node+4 or node+8 holds this slot hash. If so, the
   new node needs a slot hash that the item's +0x40 matches.
3. Parent GUID (out+0x14) must be the wardrobe container (ext4). It is only written if item+0x30 is set,
   so add the item through ext4 vt[0x48].
4. Bit0 of +0x44 (out+0x28): compare with the real watch at runtime. If the watch has 1, set it on the clone.

Quick runtime test: call 0x03EA7E90 for the real watch and for the glove, then diff the 0x40-byte out structs.

## Signatures (first 16 bytes)
```
03E9B500 41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 58  GET_ITEM_SUBSETS impl
03E9BF10 41 57 41 56 56 57 53 48 83 EC 20 48 8B 05 2E CF  GET_ITEM_SET_ENTRIES impl
03E9B7A0 56 57 48 83 EC 28 48 8B 05 A3 D6 D1 06 48 85 C0  GET_ITEM_SUBSET_ENTRIES impl
03E9B730 56 57 48 89 C8 8B 4A 08 83 F9 01 41 89 C8 41 83  path walk -> children atArray
03E9B820 56 57 45 8B 48 08 45 85 C9 74 4E 66 85 D2 74 49  path walk -> entries atArray
0333A7E0 41 56 56 57 53 48 83 EC 28 48 85 C9 74 35 89 D6  recursive node find by key
020A0750 56 48 83 EC 20 48 89 D6 89 CA 48 8B 0D 3F 6E B1  FILLOUT_ITEM_INFO impl
01A87A70 41 57 41 56 41 54 56 57 55 53 48 83 EC 50 4C 8D  FILLOUT_UI_DATA impl
01A87D70 41 56 56 57 53 48 83 EC 28 8B 02 48 89 CE 48 89  UI data -> out
0375D280 56 57 53 48 83 EC 40 45 31 C9 31 F6 E8 3F AE FF  text hash -> char*
00B85CF0 41 57 41 56 56 57 53 48 83 EC 20 4C 8D 35 B6 E7  text get (locked, "" fallback)
010FBF80 48 83 EC 28 41 89 D0 89 CA 48 8D 4C 24 20 48 B8  text get(hash,bool) default store
037580D0 41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 78  text store find -> text object
004FFE10 56 48 83 EC 20 89 C8 F7 D0 A9 FF FF 3F 00 0F 84  per-block text table lookup
03EA7E90 41 57 41 56 56 57 53 48 83 EC 30 48 89 D7 89 CA  INVENTORY_GET_INVENTORY_ITEM impl
02EBB590 41 57 41 56 41 54 56 57 55 53 48 83 EC 20 48 89  container add child(item, slot)
02EBB700 48 85 D2 78 08 48 89 D0 48 89 51 18 C3 48 8B 41  item vt[0x80] set quantity
00C20410 41 56 56 57 53 48 83 EC 28 48 8D 05 C0 64 77 05  item base ctor
```
