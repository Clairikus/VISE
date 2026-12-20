#pragma once
// Mod-defined clothing items for the game's own wardrobe.
//
// VISE::_ITEM_INFO_ADD(hash, template_hash) -> i32
//     Makes the game's item info lookup answer for `hash` with a copy of the
//     record of an existing item (`template_hash`). Nothing in the game's own
//     table is moved or changed: a hook on the lookup returns the copy only
//     when the game's table has no record for the hash. 1 = ready, 0 = refused.
// VISE::_WARDROBE_GRANT(hash, slot, mode) -> i32
//     Creates the item with the game's own item factory and puts it in the
//     player's wardrobe. slot = wardrobe slot hash (0 = the template's slot).
//     mode is reserved (pass 1): the item is inserted as a wardrobe child and
//     registered in the inventory's GUID map.
//     0 = added, 1 = already owned, negative = refused (see native_items.cpp).
//     Idempotent: an item of that hash in the wardrobe, or the item's GUID
//     {0x8000000000000000, 0x56495345_<hash>} already in the inventory's GUID
//     map (an item loaded from the save), counts as owned: no second copy,
//     and its key pair (+0x50, the saved variant) is kept when set. -11 =
//     that GUID belongs to an item of another hash. The new item's key pair is
//     the template item's.
// VISE::_WARDROBE_GRANT_V(hash, slot, mode, variant) -> i32
//     The same, but the key pair's high word (the item's variant, which the
//     save keeps per item) is `variant` (low word from an owned template
//     item, else 0); variant 0 = like _WARDROBE_GRANT. An owned item whose
//     pair is null gets the pair too.
// VISE::_ITEM_INFO_PRELOAD(hash, template_hash) -> i32
//     Lists the item in vise_item_preload.txt (next to vise_core.dll), so from
//     the next game start it is registered (as _ITEM_INFO_ADD would, without
//     UI data, which follows on the script thread) before the story save
//     loads: the game's loader drops saved items whose hash the item info
//     lookup doesn't know. template_hash 0 takes it off the list. 1 = done,
//     0 = file not written, -1 = not ready. At start, a non-empty list
//     installs the lookup hook, a hook on the item loader 0x00CEE290
//     (registers a listed item the moment the save brings one) and a worker
//     that registers each listed item once its template is loaded.
// VISE::_WARDROBE_SLOT_OF(hash) -> u32
//     Slot hash of an owned wardrobe item with that item hash, 0 when none.
// VISE::_ITEM_SET_ADD_LIKE(item_hash, template_hash) -> i32
//     Adds item_hash to every item set node (all sets, all depths) whose list
//     holds template_hash, right after the template, with the template's tag.
//     Nodes that already list the item are left alone, so calling it again is
//     safe. Returns the number of nodes changed by this call, -1 when not ready
//     (natives off or the item set db not loaded yet), -2 on a fault.
// VISE::_ITEM_SET_ADD_SECTION(parent_key, new_key, template_key, item_hash) -> i32
//     Under every set node keyed parent_key that has no child keyed new_key,
//     appends a copy of its child keyed template_key with key new_key, no
//     children and one entry: item_hash (tag taken from the template's first
//     entry). Returns the number of sections added, -1 / -2 as above.
//
// VISE::_TEXT_SET(text_hash, words buf) -> i32
//     Hooks the game's text lookup (0x0375D280) so every lookup of text_hash
//     through it answers `words` (1 to 255 bytes, NUL-terminated, no control
//     characters). Works for new hashes and overrides game ones. 1 = set.
// VISE::_ITEM_SET_NAME(item_hash, words buf) -> i32
//     For an item added with _ITEM_INFO_ADD: maps the name labels of its UI
//     data to the text hash joaat("vise_item_<8 hex digits>") and sets that
//     text to `words`. 1 = done, -3 = item not added, -4 = text hook refused.
//
// _ITEM_INFO_ADD also clones the template's UI data entry (name labels, icon
// records) and tint entry into the game's own sorted tables, so
// FILLOUT_UI_DATA, the LOCALIZATION natives and engine name lookups find the
// item; keep_native_items() puts the clones back after a table reload.
//
// Set arrays are replaced, never edited in place; new memory comes from
// VirtualAlloc and is never freed, since the game may hold the old pointers.
//
// Build 1.0.2.1 only: every function used is checked byte for byte first.
#include <vise.h>
#include <vise/native_registry.hpp>

#include <cstdint>

namespace vise::core {

using NativeItemsLog = void (*)(bool warn, const char* line);
using NativeItemsThreadReady = bool (*)() noexcept;

vise_status_t register_native_items(NativeRegistry& registry, uintptr_t image_base,
                                    uint32_t image_size, NativeItemsThreadReady thread_ready,
                                    NativeItemsLog log) noexcept;

// Call on the game script thread each tick; at most once a second it puts
// cloned UI data back if the game reloaded its item UI table.
void keep_native_items() noexcept;

} // namespace vise::core
