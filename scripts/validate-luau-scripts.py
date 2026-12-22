#!/usr/bin/env python3
"""Static validator for VISE GTA VI 1.0.2.1 Luau mod scripts.

Pure Python 3 stdlib tool that scans `.luau` files or directories (default:
`scripts/`) and checks:
  1. 64-bit native hashes (`0x[0-9A-Fa-f]{16}`) against
     `profiles/natives.1.0.2.1.json` (unknown/hallucinated hashes -> error).
  2. Canonical `NAMESPACE::NAME` native references against
     `profiles/natives.1.0.2.1.json` (unknown names -> error + suggestion).
  3. Cross-checks referenced natives against `docs/ragetools-pr-patches.json`
     for NOOP/const stubs, crash hazards (e.g. multi-cell / AVX2 >32B struct
     returns or by-val struct params), u64 width mismatches, and the dead
     write-only `PLAYER::SET_PLAYER_MODEL` (`0x895CEAF912BFC7FF`) queue.
  4. GTA VI 1.0.2.1 radian-vs-degree pitfalls on `CAMERA::GET_GAMEPLAY_CAM_ROT`
     and `ENTITY::GET_ENTITY_HEADING` (e.g. `* math.pi / 180` or `math.rad()`).

Usage:
  python scripts/validate-luau-scripts.py [paths...] [--json] [--strict] [--check]
"""

from __future__ import annotations

import argparse
import dataclasses
import difflib
import json
import pathlib
import re
import sys
from typing import Iterable, Optional


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_NATIVES_PATH = REPO_ROOT / "profiles" / "natives.1.0.2.1.json"
# The Luau declarations ship next to this script in the repo (sdk/luau) and in the runner
# bundle (tools/ and sdk/luau/ side by side); without them the vise.* name check is skipped.
DEFAULT_VISE_DEFS_PATH = REPO_ROOT / "sdk" / "luau" / "vise.d.luau"
DEFAULT_PATCHES_PATH = REPO_ROOT / "docs" / "ragetools-pr-patches.json"
if pathlib.Path(__file__).parent.name == "tools":
    DEFAULT_PATCHES_PATH = REPO_ROOT / "tools" / "ragetools-pr-patches.json"

SET_PLAYER_MODEL_HASH = "0X895CEAF912BFC7FF"
CHANGE_PLAYER_PED_HASH = "0XF4F8302A9720DDC6"
SET_PED_ARMOUR_HASH = "0X344739AAF8F29535"
NEW_LOAD_SCENE_STOP_HASH = "0X0027EED4D15D9B32"
SET_NEW_WAYPOINT_AT_COORD_HASH = "0X43D5F41AED047FF0"
SET_CAM_COORD_HASH = "0X611B6219061182BE"
SET_CAM_ROT_HASH = "0XF52878E69C20597E"
IS_VEHICLE_EXTRA_TURNED_ON_HASH = "0XDAE82BAE3137EEBD"
SET_VEHICLE_FORWARD_SPEED_HASH = "0X60ED09180606D50B"
SET_VEHICLE_ON_GROUND_PROPERLY_HASH = "0XFE1F80AD8D9CCCDA"
SET_VEHICLE_OUT_OF_CONTROL_HASH = "0X6F3C6EA75E7D4D13"
APPLY_INVENTORY_UPDATES_HASH = "0X1CBAF3CD83359F0E"
SET_AMMO_IN_CLIP_HASH = "0X29A34B68232D56CB"
SET_TOTAL_PED_DAMAGE_MODIFIER_HASH = "0XF14EF1058EFF53D6"
SET_RAIN_HASH = "0XD97CF029E6C203FA"
SET_WIND_DIRECTION_HASH = "0XA0A82DD5D52BBF6E"
CLEAR_WIND_DIRECTION_HASH = "0XA117AF47CF2C2E11"
SET_CLOCK_TIME_HASH = "0X04D21127C5AD3A60"
SET_CURR_WEATHER_STATE_HASH = "0X5E2192A205C1C357"
SET_WEATHER_TYPE_HASH = "0X01F6A4A5A6E8B0E5"
OVERRIDE_OCEAN_BEAUFORT_SCALE_HASH = "0X077EC09603F21411"
GET_WATER_HEIGHT_HASH = "0XD77EC09603574DC0"
GET_WATER_HEIGHT_NO_WAVES_HASH = "0X5D9D3FC0230C96F5"
SET_PED_CONFIG_FLAG_HASH = "0X40BE3B9CE6EC01B3"
GET_PED_CONFIG_FLAG_HASH = "0X376D4AEC811ACEE7"
GET_PLAYER_GROUP_HASH = "0XCF9B81F4F8A39054"
ADD_RELATIONSHIP_GROUP_HASH = "0XD6A6DBC9C781CF9A"
SET_AMBIENT_VEHICLE_RANGE_MULTIPLIER_THIS_FRAME_HASH = "0XFA3FF61B2CBDA50C"
CLEAR_AREA_HASH = "0X15882A4EC477D569"
SET_PED_AS_GROUP_LEADER_HASH = "0XAB9A0431D587E69F"
GET_ENTITY_HEADING_HASH = "0X91D0AAF83DCF226A"
GET_GAMEPLAY_CAM_ROT_HASH = "0XA7D6A859FDAD2D4A"

# Legacy GTA V natives proven REMOVED from GTA VI 1.0.2.1 (game_scarlett_master.exe),
# with exact binary-verified 1.0.2.1 replacement hints.
# Tuple: (canonical_legacy_name, legacy_hash_upper, replacement_hint).
REMOVED_LEGACY_NATIVES: tuple[tuple[str, str, str], ...] = (
    (
        "PED::CREATE_PED",
        "0XD49F9B0955C367DE",
        "PED::_CREATE_PED_OUTFIT (0xC3A8018F37C83A00, 64-bit MM3-64 modelHash, heading in RADIANS, +0x30 pad=0) "
        "or PED::_CREATE_PED_WITH_FLAGS (0x0565F19B487129C6, 32-bit archetypeHash)",
    ),
    (
        "PED::CREATE_RANDOM_PED",
        "0XB4AC7D0CF06BFE8F",
        "PED::_CREATE_PED_POPULATION_SET (0x2871A7B6560A108E) "
        "or PED::_CREATE_PED_OUTFIT (0xC3A8018F37C83A00)",
    ),
    (
        "PED::CLONE_PED",
        "0XEF29A16337FACADB",
        "PED::_CLONE_PED_ASYNC (0x8028290CFD9E5C58) or PED::_CLONE_PED_ALT_ASYNC (0xF6BF758C39719D5A)",
    ),
    (
        "PED::GET_PED_TYPE",
        "0XFF059E1E4C01E63C",
        "STREAMING::IS_MODEL_A_PED (0x292E82253C0F6216)",
    ),
    (
        "PED::SET_PED_NEVER_LEAVES_GROUP",
        "0X3DBFC55D5C9BB447",
        "PED::SET_PED_CONFIG_FLAG(ped, 222 /* PCF_NeverLeavesGroup */, enabled)",
    ),
    (
        "PED::SET_PED_RESET_FLAG",
        "0XC1E8A365BF3B29F2",
        "PED::SET_PED_CONFIG_FLAG (0x40BE3B9CE6EC01B3, ePedScriptConfigFlags 0..1115) "
        "or PED::_SET_PED_GAMEPLAY_FLAG (0x1EA21DD31BB8EA95)",
    ),
    (
        "PED::GET_PED_RESET_FLAG",
        "0XAF9E59B1B1FBF2A0",
        "PED::GET_PED_CONFIG_FLAG (0x376D4AEC811ACEE7, ePedScriptConfigFlags 0..1115) "
        "or PED::_GET_PED_FLAG (0x25561F473062A7F5)",
    ),
    (
        "PED::SET_PED_SUFFERS_CRITICAL_HITS",
        "0XEBD76F2359F190AC",
        "PED::SET_PED_CONFIG_FLAG(ped, 209 /* PCF_NoCriticalHits */, not enable)",
    ),
    (
        "PED::SET_PED_TO_RAGDOLL",
        "0XAE99FB955581844A",
        "PED::_REQUEST_RAGDOLL_FOR_PED (0x54B629567F80CD9A)",
    ),
    (
        "TASK::TASK_PLAY_ANIM",
        "0XEA47FE3719165B94",
        "TASK::PLAY_ENTITY_SCRIPTED_ANIM (0xB818030E885E113A)",
    ),
    (
        "TASK::TASK_PLAY_ANIM_ADVANCED",
        "0X83CDB10EA29B370B",
        "TASK::PLAY_ENTITY_SCRIPTED_ANIM (0xB818030E885E113A, ScriptedAnimParams +0x58 pos / +0x68 rot)",
    ),
)
REMOVED_LEGACY_BY_NAME: dict[str, tuple[str, str]] = {
    name: (h_key, hint) for name, h_key, hint in REMOVED_LEGACY_NATIVES
}
REMOVED_LEGACY_BY_HASH: dict[str, tuple[str, str]] = {
    h_key: (name, hint) for name, h_key, hint in REMOVED_LEGACY_NATIVES
}

# Verified 1.0.2.1 animation & clip-set natives that switched from GTA V `const char*`
# string args (`s`/`str`/`string`) to 32-bit `u32` JOAAT32 hashes (passing a string
# pointer truncates the pointer to 32 bits and silently fails!).
# Maps HASH -> (canonical_name, hash_arg_indices, example_luau_sig).
ANIM_JOAAT32_HASH_NATIVES: dict[str, tuple[str, tuple[int, ...], str]] = {
    "0XCDE06B4B579D5D52": ("STREAMING::REQUEST_ANIM_DICT", (0,), "u32->"),
    "0XFF64BF35D8009017": ("STREAMING::HAS_ANIM_DICT_LOADED", (0,), "u32->b"),
    "0XAC5CC2B9B89CEBAF": ("STREAMING::REMOVE_ANIM_DICT", (0,), "u32->"),
    "0XF280EAF2AC80BB34": ("STREAMING::DOES_ANIM_DICT_EXIST", (0,), "u32->b"),
    "0X857DFED91089EE4A": ("STREAMING::REQUEST_CLIP_SET", (0,), "u32->"),
    "0X25E33C4DE0DC2949": ("STREAMING::HAS_CLIP_SET_LOADED", (0,), "u32->b"),
    "0X1183290F7E805E4E": ("STREAMING::REMOVE_CLIP_SET", (0,), "u32->"),
    "0X2BF15FF56800C95E": ("TASK::STOP_ANIM_TASK", (1, 2), "h,u32,u32,f32->"),
    "0X593B6EB7211B62A3": ("ENTITY::IS_ENTITY_PLAYING_ANIM", (1, 2), "h,u32,u32,i32->b"),
    "0X61D7758C9D8ADFC7": ("ENTITY::GET_ENTITY_ANIM_CURRENT_TIME", (1, 2), "h,u32,u32->f32"),
    "0X79216EA6879A6E26": ("ENTITY::STOP_ENTITY_ANIM", (1, 2), "h,u32,u32,f32->"),
}

# Complete set of 2 binary-verified stubbed no-op weather MISC:: natives in GTA VI 1.0.2.1.
STUBBED_NOOP_WEATHER_NATIVES: dict[str, tuple[str, str]] = {
    "0X393BEE86D6E94CF2": (
        "MISC::_EXCLUDE_WEATHER_TYPE",
        "MISC::SET_WEATHER_TYPE (0x01F6A4A5A6E8B0E5) / MISC::_SET_WEATHER_TYPE_FROZEN",
    ),
    "0X06E9466BDBC31217": (
        "MISC::_RESET_WEATHER_OVERRIDES",
        "MISC::CLEAR_OVERRIDE_WEATHER (0x9001C33C7F5C670E) and MISC::CLEAR_WEATHER_TYPE_PERSIST (0xECE1B51627A201A3)",
    ),
}

# Complete set of 5 binary-verified stubbed no-op VEHICLE:: natives in GTA VI 1.0.2.1.
# Maps HASH -> (canonical_name, replacement_hint).
STUBBED_NOOP_VEHICLE_NATIVES: dict[str, tuple[str, str]] = {
    "0X047290F0CA65715E": (
        "VEHICLE::SET_VEHICLE_DOORS_LOCKED_FOR_PLAYER",
        "VEHICLE::_SET_VEHICLE_DOORS_LOCKED_FOR_PED (0x88EA2F09E464074E)",
    ),
    "0X56B70723DC7E6882": (
        "VEHICLE::SET_VEHICLE_DOORS_LOCKED_FOR_ALL_PLAYERS",
        "VEHICLE::SET_VEHICLE_DOORS_LOCKED (0xF8A2AA2669087595)",
    ),
    "0X2A6CF278FD7300BD": (
        "VEHICLE::DETACH_VEHICLE_FROM_ANY_TOW_TRUCK",
        "VEHICLE::DETACH_VEHICLE_FROM_TOW_TRUCK",
    ),
    "0X178990082BD779FC": (
        "VEHICLE::SET_DISABLE_RANDOM_TRAINS_THIS_FRAME",
        "VEHICLE::SET_RANDOM_TRAINS",
    ),
    "0X0F6BB7512E461A16": (
        "VEHICLE::_GET_IS_VEHICLE_STUCK",
        "VEHICLE::IS_VEHICLE_STUCK_TIMER_UP / VEHICLE::IS_VEHICLE_STUCK_ON_ROOF",
    ),
}

# GTA VI 1.0.2.1 PLAYER:: wanted/law natives that changed from GTA V's 32-bit
# Player index to a 16-byte Ped handle (`h`) in arg0.
PED_HANDLE_WANTED_NATIVES: dict[str, str] = {
    "0X88C97E5E37D82C5F": "PLAYER::SET_PLAYER_WANTED_LEVEL",
    "0XF6740262543ACD06": "PLAYER::GET_PLAYER_WANTED_LEVEL",
    "0X6D738559B1B46693": "PLAYER::CLEAR_PLAYER_WANTED_LEVEL",
    "0X3CDC5451252F7504": "PLAYER::SET_POLICE_IGNORE_PLAYER",
    "0X76DA47ADCB9CF589": "PLAYER::SET_EVERYONE_IGNORE_PLAYER",
    "0XDBCDB3C91E3F52B3": "PLAYER::IS_PLAYER_WANTED_LEVEL_GREATER",
    "0X7174F351F9D2EB0E": "PLAYER::RESET_WANTED_LEVEL_DIFFICULTY",
}

# Verified 1.0.2.1 natives whose script arg cell count changed from GTA V.
# Maps HASH -> (expected_arg_cells, canonical_name, example_luau_sig).
EXACT_CELL_COUNT_NATIVES: dict[str, tuple[int, str, str]] = {
    "0X834CDF67555CB075": (4, "TASK::CLEAR_PED_TASKS_IMMEDIATELY", "h,b,b->"),
    "0XE9500D321E10C3ED": (3, "TASK::CLEAR_PED_TASKS", "h,b->"),
    "0X27306B56B7FA2D4E": (3, "ENTITY::GET_ENTITY_VELOCITY", "h,i32->v3"),
    "0X742054EA53D89812": (7, "ENTITY::SET_ENTITY_HEALTH", "h,i32,h,b,b->"),
    "0X92E8F3C3EA28A89F": (2, "ENTITY::GET_ENTITY_MAX_HEALTH", "h->i32"),
    SET_CAM_COORD_HASH: (4, "CAMERA::SET_CAM_COORD", "i32,v3,b->"),
    SET_CAM_ROT_HASH: (5, "CAMERA::SET_CAM_ROT", "i32,v3,i32,b->"),
    SET_VEHICLE_FORWARD_SPEED_HASH: (4, "VEHICLE::SET_VEHICLE_FORWARD_SPEED", "h,f32,b->"),
    SET_VEHICLE_ON_GROUND_PROPERLY_HASH: (5, "VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY", "h,b,i32,b->b"),
    SET_VEHICLE_OUT_OF_CONTROL_HASH: (6, "VEHICLE::SET_VEHICLE_OUT_OF_CONTROL", "h,b,b,h->"),
    SET_CLOCK_TIME_HASH: (4, "CLOCK::SET_CLOCK_TIME", "i32,i32,i32,b->"),
    SET_CURR_WEATHER_STATE_HASH: (4, "MISC::SET_CURR_WEATHER_STATE", "u32,u32,f32,b->"),
    SET_WEATHER_TYPE_HASH: (7, "MISC::SET_WEATHER_TYPE", "u32,b,b,b,f32,b,b->"),
    OVERRIDE_OCEAN_BEAUFORT_SCALE_HASH: (2, "WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE", "i32,b->"),
    GET_WATER_HEIGHT_HASH: (3, "WATER::GET_WATER_HEIGHT", "v3,u64->b"),
    GET_WATER_HEIGHT_NO_WAVES_HASH: (3, "WATER::GET_WATER_HEIGHT_NO_WAVES", "v3,u64->b"),
    SET_PED_CONFIG_FLAG_HASH: (4, "PED::SET_PED_CONFIG_FLAG", "h,i32,b->"),
    GET_PED_CONFIG_FLAG_HASH: (3, "PED::GET_PED_CONFIG_FLAG", "h,i32->b"),
    CLEAR_AREA_HASH: (4, "MISC::CLEAR_AREA", "v3,f32,u64->"),
    SET_PED_AS_GROUP_LEADER_HASH: (5, "PED::SET_PED_AS_GROUP_LEADER", "h,h,b->"),
}

# Verified 1.0.2.1 setters that gained a mandatory trailing BOOL cell.
TRAILING_BOOL_NATIVES: dict[str, tuple[str, str]] = {
    SET_CAM_COORD_HASH: ("CAMERA::SET_CAM_COORD", "i32,v3,b->"),
    SET_CAM_ROT_HASH: ("CAMERA::SET_CAM_ROT", "i32,v3,i32,b->"),
    SET_VEHICLE_FORWARD_SPEED_HASH: ("VEHICLE::SET_VEHICLE_FORWARD_SPEED", "h,f32,b->"),
    SET_CLOCK_TIME_HASH: ("CLOCK::SET_CLOCK_TIME", "i32,i32,i32,b->"),
    SET_CURR_WEATHER_STATE_HASH: ("MISC::SET_CURR_WEATHER_STATE", "u32,u32,f32,b->"),
    OVERRIDE_OCEAN_BEAUFORT_SCALE_HASH: ("WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE", "i32,b->"),
    SET_PED_AS_GROUP_LEADER_HASH: ("PED::SET_PED_AS_GROUP_LEADER", "h,h,b->"),
}

RADIAN_NATIVES: dict[str, str] = {
    GET_GAMEPLAY_CAM_ROT_HASH: "CAMERA::GET_GAMEPLAY_CAM_ROT",
    GET_ENTITY_HEADING_HASH: "ENTITY::GET_ENTITY_HEADING",
}

# Known non-native 64-bit constants (e.g. MurmurHash3_x64_128 mixing constants).
KNOWN_NON_NATIVE_HEX64: set[str] = {
    "0X0000000000000000",
    "0X87C37B91114253D5",
    "0X4CF5AD432745937F",
    "0XFF51AFD7ED558CCD",
    "0XC4CEB9FE1A85EC53",
}

# Context keywords on a variable/table declaration indicating 64-bit model/asset hashes
# rather than native handler hashes.
MODEL_HASH_CONTEXT_RE = re.compile(
    r"(?:MODEL_HASH|KNOWN_MODEL|VEHICLE_HASH|PED_HASH|OBJECT_HASH|PROP_HASH|IPL_HASH|ASSET_HASH)",
    re.IGNORECASE,
)

