# RE notes: where the wardrobe Accessories tabs come from (build 1.0.2.1)

Static analysis of `game_scarlett_master.exe` (RVAs, base 0x140000000) plus the deep-trace
diagnostic in this branch. Read `re-notes-wardrobe-sections.md` first.

## 1. What the exe can tell us

### The section keys are not in the exe
A byte search of the whole exe for the u32 keys 8B4AFEEF, 022D877B (Accessories),
DBE270F9 (Watches), D5147A20 (watch pathset) and 474C4F56 (our GLOV node) finds nothing.
No code compares against them and no data table holds them. The Headwear/Eyewear/Jewelry
keys are not known yet, but the same applies. So the tab list is not hard-coded in C.

The Watches slot hash 01ADD2EE appears once, at 0x026384D4, inside 0x026383B0. That
function walks a ped's equipped items (item+0x38 info, item+0x40 slot), switches on the
slot hash, and buckets items. 01ADD2EE and F5DA1B9E share one bucket. That is the
appearance/attachment code, not the menu. **It matters for wearing gloves: a slot the
switch does not know gets no bucket.**

### Only two ways for a script to learn the sections
Nothing else in C reads the item-set tree (see the sections notes). A script can either:
1. call `_ITEMDATABASE_GET_ITEM_SUBSETS(set, path)` and get one element per child node,
   in children-array order, with `elem+8 = key | (+4 << 32)`, `elem+0x10 = flags | (+0xC << 32)`,
   `elem+0x18 = bool +0x10`; or
2. hard-code the node keys in the script and call `GET_ITEM_SET_ENTRIES(set, key)` or
   `GET_ITEM_SUBSET_ENTRIES(set, path)`.

We cannot read the scripts (no decrypting). Case 1 would pick up our node at once, because
the natives read the live tree. Case 2 would never show a new tab. The deep trace settles it:
if no `GET_ITEM_SUBSETS` call with the wardrobe set (584369CB) appears while Accessories is
open, the tabs are hard-coded in the script.

The earlier trace helper (trace_helper.luau) did **not** allow-list GET_ITEM_SUBSETS
(FFE079C8E451C6C2) or GET_ITEM_SET_ENTRIES (5A40EA054C33F259). So the earlier sessions could
not see either native. "The menu never asks for sections" has not been shown yet.

Other data sources a script could use, all now in the deep trace:
- `DATAFILE::_PARSEDDATA_*`: scripts can load parsed data files by hash and walk them. A
  menu/tab definition file would show up as `PARSEDDATA_LOAD_FILE_HASH` / `FIND_CHILD` / `TRY_GET_HASH`.
- `ITEMDATABASE_LOCALIZATION_*`, `DATABINDING_*`, `UIEVENTS_NOTIFY_ARRAY_*`: how the tab
  list reaches the UI.

### What the node fields are (parser metadata)
The node is a parser struct (`parStructure` registered at 0x058CE340; descriptor at
0x06B0F450; name hash 89140876; size 0x38; factory 0x03338180, ctor 0x033381D0). Its member
table (blob 0x06B0F22A) lists seven members, by offset:

| off | name hash | parser type | meaning |
|---|---|---|---|
| +0x00 | E9806307 = "key" | 0x0B string/hash, subtype 0x0B | node key |
| +0x04 | A302AB2E | 0x0B string/hash, subtype 0x0B (same as key) | a second hash string: most likely the label/name text hash |
| +0x08 | 67D26872 = "flags" | 0x0F bitset | 6 named bits: EBFA2074, 3414D4DE, ABCE6D62, 0895882F, 270A8032, 37C40D7B (enum at 0x063F84A0) |
| +0x0C | 058CD25B | 0x0B string/hash | a third hash string (icon, slot or description) |
| +0x10 | 2E67F00D | 0x00 bool | a flag (hidden? default?) |
| +0x18 | 60744126 | array of node pointers | children |
| +0x28 | 4DF9D633 | array of 0x18-byte structs | entries |

