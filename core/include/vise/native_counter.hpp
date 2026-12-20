#pragma once
// Opening the game's own clothing store menu from the store counter.
//
// A clothing store rack is an engine interaction group (name 0xAF7C55A7)
// registered by the shop script at the rack's position while the player is
// inside the rack's script area; its "browse" option (action 0x86466347) is
// labelled with the rack's category (the item-set list it opens). While it is
// registered, the rack script also listens for the script event type whose
// name hash is 0x1F998B4D (shopsys type_70D17EEFCE4EA991.func_01FB1B,
// subscribed in func_0573E4): an event {entity handle, position, action} whose
// position is within 0.5 m of the rack runs the rack's own "used" callback,
// which opens the store menu on the rack's list exactly as a button press does.
// The game's gun shop tutorial sends that event to open a shop menu itself
// (gunshoptutorial func_003C44: SCRIPT::_SUBMIT_SCRIPT_EVENT).
//
// VISE::_STORE_RACKS_WATCH() -> i32
//     Installs hooks on the native handlers _REGISTER_INTERACTION_GROUP,
//     _ADD_INTERACTION_OPTION, _SET_PLAYER_ACTION_PROMPT_LABEL and
//     _UNREGISTER_INTERACTION_GROUP (all checked byte for byte) and from then
//     on records every rack group as it registers (logged once: group, position,
//     category). Call once at mod start, before the player walks into a store.
//     Returns the number of racks registered now, -1 when the hooks are off.
// VISE::_STORE_COUNTER_OPEN(x, y, z, max_dist) -> i32
//     Opens the store menu of the registered rack nearest (x, y, z) (within
//     max_dist metres, 0 = 15) whose list holds the copies of a running
//     _STORE_OPEN_SECTION redirect, and narrows that redirect to that one list,
//     so the menu shows the section's items and every other rack stays as it is.
//     Call _STORE_OPEN_SECTION(section, seconds) first. 1 = event sent (the
//     menu opens within a frame or two), 0 = no registered rack in reach,
//     -1 not ready / hooks off, -2 fault, -4 no rack in reach holds the
//     redirect's copies (no redirect running).
//
// Build 1.0.2.1 only.
#include <vise.h>
#include <vise/native_registry.hpp>

#include <cstdint>

namespace vise::core {

using NativeCounterLog = void (*)(bool warn, const char* line);
using NativeCounterThreadReady = bool (*)() noexcept;

vise_status_t register_native_counter(NativeRegistry& registry, uintptr_t image_base, uint32_t image_size,
                                      NativeCounterThreadReady thread_ready, NativeCounterLog log) noexcept;

} // namespace vise::core