HEX64_RE = re.compile(r"\b0[xX][0-9A-Fa-f]{16}\b")
CANONICAL_NAME_RE = re.compile(r'(["\'])([A-Z][A-Z0-9_]*::[A-Z0-9_]+)\1')

# Matches direct or pcall-wrapped vise.native.call / vise.native.resolve invocations.
NATIVE_CALL_RE = re.compile(
    r"(?:pcall\s*\(\s*vise\.native\.(?P<pfn>call|resolve)\s*,|vise\.native\.(?P<fn>call|resolve)\s*\()\s*"
    r'(?P<target>(?:"[^"]*"|\'[^\']*\'|0[xX][0-9A-Fa-f]{16}|[A-Za-z_][A-Za-z0-9_.]*))'
    r'(?:\s*,\s*(?P<sig>(?:"[^"]*"|\'[^\']*\')))?',
    re.MULTILINE,
)

# Maximum .luau source size the VISE Luau script watcher accepts by default, and the
# range vise.ini's max_source_bytes is clamped to (plugins/luau/src/luau_config.hpp).
MAX_WATCHER_SOURCE_BYTES = 256 * 1024
MIN_MAX_SOURCE_BYTES = 4 * 1024
UPPER_MAX_SOURCE_BYTES = 1024 * 1024

# Exact slot types accepted by parse_slot_type() in plugins/luau/src/plugin.cpp:390-442.
# Maps token -> (native_slot_cells, lua_value_count).
RUNTIME_SLOT_TYPES: dict[str, tuple[int, int]] = {
    "i32": (1, 1),
    "u32": (1, 1),
    "b": (1, 1),
    "bool": (1, 1),
    "f32": (1, 1),
    "i64": (1, 1),
    "u64": (1, 1),
    "h": (2, 1),
    "handle": (2, 1),
    "v3": (2, 3),
    "vec3": (2, 3),
    "buf": (1, 1),
    "buffer": (1, 1),
    "sbuf": (1, 1),
    "str": (1, 1),
    "string": (1, 1),
}

# Natives VISE itself offers (not in profiles/natives.*.json), by name, with the
# one signature each accepts. Spellings that mean the same slot (buffer, handle,
# vec3, bool) are accepted for the tokens here.
VISE_BUILTIN_NATIVES: dict[str, str] = {
    "VISE::_SHOW_HINT": "buf,buf,f32,u32,u32,u32,u32->i32",
    "VISE::_SET_INTERACTION_PROMPT_TEXT": "i32,buf->",
    "VISE::_SET_TEXT_LABEL": "u32,buf->b",
    "VISE::_CLEAR_TEXT_LABEL": "u32->b",
    "VISE::_GET_TEXT_LABEL": "u32,buf,i32->i32",
    "VISE::_ADD_TEXT_MESSAGE": "u32->b",
    "VISE::_LOAD_OUTFIT_COLLECTION": "i32->b",
    "VISE::_REQUEST_MODEL_OUTFIT": "u64,u32->h",
    "VISE::_GET_OUTFIT_COLLECTION_ITEM": "i32,i32->u64",
    "VISE::_CREATE_VEHICLE": "u64,v3,f32->i32",
    "VISE::_SET_TIMECYCLE_VAR_OVERRIDE": "u32,f32->b",
    "VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE": "u32->b",
    "VISE::_GET_TIMECYCLE_VAR": "u32->f32",
    "VISE::_CREATE_PED": "u64,v3,f32->i32",
    "VISE::_CREATE_OBJECT": "u64,v3,b->i32",
    "VISE::_GIVE_ITEM_TO_PED": "h,u32,i32->i32",
    "VISE::_SHOW_OBJECTIVE": "buf,i32->u32",
    "VISE::_CLEAR_OBJECTIVE": "u32->b",
    "VISE::_START_GPS_ROUTE": "i32,u32,u32,v3,h->i32",
    "VISE::_START_GPS_ROUTE_TO_BLIP": "i32,u32,u32,i32->i32",
    "VISE::_SET_ENTITY_CAN_BREAK": "h,b->i32",
    "VISE::_ADD_CASH": "u32,i64->i64",
    "VISE::_GET_BANK_BALANCE": "u32->i64",
    "VISE::_LX_BANK": "u32->i64",
    "VISE::_BANK_CREDIT": "i64->i64",
    "VISE::_BANK_ROOM": "->i64",
    "VISE::_BANK_DEBIT": "i64->i64",
    "VISE::_FLOW_RUN": "u32->b",
    "VISE::_IS_MISSION_ACTIVE": "->b",
    "VISE::_FLOW_STATUS": "->u32,i32",
    "VISE::_STORY_SAVE_WRITE_COUNT": "->u64",
    "VISE::_FLOW_IS_RUNNING": "->b",
    "VISE::_FLOW_ACTIVE_COUNT": "->u32",
    "VISE::_FLOW_ACTIVE_NODE": "u32->u32",
    "VISE::_FLOW_REFRESH": "->b",
    "VISE::_FLOW_PASS_NODE": "u32,i32->b",
    "VISE::_SHOW_SUBTITLE": "buf,i32->u32",
    "VISE::_CLEAR_SUBTITLE": "u32->b",
    "VISE::_WARDROBE_ITEM_COUNT": "h->u32",
    "VISE::_WARDROBE_GET_ITEM": "h,u32->u32",
    "VISE::_WARDROBE_HAS_ITEM": "h,u32->b",
    "VISE::_WARDROBE_ADD_ITEM": "h,u32,u32->b",
    "VISE::_ITEM_INFO_FIND": "u64->u64",
    "VISE::_ITEM_INFO_COUNT": "->u32",
    "VISE::_ITEM_INFO_HASH_AT": "u32->u32",
    "VISE::_GAME_IMAGE_BASE": "->u64",
    "VISE::_ITEM_INFO_ADD": "u64,u64->i32",
    "VISE::_WARDROBE_GRANT": "u64,u64,u64->i32",
    "VISE::_WARDROBE_GRANT_V": "u64,u64,u64,u64->i32",
    "VISE::_ITEM_INFO_PRELOAD": "u64,u64->i32",
    "VISE::_WARDROBE_SLOT_OF": "u64->u32",
    "VISE::_ITEM_SET_ADD_LIKE": "u64,u64->i32",
    "VISE::_ITEM_SET_ADD_SECTION": "u64,u64,u64,u64->i32",
    "VISE::_TEXT_SET": "u64,buf->i32",
    "VISE::_ITEM_SET_NAME": "u64,buf->i32",
    "VISE::_STORE_ITEM_ADD": "u64,u64,u64->i32",
    "VISE::_ITEM_SET_ADD_TO_NODE": "u64,u64->i32",
    "VISE::_STORE_ITEM_INFO": "u64->i32",
    "VISE::_STORE_OPEN_SECTION": "u64,u64->i32",
    "VISE::_STORE_KIT_LOADED": "u64->i32",
    "VISE::_STORE_ITEM_SHOW": "u64,u64->i32",
    "VISE::_GAME_MEMORY": "->i32",
    "VISE::_STORE_RACKS_WATCH": "->i32",
    "VISE::_STORE_COUNTER_OPEN": "f32,f32,f32,f32->i32",
    "VISE::_PHONE_NOTIFY": "u32,buf,buf,buf,u32->u32",
    "VISE::_SMS_SEND": "u32,buf,i32,u32->u32",
    "VISE::_SMS_SET_REPLIES": "u32,buf->i32",
    "VISE::_SMS_POLL_REPLY": "u32,i32->i32,u32",
    "VISE::_SMS_CLEAR_THREAD": "u32->b",
    "VISE::_PHONE_INCOMING_CALL": "u32,buf,buf,u32->u32",
    "VISE::_PHONE_CALL_STATE": "i32->u32,u32,u32",
    "VISE::_PHONE_END_CALL": "u32->b",
    "VISE::_SOCIAL_REGISTER_PROFILE": "buf,buf,buf,u64,u32,u32,u32,u32,u32->u32",
    "VISE::_SOCIAL_ADD_POST": "u32,u64,buf,buf,buf,u32,u32,buf->u32",
    "VISE::_SOCIAL_ADD_COMMENT": "u32,u32,buf,buf,buf,u32->u32",
    "VISE::_SOCIAL_SET_LIKE": "u32,u32,b->i32",
    "VISE::_SOCIAL_POLL_EVENT": "->u32,u32,u32",
    "VISE::_SOCIAL_CLEAR": "->b",
    "VISE::_SOCIAL_SNAPSHOT": "buf,i32->i32",
    "VISE::_SOCIAL_REMOVE": "u32,u32->b",
    "VISE::_SOCIAL_SET_IMAGE": "u32,u64,f32,f32,f32,f32->b",
    "VISE::_SOCIAL_SET_INTERACT": "u32,buf->b",
}

# Alternate signatures accepted in addition to the canonical entry in VISE_BUILTIN_NATIVES.
VISE_BUILTIN_ALT_SIGNATURES: dict[str, tuple[str, ...]] = {
    "VISE::_WARDROBE_SLOT_OF": ("u32->u32",),
    "VISE::_CREATE_OBJECT": ("u64,v3->i32",),
    "VISE::_GIVE_ITEM_TO_PED": ("h,u32,i32,i32->i32",),
    "VISE::_WARDROBE_ITEM_COUNT": ("i32->u32", "u32->u32"),
    "VISE::_WARDROBE_GET_ITEM": ("i32,u32->u32", "u32,u32->u32"),
    "VISE::_WARDROBE_HAS_ITEM": ("i32,u32->b", "u32,u32->b"),
    "VISE::_WARDROBE_ADD_ITEM": ("i32,u32,u32->b", "u32,u32,u32->b"),
}

# `buf` arguments a native writes into: these take a buffer, never a `str` in its place.
VISE_BUILTIN_OUT_BUFFERS: dict[str, frozenset[int]] = {
    "VISE::_GET_TEXT_LABEL": frozenset({1}),
    "VISE::_SOCIAL_SNAPSHOT": frozenset({0}),
}

# Exact 64-bit hashes for VISE's built-in natives (hud_hint.hpp, interaction_text.hpp, text_labels.hpp,
# text_messages.hpp, phone_comms.hpp, outfit_collections.hpp, vehicle_create.hpp, timecycle_vars.hpp).
VISE_BUILTIN_NATIVE_HASHES: dict[str, str] = {
    "0X56495345484E5431": "VISE::_SHOW_HINT",
    "0X5649534549505431": "VISE::_SET_INTERACTION_PROMPT_TEXT",
    "0X5649534554584C31": "VISE::_SET_TEXT_LABEL",
    "0X5649534554584C30": "VISE::_CLEAR_TEXT_LABEL",
    "0X5649534554584C47": "VISE::_GET_TEXT_LABEL",
    "0X5649534554584D31": "VISE::_ADD_TEXT_MESSAGE",
    "0X564953454F434C31": "VISE::_LOAD_OUTFIT_COLLECTION",
    "0X564953454D4F5231": "VISE::_REQUEST_MODEL_OUTFIT",
    "0X564953454F434931": "VISE::_GET_OUTFIT_COLLECTION_ITEM",
    "0X5649534543525631": "VISE::_CREATE_VEHICLE",
    "0X5649534554435631": "VISE::_SET_TIMECYCLE_VAR_OVERRIDE",
    "0X5649534554435630": "VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE",
    "0X5649534554435647": "VISE::_GET_TIMECYCLE_VAR",
    "0X5649534550454431": "VISE::_CREATE_PED",
    "0X5649534543524F31": "VISE::_CREATE_OBJECT",
    "0X5649534547495631": "VISE::_GIVE_ITEM_TO_PED",
    "0X564953454F424A31": "VISE::_SHOW_OBJECTIVE",
    "0X564953454F424A30": "VISE::_CLEAR_OBJECTIVE",
    "0X5649534547505331": "VISE::_START_GPS_ROUTE",
    "0X5649534547505332": "VISE::_START_GPS_ROUTE_TO_BLIP",
    "0X5649534546524731": "VISE::_SET_ENTITY_CAN_BREAK",
    "0X5649534543415331": "VISE::_ADD_CASH",
    "0X5649534542414E4B": "VISE::_GET_BANK_BALANCE",
    "0X4C5842414E4B3031": "VISE::_LX_BANK",
    "0X56495345424B4352": "VISE::_BANK_CREDIT",
    "0X56495345424B524D": "VISE::_BANK_ROOM",
    "0X56495345424B4442": "VISE::_BANK_DEBIT",
    "0X5649534553544F01": "VISE::_FLOW_RUN",
    "0X5649534553544F02": "VISE::_IS_MISSION_ACTIVE",
    "0X5649534553544F03": "VISE::_FLOW_STATUS",
    "0X5649534553544F04": "VISE::_STORY_SAVE_WRITE_COUNT",
    "0X5649534553544F05": "VISE::_FLOW_IS_RUNNING",
    "0X5649534553544F06": "VISE::_FLOW_ACTIVE_COUNT",
    "0X5649534553544F07": "VISE::_FLOW_ACTIVE_NODE",
    "0X5649534553544F08": "VISE::_FLOW_REFRESH",
    "0X5649534553544F09": "VISE::_FLOW_PASS_NODE",
    "0X5649534553554231": "VISE::_SHOW_SUBTITLE",
    "0X5649534553554230": "VISE::_CLEAR_SUBTITLE",
    "0X5649534557524443": "VISE::_WARDROBE_ITEM_COUNT",
    "0X5649534557524447": "VISE::_WARDROBE_GET_ITEM",
    "0X5649534557524448": "VISE::_WARDROBE_HAS_ITEM",
    "0X5649534557524441": "VISE::_WARDROBE_ADD_ITEM",
    "0X564953454954464E": "VISE::_ITEM_INFO_FIND",
    "0X5649534549544354": "VISE::_ITEM_INFO_COUNT",
    "0X5649534549544841": "VISE::_ITEM_INFO_HASH_AT",
    "0X5649534547424153": "VISE::_GAME_IMAGE_BASE",
    "0X5649534549494144": "VISE::_ITEM_INFO_ADD",
    "0X5649534557475254": "VISE::_WARDROBE_GRANT",
    "0X5649534557475256": "VISE::_WARDROBE_GRANT_V",
    "0X5649534549505245": "VISE::_ITEM_INFO_PRELOAD",
    "0X5649534557534C54": "VISE::_WARDROBE_SLOT_OF",
    "0X564953455341444C": "VISE::_ITEM_SET_ADD_LIKE",
    "0X5649534553414453": "VISE::_ITEM_SET_ADD_SECTION",
    "0X5649534554585354": "VISE::_TEXT_SET",
    "0X56495345494E414D": "VISE::_ITEM_SET_NAME",
    "0X5649534553544941": "VISE::_STORE_ITEM_ADD",
    "0X564953455341544E": "VISE::_ITEM_SET_ADD_TO_NODE",
    "0X5649534553544946": "VISE::_STORE_ITEM_INFO",
    "0X564953454F50534E": "VISE::_STORE_OPEN_SECTION",
    "0X56495345534B4954": "VISE::_STORE_KIT_LOADED",
    "0X5649534553545348": "VISE::_STORE_ITEM_SHOW",
    "0X564953454D454D47": "VISE::_GAME_MEMORY",
    "0X56495345524B5754": "VISE::_STORE_RACKS_WATCH",
    "0X56495345434E5452": "VISE::_STORE_COUNTER_OPEN",
    "0X5649534550484E31": "VISE::_PHONE_NOTIFY",
    "0X56495345534D5331": "VISE::_SMS_SEND",
    "0X56495345534D5332": "VISE::_SMS_SET_REPLIES",
    "0X56495345534D5333": "VISE::_SMS_POLL_REPLY",
    "0X56495345534D5330": "VISE::_SMS_CLEAR_THREAD",
    "0X5649534550484331": "VISE::_PHONE_INCOMING_CALL",
    "0X5649534550484332": "VISE::_PHONE_CALL_STATE",
    "0X5649534550484330": "VISE::_PHONE_END_CALL",
    "0X56495345534F4331": "VISE::_SOCIAL_REGISTER_PROFILE",
    "0X56495345534F4332": "VISE::_SOCIAL_ADD_POST",
    "0X56495345534F4333": "VISE::_SOCIAL_ADD_COMMENT",
    "0X56495345534F4334": "VISE::_SOCIAL_SET_LIKE",
    "0X56495345534F4335": "VISE::_SOCIAL_POLL_EVENT",
    "0X56495345534F4336": "VISE::_SOCIAL_CLEAR",
    "0X56495345534F4337": "VISE::_SOCIAL_SNAPSHOT",
    "0X56495345534F4338": "VISE::_SOCIAL_REMOVE",
    "0X56495345534F4339": "VISE::_SOCIAL_SET_IMAGE",
    "0X56495345534F4341": "VISE::_SOCIAL_SET_INTERACT",
}

# Same-slot spellings, folded to one form when comparing signatures.
SIGNATURE_TOKEN_ALIASES: dict[str, str] = {
    "buffer": "buf",
    "string": "str",
    "handle": "h",
    "vec3": "v3",
    "bool": "b",
}

_LUA_NUM_LITERAL_RE = re.compile(
    r"^[+-]?(?:0[xX][0-9A-Fa-f_]+|\d[\d_]*(?:\.[\d_]*)?(?:[eE][+-]?\d+)?|\.\d[\d_]*(?:[eE][+-]?\d+)?)$"
)


def _parse_numeric_literal(expr: str) -> Optional[float]:
    s = expr.strip()
    if not _LUA_NUM_LITERAL_RE.fullmatch(s):
        return None
    cleaned = s.replace("_", "")
    try:
        if cleaned.lower().startswith(("0x", "+0x", "-0x")):
            return float(int(cleaned, 16))
        return float(cleaned)
    except ValueError:
        return None


def _is_non_buffer_lua_literal(expr: str) -> bool:
    """Return True if expr is a plain Lua literal that cannot be a Luau `buffer`."""
    s = expr.strip()
    if not s:
        return False
    if s in ("nil", "true", "false"):
        return True
    if _LUA_NUM_LITERAL_RE.fullmatch(s):
        return True
    if len(s) >= 2 and s[0] in ('"', "'", "`") and s[-1] == s[0]:
        q = s[0]
        i = 1
        while i < len(s) - 1:
            if s[i] == "\\":
                i += 2
                continue
            if s[i] == q:
                return False
            i += 1
        return True
    if s.startswith("[[") and s.endswith("]]") and "]]" not in s[2:-2]:
        return True
    return False


def normalize_signature(sig: str) -> str:
    """Fold whitespace and same-slot token spellings, e.g. 'h, buffer -> bool' -> 'h,buf->b'."""
    args, _, rets = re.sub(r"[ 	]+", "", sig).partition("->")

    def fold(side: str) -> str:
        return ",".join(SIGNATURE_TOKEN_ALIASES.get(t, t) for t in side.split(",")) if side else ""

    return fold(args) + "->" + fold(rets)


def vise_builtin_signature_matches(
    expected: str, actual: str, out_args: frozenset[int] = frozenset()
) -> bool:
    """True for `expected` itself, and for `str` in place of any of its `buf` arguments
    except those at the positions in `out_args`.

    A `buf` argument the native only reads is NUL-terminated text. A `str` argument passes
    the same thing: the runtime copies the Luau string and adds the terminator. A `buf` the
    native writes into needs a buffer: a string's copy is too small and is not copied back.
    """
    want_args, _, want_rets = normalize_signature(expected).partition("->")
    got_args, _, got_rets = normalize_signature(actual).partition("->")
    if want_rets != got_rets:
        return False
    want = want_args.split(",") if want_args else []
    got = got_args.split(",") if got_args else []
    return len(want) == len(got) and all(
        g == w or (w == "buf" and g == "str" and i not in out_args)
        for i, (w, g) in enumerate(zip(want, got))
    )


