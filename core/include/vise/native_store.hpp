#pragma once
// Mod items sold through the game's own clothing store menu.
// Works with the item natives of native_items.hpp: the item must first be
// known to the game through VISE::_ITEM_INFO_ADD.
//
// VISE::_STORE_ITEM_ADD(item_hash, cash_price, template_hash) -> i32
//     Puts the item on sale in every store list that holds it (see
//     _ITEM_SET_ADD_TO_NODE / _ITEM_SET_ADD_SECTION):
//     - a hook on the IS_SOURCE_LIST_ITEM implementation answers "this store
//       sells it" for the item (the store lists an item, and shows a tab, only
//       when that native says yes for the item and the list's node key);
//     - an acquire-cost record with one cash price (cash_price dollars) goes
//       into the game's own cost table (*(base+0x0ABB9AA8)+0x30), so the menu
//       shows the price and the game's purchase transaction finds the cost.
//       The record is a copy of a cash-only record of the game: template_hash's
//       own record when it is one, otherwise the first one in the table.
//     1 = on sale and priced, 2 = on sale, priced later (cost table not loaded
//     yet; keep_native_store() retries), 3 = on sale, the game has its own
//     price record for the hash (kept), 4 = on sale without a price (cost
//     table code does not match), negative = refused or faulted. The item must
//     already be known to the game (VISE::_ITEM_INFO_ADD) or the store skips it.
// VISE::_ITEM_SET_ADD_TO_NODE(node_key, item_hash) -> i32
//     Appends item_hash to the entries of every item set node keyed node_key
//     (all sets: store racks open such a node directly, e.g. 0x2A8C895A
//     "Baseball Caps"), with the tag of the node's first entry. Nodes that
//     already list the item are left alone. Returns the number of nodes
//     changed, -1 when not ready, -2 on a fault.
// VISE::_STORE_OPEN_SECTION(node_key, seconds) -> i32
//     Brings a store section (a list under the clothing store root 0x44C6B5A1,
//     e.g. one made with _ITEM_SET_ADD_SECTION) to the racks for `seconds`
//     (at most 900): any rack used in a clothing store then opens a list of
//     the section's items, priced and previewed by the game's own menu. The
//     game cannot be told to open its store menu from native code (the rack's
//     category is script data, see docs/re-notes-store-menu.md section 9), so
//     the section's entries are copied into every item list under the store
//     root and the source-list hook shows only the mod's store items in those
//     lists while the redirect runs (the time is stretched while a menu is
//     being built from them), and hides the copies otherwise. seconds 0 (or
//     node_key 0) ends it at once. Returns the number of rack lists that show
//     the section, 0 when ended, -1 not ready (or item sets not loaded),
//     -2 fault, -3 no such section with items.
// VISE::_STORE_ITEM_INFO(item_hash) -> i32
//     Diagnostics: logs whether the item is on sale, its price record and how
//     often the source-list hook said yes for it; returns that count (-1 when
//     the item is not on sale).
// VISE::_STORE_ITEM_SHOW(item_hash, on) -> i32
//     on 0 takes an item added with _STORE_ITEM_ADD out of every store list, on
//     1 puts it back; it stays registered and priced. For a different selection
//     per store. 1 = done, 0 = not added, -1 = not ready.
//
// Build 1.0.2.1 only: selected entry bytes are checked before hooks and calls.
#include <vise.h>
#include <vise/native_registry.hpp>

#include <cstdint>

namespace vise::core {

using NativeStoreLog = void (*)(bool warn, const char* line);
using NativeStoreThreadReady = bool (*)() noexcept;

vise_status_t register_native_store(NativeRegistry& registry, uintptr_t image_base, uint32_t image_size,
                                    NativeStoreThreadReady thread_ready, NativeStoreLog log) noexcept;

// Call on the game script thread each tick; at most once a second it puts
// price records back if the game reloaded its cost table, and prices items
// whose table was not loaded when _STORE_ITEM_ADD ran.
void keep_native_store() noexcept;
void shutdown_native_store() noexcept;

// Narrows a running _STORE_OPEN_SECTION redirect to the one rack list
// node_key (the copies in every other list stay hidden). False when no
// redirect runs or node_key holds no copies. Reset by the next
// _STORE_OPEN_SECTION. Used by VISE::_STORE_COUNTER_OPEN (native_counter.hpp).
bool store_redirect_only(uint32_t node_key) noexcept;

} // namespace vise::core