The member names other than key and flags did not crack (tried joaat of every exe string and
a word list). The probe tests +4 and +0xC of every node with `HUD::DOES_TEXT_LABEL_EXIST`:
the field whose values are text labels on the Headwear/Eyewear/Jewelry/Watches nodes is the
label. A cloned "Gloves" node should then get a new label hash there, served by a 0x0375D280
text hook. Watch the flags bits too. If the visible tabs share a bit that our clone lacks, or
the clone copies a "hidden" bit, that explains a missing tab.

The node ctor sets +8 to 0 only when a TLS field (+0x1448) is 0. +0xC and +0x10 are always 0.

## 2. Is a runtime-only Gloves tab possible?
- If the script calls GET_ITEM_SUBSETS on the Accessories path while the menu opens: **yes**.
  The tree is read live. The new node must be in the children array of the node the script
  passes in the path (not only "a" 022D877B node: the trace shows the exact path). It needs a
  label hash that resolves, and flags/bool like a visible sibling.
- If the script caches the subsets when it starts (the trace shows the call only once, before
  the menu), the node must be added before that script starts, for example at load.
- If the script hard-codes the tab keys: no, not without changing script code. Fall back to
  the glove under Watches. That needs the item filter fixed (GET_INVENTORY_ITEM out struct, UI
  data). The deep trace dumps the out struct of every GET_INVENTORY_ITEM call, so glove vs
  watch can be compared directly.

## 3. The deep-trace diagnostic (this branch)
`core/src/wardrobe_diag.cpp` (`vise/wardrobe_diag.hpp`), hooked into `trace_script_call` under
`VISE_FORK_DEV_NATIVES`. For allow-listed natives it records every argument (before the call),
4 result qwords, 0x80-byte dumps of every pointer argument and pointer result (after the call),
and 0x40-byte dumps of heap pointers found inside those dumps. All reads go through
`read_native_trace_memory`, which is guarded. At most 24 calls per native per window are
kept; a call with the same arguments as one already kept is only counted. Nothing is written
until asked.

`VISE::_DEV_TRACE(op, arg)` new ops: 5 deep-trace hash (also tracer-allows it), 6 write
`vise_wardrobe_diag[_<arg>].txt` and start a new window, 7 tracer on/off (returns 1 when the
game dispatch hook is active; no vise.ini change needed), 8 cap, 9 calls counted in the window
for hash (0 = all), 10 forget the deep list, 11 new window without writing.

Cost: while the tracer is on, every script native call goes through the existing tracer
filter (one mutex). Deep work happens only for the ~50 listed natives, and only until each
native's cap is reached.

The development probe `wardrobe_diag.luau` (not part of VISE): arms after 30 s, logs the wardrobe set tree (with
DOES_TEXT_LABEL_EXIST for +4/+0xC), checks every 5 s with ~5 native calls, and writes a file
20 s after menu natives start (at most one a minute, 12 files). Windows without menu calls
are dropped every 30 s.

### One in-game session
Install the dev build (VISE_FORK_DEV_NATIVES) with the gloves setup that adds the glove and the
GLOV node (section_test or the gloves mod), and `wardrobe_diag.luau`. Remove `trace_helper.luau`:
op 1 clears its filters. Load, wait 1 min, go to a wardrobe, open Accessories, then Watches,
stay ~30 s, close. Collect `vise.log` (lines `wardrobe_diag:`), `vise_wardrobe_diag_*.txt`
and `vise_native_summary.txt`.

What to read:
1. GET_ITEM_SUBSETS records: a0 = set, a1 = path array (count at +8, keys at +0x28). The
   result dump lists the children; L2 dumps show each element's key/+4/flags/+0xC/bool. Is
   474C4F56 there?
2. No GET_ITEM_SUBSETS at all, only GET_ITEM_SET_ENTRIES with fixed keys: the tabs are hard-coded.
3. INVENTORY_GET_INVENTORY_ITEM out struct (a2 dump) for the glove vs the watch: quantity
   +0x30, slot +0x24, flag +0x28, time gate +0x3C.
4. FILLOUT_UI_DATA out struct for the watch: its key/value pairs (L2) give the name/icon hashes.