def vise_builtin_diagnostic(
    *,
    file_label: str,
    line: int,
    col: int,
    name: str,
    luau_sig: Optional[str],
    call_args: Optional[list[str]] = None,
) -> Optional[Diagnostic]:
    """An error for an unknown VISE:: name, wrong signature, or out-of-range literal arg."""
    expected = VISE_BUILTIN_NATIVES.get(name)
    if expected is None:
        close = difflib.get_close_matches(name, list(VISE_BUILTIN_NATIVES), n=2, cutoff=0.65)
        hint = f" Did you mean {', '.join(close)}?" if close else ""
        return Diagnostic(
            file=file_label,
            line=line,
            column=col,
            severity="error",
            rule="unknown-native-name",
            native=name,
            message=(
                f"Unknown VISE native '{name}'. VISE offers "
                f"{', '.join(sorted(VISE_BUILTIN_NATIVES))}.{hint}"
            ),
        )
    accepted = (expected, *VISE_BUILTIN_ALT_SIGNATURES.get(name, ()))
    out_bufs = VISE_BUILTIN_OUT_BUFFERS.get(name, frozenset())
    if luau_sig is not None and not any(
        vise_builtin_signature_matches(sig, luau_sig, out_bufs) for sig in accepted
    ):
        return Diagnostic(
            file=file_label,
            line=line,
            column=col,
            severity="error",
            rule="vise-native-signature",
            native=name,
            message=f"{name} takes the signature `{expected}`, not `{luau_sig}`.",
        )
    if (
        name == "VISE::_SHOW_HINT"
        and luau_sig is not None
        and call_args is not None
        and len(call_args) >= 3
    ):
        secs = _parse_numeric_literal(call_args[2])
        if secs is not None and (secs < 0.0 or secs > 60.0):
            return Diagnostic(
                file=file_label,
                line=line,
                column=col,
                severity="error",
                rule="vise-native-arg-range",
                native=name,
                message=(
                    f"{name} `seconds` argument must be between 0 and 60 "
                    f"(0 keeps the hint up until cleared), got `{call_args[2].strip()}`."
                ),
            )
    return None


# Slot types parse_signature() accepts only on the argument side.
ARGUMENT_ONLY_SLOT_TYPES: frozenset[str] = frozenset({"buf", "buffer", "sbuf"})

# Exact named key table from plugins/luau/src/input_keys.cpp (kNamedKeys + kExtraPunctuation).
INPUT_NAMED_KEYS: frozenset[str] = frozenset({
    # Mouse
    "LMB", "MOUSE1", "RMB", "MOUSE2", "MMB", "MOUSE3",
    "XBUTTON1", "MOUSE4", "XBUTTON2", "MOUSE5",
    # Editing & Navigation
    "BACKSPACE", "BACK", "TAB", "ENTER", "RETURN",
    "SHIFT", "CTRL", "CONTROL", "ALT", "MENU", "PAUSE",
    "CAPSLOCK", "CAPS", "ESC", "ESCAPE", "SPACE", "SPACEBAR",
    "PAGEUP", "PGUP", "PAGEDOWN", "PGDN", "END", "HOME",
    "LEFT", "UP", "RIGHT", "DOWN", "INSERT", "INS", "DELETE", "DEL",
    # Numpad
    "NUMPAD0", "NUMPAD1", "NUMPAD2", "NUMPAD3", "NUMPAD4",
    "NUMPAD5", "NUMPAD6", "NUMPAD7", "NUMPAD8", "NUMPAD9",
    "NUM0", "NUM1", "NUM2", "NUM3", "NUM4",
    "NUM5", "NUM6", "NUM7", "NUM8", "NUM9",
    "MULTIPLY", "ADD", "SUBTRACT", "DECIMAL", "DIVIDE",
    # Left/Right Modifiers
    "LSHIFT", "RSHIFT", "LCTRL", "LCONTROL", "RCTRL", "RCONTROL",
    "LALT", "LMENU", "RALT", "RMENU",
    # Punctuation + kExtraPunctuation
    "SEMICOLON", "EQUALS", "PLUS", "COMMA", "MINUS", "PERIOD",
    "SLASH", "GRAVE", "TILDE", "LBRACKET", "BACKSLASH", "RBRACKET", "APOSTROPHE",
})
INPUT_SINGLE_CHAR_SYMBOLS: frozenset[str] = frozenset("-=[];',./\\`")

# Exact gamepad button and axis name tables from plugins/luau/src/input_pad.cpp.
INPUT_PAD_BUTTONS: frozenset[str] = frozenset({
    "A", "B", "X", "Y",
    "CROSS", "CIRCLE", "SQUARE", "TRIANGLE",
    "LB", "RB", "L1", "R1", "LEFT_SHOULDER", "RIGHT_SHOULDER",
    "LT", "RT", "L2", "R2", "LEFT_TRIGGER", "RIGHT_TRIGGER",
    "LS", "RS", "L3", "R3", "LEFT_STICK", "RIGHT_STICK",
    "START", "OPTIONS", "MENU",
    "BACK", "VIEW", "SELECT", "SHARE", "CREATE",
    "GUIDE", "PS", "HOME",
    "TOUCHPAD", "TOUCH_PAD", "TOUCH",
    "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT",
    "DPADUP", "DPADDOWN", "DPADLEFT", "DPADRIGHT",
    "DUP", "DDOWN", "DLEFT", "DRIGHT",
})
INPUT_PAD_AXES: frozenset[str] = frozenset({
    "LX", "LY", "RX", "RY", "LT", "RT",
    "LEFT_X", "LEFT_Y", "RIGHT_X", "RIGHT_Y",
    "L2", "R2", "LEFT_TRIGGER", "RIGHT_TRIGGER",
})

INTERFACE_CALL_RE = re.compile(
    r"(?:pcall\s*\(\s*vise\.native\.interface_call\s*,|vise\.native\.interface_call\s*\()",
    re.MULTILINE,
)
UI_CALLBACK_RE = re.compile(
    r"\bvise\.ui\.(?P<fn>on_menu|on_hud|on_render)\s*\(",
    re.MULTILINE,
)
NATIVE_CALL_OR_IFACE_RE = re.compile(
    r"\bvise\.native\.(?P<fn>call|interface_call)\b"
)
MENU_BRIDGE_CALL_RE = re.compile(
    r"\bvise\.menu\.(?P<fn>sync|poll_cmd)\b"
)
GLOBAL_PRINT_CALL_RE = re.compile(r"(?<![A-Za-z0-9_.:])print\s*\(")
INPUT_KEY_CALL_RE = re.compile(
    r"(?:pcall\s*\(\s*vise\.input\.(?P<pfn>is_down|just_pressed)\s*,|vise\.input\.(?P<fn>is_down|just_pressed)\s*\()",
    re.MULTILINE,
)
INPUT_PAD_BUTTON_CALL_RE = re.compile(
    r"(?:pcall\s*\(\s*vise\.input\.(?P<pfn>pad_is_down|pad_just_pressed)\s*,|vise\.input\.(?P<fn>pad_is_down|pad_just_pressed)\s*\()",
    re.MULTILINE,
)
INPUT_PAD_AXIS_CALL_RE = re.compile(
    r"(?:pcall\s*\(\s*vise\.input\.(?P<pfn>pad_axis)\s*,|vise\.input\.(?P<fn>pad_axis)\s*\()",
    re.MULTILINE,
)

# Sandboxed require() limits matching plugins/luau/src/luau_config.hpp / luau_config.cpp.
MAX_MODULE_NAME_BYTES = 128
MAX_MODULE_SEGMENT_BYTES = 64
MAX_MODULE_DEPTH = 4
WINDOWS_RESERVED_MODULE_NAMES: frozenset[str] = frozenset({
    "CON", "PRN", "AUX", "NUL",
    "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
    "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
})
REQUIRE_CALL_RE = re.compile(
    r"(?:pcall\s*\(\s*(?P<pfn>require)\s*,|(?<![A-Za-z0-9_.:])(?P<fn>require)\s*(?P<delim>\(|[\"']))",
    re.MULTILINE,
)

# Degree-to-radian conversion idioms that indicate a radians-as-degrees mistake.
DEG_TO_RAD_EXPR_RE = re.compile(
    r"(?:"
    r"\*\s*\(?\s*math\.pi\s*/\s*180(?:\.0*)?\s*\)?"
    r"|/\s*180(?:\.0*)?\s*\*\s*math\.pi"
    r"|math\.pi\s*/\s*180(?:\.0*)?\s*\*"
    r"|\*\s*(?:DEG_TO_RAD|deg_to_rad|kDegToRad|0\.01745\d*)\b"
    r")"
)

LOCAL_ASSIGN_RE = re.compile(
    r"^\s*(?:local\s+)?(?P<lhs>[A-Za-z_][A-Za-z0-9_]*(?:\s*,\s*[A-Za-z_][A-Za-z0-9_]*)*)\s*="
)


@dataclasses.dataclass(frozen=True)
class Diagnostic:
    file: str
    line: int
    column: int
    severity: str  # "error" | "warning"
    rule: str
    message: str
    native: Optional[str] = None
    hash: Optional[str] = None

    def to_dict(self) -> dict[str, object]:
        out: dict[str, object] = {
            "file": self.file,
            "line": self.line,
            "column": self.column,
            "severity": self.severity,
            "rule": self.rule,
            "message": self.message,
        }
        if self.native is not None:
            out["native"] = self.native
        if self.hash is not None:
            out["hash"] = self.hash
        return out


@dataclasses.dataclass
class Catalog:
    build: str
    by_hash: dict[str, dict[str, str]]
    by_name: dict[str, dict[str, str]]
    namespaces: set[str]
    names_by_ns: dict[str, list[str]]
    patches_by_hash: dict[str, dict[str, object]]


def normalize_hex64(raw: str) -> str:
    return "0x" + raw[2:].upper()


def load_catalog(natives_path: pathlib.Path, patches_path: Optional[pathlib.Path]) -> Catalog:
    if not natives_path.is_file():
        raise FileNotFoundError(f"Native profile not found: {natives_path}")

    raw_natives = json.loads(natives_path.read_text(encoding="utf-8"))
    build = str(raw_natives.get("build", "unknown"))
    by_hash: dict[str, dict[str, str]] = {}
    by_name: dict[str, dict[str, str]] = {}
    namespaces: set[str] = set()
    names_by_ns: dict[str, list[str]] = {}

    for entry in raw_natives.get("natives", []):
        h_raw = str(entry.get("hash", "")).strip()
        name = str(entry.get("name", "")).strip()
        if not h_raw or not name:
            continue
        h_key = h_raw.upper()
        norm_entry = {
            "hash": normalize_hex64(h_raw),
            "name": name,
            "rva": str(entry.get("rva", "")),
        }
        by_hash[h_key] = norm_entry
        by_name[name] = norm_entry
        if "::" in name:
            ns = name.split("::", 1)[0]
            namespaces.add(ns)
            names_by_ns.setdefault(ns, []).append(name)

    patches_by_hash: dict[str, dict[str, object]] = {}
    if patches_path is not None and patches_path.is_file():
        raw_patches = json.loads(patches_path.read_text(encoding="utf-8"))
        for patch in raw_patches.get("patches", []):
            h_raw = str(patch.get("hash", "")).strip()
            if h_raw:
                patches_by_hash[h_raw.upper()] = patch

    for entry in raw_natives.get("natives", []):
        signature = entry.get("verified_x64_sig")
        key = str(entry.get("hash", "")).strip().upper()
        if key in by_hash and signature:
            patches_by_hash.setdefault(key, {})["verified_x64_sig"] = signature

    return Catalog(
        build=build,
        by_hash=by_hash,
        by_name=by_name,
        namespaces=namespaces,
        names_by_ns=names_by_ns,
        patches_by_hash=patches_by_hash,
    )


def strip_luau_comments(source: str) -> tuple[str, dict[int, set[str]]]:
    """Strip Luau single-line and block comments while preserving line/column positions.

    Also records per-line inline validator directives (`-- vise-validate: ignore`
    or `-- vise-validate: model-hash`).
    """
    n = len(source)
    out: list[str] = []
    directives: dict[int, set[str]] = {}
    i = 0
    line = 1

    while i < n:
        ch = source[i]

        # String literals: preserve verbatim so "--" inside strings is never stripped.
        if ch in ('"', "'", "`"):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = source[i]
                out.append(c)
                if c == "\n":
                    line += 1
                if c == "\\" and i + 1 < n:
                    i += 1
                    nxt = source[i]
                    out.append(nxt)
                    if nxt == "\n":
                        line += 1
                    i += 1
                    continue
                i += 1
                if c == quote:
                    break
            continue

        # Long bracket string literal [[ ... ]] or [=[ ... ]=]
        if ch == "[" and i + 1 < n and source[i + 1] in ("[", "="):
            j = i + 1
            while j < n and source[j] == "=":
                j += 1
            if j < n and source[j] == "[":
                eq_count = j - (i + 1)
                close_seq = "]" + ("=" * eq_count) + "]"
                end_idx = source.find(close_seq, j + 1)
                if end_idx == -1:
                    chunk = source[i:]
                    out.append(chunk)
                    line += chunk.count("\n")
                    i = n
                else:
                    chunk = source[i : end_idx + len(close_seq)]
                    out.append(chunk)
                    line += chunk.count("\n")
                    i = end_idx + len(close_seq)
                continue

        # Comments: --[[ ... ]] or -- ...
        if ch == "-" and i + 1 < n and source[i + 1] == "-":
            comment_start = i
            j = i + 2
            is_block = False
            if j < n and source[j] == "[":
                k = j + 1
                while k < n and source[k] == "=":
                    k += 1
                if k < n and source[k] == "[":
                    is_block = True
                    eq_count = k - (j + 1)
                    close_seq = "]" + ("=" * eq_count) + "]"
                    end_idx = source.find(close_seq, k + 1)
                    if end_idx == -1:
                        comment_text = source[comment_start:]
                        i = n
                    else:
                        comment_text = source[comment_start : end_idx + len(close_seq)]
                        i = end_idx + len(close_seq)
                    for c in comment_text:
                        if c == "\n":
                            out.append("\n")
                            line += 1
                        else:
                            out.append(" ")
            if not is_block:
                nl = source.find("\n", i)
                if nl == -1:
                    comment_text = source[comment_start:]
                    i = n
                else:
                    comment_text = source[comment_start:nl]
                    i = nl
                m_dir = re.search(r"vise-validate\s*:\s*([a-zA-Z0-9_,-]+)", comment_text)
                if m_dir:
                    tokens = {t.strip().lower() for t in m_dir.group(1).split(",") if t.strip()}
                    directives.setdefault(line, set()).update(tokens)
                out.append(" " * len(comment_text))
            continue

        out.append(ch)
        if ch == "\n":
            line += 1
        i += 1

    return "".join(out), directives


def offset_to_line_col(text: str, offset: int) -> tuple[int, int]:
    line = text.count("\n", 0, offset) + 1
    last_nl = text.rfind("\n", 0, offset)
    col = offset + 1 if last_nl == -1 else offset - last_nl
    return line, col


def find_model_hash_table_lines(code_lines: list[str]) -> set[int]:
    """Return 1-based line numbers inside table literals clearly holding model/asset hashes."""
    model_lines: set[int] = set()
    depth = 0
    in_model_table = False
    for idx, line in enumerate(code_lines, start=1):
        if not in_model_table:
            if MODEL_HASH_CONTEXT_RE.search(line):
                model_lines.add(idx)
                opens = line.count("{")
                closes = line.count("}")
                if opens > closes:
                    in_model_table = True
                    depth = opens - closes
        else:
            model_lines.add(idx)
            depth += line.count("{") - line.count("}")
            if depth <= 0:
                in_model_table = False
                depth = 0
    return model_lines


def mask_luau_strings(code: str) -> str:
    """Replace Luau string literal contents with spaces while preserving offsets and newlines."""
    n = len(code)
    out: list[str] = []
    i = 0
    while i < n:
        ch = code[i]
        if ch in ('"', "'", "`"):
            q = ch
            out.append(ch)
            i += 1
            while i < n:
                c = code[i]
                if c == "\\" and i + 1 < n:
                    nxt = code[i + 1]
                    out.append(" ")
                    out.append("\n" if nxt == "\n" else " ")
                    i += 2
                    continue
                i += 1
                if c == q:
                    out.append(q)
                    break
                out.append("\n" if c == "\n" else " ")
            continue
        if ch == "[" and i + 1 < n and code[i + 1] in ("[", "="):
            j = i + 1
            while j < n and code[j] == "=":
                j += 1
            if j < n and code[j] == "[":
                eq_count = j - (i + 1)
                close_seq = "]" + ("=" * eq_count) + "]"
                end_idx = code.find(close_seq, j + 1)
                chunk_end = n if end_idx == -1 else end_idx + len(close_seq)
                for c in code[i:chunk_end]:
                    out.append("\n" if c == "\n" else " ")
                i = chunk_end
                continue
        out.append(ch)
        i += 1
    return "".join(out)


def _find_matching_paren(code: str, open_paren: int) -> int:
    """Return the index of the ')' matching code[open_paren] == '(', or -1."""
    depth = 0
    i = open_paren
    n = len(code)
    while i < n:
        c = code[i]
        if c in ('"', "'", "`"):
            q = c
            i += 1
            while i < n:
                if code[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if code[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if c == "[" and i + 1 < n and code[i + 1] in ("[", "="):
            j = i + 1
            while j < n and code[j] == "=":
                j += 1
            if j < n and code[j] == "[":
                close_seq = "]" + ("=" * (j - (i + 1))) + "]"
                end_idx = code.find(close_seq, j + 1)
                if end_idx == -1:
                    return -1
                i = end_idx + len(close_seq)
                continue
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def _split_top_level_args(payload: str) -> list[str]:
    """Split a comma-separated Luau argument list at top-level nesting depth."""
    payload = payload.strip()
    if not payload:
        return []
    args: list[str] = []
    buf: list[str] = []
    depth_paren = 0
    depth_brace = 0
    depth_brack = 0
    i = 0
    n = len(payload)
    while i < n:
        c = payload[i]
        if c in ('"', "'", "`"):
            q = c
            buf.append(c)
            i += 1
            while i < n:
                ch = payload[i]
                buf.append(ch)
                if ch == "\\" and i + 1 < n:
                    i += 1
                    buf.append(payload[i])
                    i += 1
                    continue
                i += 1
                if ch == q:
                    break
            continue
        if c == "(":
            depth_paren += 1
        elif c == ")":
            depth_paren = max(0, depth_paren - 1)
        elif c == "{":
            depth_brace += 1
        elif c == "}":
            depth_brace = max(0, depth_brace - 1)
        elif c == "[":
            depth_brack += 1
        elif c == "]":
            depth_brack = max(0, depth_brack - 1)
        elif c == "," and depth_paren == 0 and depth_brace == 0 and depth_brack == 0:
            args.append("".join(buf).strip())
            buf = []
            i += 1
            continue
        buf.append(c)
        i += 1
    tail = "".join(buf).strip()
    if tail:
        args.append(tail)
    return args


def _unquote_luau_string(expr: str) -> Optional[str]:
    """Return unescaped string value if expr is a quoted Luau string literal, else None."""
    s = expr.strip()
    if len(s) < 2 or s[0] not in ('"', "'") or s[-1] != s[0]:
        return None
    q = s[0]
    inner = s[1:-1]
    out: list[str] = []
    i = 0
    n = len(inner)
    while i < n:
        c = inner[i]
        if c == "\\" and i + 1 < n:
            nxt = inner[i + 1]
            escapes = {"n": "\n", "r": "\r", "t": "\t", "0": "\0", "\\": "\\", '"': '"', "'": "'"}
            out.append(escapes.get(nxt, nxt))
            i += 2
            continue
        if c == q:
            return None
        out.append(c)
        i += 1
    return "".join(out)


def is_valid_input_key(name: str) -> bool:
    """Match resolve_virtual_key() in plugins/luau/src/input_keys.cpp exactly."""
    if not name or len(name) > 16 or not name.isascii():
        return False
    upper = name.upper()
    if len(upper) == 1:
        ch = upper[0]
        return ("A" <= ch <= "Z") or ("0" <= ch <= "9") or (ch in INPUT_SINGLE_CHAR_SYMBOLS)
    if upper[0] == "F" and len(upper) in (2, 3) and upper[1:].isdigit():
        if 1 <= int(upper[1:]) <= 24:
            return True
    return upper in INPUT_NAMED_KEYS


def _extract_call_args(code: str, m: re.Match[str]) -> Optional[list[str]]:
    """Extract top-level runtime argument expressions after target/sig in vise.native.call(...)."""
    fn = m.group("fn") or m.group("pfn")
    if fn != "call":
        return None
    open_paren = code.find("(", m.start())
    if open_paren == -1:
        return None
    end_paren = _find_matching_paren(code, open_paren)
    if end_paren == -1:
        return None
    payload_start = m.end("sig") if m.group("sig") else m.end("target")
    if payload_start >= end_paren:
        return []
    payload = code[payload_start:end_paren].strip()
    if payload.startswith(","):
        payload = payload[1:].strip()
    return _split_top_level_args(payload)


_FLOAT_LITERAL_RE = re.compile(r"^[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?$")
_EMBEDDED_NUM_RE = re.compile(
    r"(?<![A-Za-z0-9_.])(?<!0[xX])(\d+(?:\.\d+)?|\.\d+)(?![A-Za-z0-9_])"
)


def _expr_exceeds_one(expr: str) -> Optional[float]:
    """Return a float > 1.0 if a Luau argument expression sets a multiplier > 1.0."""
    cleaned = expr.strip()
    while cleaned.startswith("(") and cleaned.endswith(")"):
        inner = cleaned[1:-1].strip()
        if inner.count("(") == inner.count(")"):
            cleaned = inner
        else:
            break
    if _FLOAT_LITERAL_RE.fullmatch(cleaned):
        val = float(cleaned)
        return val if val > 1.0 else None
    # Strip hex literals before scanning embedded numeric literals (e.g. `if ohk then 100.0 else 1.0`).
    no_hex = re.sub(r"\b0[xX][0-9A-Fa-f]+\b", " ", cleaned)
    best: Optional[float] = None
    for m in _EMBEDDED_NUM_RE.finditer(no_hex):
        val = float(m.group(1))
        if val > 1.0 and (best is None or val > best):
            best = val
    return best


def find_native_call_arg_hex_spans(code: str) -> list[tuple[int, int]]:
    """Return character spans of non-target arguments inside vise.native.call(...).

    In `vise.native.call(target, sig, arg1, arg2, ...)`, arg1+ may be 64-bit
    model hashes (`"0x4892BE1F9E76DE37"` passed to a `u64` slot), which must not
    be misclassified as native handler hashes.
    """
    spans: list[tuple[int, int]] = []
    for m in NATIVE_CALL_RE.finditer(code):
        fn = m.group("fn") or m.group("pfn")
        if fn != "call":
            continue
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        # Everything after the signature argument (or after target) inside the call is arg payload.
        payload_start = m.end("sig") if m.group("sig") else m.end("target")
        if payload_start < end_paren:
            spans.append((payload_start, end_paren))
    return spans


def span_contains(spans: list[tuple[int, int]], pos: int) -> bool:
    for lo, hi in spans:
        if lo <= pos < hi:
            return True
    return False


def _short_note(note: str, limit: int = 180) -> str:
    compact = " ".join(note.split())
    if len(compact) <= limit:
        return compact
    return compact[: limit - 3].rstrip() + "..."


def _parse_luau_sig_args(luau_sig: str) -> Optional[list[str]]:
    if "->" not in luau_sig:
        return None
    arg_part = luau_sig.split("->", 1)[0].strip()
    if not arg_part:
        return []
    return [t.strip().lower() for t in arg_part.split(",") if t.strip()]


def _luau_sig_arg_cells(luau_sig: str) -> Optional[int]:
    args = _parse_luau_sig_args(luau_sig)
    if args is None:
        return None
    cells = 0
    for tok in args:
        slot_info = RUNTIME_SLOT_TYPES.get(tok)
        if slot_info is None:
            return None
        cells += slot_info[0]
    return cells


def check_runtime_signature_and_arity(
    *,
    file_label: str,
    line: int,
    col: int,
    call_kind: str,
    luau_sig: str,
    call_args: Optional[list[str]],
    diagnostics: list[Diagnostic],
    native_name: Optional[str] = None,
    norm_hash: Optional[str] = None,
) -> None:
    """Validate Luau native signature tokens and Lua argument count against plugin.cpp ABI."""
    if "->" not in luau_sig:
        diagnostics.append(
            Diagnostic(
                file=file_label,
                line=line,
                column=col,
                severity="error",
                rule="malformed-native-signature",
                native=native_name,
                hash=norm_hash,
                message=(
                    f"{call_kind} signature `{luau_sig}` is missing `->` "
                    "(expected `<args>-><returns>`, e.g. `h,i32->b` or `->`)."
                ),
            )
        )
        return

    args_part, rets_part = luau_sig.split("->", 1)
    expected_lua_args = 0
    sig_valid = True
    has_vec3_arg = False
    buf_arg_indices: list[int] = []

    for side_name, side_raw in (("argument", args_part), ("return", rets_part)):
        trimmed = side_raw.strip(" \t")
        if not trimmed:
            continue
        for raw_tok in trimmed.split(","):
            tok = raw_tok.strip(" \t")
            if not tok:
                sig_valid = False
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="malformed-native-signature",
                        native=native_name,
                        hash=norm_hash,
                        message=(
                            f"{call_kind} signature `{luau_sig}` contains an empty {side_name} "
                            "type token."
                        ),
                    )
                )
                continue
            slot_info = RUNTIME_SLOT_TYPES.get(tok)
            if slot_info is None:
                sig_valid = False
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="unsupported-signature-token",
                        native=native_name,
                        hash=norm_hash,
                        message=(
                            f"{call_kind} signature `{luau_sig}` uses unsupported {side_name} "
                            f"token `{tok}` (runtime parse_slot_type accepts only: "
                            "i32, u32, b/bool, f32, i64, u64, h/handle, v3/vec3, str/string, "
                            "and for arguments buf/buffer/sbuf)."
                        ),
                    )
                )
                continue
            if side_name == "return" and tok in ARGUMENT_ONLY_SLOT_TYPES:
                sig_valid = False
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="unsupported-signature-token",
                        native=native_name,
                        hash=norm_hash,
                        message=(
                            f"{call_kind} signature `{luau_sig}` returns `{tok}`; "
                            "buf/buffer/sbuf is only allowed as a native argument."
                        ),
                    )
                )
                continue
            if side_name == "argument":
                if tok in ARGUMENT_ONLY_SLOT_TYPES:
                    buf_arg_indices.append(expected_lua_args)
                expected_lua_args += slot_info[1]
                if tok in ("v3", "vec3"):
                    has_vec3_arg = True

    if not sig_valid or call_args is None:
        return
    if any(arg.strip() == "..." for arg in call_args):
        return
    actual_lua_args = len(call_args)
    if actual_lua_args != expected_lua_args:
        vec3_note = " (`v3`/`vec3` consumes 3 Lua args)" if has_vec3_arg else ""
        diagnostics.append(
            Diagnostic(
                file=file_label,
                line=line,
                column=col,
                severity="error",
                rule="native-call-arity-mismatch",
                native=native_name,
                hash=norm_hash,
                message=(
                    f"{call_kind} with signature `{luau_sig}` expects {expected_lua_args} Lua "
                    f"argument(s){vec3_note}, but got {actual_lua_args}."
                ),
            )
        )
        return
    for buf_idx in buf_arg_indices:
        if buf_idx < len(call_args):
            arg_expr = call_args[buf_idx].strip()
            if _is_non_buffer_lua_literal(arg_expr):
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="buffer-arg-not-buffer",
                        native=native_name,
                        hash=norm_hash,
                        message=(
                            f"Argument {buf_idx + 1} for `buf`/`buffer` slot in `{call_kind}` "
                            f"is a Lua literal (`{arg_expr}`), not a Luau `buffer`; allocate a "
                            "NUL-terminated buffer with `buffer.create(#s + 1)` and "
                            "`buffer.writestring(b, 0, s)`."
                        ),
                    )
                )


def _check_u64_sig_mismatch(luau_sig: str, verified_sig: str) -> bool:
    """Return True if a Luau signature passes 32-bit int/u32 where verified_x64_sig expects u64."""
    if "->" not in luau_sig or "->" not in verified_sig:
        return False
    luau_args = [t.strip().lower() for t in luau_sig.split("->", 1)[0].split(",") if t.strip()]
    ver_args = [t.strip().lower() for t in verified_sig.split("->", 1)[0].split(",") if t.strip()]
    for l_tok, v_tok in zip(luau_args, ver_args):
        if v_tok == "u64" and l_tok in ("u32", "i32"):
            return True
    return False


def emit_patch_diagnostics(
    *,
    file_label: str,
    line: int,
    col: int,
    hash_key: str,
    native_name: str,
    luau_sig: Optional[str],
    catalog: Catalog,
    seen_warnings: set[tuple[int, str, str]],
    diagnostics: list[Diagnostic],
    call_args: Optional[list[str]] = None,
) -> None:
    norm_hash = normalize_hex64(hash_key)

    # 1. Explicit GTA VI 1.0.2.1 dead ring buffer warning for SET_PLAYER_MODEL.
    if hash_key == SET_PLAYER_MODEL_HASH:
        key = (line, "dead-native-set-player-model", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="dead-native-set-player-model",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) writes to a dead write-only queue "
                        "(dead ring buffer) in GTA VI 1.0.2.1 and does not swap the player model at runtime."
                    ),
                )
            )
        return

    # 2. Explicit GTA VI 1.0.2.1 warning for PLAYER::CHANGE_PLAYER_PED (event 0x24A only).
    if hash_key == CHANGE_PLAYER_PED_HASH:
        key = (line, "dead-native-change-player-ped", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="dead-native-change-player-ped",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) only dispatches script event 0x24A and does not "
                        "swap the player ped in GTA VI 1.0.2.1; use PLAYER::_CHANGE_PLAYER_TO_PED "
                        "(0x0AB768C90340657C) instead."
                    ),
                )
            )
        return

    # 3. Explicit GTA VI 1.0.2.1 warning for misnamed PED::SET_PED_ARMOUR (CPedECS_C3E timer).
    if hash_key == SET_PED_ARMOUR_HASH:
        key = (line, "misnamed-native-set-ped-armour", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="misnamed-native-set-ped-armour",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) is a repurposed CPedECS_C3E timer native in "
                        "GTA VI 1.0.2.1 (NOT body armour); use 6-zone armour natives "
                        "PED::_FORCE_SET_PED_ARMOUR_ON_BODY_PART (0xD4074D363491668F), "
                        "PED::_SET_PED_ARMOUR_ZONE_HEALTH (0xC3357AF4A6E5DEC9), or "
                        "PED::_GET_PED_TOTAL_ARMOUR (0x6FC6758E4241EB7C)."
                    ),
                )
            )
        return

    # 3b. Explicit GTA VI 1.0.2.1 warning for misnamed STREAMING::NEW_LOAD_SCENE_STOP.
    if hash_key == NEW_LOAD_SCENE_STOP_HASH:
        key = (line, "misnamed-native-new-load-scene-stop", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="misnamed-native-new-load-scene-stop",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) is misnamed upstream in GTA VI 1.0.2.1 "
                        "(only zeroes a timer counter and does NOT stop the load scene); "
                        "use STREAMING::LOAD_SCENE_STOP (0x63C1863CA574FEE6) instead."
                    ),
                )
            )
        return

    # 3b2. Explicit GTA VI 1.0.2.1 warning for misnamed VEHICLE::IS_VEHICLE_EXTRA_TURNED_ON.
    if hash_key == IS_VEHICLE_EXTRA_TURNED_ON_HASH:
        key = (line, "misnamed-native-is-vehicle-extra-turned-on", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="misnamed-native-is-vehicle-extra-turned-on",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) is misnamed in GTA VI 1.0.2.1: it resolves "
                        "CVehicleECS_C0F and queries a CVehicleDoor flag bit (bit 17 / 0x20000), "
                        "NOT vehicle extras (use CVehicleModComponent shop items instead)."
                    ),
                )
            )
        return

    # 3b3. Built-in warnings for all 5 binary-verified stubbed no-op VEHICLE:: natives in 1.0.2.1.
    if hash_key in STUBBED_NOOP_VEHICLE_NATIVES:
        veh_name, replacement = STUBBED_NOOP_VEHICLE_NATIVES[hash_key]
        key = (line, "noop-stub", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="noop-stub",
                    native=veh_name,
                    hash=norm_hash,
                    message=(
                        f"{veh_name} ({norm_hash}) is a stubbed no-op in GTA VI 1.0.2.1 "
                        f"(lock/unlock immediate return); use {replacement} instead."
                    ),
                )
            )
        return

    # 3b4. Built-in warning for stubbed no-op INVENTORY::_APPLY_INVENTORY_UPDATES (0x03E82AB0).
    if hash_key == APPLY_INVENTORY_UPDATES_HASH:
        key = (line, "noop-stub", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="noop-stub",
                    native="INVENTORY::_APPLY_INVENTORY_UPDATES",
                    hash=norm_hash,
                    message=(
                        f"INVENTORY::_APPLY_INVENTORY_UPDATES ({norm_hash} @ 0x03E82AB0) is a "
                        "stubbed no-op in GTA VI 1.0.2.1 (empty lock/unlock with no implementation "
                        "call); inventory updates execute asynchronously without calling this native."
                    ),
                )
            )
        return

    # 3b4b. Built-in warning for orphaned write-only MISC::SET_RAIN (0xD97CF029E6C203FA).
    if hash_key == SET_RAIN_HASH:
        key = (line, "dead-native-set-rain", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="dead-native-set-rain",
                    native="MISC::SET_RAIN",
                    hash=norm_hash,
                    message=(
                        f"MISC::SET_RAIN ({norm_hash}) writes to an orphaned write-only global "
                        "(0x14AB46404, 0 readers in .text) in GTA VI 1.0.2.1; rain is driven by "
                        "volumetric cloud/weather state — use MISC::SET_WEATHER_TYPE / "
                        "MISC::SET_CURR_WEATHER_STATE or MISC::_SET_PUDDLE_LEVEL_OVERRIDE instead."
                    ),
                )
            )
        return

    # 3b4c. Built-in warning for misnamed MISC::SET_WIND_DIRECTION / _CLEAR_WIND_DIRECTION.
    if hash_key in (SET_WIND_DIRECTION_HASH, CLEAR_WIND_DIRECTION_HASH):
        key = (line, "misnamed-native-set-wind-direction", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="misnamed-native-set-wind-direction",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) is MISNAMED upstream in GTA VI 1.0.2.1: "
                        "it does NOT touch wind direction — it sets/clears the surface wetness "
                        "override global (0x14AB46410, read by CWeather::UpdateWetness @ 0x00D74BF0). "
                        "Use MISC::SET_WIND_SPEED (minimum floor) for wind or document wetness intent."
                    ),
                )
            )
        return

    # 3b4d. Built-in warnings for complete no-op stub weather MISC:: natives in 1.0.2.1.
    if hash_key in STUBBED_NOOP_WEATHER_NATIVES:
        w_name, replacement = STUBBED_NOOP_WEATHER_NATIVES[hash_key]
        key = (line, "noop-stub", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="noop-stub",
                    native=w_name,
                    hash=norm_hash,
                    message=(
                        f"{w_name} ({norm_hash}) is a complete no-op stub in GTA VI 1.0.2.1 "
                        f"(locks/unlocks 0x14AAD44E0 with zero side effects); use {replacement} instead."
                    ),
                )
            )
        return

    # 3b4d2. TRAP: PLAYER::GET_PLAYER_GROUP returns an i32 interaction group, NOT a 16B CPedGroup!
    if hash_key == GET_PLAYER_GROUP_HASH:
        key = (line, "trap-native-get-player-group", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="trap-native-get-player-group",
                    native="PLAYER::GET_PLAYER_GROUP",
                    hash=norm_hash,
                    message=(
                        f"PLAYER::GET_PLAYER_GROUP ({norm_hash}) is a TRAP in GTA VI 1.0.2.1: "
                        "it returns a 32-bit `i32` interaction-option group, NOT a 16-byte `CPedGroup` "
                        "handle! Use PED::GET_PED_GROUP_INDEX (0x4B18598A0E9D1ECC, `h->h`) instead."
                    ),
                )
            )
        return

    # 3b4d3. MISNAMED: VEHICLE::SET_AMBIENT_VEHICLE_RANGE_MULTIPLIER_THIS_FRAME writes persistent cap!
    if hash_key == SET_AMBIENT_VEHICLE_RANGE_MULTIPLIER_THIS_FRAME_HASH:
        key = (line, "misnamed-native-set-ambient-vehicle-range", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="misnamed-native-set-ambient-vehicle-range",
                    native="VEHICLE::SET_AMBIENT_VEHICLE_RANGE_MULTIPLIER_THIS_FRAME",
                    hash=norm_hash,
                    message=(
                        f"VEHICLE::SET_AMBIENT_VEHICLE_RANGE_MULTIPLIER_THIS_FRAME ({norm_hash}) is "
                        "MISNAMED upstream in GTA VI 1.0.2.1: it writes the PERSISTENT random-vehicle "
                        "density cap global (0x0A4A7D1C, NOT range and NOT per-frame)! Use "
                        "VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_CAP (0x5500241FDEFFE663) to control "
                        "both persistent vehicle density caps cleanly."
                    ),
                )
            )
        return

    # 3b4d4. CRITICAL ABI BREAK: PED::ADD_RELATIONSHIP_GROUP takes u32 JOAAT32 hash, NOT string!
    if luau_sig is not None and hash_key == ADD_RELATIONSHIP_GROUP_HASH:
        luau_args = _parse_luau_sig_args(luau_sig)
        if luau_args is not None and len(luau_args) >= 1 and luau_args[0] in ("s", "str", "string"):
            key = (line, "rel-group-hash-string-abi", hash_key)
            if key not in seen_warnings:
                seen_warnings.add(key)
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="warning",
                        rule="rel-group-hash-string-abi",
                        native="PED::ADD_RELATIONSHIP_GROUP",
                        hash=norm_hash,
                        message=(
                            f"PED::ADD_RELATIONSHIP_GROUP ({norm_hash}) takes a 32-bit `u32` JOAAT32 "
                            "hash (`u32,u64->b` via `vise.joaat(...)`) as arg0 in GTA VI 1.0.2.1 — "
                            "NOT a string (`s`/`str`), which truncates the pointer to 32 bits! "
                            f"Script signature `{luau_sig}` passes `{luau_args[0]}`."
                        ),
                    )
                )

    # 3b4e. CRITICAL ABI BREAK: STREAMING::*ANIM_DICT*/*CLIP_SET* & anim task natives take u32 JOAAT32 hashes, NOT strings!
    if luau_sig is not None and hash_key in ANIM_JOAAT32_HASH_NATIVES:
        anim_name, hash_arg_indices, example_sig = ANIM_JOAAT32_HASH_NATIVES[hash_key]
        luau_args = _parse_luau_sig_args(luau_sig)
        if luau_args is not None:
            for arg_idx in hash_arg_indices:
                if arg_idx < len(luau_args) and luau_args[arg_idx] in ("s", "str", "string"):
                    bad_tok = luau_args[arg_idx]
                    key = (line, "anim-hash-string-abi", hash_key)
                    if key not in seen_warnings:
                        seen_warnings.add(key)
                        diagnostics.append(
                            Diagnostic(
                                file=file_label,
                                line=line,
                                column=col,
                                severity="warning",
                                rule="anim-hash-string-abi",
                                native=anim_name,
                                hash=norm_hash,
                                message=(
                                    f"{anim_name} ({norm_hash}) takes a 32-bit `u32` JOAAT32 hash "
                                    f"(e.g. `{example_sig}` via `vise.joaat(...)`) in GTA VI 1.0.2.1 "
                                    "— NOT a string (`s`/`str`), which truncates the pointer to 32 bits "
                                    f"and silently fails! Script signature `{luau_sig}` passes `{bad_tok}`."
                                ),
                            )
                        )
                    break

    # 3b5. CRITICAL ABI BREAK: WEAPON::SET_AMMO_IN_CLIP takes Guid* (u64) as arg2, NOT u32/i32!
    # A `buf`/`buffer` argument passes its bytes' address, so it is a pointer too.
    if luau_sig is not None and hash_key == SET_AMMO_IN_CLIP_HASH:
        luau_args = _parse_luau_sig_args(luau_sig)
        if luau_args is not None and len(luau_args) >= 2 and luau_args[1] not in ("u64", "buf", "buffer"):
            key = (line, "set-ammo-in-clip-guid-ptr-abi", hash_key)
            if key not in seen_warnings:
                seen_warnings.add(key)
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="warning",
                        rule="set-ammo-in-clip-guid-ptr-abi",
                        native="WEAPON::SET_AMMO_IN_CLIP",
                        hash=norm_hash,
                        message=(
                            f"WEAPON::SET_AMMO_IN_CLIP ({norm_hash}) takes a 64-bit Guid* pointer "
                            "as arg2 in GTA VI 1.0.2.1 (NOT a u32/i32 weaponHash — passing a 32-bit "
                            f"hash dereferences it as a pointer and crashes!), but script signature "
                            f"`{luau_sig}` passes `{luau_args[1]}`. Use "
                            "WEAPON::_REFILL_AMMO_IN_CURRENT_PED_WEAPON (0x543FAA0BF5D54848) or "
                            "pass a Guid* (`u64`, or a `buf` holding the Guid)."
                        ),
                    )
                )

    # 3b6. CRITICAL DIRECTION TRAP: PED::_SET_TOTAL_PED_DAMAGE_MODIFIER scales INCOMING damage!
    if hash_key == SET_TOTAL_PED_DAMAGE_MODIFIER_HASH and call_args is not None and len(call_args) >= 2:
        bad_mult = _expr_exceeds_one(call_args[-1])
        if bad_mult is not None:
            key = (line, "damage-modifier-direction-trap", hash_key)
            if key not in seen_warnings:
                seen_warnings.add(key)
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="warning",
                        rule="damage-modifier-direction-trap",
                        native="PED::_SET_TOTAL_PED_DAMAGE_MODIFIER",
                        hash=norm_hash,
                        message=(
                            f"PED::_SET_TOTAL_PED_DAMAGE_MODIFIER ({norm_hash}) scales INCOMING "
                            "damage taken by the ped (CPedDamageModifier+0x20), NOT outgoing damage "
                            f"— passing {bad_mult:g} (> 1.0) on the player causes instant self-death! "
                            "For outgoing damage / One-Hit Kill, loop damage types 0..18 with "
                            "PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE (0x382010F8E2E729CB)."
                        ),
                    )
                )

    # 3c. CRITICAL ABI TRAP: HUD::_SET_NEW_WAYPOINT_AT_COORD takes 3 UNPACKED f32 cells + i32 (NEVER v3!).
    if luau_sig is not None and hash_key == SET_NEW_WAYPOINT_AT_COORD_HASH:
        luau_args = _parse_luau_sig_args(luau_sig)
        if luau_args is not None:
            uses_packed_vec3 = any(tok in ("v3", "vec3") for tok in luau_args)
            valid_unpacked = (
                len(luau_args) == 4
                and luau_args[:3] == ["f32", "f32", "f32"]
                and luau_args[3] in ("i32", "u32")
            )
            if uses_packed_vec3 or not valid_unpacked:
                key = (line, "unpacked-waypoint-coord-abi", hash_key)
                if key not in seen_warnings:
                    seen_warnings.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="warning",
                            rule="unpacked-waypoint-coord-abi",
                            native="HUD::_SET_NEW_WAYPOINT_AT_COORD",
                            hash=norm_hash,
                            message=(
                                f"HUD::_SET_NEW_WAYPOINT_AT_COORD ({norm_hash}) takes 3 UNPACKED "
                                "f32 cells + i32 (`f32,f32,f32,i32->`) in GTA VI 1.0.2.1 — NEVER "
                                f"packed `v3`! Script signature `{luau_sig}` is invalid."
                            ),
                        )
                    )

    # 4. GTA VI 1.0.2.1 PLAYER:: wanted natives require a 16-byte Ped handle (`h`), NOT i32/u32.
    if luau_sig is not None and hash_key in PED_HANDLE_WANTED_NATIVES:
        luau_args = _parse_luau_sig_args(luau_sig)
        if luau_args is not None:
            first_arg = luau_args[0] if luau_args else "<none>"
            if first_arg not in ("h", "handle"):
                key = (line, "wanted-ped-handle-abi", hash_key)
                if key not in seen_warnings:
                    seen_warnings.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="warning",
                            rule="wanted-ped-handle-abi",
                            native=native_name,
                            hash=norm_hash,
                            message=(
                                f"{native_name} ({norm_hash}) takes a 16-byte Ped handle (`h`) as arg0 "
                                f"in GTA VI 1.0.2.1 (NOT a 32-bit Player index), but script signature "
                                f"`{luau_sig}` passes `{first_arg}`."
                            ),
                        )
                    )

    # 5. Verified 1.0.2.1 exact arg cell count checks (TASK/ENTITY/CAMERA ABI shifts from GTA V).
    if luau_sig is not None and hash_key in EXACT_CELL_COUNT_NATIVES:
        expected_cells, canonical, example_sig = EXACT_CELL_COUNT_NATIVES[hash_key]
        actual_cells = _luau_sig_arg_cells(luau_sig)
        if actual_cells is not None and actual_cells != expected_cells:
            key = (line, "abi-cell-count-mismatch", hash_key)
            if key not in seen_warnings:
                seen_warnings.add(key)
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="warning",
                        rule="abi-cell-count-mismatch",
                        native=canonical,
                        hash=norm_hash,
                        message=(
                            f"{canonical} ({norm_hash}) expects {expected_cells} script arg cells "
                            f"in GTA VI 1.0.2.1 (e.g. `{example_sig}`), but script signature "
                            f"`{luau_sig}` encodes {actual_cells} cell(s)."
                        ),
                    )
                )
        elif hash_key in TRAILING_BOOL_NATIVES:
            luau_args = _parse_luau_sig_args(luau_sig)
            if luau_args is not None and (not luau_args or luau_args[-1] not in ("b", "bool")):
                tr_name, tr_sig = TRAILING_BOOL_NATIVES[hash_key]
                key = (line, "abi-cell-count-mismatch", hash_key)
                if key not in seen_warnings:
                    seen_warnings.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="warning",
                            rule="abi-cell-count-mismatch",
                            native=tr_name,
                            hash=norm_hash,
                            message=(
                                f"{tr_name} ({norm_hash}) requires a trailing BOOL cell "
                                f"(`{tr_sig}`) in GTA VI 1.0.2.1, but script signature `{luau_sig}` "
                                f"ends with `{luau_args[-1] if luau_args else '<none>'}`."
                            ),
                        )
                    )
        elif hash_key == SET_VEHICLE_ON_GROUND_PROPERLY_HASH:
            luau_args = _parse_luau_sig_args(luau_sig)
            valid_ground = (
                luau_args is not None
                and len(luau_args) == 4
                and luau_args[0] in ("h", "handle")
                and luau_args[1] in ("b", "bool")
                and luau_args[2] in ("i32", "u32")
                and luau_args[3] in ("b", "bool")
            )
            if luau_args is not None and not valid_ground:
                key = (line, "abi-cell-count-mismatch", hash_key)
                if key not in seen_warnings:
                    seen_warnings.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="warning",
                            rule="abi-cell-count-mismatch",
                            native="VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY",
                            hash=norm_hash,
                            message=(
                                f"VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY ({norm_hash}) takes "
                                "`h,b,i32,b->b` in GTA VI 1.0.2.1 (replaced GTA V's float p1), "
                                f"but script signature `{luau_sig}` does not match."
                            ),
                        )
                    )

    patch = catalog.patches_by_hash.get(hash_key)
    if not patch:
        return

    severity = str(patch.get("severity", ""))
    categories = [str(c) for c in (patch.get("categories") or [])]
    verified_sig = str(patch.get("verified_x64_sig", ""))
    note = _short_note(str(patch.get("note", "")))

    if "noop_or_const_stub" in categories:
        key = (line, "noop-stub", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="noop-stub",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) is a NOOP or constant-return stub in "
                        f"GTA VI 1.0.2.1: {note}"
                    ),
                )
            )

    is_crash_hazard = (
        severity == "critical_crash_hazard"
        or "avx2_byval_struct_param" in categories
        or "multi_cell_struct_return" in categories
    )
    if is_crash_hazard:
        key = (line, "crash-hazard", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            cat_str = ", ".join(categories) if categories else severity
            sig_hint = f" (verified x64 sig: `{verified_sig}`)" if verified_sig else ""
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="crash-hazard",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) is flagged as a crash hazard "
                        f"[{cat_str}]{sig_hint}: {note}"
                    ),
                )
            )

    if (
        luau_sig is not None
        and "u64_width_mismatch" in categories
        and verified_sig
        and _check_u64_sig_mismatch(luau_sig, verified_sig)
    ):
        key = (line, "u64-width-mismatch", hash_key)
        if key not in seen_warnings:
            seen_warnings.add(key)
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="u64-width-mismatch",
                    native=native_name,
                    hash=norm_hash,
                    message=(
                        f"{native_name} ({norm_hash}) uses a 64-bit `u64` parameter in 1.0.2.1 "
                        f"(verified sig `{verified_sig}`), but script signature `{luau_sig}` "
                        "passes a 32-bit slot."
                    ),
                )
            )


def check_radian_pitfalls(
    file_label: str,
    code_lines: list[str],
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Detect degree->radian conversions erroneously applied to radian-returning 1.0.2.1 natives."""
    # Track active radian variables: var_name -> (native_name, native_hash, decl_line, decl_indent)
    active_rad_vars: dict[str, tuple[str, str, int, int]] = {}
    reported_lines: set[tuple[int, str]] = set()

    for idx, line in enumerate(code_lines, start=1):
        line_dirs = directives.get(idx, set())
        if "ignore" in line_dirs:
            continue

        stripped = line.lstrip()
        indent = len(line) - len(stripped)

        # Reset tracked local variables when a new function starts or block closes above decl indent.
        if re.match(r"^(?:local\s+)?function\b", stripped):
            active_rad_vars.clear()
        elif stripped.startswith("end"):
            active_rad_vars = {
                var: info for var, info in active_rad_vars.items() if info[3] < indent
            }

        # Check if this line calls GET_GAMEPLAY_CAM_ROT or GET_ENTITY_HEADING (by name or hash).
        matched_rad_hash: Optional[str] = None
        if "GET_GAMEPLAY_CAM_ROT" in line or GET_GAMEPLAY_CAM_ROT_HASH in line.upper():
            matched_rad_hash = GET_GAMEPLAY_CAM_ROT_HASH
        elif "GET_ENTITY_HEADING" in line or GET_ENTITY_HEADING_HASH in line.upper():
            matched_rad_hash = GET_ENTITY_HEADING_HASH

        if matched_rad_hash is not None:
            native_name = RADIAN_NATIVES[matched_rad_hash]
            norm_hash = normalize_hex64(matched_rad_hash)

            # Inline conversion on the same line (e.g. `math.rad(vise.native.call(...))` or `* math.pi / 180`).
            if DEG_TO_RAD_EXPR_RE.search(line) or re.search(r"\bmath\.rad\s*\(", line):
                key = (idx, "radians-treated-as-degrees")
                if key not in reported_lines:
                    reported_lines.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=idx,
                            column=indent + 1,
                            severity="warning",
                            rule="radians-treated-as-degrees",
                            native=native_name,
                            hash=norm_hash,
                            message=(
                                f"{native_name} already returns RADIANS in GTA VI 1.0.2.1; "
                                "do not apply `* math.pi / 180` or `math.rad(...)` to its result."
                            ),
                        )
                    )

            # Record assigned local variable names for follow-up checks in this block.
            m_lhs = LOCAL_ASSIGN_RE.match(line)
            if m_lhs:
                raw_vars = [v.strip() for v in m_lhs.group("lhs").split(",")]
                is_pcall = "pcall" in line
                angle_vars = raw_vars[1:] if is_pcall and len(raw_vars) >= 2 else raw_vars
                for v in angle_vars:
                    if v and not v.startswith("_"):
                        active_rad_vars[v] = (native_name, norm_hash, idx, indent)
            continue

        if not active_rad_vars:
            continue

        # Expire tracked variables after 40 lines to avoid cross-section noise.
        active_rad_vars = {
            var: info for var, info in active_rad_vars.items() if idx - info[2] <= 40
        }

        for var, (native_name, norm_hash, _decl_line, _decl_indent) in list(active_rad_vars.items()):
            var_pat = rf"\b{re.escape(var)}\b"
            if not re.search(var_pat, line):
                continue

            # Check `math.rad(var)` or `var * math.pi / 180` / `math.pi / 180 * var`
            uses_math_rad = re.search(rf"\bmath\.rad\s*\(\s*{re.escape(var)}\b", line) is not None
            uses_pi_conv = DEG_TO_RAD_EXPR_RE.search(line) is not None
            if uses_math_rad or uses_pi_conv:
                key = (idx, "radians-treated-as-degrees")
                if key not in reported_lines:
                    reported_lines.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=idx,
                            column=indent + 1,
                            severity="warning",
                            rule="radians-treated-as-degrees",
                            native=native_name,
                            hash=norm_hash,
                            message=(
                                f"Suspicious degree->radian conversion on `{var}` from "
                                f"{native_name}: GTA VI 1.0.2.1 already returns RADIANS "
                                "(use the value directly, or `math.deg(...)` for degrees)."
                            ),
                        )
                    )
                continue

            # Check direct clamping of radian camera/heading values to degree ranges like -89..89 or -90..90.
            if (
                re.search(
                    rf"\bclamp\s*\(\s*{re.escape(var)}\s*,\s*-\s*(?:8[0-9]|90)(?:\.0*)?\s*,",
                    line,
                )
                and "math.deg" not in line
            ):
                key = (idx, "radians-clamped-as-degrees")
                if key not in reported_lines:
                    reported_lines.add(key)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=idx,
                            column=indent + 1,
                            severity="warning",
                            rule="radians-clamped-as-degrees",
                            native=native_name,
                            hash=norm_hash,
                            message=(
                                f"`{var}` from {native_name} is in RADIANS in GTA VI 1.0.2.1, "
                                "but is being clamped with degree bounds (-89..89). Convert with "
                                "`math.deg(...)` first or clamp in radians (-1.52..1.52)."
                            ),
                        )
                    )

            # If reassigned after math.deg(var), stop tracking it as radians.
            if re.search(rf"^\s*(?:local\s+)?{re.escape(var)}\s*=.*math\.deg\s*\(", line):
                active_rad_vars.pop(var, None)


def check_interface_calls(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Validate signature tokens and Lua arity on vise.native.interface_call invocations."""
    for m in INTERFACE_CALL_RE.finditer(masked_code):
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        payload = code[m.end() : end_paren].strip()
        args = _split_top_level_args(payload)
        if len(args) < 3:
            continue
        sig_str = _unquote_luau_string(args[2])
        if sig_str is None:
            continue
        check_runtime_signature_and_arity(
            file_label=file_label,
            line=line,
            col=col,
            call_kind="vise.native.interface_call",
            luau_sig=sig_str,
            call_args=args[3:],
            diagnostics=diagnostics,
        )


HELPER_MODULE_NATIVE_METHODS: dict[str, tuple[str, ...]] = {
    "prompt_helpers": ("at", "on", "set_text", "exists", "pressed", "remove", "remove_all"),
    "list_menu_helpers": ("open", "update", "close", "set_enabled"),
}
_HELPER_REQUIRE_ALIAS_RE = re.compile(
    r'\blocal\s+(?P<alias>[A-Za-z_][A-Za-z0-9_]*)\s*=\s*require\s*\(\s*["\'](?P<mod>prompt_helpers|list_menu_helpers)["\']\s*\)'
)


def _build_helper_ui_call_re(code: str) -> Optional[re.Pattern[str]]:
    patterns: list[str] = []
    for rm in _HELPER_REQUIRE_ALIAS_RE.finditer(code):
        alias = re.escape(rm.group("alias"))
        methods = "|".join(HELPER_MODULE_NATIVE_METHODS[rm.group("mod")])
        patterns.append(rf"\b{alias}\.(?:{methods})\b")
    if not patterns:
        return None
    return re.compile("|".join(patterns))


def check_native_in_ui_callbacks(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Flag vise.native.call / interface_call and native-calling helper methods inside vise.ui.*."""
    reported: set[tuple[int, int]] = set()
    named_ui_funcs: dict[str, str] = {}
    helper_call_re = _build_helper_ui_call_re(code)

    for m in UI_CALLBACK_RE.finditer(masked_code):
        cb_name = f"vise.ui.{m.group('fn')}"
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        inner_masked = masked_code[open_paren + 1 : end_paren]
        for nm in NATIVE_CALL_OR_IFACE_RE.finditer(inner_masked):
            abs_pos = open_paren + 1 + nm.start()
            line, col = offset_to_line_col(code, abs_pos)
            if "ignore" in directives.get(line, set()) or (line, col) in reported:
                continue
            reported.add((line, col))
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="native-in-ui-callback",
                    message=(
                        f"`vise.native.{nm.group('fn')}` cannot be called inside `{cb_name}` "
                        "(UI render callbacks run off the script tick context and return "
                        "VISE_ERR_UNAVAILABLE); queue a flag and invoke natives in `vise.on_tick`."
                    ),
                )
            )
        if helper_call_re is not None:
            for hm in helper_call_re.finditer(inner_masked):
                abs_pos = open_paren + 1 + hm.start()
                line, col = offset_to_line_col(code, abs_pos)
                if "ignore" in directives.get(line, set()) or (line, col) in reported:
                    continue
                reported.add((line, col))
                call_txt = hm.group(0)
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="native-in-ui-callback",
                        message=(
                            f"`{call_txt}` calls game natives and cannot be called inside "
                            f"`{cb_name}` (UI render callbacks run off the script tick context); "
                            "queue a flag and call it inside `vise.on_tick`."
                        ),
                    )
                )
        inner_ident = inner_masked.strip()
        if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", inner_ident):
            named_ui_funcs[inner_ident] = cb_name

    if not named_ui_funcs:
        return

    masked_lines = masked_code.splitlines()
    for fn_name, cb_name in named_ui_funcs.items():
        fn_re = re.compile(rf"^(\s*)(?:local\s+)?function\s+{re.escape(fn_name)}\s*\(")
        in_fn = False
        fn_indent = 0
        for idx, mline in enumerate(masked_lines, start=1):
            if not in_fn:
                mf = fn_re.match(mline)
                if mf:
                    in_fn = True
                    fn_indent = len(mf.group(1))
                continue
            stripped = mline.lstrip()
            indent = len(mline) - len(stripped)
            for nm in NATIVE_CALL_OR_IFACE_RE.finditer(mline):
                col = nm.start() + 1
                if "ignore" in directives.get(idx, set()) or (idx, col) in reported:
                    continue
                reported.add((idx, col))
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=idx,
                        column=col,
                        severity="error",
                        rule="native-in-ui-callback",
                        message=(
                            f"`vise.native.{nm.group('fn')}` cannot be called inside `{fn_name}` "
                            f"registered with `{cb_name}` (UI render callbacks run off the script "
                            "tick context); queue a flag and invoke natives in `vise.on_tick`."
                        ),
                    )
                )
            if helper_call_re is not None:
                for hm in helper_call_re.finditer(mline):
                    col = hm.start() + 1
                    if "ignore" in directives.get(idx, set()) or (idx, col) in reported:
                        continue
                    reported.add((idx, col))
                    call_txt = hm.group(0)
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=idx,
                            column=col,
                            severity="error",
                            rule="native-in-ui-callback",
                            message=(
                                f"`{call_txt}` calls game natives and cannot be called inside "
                                f"`{fn_name}` registered with `{cb_name}` (UI render callbacks "
                                "run off the script tick context); queue a flag and call it inside "
                                "`vise.on_tick`."
                            ),
                        )
                    )
            if stripped.startswith("end") and indent <= fn_indent:
                in_fn = False


def check_menu_in_ui_callbacks(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Flag vise.menu.sync / vise.menu.poll_cmd inside vise.ui.on_render / on_menu / on_hud."""
    reported: set[tuple[int, int]] = set()
    named_ui_funcs: dict[str, str] = {}

    for m in UI_CALLBACK_RE.finditer(masked_code):
        cb_name = f"vise.ui.{m.group('fn')}"
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        inner_masked = masked_code[open_paren + 1 : end_paren]
        for mm in MENU_BRIDGE_CALL_RE.finditer(inner_masked):
            abs_pos = open_paren + 1 + mm.start()
            line, col = offset_to_line_col(code, abs_pos)
            if "ignore" in directives.get(line, set()) or (line, col) in reported:
                continue
            reported.add((line, col))
            fn_name = mm.group("fn")
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="menu-in-ui-callback",
                    message=(
                        f"`vise.menu.{fn_name}` cannot be called inside `{cb_name}` "
                        "(UI render callbacks run on the UI thread and must not perform "
                        f"menu-bridge IPC I/O); call `vise.menu.{fn_name}` inside `vise.on_tick`."
                    ),
                )
            )
        inner_ident = inner_masked.strip()
        if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", inner_ident):
            named_ui_funcs[inner_ident] = cb_name

    if not named_ui_funcs:
        return

    masked_lines = masked_code.splitlines()
    for fn_name, cb_name in named_ui_funcs.items():
        fn_re = re.compile(rf"^(\s*)(?:local\s+)?function\s+{re.escape(fn_name)}\s*\(")
        in_fn = False
        fn_indent = 0
        for idx, mline in enumerate(masked_lines, start=1):
            if not in_fn:
                mf = fn_re.match(mline)
                if mf:
                    in_fn = True
                    fn_indent = len(mf.group(1))
                continue
            stripped = mline.lstrip()
            indent = len(mline) - len(stripped)
            for mm in MENU_BRIDGE_CALL_RE.finditer(mline):
                col = mm.start() + 1
                if "ignore" in directives.get(idx, set()) or (idx, col) in reported:
                    continue
                reported.add((idx, col))
                menu_fn = mm.group("fn")
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=idx,
                        column=col,
                        severity="error",
                        rule="menu-in-ui-callback",
                        message=(
                            f"`vise.menu.{menu_fn}` cannot be called inside `{fn_name}` "
                            f"registered with `{cb_name}` (UI render callbacks run on the UI "
                            f"thread and must not perform menu-bridge IPC I/O); call "
                            f"`vise.menu.{menu_fn}` inside `vise.on_tick`."
                        ),
                    )
                )
            if stripped.startswith("end") and indent <= fn_indent:
                in_fn = False


def check_removed_global_print(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Flag calls to removed global `print(` in VISE Luau scripts."""
    for m in GLOBAL_PRINT_CALL_RE.finditer(masked_code):
        prefix = masked_code[max(0, m.start() - 16) : m.start()]
        if re.search(r"\bfunction\s+$", prefix):
            continue
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        diagnostics.append(
            Diagnostic(
                file=file_label,
                line=line,
                column=col,
                severity="error",
                rule="removed-global-print",
                message=(
                    "Global `print(...)` is removed in the VISE Luau runtime; "
                    "use `vise.log(...)` instead."
                ),
            )
        )


# Libraries plugins/luau/src/plugin.cpp does not open: indexing them fails at run time.
MISSING_LIBRARY_RE = re.compile(r"(?<![A-Za-z0-9_.:])(os|coroutine|utf8|debug)\s*[.:\[]")
# Names a chunk declares itself (local, function parameters, for loop variables).
DECLARED_RE = re.compile(
    r"\blocal\s+(?!function\b)([^=\n]+)"
    r"|\bfunction\b[^(\n]*\(((?:[^()]|\((?:[^()]|\([^()]*\))*\))*)\)"
    r"|\bfor\s+([^=\n]+?)(?:=|\bin\b)"
)
# `a = `, `a, b = `, `a += ` where a statement can start, and `function name(`.
GLOBAL_WRITE_RE = re.compile(
    r"(?:^|;|\bthen\b|\bdo\b|\belse\b|\brepeat\b)[ \t]*"
    r"(?P<names>[A-Za-z_]\w*(?:[ \t]*,[ \t]*[A-Za-z_]\w*)*)[ \t]*(?:=(?!=)|\+=|-=|\*=|//=|/=|%=|\^=|\.\.=)"
    r"|^[ \t]*function[ \t]+(?P<fn>[A-Za-z_]\w*)[ \t]*[(<]",
    re.MULTILINE,
)


def check_sandbox_globals(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Flag missing standard libraries and writes to the read-only global table."""
    declared: set[str] = set()
    declared.update(re.findall(r"\blocal\s+function\s+([A-Za-z_]\w*)", masked_code))
    for m in DECLARED_RE.finditer(masked_code):
        declared.update(re.findall(r"[A-Za-z_]\w*", " ".join(g for g in m.groups() if g)))

    def report(offset: int, rule: str, message: str) -> None:
        line, col = offset_to_line_col(code, offset)
        if "ignore" not in directives.get(line, set()):
            diagnostics.append(
                Diagnostic(file=file_label, line=line, column=col, severity="error", rule=rule, message=message)
            )

    for m in MISSING_LIBRARY_RE.finditer(masked_code):
        if m.group(1) not in declared:
            report(
                m.start(1),
                "sandbox-missing-library",
                f"The `{m.group(1)}` library is not available in VISE Luau.",
            )

    for m in GLOBAL_WRITE_RE.finditer(masked_code):
        group = "fn" if m.group("fn") else "names"
        start = m.start(group)
        # A table constructor field follows `{` or `,`; a statement never does.
        if group == "names" and masked_code[:start].rstrip()[-1:] in ("{", ","):
            continue
        names = re.findall(r"[A-Za-z_]\w*", m.group(group))
        if any(name in ("nil", "true", "false") for name in names):
            continue  # `else nil, key =` inside a table constructor
        for name in names:
            if name not in declared:
                report(
                    start,
                    "global-write",
                    f"`{name}` is not declared `local`; the global table is read-only in VISE Luau.",
                )


def check_input_keys(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Validate string-literal key names in vise.input.is_down / just_pressed."""
    valid_names_sorted = sorted(INPUT_NAMED_KEYS)
    for m in INPUT_KEY_CALL_RE.finditer(masked_code):
        fn = m.group("fn") or m.group("pfn")
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        payload = code[m.end() : end_paren].strip()
        args = _split_top_level_args(payload)
        if not args:
            continue
        key_val = _unquote_luau_string(args[0])
        if key_val is None:
            continue
        if not is_valid_input_key(key_val):
            close = difflib.get_close_matches(key_val.upper(), valid_names_sorted, n=2, cutoff=0.6)
            hint = f" Did you mean {', '.join(close)}?" if close else ""
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-input-key",
                    message=(
                        f"Unknown input key `{key_val}` in `vise.input.{fn}(...)` "
                        f"(not accepted by resolve_virtual_key in input_keys.cpp).{hint}"
                    ),
                )
            )

    valid_pad_buttons_sorted = sorted(INPUT_PAD_BUTTONS)
    for m in INPUT_PAD_BUTTON_CALL_RE.finditer(masked_code):
        fn = m.group("fn") or m.group("pfn")
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        payload = code[m.end() : end_paren].strip()
        args = _split_top_level_args(payload)
        if not args:
            continue
        btn_val = _unquote_luau_string(args[0])
        if btn_val is None:
            continue
        if btn_val.upper() not in INPUT_PAD_BUTTONS:
            close = difflib.get_close_matches(btn_val.upper(), valid_pad_buttons_sorted, n=2, cutoff=0.6)
            hint = f" Did you mean {', '.join(close)}?" if close else ""
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-pad-button",
                    message=(
                        f"Unknown gamepad button `{btn_val}` in `vise.input.{fn}(...)` "
                        f"(not accepted by resolve_pad_button in input_pad.cpp).{hint}"
                    ),
                )
            )

    valid_pad_axes_sorted = sorted(INPUT_PAD_AXES)
    for m in INPUT_PAD_AXIS_CALL_RE.finditer(masked_code):
        fn = m.group("fn") or m.group("pfn")
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        payload = code[m.end() : end_paren].strip()
        args = _split_top_level_args(payload)
        if not args:
            continue
        axis_val = _unquote_luau_string(args[0])
        if axis_val is None:
            continue
        if axis_val.upper() not in INPUT_PAD_AXES:
            close = difflib.get_close_matches(axis_val.upper(), valid_pad_axes_sorted, n=2, cutoff=0.6)
            hint = f" Did you mean {', '.join(close)}?" if close else ""
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-pad-axis",
                    message=(
                        f"Unknown gamepad axis `{axis_val}` in `vise.input.{fn}(...)` "
                        f"(not accepted by resolve_pad_axis in input_pad.cpp).{hint}"
                    ),
                )
            )


def _find_closing_quote(code: str, quote_pos: int) -> int:
    """Return the index of the closing quote matching code[quote_pos], or -1."""
    if quote_pos < 0 or quote_pos >= len(code):
        return -1
    q = code[quote_pos]
    i = quote_pos + 1
    n = len(code)
    while i < n:
        c = code[i]
        if c == "\\" and i + 1 < n:
            i += 2
            continue
        if c == q:
            return i
        i += 1
    return -1


def _is_windows_reserved_module_name(seg: str) -> bool:
    base = seg.split(".", 1)[0].upper()
    return base in WINDOWS_RESERVED_MODULE_NAMES


def validate_require_module_name(module_name: str) -> Optional[str]:
    """Validate a sandboxed require() module name against luau_config.cpp rules.

    Returns None when valid, or a descriptive error reason when invalid.
    """
    if not module_name:
        return "module name must not be empty"
    if len(module_name.encode("utf-8")) > MAX_MODULE_NAME_BYTES:
        return f"module name exceeds the {MAX_MODULE_NAME_BYTES}-byte runtime limit"
    if "\0" in module_name:
        return "module name must not contain null bytes"
    if "\\" in module_name:
        return "backslashes are forbidden (use forward slashes '/' for nested modules)"
    if ":" in module_name:
        return "drive letters and colons (':') are forbidden in sandboxed module names"
    if module_name.startswith("/") or module_name.endswith("/"):
        return "leading or trailing '/' is forbidden"
    if ".." in module_name:
        return "path traversal ('..') is forbidden in sandboxed module names"

    segments = module_name.split("/")
    if len(segments) > MAX_MODULE_DEPTH:
        return f"module path exceeds the maximum nesting depth of {MAX_MODULE_DEPTH} segments"

    for seg in segments:
        if not seg:
            return "empty path segment ('//') is forbidden"
        if len(seg.encode("utf-8")) > MAX_MODULE_SEGMENT_BYTES:
            return f"path segment '{seg}' exceeds the {MAX_MODULE_SEGMENT_BYTES}-byte limit"
        if seg.startswith(".") or seg.endswith("."):
            return f"leading or trailing '.' in segment '{seg}' is forbidden"
        if not all(ch.isascii() and (ch.isalnum() or ch in "_-.") for ch in seg):
            return (
                f"segment '{seg}' contains unsupported character(s) "
                "(allowed: ASCII letters, digits, '_', '-', '.')"
            )
        if _is_windows_reserved_module_name(seg):
            return f"segment '{seg}' uses a Windows reserved device name"

    return None


def find_scripts_lib_dir(
    source_path: Optional[pathlib.Path], file_label: str
) -> Optional[pathlib.Path]:
    """Locate `<scripts>/lib` when validating a file inside a `scripts/` directory tree."""
    candidates: list[pathlib.Path] = []
    if source_path is not None:
        candidates.append(source_path.resolve())
    elif file_label:
        label_path = pathlib.Path(file_label)
        if any(p.lower() == "scripts" for p in label_path.parts):
            if label_path.is_absolute():
                candidates.append(label_path.resolve())
            else:
                candidates.append((pathlib.Path.cwd() / label_path).resolve())
                candidates.append((REPO_ROOT / label_path).resolve())

    for cand in candidates:
        parent = cand if cand.is_dir() else cand.parent
        for ancestor in (parent, *parent.parents):
            if ancestor.name.lower() == "scripts":
                lib_dir = ancestor / "lib"
                if lib_dir.is_dir():
                    return lib_dir
                break
    return None


def _list_available_lib_modules(lib_dir: pathlib.Path) -> list[str]:
    modules: list[str] = []
    for path in sorted(lib_dir.rglob("*.luau")):
        if not path.is_file():
            continue
        rel = path.relative_to(lib_dir).as_posix()
        if rel.endswith(".luau"):
            modules.append(rel[:-5])
    return modules


def check_require_calls(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
    *,
    lib_dir: Optional[pathlib.Path] = None,
) -> None:
    """Validate sandboxed require() calls for module name safety and scripts/lib/ existence."""
    available_modules: Optional[list[str]] = None

    for m in REQUIRE_CALL_RE.finditer(masked_code):
        is_pcall = m.group("pfn") is not None
        if not is_pcall:
            prefix = masked_code[max(0, m.start() - 16) : m.start()]
            if re.search(r"\bfunction\s+$", prefix):
                continue

        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue

        arg0: Optional[str] = None
        if is_pcall:
            open_paren = code.find("(", m.start())
            if open_paren == -1:
                continue
            end_paren = _find_matching_paren(code, open_paren)
            if end_paren == -1:
                continue
            args = _split_top_level_args(code[m.end() : end_paren].strip())
            arg0 = args[0] if args else None
        elif m.group("delim") == "(":
            open_paren = m.end() - 1
            end_paren = _find_matching_paren(code, open_paren)
            if end_paren == -1:
                continue
            args = _split_top_level_args(code[open_paren + 1 : end_paren].strip())
            arg0 = args[0] if args else None
        else:
            quote_start = m.end() - 1
            quote_end = _find_closing_quote(code, quote_start)
            if quote_end == -1:
                continue
            arg0 = code[quote_start : quote_end + 1]

        if arg0 is None:
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-require-module",
                    message=(
                        "`require()` requires a module name string literal "
                        '(e.g. `require("math_helpers")`).'
                    ),
                )
            )
            continue

        mod_name = _unquote_luau_string(arg0)
        if mod_name is None:
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="warning",
                    rule="dynamic-require-module",
                    message=(
                        f"`require({arg0})` uses a non-literal module name; VISE's sandboxed "
                        "`require()` should be called with a static string literal so module "
                        "paths can be verified against `scripts/lib/`."
                    ),
                )
            )
            continue

        reason = validate_require_module_name(mod_name)
        if reason is not None:
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-require-module",
                    message=f'Invalid `require("{mod_name}")` module name: {reason}.',
                )
            )
            continue

        if lib_dir is not None:
            segments = mod_name.split("/")
            target = lib_dir.joinpath(*segments[:-1], segments[-1] + ".luau")
            if not target.is_file():
                if available_modules is None:
                    available_modules = _list_available_lib_modules(lib_dir)
                close = difflib.get_close_matches(mod_name, available_modules, n=2, cutoff=0.55)
                hint = f" Did you mean {', '.join(close)}?" if close else ""
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="missing-require-module",
                        message=(
                            f'Module `"{mod_name}"` passed to `require()` was not found at '
                            f"`scripts/lib/{mod_name}.luau`.{hint}"
                        ),
                    )
                )


def _make_removed_legacy_diagnostic(
    *,
    file_label: str,
    line: int,
    col: int,
    legacy_name: str,
    legacy_hash: str,
    replacement: str,
) -> Diagnostic:
    norm_hash = normalize_hex64(legacy_hash)
    return Diagnostic(
        file=file_label,
        line=line,
        column=col,
        severity="error",
        rule="removed-legacy-native",
        native=legacy_name,
        hash=norm_hash,
        message=(
            f"{legacy_name} ({norm_hash}) was REMOVED in GTA VI 1.0.2.1; "
            f"use {replacement} instead."
        ),
    )



# ---------------------------------------------------------------------------
# Pass 10: vise.gameui.* API surface, argument validation, and UI-thread safety
# ---------------------------------------------------------------------------

GAMEUI_TOP_FUNCS: frozenset[str] = frozenset(
    {
        "available",
        "generation",
        "status",
        "notice",
        "cancel",
        "hud",
        "hud_poll",
        "prompt",
        "prompt_pressed",
        "prompt_hide",
        "group",
        "group_poll",
        "group_close",
        "page",
        "page_update",
        "page_poll",
        "page_close",
        "picture_load",
        "picture_rgba",
        "picture_release",
        "picture_bind",
        "mission_flag",
        "game_atlas",
        "texture_set",
        "texture_set_release",
        "phone_contact_add",
        "phone_contact_remove",
        "phone_contact_poll",
        "text_key",
        "text_key_release",
        "text_set",
        "text_clear",
        "text_override",
        "save_get",
        "save_set",
        "save_reset",
    }
)

GAMEUI_SUBTABLES: dict[str, frozenset[str]] = {
    "phone": frozenset(
        {
            "app_add",
            "app_remove",
            "app_poll",
            "app_lock",
            "app_dot",
            "label_watch",
            "label_show",
            "label_rows",
            "select_watch",
            "select_poll",
            "reminder_add",
            "message_send",
            "feed_post",
            "wallpaper_set",
            "picture_set",
            "is_open",
            "screen_rect",
            "set_screen_rect",
            "call_show",
            "call_update",
            "call_end",
            "call_state",
            "screen_state",
            "overlay_set",
            "selected_app",
            "home_apps",
            "unlocked_apps",
            "home_status",
            "open_app",
            "messages",
            "reminders",
            "contact_add",
            "contact_remove",
            "contact_clear",
            "contact_poll",
            "contact_choose",
        }
    ),
    "pause": frozenset({"row_add", "row_remove"}),
    "settings": frozenset({"section_add", "section_remove", "row_add", "row_remove"}),
    "radio": frozenset({"station_add", "station_remove", "tile_set"}),
    "map": frozenset({"style_add", "style_remove", "sprite_add", "sprite_remove", "sprite_swap", "row_add", "row_remove"}),
}

GAMEUI_NOTICE_KINDS: frozenset[str] = frozenset({"tip", "toast", "banner", "big", "card", "choice"})

GAMEUI_TYPO_RE = re.compile(r"\bvise\.game_ui(?:\.[A-Za-z_][A-Za-z0-9_]*)*")
GAMEUI_MEMBER_RE = re.compile(
    r"\bvise\.gameui\.(?P<first>[A-Za-z_][A-Za-z0-9_]*)(?:\.(?P<second>[A-Za-z_][A-Za-z0-9_]*))?"
)
GAMEUI_CALL_RE = re.compile(
    r"(?:\bpcall\s*\(\s*)?\bvise\.gameui\.(?P<path>[A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)*)"
)


def _is_zero_key_expr(expr: str) -> bool:
    s = expr.strip()
    if not s:
        return False
    unq = _unquote_luau_string(s)
    if unq is not None:
        s_val = unq.strip()
        if re.fullmatch(r"0", s_val) or re.fullmatch(r"0[xX]0+", s_val):
            return True
        return False
    num = _parse_numeric_literal(s)
    return num is not None and num == 0


def _extract_call_args_from_match(code: str, masked_code: str, match_start: int, match_end: int) -> list[str] | None:
    """Return top-level arg expressions for either `fn(a, b)` or `pcall(fn, a, b)`."""
    prefix = masked_code[match_start:match_end]
    is_pcall = prefix.lstrip().startswith("pcall")
    rest = masked_code[match_end:]
    if is_pcall:
        m_comma = re.match(r"\s*,", rest)
        if m_comma:
            open_paren = masked_code.rfind("(", match_start, match_end)
            if open_paren == -1:
                return None
            close_paren = _find_matching_paren(code, open_paren)
            if close_paren == -1:
                return None
            all_args = _split_top_level_args(code[open_paren + 1 : close_paren])
            return all_args[1:]
        # pcall(fn) with no extra args
        return []
    m_open = re.match(r"\s*\(", rest)
    if not m_open:
        return None
    open_paren = match_end + m_open.end() - 1
    close_paren = _find_matching_paren(code, open_paren)
    if close_paren == -1:
        return None
    return _split_top_level_args(code[open_paren + 1 : close_paren])


def check_gameui_calls(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Validate vise.gameui.* API names, arguments, and UI-thread safety."""
    # 1. Catch common `vise.game_ui` typo
    for m in GAMEUI_TYPO_RE.finditer(masked_code):
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        diagnostics.append(
            Diagnostic(
                file=file_label,
                line=line,
                column=col,
                severity="error",
                rule="unknown-gameui-api",
                message="`vise.game_ui` is not a valid namespace; use `vise.gameui`.",
            )
        )

    # 2. Validate member names under vise.gameui.*
    all_top = sorted(GAMEUI_TOP_FUNCS | set(GAMEUI_SUBTABLES.keys()))
    for m in GAMEUI_MEMBER_RE.finditer(masked_code):
        first = m.group("first")
        second = m.group("second")
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        if first in GAMEUI_SUBTABLES:
            if second is not None and second not in GAMEUI_SUBTABLES[first]:
                matches = difflib.get_close_matches(second, sorted(GAMEUI_SUBTABLES[first]), n=1, cutoff=0.6)
                hint = f" Did you mean `vise.gameui.{first}.{matches[0]}`?" if matches else ""
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="unknown-gameui-api",
                        message=f"Unknown `vise.gameui.{first}` member `{second}`.{hint}",
                    )
                )
        elif first not in GAMEUI_TOP_FUNCS:
            matches = difflib.get_close_matches(first, all_top, n=1, cutoff=0.6)
            hint = f" Did you mean `vise.gameui.{matches[0]}`?" if matches else ""
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="unknown-gameui-api",
                    message=f"Unknown `vise.gameui` member `{first}`.{hint}",
                )
            )
        elif second is not None:
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="unknown-gameui-api",
                    message=f"`vise.gameui.{first}` is a function, not a subtable (`{second}`).",
                )
            )

    # 3. Argument validation on known vise.gameui.* calls
    for m in GAMEUI_CALL_RE.finditer(masked_code):
        path = m.group("path")
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        args = _extract_call_args_from_match(code, masked_code, m.start(), m.end())
        if args is None:
            continue

        if path == "notice":
            if len(args) >= 1:
                kind_expr = args[0].strip()
                kind_str = _unquote_luau_string(kind_expr)
                if kind_str is not None:
                    if kind_str not in GAMEUI_NOTICE_KINDS:
                        diagnostics.append(
                            Diagnostic(
                                file=file_label,
                                line=line,
                                column=col,
                                severity="error",
                                rule="invalid-gameui-arg",
                                message=(
                                    f"`vise.gameui.notice` kind {kind_str!r} is unsupported; "
                                    "expected 'tip', 'toast', 'banner', 'big', 'card', 'choice', or 0..5."
                                ),
                            )
                        )
                else:
                    kind_num = _parse_numeric_literal(kind_expr)
                    if kind_num is not None and (kind_num != int(kind_num) or kind_num < 0 or kind_num > 5):
                        diagnostics.append(
                            Diagnostic(
                                file=file_label,
                                line=line,
                                column=col,
                                severity="error",
                                rule="invalid-gameui-arg",
                                message=f"`vise.gameui.notice` numeric kind {kind_expr} must be an integer in 0..5.",
                            )
                        )
            if len(args) >= 5:
                sec = _parse_numeric_literal(args[4].strip())
                if sec is not None and sec < 0:
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="error",
                            rule="invalid-gameui-arg",
                            message=f"`vise.gameui.notice` seconds ({args[4].strip()}) must be >= 0.",
                        )
                    )
        elif path == "hud" and len(args) >= 5:
            sec = _parse_numeric_literal(args[4].strip())
            if sec is not None and sec < 0:
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="invalid-gameui-arg",
                        message=f"`vise.gameui.hud` seconds ({args[4].strip()}) must be >= 0.",
                    )
                )
        elif path == "settings.row_add":
            if len(args) >= 3:
                k_expr = args[2].strip()
                if k_expr != "nil":
                    k_str = _unquote_luau_string(k_expr)
                    if k_str is not None:
                        if k_str != "bool":
                            diagnostics.append(
                                Diagnostic(
                                    file=file_label,
                                    line=line,
                                    column=col,
                                    severity="error",
                                    rule="invalid-gameui-arg",
                                    message=f"`vise.gameui.settings.row_add` kind {k_str!r} is unsupported; expected nil, 0, or 'bool'.",
                                )
                            )
                    else:
                        k_num = _parse_numeric_literal(k_expr)
                        if k_num is not None and k_num != 0:
                            diagnostics.append(
                                Diagnostic(
                                    file=file_label,
                                    line=line,
                                    column=col,
                                    severity="error",
                                    rule="invalid-gameui-arg",
                                    message=f"`vise.gameui.settings.row_add` numeric kind {k_expr} must be 0 or 'bool'.",
                                )
                            )
            if len(args) >= 4:
                v_expr = args[3].strip()
                if v_expr not in ("nil", "true", "false"):
                    v_str = _unquote_luau_string(v_expr)
                    v_num = _parse_numeric_literal(v_expr)
                    if v_str is not None or (v_num is not None and v_num not in (0, 1)):
                        diagnostics.append(
                            Diagnostic(
                                file=file_label,
                                line=line,
                                column=col,
                                severity="error",
                                rule="invalid-gameui-arg",
                                message=f"`vise.gameui.settings.row_add` value ({v_expr}) must be a boolean or 0/1.",
                            )
                        )
        elif path == "page":
            for index, name, maximum in ((3, "priority", 255), (4, "background", 6)):
                if len(args) <= index:
                    continue
                value = _parse_numeric_literal(args[index])
                if value is not None and not (value.is_integer() and 0 <= value <= maximum):
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="error",
                            rule="invalid-gameui-arg",
                            message=f"`vise.gameui.page` {name} must be an integer in 0..{maximum}.",
                        )
                    )
        elif path in {
            "texture_set",
            "texture_set_release",
            "page_close",
            "page_update",
            "page_poll",
            "picture_release",
            "picture_bind",
            "phone.wallpaper_set",
            "phone.picture_set",
            "radio.tile_set",
        }:
            indices = {"radio.tile_set": (1,)}.get(path, (0,))
            for key_idx in indices:
                if len(args) <= key_idx or not _is_zero_key_expr(args[key_idx]):
                    continue
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="invalid-gameui-arg",
                        message=f"`vise.gameui.{path}` requires a non-zero 64-bit key/handle (got {args[key_idx].strip()}).",
                    )
                )

    # 4. UI-thread safety: mutating vise.gameui.* calls cannot run inside UI callbacks
    reported_ui: set[tuple[int, int]] = set()
    named_ui_funcs: dict[str, str] = {}

    def _is_mutating_gameui(path: str) -> bool:
        return path not in ("available", "generation", "status", "phone.is_open", "phone.screen_rect")

    for m in UI_CALLBACK_RE.finditer(masked_code):
        cb_name = f"vise.ui.{m.group('fn')}"
        open_paren = code.find("(", m.start())
        if open_paren == -1:
            continue
        end_paren = _find_matching_paren(code, open_paren)
        if end_paren == -1:
            continue
        inner_masked = masked_code[open_paren + 1 : end_paren]
        for gm in GAMEUI_CALL_RE.finditer(inner_masked):
            gpath = gm.group("path")
            if not _is_mutating_gameui(gpath):
                continue
            abs_pos = open_paren + 1 + gm.start()
            line, col = offset_to_line_col(code, abs_pos)
            if "ignore" in directives.get(line, set()) or (line, col) in reported_ui:
                continue
            reported_ui.add((line, col))
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="gameui-in-ui-callback",
                    message=(
                        f"`vise.gameui.{gpath}` cannot be called inside `{cb_name}` "
                        "(UI render callbacks run on the UI thread); call it inside `vise.on_tick`."
                    ),
                )
            )
        inner_ident = inner_masked.strip()
        if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", inner_ident):
            named_ui_funcs[inner_ident] = cb_name

    if not named_ui_funcs:
        return

    masked_lines = masked_code.splitlines()
    for fn_name, cb_name in named_ui_funcs.items():
        fn_re = re.compile(rf"^(\s*)(?:local\s+)?function\s+{re.escape(fn_name)}\s*\(")
        in_fn = False
        fn_indent = 0
        for idx, mline in enumerate(masked_lines, start=1):
            if not in_fn:
                mf = fn_re.match(mline)
                if mf:
                    in_fn = True
                    fn_indent = len(mf.group(1))
                continue
            stripped = mline.lstrip()
            indent = len(mline) - len(stripped)
            for gm in GAMEUI_CALL_RE.finditer(mline):
                gpath = gm.group("path")
                if not _is_mutating_gameui(gpath):
                    continue
                col = gm.start() + 1
                if "ignore" in directives.get(idx, set()) or (idx, col) in reported_ui:
                    continue
                reported_ui.add((idx, col))
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=idx,
                        column=col,
                        severity="error",
                        rule="gameui-in-ui-callback",
                        message=(
                            f"`vise.gameui.{gpath}` cannot be called inside `{cb_name}` "
                            "(UI render callbacks run on the UI thread); call it inside `vise.on_tick`."
                        ),
                    )
                )
            if stripped == "end" and indent <= fn_indent:
                in_fn = False


# ---------------------------------------------------------------------------
# Pass 11: vise.memory.read size & argument order validation
# ---------------------------------------------------------------------------

MEMORY_READ_RE = re.compile(r"(?:\bpcall\s*\(\s*)?\bvise\.memory\.read\b")


def check_memory_calls(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Validate vise.memory.read(address, size) size bounds (1..4096) and arg order."""
    for m in MEMORY_READ_RE.finditer(masked_code):
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        args = _extract_call_args_from_match(code, masked_code, m.start(), m.end())
        if args is None or len(args) < 2:
            continue
        size_expr = args[1].strip()
        if _unquote_luau_string(size_expr) is not None:
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-memory-read-size",
                    message="`vise.memory.read(address, size)` expects a numeric byte count as arg 2 (got string literal; check argument order).",
                )
            )
            continue
        size_num = _parse_numeric_literal(size_expr)
        if size_num is not None and (size_num != int(size_num) or size_num < 1 or size_num > 4096):
            diagnostics.append(
                Diagnostic(
                    file=file_label,
                    line=line,
                    column=col,
                    severity="error",
                    rule="invalid-memory-read-size",
                    message=f"`vise.memory.read` byte count ({size_expr}) must be a whole number between 1 and 4096.",
                )
            )


# ---------------------------------------------------------------------------
# Pass 12: Font, image, and audio asset path / parameter validation
# ---------------------------------------------------------------------------

LOAD_FONT_RE = re.compile(r"(?:\bpcall\s*\(\s*)?\bvise\.ui\.load_font\b")
DRAW_IMAGE_RE = re.compile(r"(?:\bpcall\s*\(\s*)?\bvise\.ui\.draw_image\b")
AUDIO_PLAY_RE = re.compile(r"(?:\bpcall\s*\(\s*)?\bvise\.audio\.play\b")
AUDIO_PLAY_AT_RE = re.compile(r"(?:\bpcall\s*\(\s*)?\bvise\.audio\.play_at\b")

FONT_EXTS: frozenset[str] = frozenset({".ttf", ".otf"})
IMAGE_EXTS: frozenset[str] = frozenset({".png", ".jpg", ".jpeg", ".bmp", ".gif"})
AUDIO_EXTS: frozenset[str] = frozenset({".wav", ".opus"})


def _validate_asset_rel_path(path_str: str, allowed_exts: frozenset[str], api_name: str) -> str | None:
    if not path_str or "\x00" in path_str:
        return f"`{api_name}` path cannot be empty or contain NUL bytes."
    if path_str.startswith(("/", "\\")) or "\\" in path_str:
        return f"`{api_name}` path {path_str!r} must be a relative forward-slash path."
    if len(path_str) >= 2 and path_str[1] == ":" and path_str[0].isalpha():
        return f"`{api_name}` path {path_str!r} cannot contain a drive letter."
    parts = path_str.split("/")
    if any(part == ".." for part in parts):
        return f"`{api_name}` path {path_str!r} cannot contain '..' traversal."
    lower = path_str.lower()
    if not any(lower.endswith(ext) for ext in allowed_exts):
        exts = ", ".join(sorted(allowed_exts))
        return f"`{api_name}` path {path_str!r} must end with one of: {exts}."
    return None


def check_asset_api_calls(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
) -> None:
    """Validate relative paths, extensions, and size_px for load_font, draw_image, audio.play and audio.play_at."""
    for pattern, api_name, exts, rule in (
        (LOAD_FONT_RE, "vise.ui.load_font", FONT_EXTS, "invalid-font-arg"),
        (DRAW_IMAGE_RE, "vise.ui.draw_image", IMAGE_EXTS, "invalid-image-arg"),
        (AUDIO_PLAY_RE, "vise.audio.play", AUDIO_EXTS, "invalid-audio-arg"),
        (AUDIO_PLAY_AT_RE, "vise.audio.play_at", AUDIO_EXTS, "invalid-audio-arg"),
    ):
        for m in pattern.finditer(masked_code):
            line, col = offset_to_line_col(code, m.start())
            if "ignore" in directives.get(line, set()):
                continue
            args = _extract_call_args_from_match(code, masked_code, m.start(), m.end())
            if args is None or not args:
                continue
            path_lit = _unquote_luau_string(args[0].strip())
            if path_lit is not None:
                err = _validate_asset_rel_path(path_lit, exts, api_name)
                if err is not None:
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="error",
                            rule=rule,
                            message=err,
                        )
                    )
            if api_name == "vise.ui.load_font" and len(args) >= 2:
                sz = _parse_numeric_literal(args[1].strip())
                if sz is not None and (sz < 6 or sz > 128):
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="error",
                            rule="invalid-font-arg",
                            message=f"`vise.ui.load_font` size_px ({args[1].strip()}) must be in 6..128.",
                        )
                    )

# ---------------------------------------------------------------------------
# vise.* API surface (Pass 13), read from sdk/luau/vise.d.luau
# ---------------------------------------------------------------------------

LUAU_DEFS_TYPE_RE = re.compile(r"^type (\w+) = \{\s*$")
LUAU_DEFS_FIELD_RE = re.compile(r"^\s+(\w+)\s*:\s*(.*)$")
# `vise.a` or `vise.a.b`, not `t.vise.a` (a field of some other table).
VISE_MEMBER_RE = re.compile(
    r"(?<![\w.:])vise\.(?P<first>[A-Za-z_][A-Za-z0-9_]*)(?:\.(?P<second>[A-Za-z_][A-Za-z0-9_]*))?"
)


@dataclasses.dataclass(frozen=True)
class ViseApi:
    top: frozenset[str]  # every field of `vise`
    members: dict[str, frozenset[str]]  # the fields of each `vise.<namespace>` table


_VISE_API_CACHE: dict[pathlib.Path, Optional[ViseApi]] = {}


def load_vise_api(defs_path: pathlib.Path) -> Optional[ViseApi]:
    """Read the `vise` table's fields from vise.d.luau; None when the file is missing or unreadable."""
    key = defs_path.resolve()
    if key in _VISE_API_CACHE:
        return _VISE_API_CACHE[key]
    api: Optional[ViseApi] = None
    try:
        lines = key.read_text(encoding="utf-8").splitlines()
    except OSError:
        lines = []
    types: dict[str, dict[str, str]] = {}
    i = 0
    while i < len(lines):
        block = LUAU_DEFS_TYPE_RE.match(lines[i])
        i += 1
        if not block:
            continue
        fields: dict[str, str] = {}
        braces = 1
        parens = 0
        while i < len(lines) and braces > 0:
            line = lines[i]
            # A field sits at the block's own level: not inside a nested table or the
            # parameter list of a function type that spans lines.
            if braces == 1 and parens == 0:
                field = LUAU_DEFS_FIELD_RE.match(line)
                if field:
                    fields[field.group(1)] = field.group(2).strip()
            braces += line.count("{") - line.count("}")
            parens += line.count("(") - line.count(")")
            i += 1
        types[block.group(1)] = fields
    root_fields = types.get("ViseApi")
    if root_fields:
        members: dict[str, frozenset[str]] = {}
        for name, type_text in root_fields.items():
            head = re.match(r"\w+", type_text)
            if head and head.group(0) in types:
                members[name] = frozenset(types[head.group(0)])
        api = ViseApi(top=frozenset(root_fields), members=members)
    _VISE_API_CACHE[key] = api
    return api


def check_vise_api_members(
    file_label: str,
    code: str,
    masked_code: str,
    directives: dict[int, set[str]],
    diagnostics: list[Diagnostic],
    api: Optional[ViseApi],
) -> None:
    """Report `vise.<name>` / `vise.<namespace>.<name>` that VISE does not have.

    Such a call fails only when it runs (`attempt to call a nil value`), which can be
    a key press or a mission step away. `vise.gameui` has its own checks (Pass 10).
    """
    if api is None:
        return
    for m in VISE_MEMBER_RE.finditer(masked_code):
        first = m.group("first")
        second = m.group("second")
        if first in ("gameui", "game_ui"):  # Pass 10 checks these (and the game_ui typo)
            continue
        line, col = offset_to_line_col(code, m.start())
        if "ignore" in directives.get(line, set()):
            continue
        message: Optional[str] = None
        if first not in api.top:
            matches = difflib.get_close_matches(first, sorted(api.top), n=1, cutoff=0.6)
            hint = f" Did you mean `vise.{matches[0]}`?" if matches else ""
            message = f"`vise` has no member `{first}`.{hint}"
        elif second is not None and first in api.members:
            if second not in api.members[first]:
                matches = difflib.get_close_matches(second, sorted(api.members[first]), n=1, cutoff=0.6)
                hint = f" Did you mean `vise.{first}.{matches[0]}`?" if matches else ""
                message = f"`vise.{first}` has no member `{second}`.{hint}"
        elif second is not None:
            message = f"`vise.{first}` is a function, not a table: `vise.{first}.{second}` does not exist."
        if message is None:
            continue
        diagnostics.append(
            Diagnostic(
                file=file_label,
                line=line,
                column=col,
                severity="error",
                rule="unknown-vise-api",
                message=message,
            )
        )


def validate_source(
    source: str,
    file_label: str,
    catalog: Catalog,
    *,
    source_bytes: Optional[int] = None,
    source_path: Optional[pathlib.Path] = None,
    max_source_bytes: int = MAX_WATCHER_SOURCE_BYTES,
    vise_defs_path: pathlib.Path = DEFAULT_VISE_DEFS_PATH,
) -> tuple[list[Diagnostic], int, int]:
    """Validate Luau source text and return (diagnostics, hashes_checked, names_checked)."""
    code, directives = strip_luau_comments(source)
    masked_code = mask_luau_strings(code)
    code_lines = code.splitlines()
    model_table_lines = find_model_hash_table_lines(code_lines)
    call_arg_spans = find_native_call_arg_hex_spans(code)

    diagnostics: list[Diagnostic] = []
    seen_warnings: set[tuple[int, str, str]] = set()
    checked_call_targets: set[tuple[int, int]] = set()
    hashes_checked = 0
    names_checked = 0

    byte_len = source_bytes if source_bytes is not None else len(source.encode("utf-8"))
    if byte_len > max_source_bytes:
        diagnostics.append(
            Diagnostic(
                file=file_label,
                line=1,
                column=1,
                severity="error",
                rule="source-over-watcher-limit",
                message=(
                    f"Source file is {byte_len} bytes, exceeding the "
                    f"{max_source_bytes}-byte Luau watcher limit."
                ),
            )
        )

    # Pass 1: Direct vise.native.call / vise.native.resolve invocations (gives signature context).
    for m in NATIVE_CALL_RE.finditer(code):
        target_raw = m.group("target")
        target_start = m.start("target")
        line, col = offset_to_line_col(code, target_start)
        line_dirs = directives.get(line, set())
        if "ignore" in line_dirs:
            continue

        fn = m.group("fn") or m.group("pfn")
        sig_raw = m.group("sig")
        luau_sig = sig_raw[1:-1] if sig_raw and len(sig_raw) >= 2 else None
        call_args = _extract_call_args(code, m)

        if fn == "call" and luau_sig is not None:
            sig_line, sig_col = offset_to_line_col(code, m.start("sig"))
            check_runtime_signature_and_arity(
                file_label=file_label,
                line=sig_line,
                col=sig_col,
                call_kind="vise.native.call",
                luau_sig=luau_sig,
                call_args=call_args,
                diagnostics=diagnostics,
            )

        unquoted = (
            target_raw[1:-1]
            if len(target_raw) >= 2 and target_raw[0] in ('"', "'") and target_raw[-1] == target_raw[0]
            else target_raw
        )

        if HEX64_RE.fullmatch(unquoted):
            hashes_checked += 1
            checked_call_targets.add((m.start("target"), m.end("target")))
            h_key = unquoted.upper()
            in_string = masked_code[m.start()] != code[m.start()]
            if fn == "call" and unquoted == target_raw and not in_string:
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="unquoted-native-hash",
                        hash=normalize_hex64(h_key),
                        message=(
                            f'vise.native.call takes a hash as a string. Write "{normalize_hex64(h_key)}": '
                            "a Luau number does not hold all 64 bits, and the call fails."
                        ),
                    )
                )
            vise_name = VISE_BUILTIN_NATIVE_HASHES.get(h_key)
            entry = catalog.by_hash.get(h_key)
            if vise_name is not None:
                problem = vise_builtin_diagnostic(
                    file_label=file_label,
                    line=line,
                    col=col,
                    name=vise_name,
                    luau_sig=luau_sig if fn == "call" else None,
                    call_args=call_args,
                )
                if problem is not None:
                    diagnostics.append(problem)
            elif entry is None:
                removed = REMOVED_LEGACY_BY_HASH.get(h_key)
                if removed is not None:
                    legacy_name, replacement = removed
                    diagnostics.append(
                        _make_removed_legacy_diagnostic(
                            file_label=file_label,
                            line=line,
                            col=col,
                            legacy_name=legacy_name,
                            legacy_hash=h_key,
                            replacement=replacement,
                        )
                    )
                else:
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="error",
                            rule="unknown-native-hash",
                            hash=normalize_hex64(h_key),
                            message=(
                                f"Unknown 64-bit native hash {normalize_hex64(h_key)} is not present "
                                f"in profiles/natives.{catalog.build}.json."
                            ),
                        )
                    )
            else:
                emit_patch_diagnostics(
                    file_label=file_label,
                    line=line,
                    col=col,
                    hash_key=h_key,
                    native_name=entry["name"],
                    luau_sig=luau_sig,
                    catalog=catalog,
                    seen_warnings=seen_warnings,
                    diagnostics=diagnostics,
                    call_args=call_args,
                )
        elif "::" in unquoted and target_raw[0] in ('"', "'"):
            names_checked += 1
            checked_call_targets.add((m.start("target"), m.end("target")))
            entry = catalog.by_name.get(unquoted)
            if unquoted.startswith("VISE::"):
                problem = vise_builtin_diagnostic(
                    file_label=file_label,
                    line=line,
                    col=col,
                    name=unquoted,
                    luau_sig=luau_sig if fn == "call" else None,
                    call_args=call_args,
                )
                if problem is not None:
                    diagnostics.append(problem)
            elif entry is None:
                removed = REMOVED_LEGACY_BY_NAME.get(unquoted)
                if removed is not None:
                    legacy_hash, replacement = removed
                    diagnostics.append(
                        _make_removed_legacy_diagnostic(
                            file_label=file_label,
                            line=line,
                            col=col,
                            legacy_name=unquoted,
                            legacy_hash=legacy_hash,
                            replacement=replacement,
                        )
                    )
                else:
                    ns = unquoted.split("::", 1)[0]
                    candidates = catalog.names_by_ns.get(ns, [])
                    close = difflib.get_close_matches(unquoted, candidates, n=2, cutoff=0.65)
                    hint = f" Did you mean {', '.join(close)}?" if close else ""
                    diagnostics.append(
                        Diagnostic(
                            file=file_label,
                            line=line,
                            column=col,
                            severity="error",
                            rule="unknown-native-name",
                            native=unquoted,
                            message=(
                                f"Unknown native '{unquoted}' is not present in "
                                f"profiles/natives.{catalog.build}.json.{hint}"
                            ),
                        )
                    )
            else:
                emit_patch_diagnostics(
                    file_label=file_label,
                    line=line,
                    col=col,
                    hash_key=entry["hash"].upper(),
                    native_name=entry["name"],
                    luau_sig=luau_sig,
                    catalog=catalog,
                    seen_warnings=seen_warnings,
                    diagnostics=diagnostics,
                    call_args=call_args,
                )

    # Exclude 64-bit hex arguments to vise.gameui.* (picture keys / page handles) and
    # vise.memory.* (addresses) from Pass 2's standalone native-hash sweep.
    for m_non_native in re.finditer(r"\bvise\.(?:gameui|memory|story)(?:\.[A-Za-z_][A-Za-z0-9_]*)+\s*\(", code):
        open_idx = m_non_native.end() - 1
        close_idx = _find_matching_paren(code, open_idx)
        if close_idx != -1:
            call_arg_spans.append((open_idx + 1, close_idx))

    # Pass 2: Any remaining 64-bit hex literals in code (e.g. `local H = "0x..."` or `0x...`).
    for m in HEX64_RE.finditer(code):
        start, end = m.start(), m.end()
        if any(lo <= start and end <= hi for lo, hi in checked_call_targets):
            continue
        if span_contains(call_arg_spans, start):
            continue

        line, col = offset_to_line_col(code, start)
        line_dirs = directives.get(line, set())
        if "ignore" in line_dirs or "model-hash" in line_dirs:
            continue

        h_key = m.group(0).upper()
        if h_key in KNOWN_NON_NATIVE_HEX64:
            continue
        if line in model_table_lines:
            continue

        hashes_checked += 1
        if h_key in VISE_BUILTIN_NATIVE_HASHES:
            continue
        entry = catalog.by_hash.get(h_key)
        if entry is None:
            removed = REMOVED_LEGACY_BY_HASH.get(h_key)
            if removed is not None:
                legacy_name, replacement = removed
                diagnostics.append(
                    _make_removed_legacy_diagnostic(
                        file_label=file_label,
                        line=line,
                        col=col,
                        legacy_name=legacy_name,
                        legacy_hash=h_key,
                        replacement=replacement,
                    )
                )
            else:
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="unknown-native-hash",
                        hash=normalize_hex64(h_key),
                        message=(
                            f"Unknown 64-bit native hash {normalize_hex64(h_key)} is not present "
                            f"in profiles/natives.{catalog.build}.json "
                            "(add `-- vise-validate: model-hash` if this is a 64-bit model hash)."
                        ),
                    )
                )
        else:
            emit_patch_diagnostics(
                file_label=file_label,
                line=line,
                col=col,
                hash_key=h_key,
                native_name=entry["name"],
                luau_sig=None,
                catalog=catalog,
                seen_warnings=seen_warnings,
                diagnostics=diagnostics,
            )

    # Pass 3: Any remaining quoted canonical `NAMESPACE::NAME` strings belonging to known namespaces.
    for m in CANONICAL_NAME_RE.finditer(code):
        start, end = m.start(), m.end()
        if any(lo <= start and end <= hi for lo, hi in checked_call_targets):
            continue
        name = m.group(2)
        ns = name.split("::", 1)[0]
        if ns not in catalog.namespaces and ns != "VISE":
            continue

        line, col = offset_to_line_col(code, start)
        line_dirs = directives.get(line, set())
        if "ignore" in line_dirs:
            continue

        names_checked += 1
        entry = catalog.by_name.get(name)
        if ns == "VISE":
            problem = vise_builtin_diagnostic(
                file_label=file_label, line=line, col=col, name=name, luau_sig=None
            )
            if problem is not None:
                diagnostics.append(problem)
        elif entry is None:
            removed = REMOVED_LEGACY_BY_NAME.get(name)
            if removed is not None:
                legacy_hash, replacement = removed
                diagnostics.append(
                    _make_removed_legacy_diagnostic(
                        file_label=file_label,
                        line=line,
                        col=col,
                        legacy_name=name,
                        legacy_hash=legacy_hash,
                        replacement=replacement,
                    )
                )
            else:
                candidates = catalog.names_by_ns.get(ns, [])
                close = difflib.get_close_matches(name, candidates, n=2, cutoff=0.65)
                hint = f" Did you mean {', '.join(close)}?" if close else ""
                diagnostics.append(
                    Diagnostic(
                        file=file_label,
                        line=line,
                        column=col,
                        severity="error",
                        rule="unknown-native-name",
                        native=name,
                        message=(
                            f"Unknown native '{name}' is not present in "
                            f"profiles/natives.{catalog.build}.json.{hint}"
                        ),
                    )
                )
        else:
            emit_patch_diagnostics(
                file_label=file_label,
                line=line,
                col=col,
                hash_key=entry["hash"].upper(),
                native_name=entry["name"],
                luau_sig=None,
                catalog=catalog,
                seen_warnings=seen_warnings,
                diagnostics=diagnostics,
            )

    # Pass 4: Radian-vs-degree pitfall analysis.
    check_radian_pitfalls(file_label, code_lines, directives, diagnostics)

    # Pass 5: Runtime signature & arity checks on vise.native.interface_call.
    check_interface_calls(file_label, code, masked_code, directives, diagnostics)

    # Pass 6: UI-thread safety (no vise.native.call / interface_call in UI callbacks).
    check_native_in_ui_callbacks(file_label, code, masked_code, directives, diagnostics)

    # Pass 6b: UI-thread safety (no vise.menu.sync / poll_cmd in UI callbacks).
    check_menu_in_ui_callbacks(file_label, code, masked_code, directives, diagnostics)

    # Pass 7: Removed global print(...) check.
    check_removed_global_print(file_label, code, masked_code, directives, diagnostics)
    check_sandbox_globals(file_label, code, masked_code, directives, diagnostics)

    # Pass 8: Input key validation for vise.input.is_down / just_pressed.
    check_input_keys(file_label, code, masked_code, directives, diagnostics)

    # Pass 9: Sandboxed require() module name & scripts/lib/ existence validation.
    lib_dir = find_scripts_lib_dir(source_path, file_label)
    check_require_calls(file_label, code, masked_code, directives, diagnostics, lib_dir=lib_dir)

    # Pass 10: vise.gameui.* API surface, argument, and UI-thread safety checks.
    check_gameui_calls(file_label, code, masked_code, directives, diagnostics)

    # Pass 11: vise.memory.read size and argument order validation.
    check_memory_calls(file_label, code, masked_code, directives, diagnostics)

    # Pass 12: Font, image, and audio asset path / parameter validation.
    check_asset_api_calls(file_label, code, masked_code, directives, diagnostics)

    # Pass 13: vise.* names must exist (sdk/luau/vise.d.luau).
    check_vise_api_members(
        file_label, code, masked_code, directives, diagnostics, load_vise_api(vise_defs_path)
    )

    diagnostics.sort(key=lambda d: (d.line, d.column, d.severity, d.rule))
    return diagnostics, hashes_checked, names_checked


def collect_luau_files(targets: Iterable[pathlib.Path]) -> list[pathlib.Path]:
    files: list[pathlib.Path] = []
    seen: set[pathlib.Path] = set()
    for target in targets:
        if not target.exists():
            raise FileNotFoundError(f"Path not found: {target}")
        if target.is_file():
            resolved = target.resolve()
            if resolved not in seen:
                seen.add(resolved)
                files.append(target)
        elif target.is_dir():
            for path in sorted(target.rglob("*.luau")):
                if path.is_file():
                    resolved = path.resolve()
                    if resolved not in seen:
                        seen.add(resolved)
                        files.append(path)
    return files


def format_display_path(path: pathlib.Path) -> str:
    try:
        return path.resolve().relative_to(pathlib.Path.cwd().resolve()).as_posix()
    except ValueError:
        return path.as_posix()


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Validate VISE GTA VI 1.0.2.1 Luau mod scripts against native & ABI profiles."
    )
    parser.add_argument(
        "paths",
        nargs="*",
        default=None,
        help="One or more .luau files or directories to scan (default: scripts/).",
    )
    parser.add_argument(
        "--natives",
        type=pathlib.Path,
        default=DEFAULT_NATIVES_PATH,
        help=f"Path to natives profile JSON (default: {DEFAULT_NATIVES_PATH}).",
    )
    parser.add_argument(
        "--patches",
        type=pathlib.Path,
        default=DEFAULT_PATCHES_PATH,
        help=f"Path to ragetools ABI audit patches JSON (default: {DEFAULT_PATCHES_PATH}).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON diagnostics.",
    )
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Treat warnings as validation failures (exit code 1).",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="CI/check mode: concise summary and non-zero exit code on failure.",
    )
    parser.add_argument(
        "--max-source-bytes",
        type=int,
        default=MAX_WATCHER_SOURCE_BYTES,
        help=(
            "Source size limit in bytes; pass the max_source_bytes of your vise.ini when it "
            f"sets one (default: {MAX_WATCHER_SOURCE_BYTES}, clamped to "
            f"{MIN_MAX_SOURCE_BYTES}..{UPPER_MAX_SOURCE_BYTES} like the runtime)."
        ),
    )
    return parser.parse_args(argv)


def main(argv: Optional[list[str]] = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)

    if args.paths:
        target_paths = [pathlib.Path(p) for p in args.paths]
    else:
        cwd_scripts = pathlib.Path("scripts")
        target_paths = [cwd_scripts if cwd_scripts.exists() else REPO_ROOT / "scripts"]

    try:
        catalog = load_catalog(args.natives, args.patches)
        files = collect_luau_files(target_paths)
    except (FileNotFoundError, json.JSONDecodeError, OSError) as exc:
        if args.json:
            print(json.dumps({"error": str(exc)}, indent=2))
        else:
            print(f"error: {exc}", file=sys.stderr)
        return 2

    max_source_bytes = min(max(args.max_source_bytes, MIN_MAX_SOURCE_BYTES), UPPER_MAX_SOURCE_BYTES)

    all_diagnostics: list[Diagnostic] = []
    scanned_files: list[str] = []
    total_hashes = 0
    total_names = 0

    for file_path in files:
        label = format_display_path(file_path)
        scanned_files.append(label)
        raw_bytes = file_path.read_bytes()
        source = raw_bytes.decode("utf-8", errors="replace")
        file_diags, h_count, n_count = validate_source(
            source,
            label,
            catalog,
            source_bytes=len(raw_bytes),
            source_path=file_path,
            max_source_bytes=max_source_bytes,
        )
        all_diagnostics.extend(file_diags)
        total_hashes += h_count
        total_names += n_count

    error_count = sum(1 for d in all_diagnostics if d.severity == "error")
    warning_count = sum(1 for d in all_diagnostics if d.severity == "warning")
    passed = error_count == 0 and (not args.strict or warning_count == 0)

    if args.json:
        payload = {
            "schema": "vise.luau-validator.v1",
            "build": catalog.build,
            "strict": args.strict,
            "check": args.check,
            "passed": passed,
            "summary": {
                "files_scanned": len(scanned_files),
                "native_hashes_checked": total_hashes,
                "native_names_checked": total_names,
                "errors": error_count,
                "warnings": warning_count,
            },
            "files": scanned_files,
            "diagnostics": [d.to_dict() for d in all_diagnostics],
        }
        print(json.dumps(payload, indent=2))
    else:
        for d in all_diagnostics:
            sev = d.severity.upper()
            print(f"{d.file}:{d.line}:{d.column}: {sev} [{d.rule}] {d.message}")

        status_tag = "OK" if passed else "FAIL"
        summary = (
            f"{status_tag}: scanned {len(scanned_files)} .luau file(s) "
            f"({total_names} native name(s), {total_hashes} 64-bit hash(es)) - "
            f"{error_count} error(s), {warning_count} warning(s)"
        )
        if args.strict:
            summary += " [strict]"
        if not args.check or not passed:
            print(summary)
        else:
            print(f"OK: {len(scanned_files)} .luau file(s) checked ({error_count} errors, {warning_count} warnings)")

    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
