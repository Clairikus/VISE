#!/usr/bin/env python3
"""Static Profiler, Native-Call Hotspot & Dependency Graph Tool for VISE Luau scripts.

Pure Python 3 stdlib tool (zero external dependencies) that inspects `.luau`
scripts or directories (default: `scripts/`) and performs four static passes:

  1. Watcher size & headroom budget:
     Exact byte size vs. VISE's 262,144 B (256 KiB) source cap + headroom %.
  2. Native call inventory & hotspot analysis:
     Resolves every `vise.native.call`, `vise.native.resolve`, and `VISE::*`
     invocation against `profiles/natives.1.0.2.1.json` (plus VISE built-in
     natives), flags calls inside hot loops/callbacks (`while`, `for`, `repeat`,
     `on_tick`, `on_frame`, `on_hud`, `on_menu`), and detects per-tick
     `buffer.create`, `string.format`, and table-allocation pressure.
  3. `require(...)` module dependency graph & cycle detector:
     Builds the full directed module graph across scanned scripts, detects
     circular `require` chains and missing local modules, and outputs either a
     readable dependency tree (`--graph`) or a `--json` adjacency list.
  4. Cleanup & unload hygiene score:
     Checks whether scripts that mutate persistent state (`SET_TIME_SCALE`,
     `PAUSE_CLOCK`, `SET_PLAYER_INVINCIBLE`, `Prompt.at`/`Prompt.on`,
     `ListMenu.open`) register a `vise.on_unload` cleanup handler.

Usage:
  python3 scripts/vise-luau-prof.py [paths...] [--json] [--budget] [--graph] [--strict]
"""

from __future__ import annotations

import argparse
import collections
import dataclasses
import json
import pathlib
import re
import sys
from typing import Iterable, Optional, Sequence


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_NATIVES_PATH = REPO_ROOT / "profiles" / "natives.1.0.2.1.json"
DEFAULT_SCRIPTS_DIR = REPO_ROOT / "scripts"

# Authoritative VISE Luau runtime default (plugins/luau/src/luau_config.hpp
# default_max_source_bytes).
WATCHER_CAP_BYTES = 256 * 1024  # 262,144 bytes
MAX_REQUIRE_DEPTH = 16
DEFAULT_WARN_HEADROOM_PCT = 10.0

# Synthetic built-in natives provided directly by VISE (not in profiles/natives.*.json)
VISE_BUILTIN_NATIVES: dict[str, dict[str, str]] = {
    "VISE::_SHOW_HINT": {
        "name": "VISE::_SHOW_HINT",
        "hash": "0x56495345484E5431",
        "signature": "buf,buf,f32,u32,u32,u32,u32->i32",
    },
    "VISE::_SET_INTERACTION_PROMPT_TEXT": {
        "name": "VISE::_SET_INTERACTION_PROMPT_TEXT",
        "hash": "0x5649534549505431",
        "signature": "i32,buf->",
    },
    "VISE::_SET_TEXT_LABEL": {
        "name": "VISE::_SET_TEXT_LABEL",
        "hash": "0x5649534554584C31",
        "signature": "u32,buf->b",
    },
    "VISE::_CLEAR_TEXT_LABEL": {
        "name": "VISE::_CLEAR_TEXT_LABEL",
        "hash": "0x5649534554584C30",
        "signature": "u32->b",
    },
    "VISE::_ADD_TEXT_MESSAGE": {
        "name": "VISE::_ADD_TEXT_MESSAGE",
        "hash": "0x5649534554584D31",
        "signature": "u32->b",
    },
    "VISE::_GET_TEXT_LABEL": {
        "name": "VISE::_GET_TEXT_LABEL",
        "hash": "0x5649534554584C47",
        "signature": "u32,buf,i32->i32",
    },
    "VISE::_LOAD_OUTFIT_COLLECTION": {
        "name": "VISE::_LOAD_OUTFIT_COLLECTION",
        "hash": "0x564953454F434C31",
        "signature": "i32->b",
    },
    "VISE::_REQUEST_MODEL_OUTFIT": {
        "name": "VISE::_REQUEST_MODEL_OUTFIT",
        "hash": "0x564953454D4F5231",
        "signature": "u64,u32->h",
    },
    "VISE::_GET_OUTFIT_COLLECTION_ITEM": {
        "name": "VISE::_GET_OUTFIT_COLLECTION_ITEM",
        "hash": "0x564953454F434931",
        "signature": "i32,i32->u64",
    },
    "VISE::_CREATE_VEHICLE": {
        "name": "VISE::_CREATE_VEHICLE",
        "hash": "0x5649534543525631",
        "signature": "u64,v3,f32->i32",
    },
    "VISE::_SET_TIMECYCLE_VAR_OVERRIDE": {
        "name": "VISE::_SET_TIMECYCLE_VAR_OVERRIDE",
        "hash": "0x5649534554435631",
        "signature": "u32,f32->b",
    },
    "VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE": {
        "name": "VISE::_CLEAR_TIMECYCLE_VAR_OVERRIDE",
        "hash": "0x5649534554435630",
        "signature": "u32->b",
    },
    "VISE::_GET_TIMECYCLE_VAR": {
        "name": "VISE::_GET_TIMECYCLE_VAR",
        "hash": "0x5649534554435647",
        "signature": "u32->f32",
    },
    "VISE::_CREATE_PED": {
        "name": "VISE::_CREATE_PED",
        "hash": "0x5649534550454431",
        "signature": "u64,v3,f32->i32",
    },
    "VISE::_CREATE_OBJECT": {
        "name": "VISE::_CREATE_OBJECT",
        "hash": "0x5649534543524F31",
        "signature": "u64,v3,b->i32",
    },
    "VISE::_GIVE_ITEM_TO_PED": {
        "name": "VISE::_GIVE_ITEM_TO_PED",
        "hash": "0x5649534547495631",
        "signature": "h,u32,i32->i32",
    },
    "VISE::_SHOW_OBJECTIVE": {
        "name": "VISE::_SHOW_OBJECTIVE",
        "hash": "0x564953454F424A31",
        "signature": "buf,i32->u32",
    },
    "VISE::_CLEAR_OBJECTIVE": {
        "name": "VISE::_CLEAR_OBJECTIVE",
        "hash": "0x564953454F424A30",
        "signature": "u32->b",
    },
    "VISE::_START_GPS_ROUTE": {
        "name": "VISE::_START_GPS_ROUTE",
        "hash": "0x5649534547505331",
        "signature": "i32,u32,u32,v3,h->i32",
    },
    "VISE::_START_GPS_ROUTE_TO_BLIP": {
        "name": "VISE::_START_GPS_ROUTE_TO_BLIP",
        "hash": "0x5649534547505332",
        "signature": "i32,u32,u32,i32->i32",
    },
    "VISE::_SET_ENTITY_CAN_BREAK": {
        "name": "VISE::_SET_ENTITY_CAN_BREAK",
        "hash": "0x5649534546524731",
        "signature": "h,b->i32",
    },
    "VISE::_ADD_CASH": {
        "name": "VISE::_ADD_CASH",
        "hash": "0x5649534543415331",
        "signature": "u32,i64->i64",
    },
    "VISE::_GET_BANK_BALANCE": {
        "name": "VISE::_GET_BANK_BALANCE",
        "hash": "0x5649534542414E4B",
        "signature": "u32->i64",
    },
    "VISE::_LX_BANK": {
        "name": "VISE::_LX_BANK",
        "hash": "0x4C5842414E4B3031",
        "signature": "u32->i64",
    },
    "VISE::_BANK_CREDIT": {
        "name": "VISE::_BANK_CREDIT",
        "hash": "0x56495345424B4352",
        "signature": "i64->i64",
    },
    "VISE::_BANK_ROOM": {
        "name": "VISE::_BANK_ROOM",
        "hash": "0x56495345424B524D",
        "signature": "->i64",
    },
    "VISE::_BANK_DEBIT": {
        "name": "VISE::_BANK_DEBIT",
        "hash": "0x56495345424B4442",
        "signature": "i64->i64",
    },
    "VISE::_FLOW_RUN": {
        "name": "VISE::_FLOW_RUN",
        "hash": "0x5649534553544F01",
        "signature": "u32->b",
    },
    "VISE::_IS_MISSION_ACTIVE": {
        "name": "VISE::_IS_MISSION_ACTIVE",
        "hash": "0x5649534553544F02",
        "signature": "->b",
    },
    "VISE::_FLOW_STATUS": {
        "name": "VISE::_FLOW_STATUS",
        "hash": "0x5649534553544F03",
        "signature": "->u32,i32",
    },
    "VISE::_STORY_SAVE_WRITE_COUNT": {
        "name": "VISE::_STORY_SAVE_WRITE_COUNT",
        "hash": "0x5649534553544F04",
        "signature": "->u64",
    },
    "VISE::_FLOW_IS_RUNNING": {
        "name": "VISE::_FLOW_IS_RUNNING",
        "hash": "0x5649534553544F05",
        "signature": "->b",
    },
    "VISE::_FLOW_ACTIVE_COUNT": {
        "name": "VISE::_FLOW_ACTIVE_COUNT",
        "hash": "0x5649534553544F06",
        "signature": "->u32",
    },
    "VISE::_FLOW_ACTIVE_NODE": {
        "name": "VISE::_FLOW_ACTIVE_NODE",
        "hash": "0x5649534553544F07",
        "signature": "u32->u32",
    },
    "VISE::_FLOW_REFRESH": {
        "name": "VISE::_FLOW_REFRESH",
        "hash": "0x5649534553544F08",
        "signature": "->b",
    },
    "VISE::_FLOW_PASS_NODE": {
        "name": "VISE::_FLOW_PASS_NODE",
        "hash": "0x5649534553544F09",
        "signature": "u32,i32->b",
    },
    "VISE::_SHOW_SUBTITLE": {
        "name": "VISE::_SHOW_SUBTITLE",
        "hash": "0x5649534553554231",
        "signature": "buf,i32->u32",
    },
    "VISE::_CLEAR_SUBTITLE": {
        "name": "VISE::_CLEAR_SUBTITLE",
        "hash": "0x5649534553554230",
        "signature": "u32->b",
    },
    "VISE::_WARDROBE_ITEM_COUNT": {
        "name": "VISE::_WARDROBE_ITEM_COUNT",
        "hash": "0x5649534557524443",
        "signature": "h->u32",
    },
    "VISE::_WARDROBE_GET_ITEM": {
        "name": "VISE::_WARDROBE_GET_ITEM",
        "hash": "0x5649534557524447",
        "signature": "h,u32->u32",
    },
    "VISE::_WARDROBE_HAS_ITEM": {
        "name": "VISE::_WARDROBE_HAS_ITEM",
        "hash": "0x5649534557524448",
        "signature": "h,u32->b",
    },
    "VISE::_WARDROBE_ADD_ITEM": {
        "name": "VISE::_WARDROBE_ADD_ITEM",
        "hash": "0x5649534557524441",
        "signature": "h,u32,u32->b",
    },
    # Clothing, wardrobe, and store natives. Signatures and hashes match
    # scripts/validate-luau-scripts.py. Behavior is documented in
    # docs/native-wardrobe-store.md.
    "VISE::_ITEM_INFO_FIND": {
        "name": "VISE::_ITEM_INFO_FIND",
        "hash": "0x564953454954464E",
        "signature": "u64->u64",  # address of the item record, 0 when the game has none
    },
    "VISE::_ITEM_INFO_COUNT": {
        "name": "VISE::_ITEM_INFO_COUNT",
        "hash": "0x5649534549544354",
        "signature": "->u32",  # number of item records
    },
    "VISE::_ITEM_INFO_HASH_AT": {
        "name": "VISE::_ITEM_INFO_HASH_AT",
        "hash": "0x5649534549544841",
        "signature": "u32->u32",  # item hash at a sorted index
    },
    "VISE::_GAME_IMAGE_BASE": {
        "name": "VISE::_GAME_IMAGE_BASE",
        "hash": "0x5649534547424153",
        "signature": "->u64",  # load address of the game executable
    },
    "VISE::_ITEM_INFO_ADD": {
        "name": "VISE::_ITEM_INFO_ADD",
        "hash": "0x5649534549494144",
        "signature": "u64,u64->i32",  # item, template -> 1 when the cloned record is ready
    },
    "VISE::_WARDROBE_GRANT": {
        "name": "VISE::_WARDROBE_GRANT",
        "hash": "0x5649534557475254",
        "signature": "u64,u64,u64->i32",  # item, slot, mode -> 0 added, 1 owned, negative refused
    },
    "VISE::_WARDROBE_GRANT_V": {
        "name": "VISE::_WARDROBE_GRANT_V",
        "hash": "0x5649534557475256",
        "signature": "u64,u64,u64,u64->i32",  # item, slot, mode, variant
    },
    "VISE::_ITEM_INFO_PRELOAD": {
        "name": "VISE::_ITEM_INFO_PRELOAD",
        "hash": "0x5649534549505245",
        "signature": "u64,u64->i32",  # item, template -> register before the next save load
    },
    "VISE::_WARDROBE_SLOT_OF": {
        "name": "VISE::_WARDROBE_SLOT_OF",
        "hash": "0x5649534557534C54",
        "signature": "u64->u32",  # slot hash of an owned item, 0 when none
    },
    "VISE::_ITEM_SET_ADD_LIKE": {
        "name": "VISE::_ITEM_SET_ADD_LIKE",
        "hash": "0x564953455341444C",
        "signature": "u64,u64->i32",  # item, template -> lists changed
    },
    "VISE::_ITEM_SET_ADD_SECTION": {
        "name": "VISE::_ITEM_SET_ADD_SECTION",
        "hash": "0x5649534553414453",
        "signature": "u64,u64,u64,u64->i32",  # parent, new key, template key, item
    },
    "VISE::_TEXT_SET": {
        "name": "VISE::_TEXT_SET",
        "hash": "0x5649534554585354",
        "signature": "u64,buf->i32",  # text hash, words
    },
    "VISE::_ITEM_SET_NAME": {
        "name": "VISE::_ITEM_SET_NAME",
        "hash": "0x56495345494E414D",
        "signature": "u64,buf->i32",  # item, words
    },
    "VISE::_STORE_ITEM_ADD": {
        "name": "VISE::_STORE_ITEM_ADD",
        "hash": "0x5649534553544941",
        "signature": "u64,u64,u64->i32",  # item, cash price, template
    },
    "VISE::_ITEM_SET_ADD_TO_NODE": {
        "name": "VISE::_ITEM_SET_ADD_TO_NODE",
        "hash": "0x564953455341544E",
        "signature": "u64,u64->i32",  # node key, item
    },
    "VISE::_STORE_ITEM_INFO": {
        "name": "VISE::_STORE_ITEM_INFO",
        "hash": "0x5649534553544946",
        "signature": "u64->i32",  # diagnostics for an item on sale
    },
    "VISE::_STORE_OPEN_SECTION": {
        "name": "VISE::_STORE_OPEN_SECTION",
        "hash": "0x564953454F50534E",
        "signature": "u64,u64->i32",  # node key, seconds
    },
    "VISE::_STORE_KIT_LOADED": {
        "name": "VISE::_STORE_KIT_LOADED",
        "hash": "0x56495345534B4954",
        "signature": "u64->i32",  # 1 when the item's clothing kit is loaded
    },
    "VISE::_STORE_ITEM_SHOW": {
        "name": "VISE::_STORE_ITEM_SHOW",
        "hash": "0x5649534553545348",
        "signature": "u64,u64->i32",  # item, 1 show / 0 hide in the store lists
    },
    "VISE::_GAME_MEMORY": {
        "name": "VISE::_GAME_MEMORY",
        "hash": "0x564953454D454D47",
        "signature": "->i32",  # MB of the game's main memory still free
    },
    "VISE::_STORE_RACKS_WATCH": {
        "name": "VISE::_STORE_RACKS_WATCH",
        "hash": "0x56495345524B5754",
        "signature": "->i32",  # start recording clothing store racks
    },
    "VISE::_STORE_COUNTER_OPEN": {
        "name": "VISE::_STORE_COUNTER_OPEN",
        "hash": "0x56495345434E5452",
        "signature": "f32,f32,f32,f32->i32",  # x, y, z, max distance
    },
    "VISE::_PHONE_NOTIFY": {
        "name": "VISE::_PHONE_NOTIFY",
        "hash": "0x5649534550484E31",
        "signature": "u32,buf,buf,buf,u32->u32",  # transient phone notification
    },
    "VISE::_SMS_SEND": {
        "name": "VISE::_SMS_SEND",
        "hash": "0x56495345534D5331",
        "signature": "u32,buf,i32,u32->u32",  # append transient sms message
    },
    "VISE::_SMS_SET_REPLIES": {
        "name": "VISE::_SMS_SET_REPLIES",
        "hash": "0x56495345534D5332",
        "signature": "u32,buf->i32",  # set text-back reply options
    },
    "VISE::_SMS_POLL_REPLY": {
        "name": "VISE::_SMS_POLL_REPLY",
        "hash": "0x56495345534D5333",
        "signature": "u32,i32->i32,u32",  # poll player sms reply choice
    },
    "VISE::_SMS_CLEAR_THREAD": {
        "name": "VISE::_SMS_CLEAR_THREAD",
        "hash": "0x56495345534D5330",
        "signature": "u32->b",  # clear transient sms thread
    },
    "VISE::_PHONE_INCOMING_CALL": {
        "name": "VISE::_PHONE_INCOMING_CALL",
        "hash": "0x5649534550484331",
        "signature": "u32,buf,buf,u32->u32",  # trigger incoming phone call
    },
    "VISE::_PHONE_CALL_STATE": {
        "name": "VISE::_PHONE_CALL_STATE",
        "hash": "0x5649534550484332",
        "signature": "i32->u32,u32,u32",  # query/transition call phase
    },
    "VISE::_PHONE_END_CALL": {
        "name": "VISE::_PHONE_END_CALL",
        "hash": "0x5649534550484330",
        "signature": "u32->b",  # end active or ringing phone call
    },
    "VISE::_SOCIAL_REGISTER_PROFILE": {
        "name": "VISE::_SOCIAL_REGISTER_PROFILE",
        "hash": "0x56495345534F4331",
        "signature": "buf,buf,buf,u64,u32,u32,u32,u32,u32->u32",
    },
    "VISE::_SOCIAL_ADD_POST": {
        "name": "VISE::_SOCIAL_ADD_POST",
        "hash": "0x56495345534F4332",
        "signature": "u32,u64,buf,buf,buf,u32,u32,buf->u32",
    },
    "VISE::_SOCIAL_ADD_COMMENT": {
        "name": "VISE::_SOCIAL_ADD_COMMENT",
        "hash": "0x56495345534F4333",
        "signature": "u32,u32,buf,buf,buf,u32->u32",
    },
    "VISE::_SOCIAL_SET_LIKE": {
        "name": "VISE::_SOCIAL_SET_LIKE",
        "hash": "0x56495345534F4334",
        "signature": "u32,u32,b->i32",
    },
    "VISE::_SOCIAL_POLL_EVENT": {
        "name": "VISE::_SOCIAL_POLL_EVENT",
        "hash": "0x56495345534F4335",
        "signature": "->u32,u32,u32",
    },
    "VISE::_SOCIAL_CLEAR": {
        "name": "VISE::_SOCIAL_CLEAR",
        "hash": "0x56495345534F4336",
        "signature": "->b",
    },
    "VISE::_SOCIAL_SNAPSHOT": {
        "name": "VISE::_SOCIAL_SNAPSHOT",
        "hash": "0x56495345534F4337",
        "signature": "buf,i32->i32",
    },
    "VISE::_SOCIAL_REMOVE": {
        "name": "VISE::_SOCIAL_REMOVE",
        "hash": "0x56495345534F4338",
        "signature": "u32,u32->b",
    },
    "VISE::_SOCIAL_SET_IMAGE": {
        "name": "VISE::_SOCIAL_SET_IMAGE",
        "hash": "0x56495345534F4339",
        "signature": "u32,u64,f32,f32,f32,f32->b",
    },
    "VISE::_SOCIAL_SET_INTERACT": {
        "name": "VISE::_SOCIAL_SET_INTERACT",
        "hash": "0x56495345534F4341",
        "signature": "u32,buf->b",
    },
}
VISE_BUILTIN_BY_HASH: dict[str, dict[str, str]] = {
    entry["hash"].upper(): entry for entry in VISE_BUILTIN_NATIVES.values()
}

# Persistent-state mutators that should pair with a `vise.on_unload` handler
PERSISTENT_STATE_NATIVES: dict[str, str] = {
    "MISC::SET_TIME_SCALE": "SET_TIME_SCALE",
    "CLOCK::PAUSE_CLOCK": "PAUSE_CLOCK",
    "PLAYER::SET_PLAYER_INVINCIBLE": "SET_PLAYER_INVINCIBLE",
}
PERSISTENT_STATE_NATIVE_HASHES: dict[str, str] = {
    "0XAF7AB7A9697D509F": "SET_TIME_SCALE",
    "0X6D40C881B2E5A6F3": "PAUSE_CLOCK",
    "0X7FB384F8DD8F14DF": "SET_PLAYER_INVINCIBLE",
}

HOT_LOOP_CONTEXTS: frozenset[str] = frozenset({"while", "for", "repeat"})
HOT_CALLBACK_CONTEXTS: frozenset[str] = frozenset({"on_tick", "on_frame", "on_hud", "on_menu"})
ALL_HOT_CONTEXTS: frozenset[str] = HOT_LOOP_CONTEXTS | HOT_CALLBACK_CONTEXTS

HEX64_RE = re.compile(r"^0[xX][0-9A-Fa-f]{16}$")
CANONICAL_NATIVE_RE = re.compile(r"^[A-Z][A-Z0-9_]*::[A-Z0-9_]+$")

# Tokens after which `if` introduces a Luau if-expression (no closing `end`)
_IF_EXPR_PREV_VALUES: frozenset[str] = frozenset({
    "=", "(", ",", "{", "[", "return", "and", "or", "not",
    "+", "-", "*", "/", "//", "%", "^", "..",
    "==", "~=", "<", "<=", ">", ">=",
    "then", "else", "elseif",
})


# ---------------------------------------------------------------------------
# Data models
# ---------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Token:
    kind: str  # "IDENT" | "STRING" | "NUMBER" | "OP"
    value: str
    line: int
    col: int


@dataclasses.dataclass(frozen=True)
class NativeCatalog:
    build: str
    by_name: dict[str, dict[str, str]]
    by_hash: dict[str, dict[str, str]]

    def resolve(self, raw_ref: str) -> tuple[str, Optional[dict[str, str]]]:
        """Resolve a native name or 64-bit hex hash.

        Returns `(source, entry)` where `source` is one of:
        `"profile"`, `"vise_builtin"`, or `"unknown"`.
        """
        ref = raw_ref.strip()
        if ref in VISE_BUILTIN_NATIVES:
            return "vise_builtin", VISE_BUILTIN_NATIVES[ref]
        ref_upper = ref.upper()
        if ref_upper in VISE_BUILTIN_BY_HASH:
            return "vise_builtin", VISE_BUILTIN_BY_HASH[ref_upper]
        if ref in self.by_name:
            return "profile", self.by_name[ref]
        if ref_upper in self.by_hash:
            return "profile", self.by_hash[ref_upper]
        return "unknown", None


@dataclasses.dataclass
class BudgetMetrics:
    size_bytes: int
    cap_bytes: int
    headroom_bytes: int
    headroom_pct: float
    utilization_pct: float
    status: str  # "ok" | "tight" | "over_budget"

    def to_dict(self) -> dict[str, object]:
        return dataclasses.asdict(self)


@dataclasses.dataclass
class NativeCallRecord:
    line: int
    col: int
    kind: str  # "call" | "resolve" | "vise_ref"
    raw_target: str
    resolved_name: Optional[str]
    resolved_hash: Optional[str]
    rva: Optional[str]
    resolution: str  # "profile" | "vise_builtin" | "dynamic" | "unknown"
    in_hot_context: bool
    hot_contexts: list[str]

    def to_dict(self) -> dict[str, object]:
        return dataclasses.asdict(self)


@dataclasses.dataclass
class AllocationHotspot:
    line: int
    col: int
    kind: str  # "buffer.create" | "string.format" | "table_alloc"
    hot_contexts: list[str]

    def to_dict(self) -> dict[str, object]:
        return dataclasses.asdict(self)


@dataclasses.dataclass
class PersistentMutation:
    line: int
    mutator: str
    detail: str

    def to_dict(self) -> dict[str, object]:
        return dataclasses.asdict(self)


@dataclasses.dataclass
class UnloadHygiene:
    score: int  # 0..100
    status: str  # "clean" | "missing_unload_handler"
    has_on_unload: bool
    on_unload_lines: list[int]
    persistent_mutations: list[PersistentMutation]
    distinct_mutators: list[str]

    def to_dict(self) -> dict[str, object]:
        return {
            "score": self.score,
            "status": self.status,
            "has_on_unload": self.has_on_unload,
            "on_unload_lines": self.on_unload_lines,
            "persistent_mutations": [m.to_dict() for m in self.persistent_mutations],
            "distinct_mutators": self.distinct_mutators,
        }


@dataclasses.dataclass
class RequireRef:
    line: int
    module_name: str
    resolved_path: Optional[str]  # relative POSIX path if resolved, else None
    is_dynamic: bool = False

    def to_dict(self) -> dict[str, object]:
        return dataclasses.asdict(self)


@dataclasses.dataclass
class ScriptProfile:
    path: str  # relative POSIX path
    abs_path: str
    budget: BudgetMetrics
    native_calls: list[NativeCallRecord]
    alloc_hotspots: list[AllocationHotspot]
    requires: list[RequireRef]
    hygiene: UnloadHygiene

    @property
    def unknown_natives(self) -> list[NativeCallRecord]:
        return [c for c in self.native_calls if c.resolution == "unknown"]

    @property
    def hot_native_calls(self) -> list[NativeCallRecord]:
        return [c for c in self.native_calls if c.in_hot_context]

    @property
    def hot_resolves(self) -> list[NativeCallRecord]:
        return [c for c in self.native_calls if c.kind == "resolve" and c.in_hot_context]

    def alloc_counts(self) -> dict[str, int]:
        counts = {"buffer.create": 0, "string.format": 0, "table_alloc": 0}
        for h in self.alloc_hotspots:
            counts[h.kind] = counts.get(h.kind, 0) + 1
        return counts

    def to_dict(self) -> dict[str, object]:
        alloc_counts = self.alloc_counts()
        unique_natives = sorted({
            c.resolved_name or c.raw_target
            for c in self.native_calls
            if c.resolution in ("profile", "vise_builtin")
        })
        return {
            "path": self.path,
            "budget": self.budget.to_dict(),
            "natives": {
                "total_calls": len(self.native_calls),
                "unique_resolved": len(unique_natives),
                "resolved_names": unique_natives,
                "hot_calls": len(self.hot_native_calls),
                "hot_resolves": len(self.hot_resolves),
                "unknown_count": len(self.unknown_natives),
                "calls": [c.to_dict() for c in self.native_calls],
            },
            "allocations": {
                "total_hot_allocs": len(self.alloc_hotspots),
                "by_kind": alloc_counts,
                "hotspots": [h.to_dict() for h in self.alloc_hotspots],
            },
            "requires": [r.to_dict() for r in self.requires],
            "hygiene": self.hygiene.to_dict(),
        }


@dataclasses.dataclass
class DependencyGraph:
    nodes: list[str]
    edges: dict[str, list[str]]
    reverse_edges: dict[str, list[str]]
    cycles: list[list[str]]
    missing_modules: list[dict[str, object]]
    max_depth: int

    def to_dict(self) -> dict[str, object]:
        return {
            "nodes": self.nodes,
            "edges": self.edges,
            "reverse_edges": self.reverse_edges,
            "cycles": self.cycles,
            "missing_modules": self.missing_modules,
            "max_depth": self.max_depth,
            "max_require_depth_limit": MAX_REQUIRE_DEPTH,
        }


@dataclasses.dataclass
class ProfileReport:
    schema: str
    natives_build: str
    natives_count: int
    cap_bytes: int
    warn_headroom_pct: float
    min_headroom_pct: float
    scripts: list[ScriptProfile]
    graph: DependencyGraph
    errors: list[dict[str, object]]
    warnings: list[dict[str, object]]

    def summary(self) -> dict[str, object]:
        total_bytes = sum(s.budget.size_bytes for s in self.scripts)
        largest = max(self.scripts, key=lambda s: s.budget.size_bytes) if self.scripts else None
        over_budget = [s.path for s in self.scripts if s.budget.status == "over_budget"]
        tight_budget = [s.path for s in self.scripts if s.budget.status == "tight"]
        total_native_calls = sum(len(s.native_calls) for s in self.scripts)
        total_hot_native_calls = sum(len(s.hot_native_calls) for s in self.scripts)
        total_unknown_natives = sum(len(s.unknown_natives) for s in self.scripts)
        total_hot_allocs = sum(len(s.alloc_hotspots) for s in self.scripts)
        alloc_by_kind = {"buffer.create": 0, "string.format": 0, "table_alloc": 0}
        for s in self.scripts:
            for k, v in s.alloc_counts().items():
                alloc_by_kind[k] = alloc_by_kind.get(k, 0) + v
        avg_hygiene = (
            round(sum(s.hygiene.score for s in self.scripts) / len(self.scripts), 2)
            if self.scripts
            else 100.0
        )
        missing_unload = [
            s.path for s in self.scripts if s.hygiene.status == "missing_unload_handler"
        ]
        return {
            "scripts_scanned": len(self.scripts),
            "total_bytes": total_bytes,
            "largest_script": largest.path if largest else None,
            "largest_bytes": largest.budget.size_bytes if largest else 0,
            "largest_headroom_pct": largest.budget.headroom_pct if largest else 100.0,
            "over_budget_count": len(over_budget),
            "over_budget_scripts": over_budget,
            "tight_headroom_count": len(tight_budget),
            "tight_headroom_scripts": tight_budget,
            "total_native_calls": total_native_calls,
            "hot_native_calls": total_hot_native_calls,
            "unknown_natives": total_unknown_natives,
            "total_hot_allocs": total_hot_allocs,
            "hot_allocs_by_kind": alloc_by_kind,
            "require_cycles": len(self.graph.cycles),
            "missing_modules": len(self.graph.missing_modules),
            "max_require_depth": self.graph.max_depth,
            "avg_hygiene_score": avg_hygiene,
            "missing_unload_count": len(missing_unload),
            "missing_unload_scripts": missing_unload,
            "error_count": len(self.errors),
            "warning_count": len(self.warnings),
        }

    def to_dict(self) -> dict[str, object]:
        return {
            "schema": self.schema,
            "natives_build": self.natives_build,
            "natives_catalog_size": self.natives_count,
            "cap_bytes": self.cap_bytes,
            "warn_headroom_pct": self.warn_headroom_pct,
            "min_headroom_pct": self.min_headroom_pct,
            "summary": self.summary(),
            "graph": self.graph.to_dict(),
            "scripts": [s.to_dict() for s in self.scripts],
            "errors": self.errors,
            "warnings": self.warnings,
        }


# ---------------------------------------------------------------------------
# Catalog loading
# ---------------------------------------------------------------------------

def load_native_catalog(natives_path: pathlib.Path) -> NativeCatalog:
    """Load `profiles/natives.1.0.2.1.json` into fast name/hash lookup tables."""
    if not natives_path.is_file():
        return NativeCatalog(build="unknown", by_name={}, by_hash={})
    data = json.loads(natives_path.read_text(encoding="utf-8"))
    by_name: dict[str, dict[str, str]] = {}
    by_hash: dict[str, dict[str, str]] = {}
    for entry in data.get("natives", []):
        if not isinstance(entry, dict):
            continue
        name = entry.get("name")
        h = entry.get("hash")
        rva = entry.get("rva")
        if isinstance(name, str) and isinstance(h, str):
            rec = {"name": name, "hash": h, "rva": str(rva) if rva is not None else ""}
            by_name[name] = rec
            by_hash[h.upper()] = rec
    return NativeCatalog(
        build=str(data.get("build", "unknown")),
        by_name=by_name,
        by_hash=by_hash,
    )


# ---------------------------------------------------------------------------
# Luau Tokenizer (strips line/block comments; preserves strings & positions)
# ---------------------------------------------------------------------------

def _match_long_bracket(src: str, pos: int) -> Optional[int]:
    """If src[pos:] starts with `[=*[` return the number of `=` signs, else None."""
    n = len(src)
    if pos >= n or src[pos] != "[":
        return None
    i = pos + 1
    while i < n and src[i] == "=":
        i += 1
    if i < n and src[i] == "[":
        return i - (pos + 1)
    return None


def _consume_long_bracket(src: str, pos: int, eq_count: int, line: int, col: int) -> tuple[str, int, int, int]:
    """Consume `[=*[ ... ]=*]` starting at `pos`. Returns `(content, new_pos, new_line, new_col)`."""
    open_len = 2 + eq_count
    close_seq = "]" + ("=" * eq_count) + "]"
    start = pos + open_len
    col += open_len
    end = src.find(close_seq, start)
    if end == -1:
        content = src[start:]
        new_pos = len(src)
    else:
        content = src[start:end]
        new_pos = end + len(close_seq)
    for ch in src[start:new_pos]:
        if ch == "\n":
            line += 1
            col = 1
        else:
            col += 1
    return content, new_pos, line, col


def tokenize_luau(src: str) -> list[Token]:
    """Tokenize Luau source code, skipping comments and preserving line/col info."""
    tokens: list[Token] = []
    n = len(src)
    i = 0
    line = 1
    col = 1

    while i < n:
        ch = src[i]

        # Whitespace
        if ch in " \t\r\f\v":
            i += 1
            col += 1
            continue
        if ch == "\n":
            i += 1
            line += 1
            col = 1
            continue

        # Comments: `--[[...]]` or `--...`
        if ch == "-" and i + 1 < n and src[i + 1] == "-":
            eq = _match_long_bracket(src, i + 2)
            if eq is not None:
                _, i, line, col = _consume_long_bracket(src, i + 2, eq, line, col + 2)
            else:
                nl = src.find("\n", i + 2)
                if nl == -1:
                    break
                i = nl + 1
                line += 1
                col = 1
            continue

        # Long string literal `[=[ ... ]=]`
        if ch == "[":
            eq = _match_long_bracket(src, i)
            if eq is not None:
                tok_line, tok_col = line, col
                content, i, line, col = _consume_long_bracket(src, i, eq, line, col)
                tokens.append(Token("STRING", content, tok_line, tok_col))
                continue

        # Quoted strings (`"..."`, `'...'`, `` `...` ``)
        if ch in ('"', "'", "`"):
            quote = ch
            tok_line, tok_col = line, col
            i += 1
            col += 1
            buf: list[str] = []
            while i < n and src[i] != quote:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    nxt = src[i + 1]
                    if nxt == "\n":
                        line += 1
                        col = 1
                        i += 2
                        continue
                    escape_map = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'", "`": "`"}
                    buf.append(escape_map.get(nxt, nxt))
                    i += 2
                    col += 2
                    continue
                if c == "\n":
                    line += 1
                    col = 1
                else:
                    col += 1
                buf.append(c)
                i += 1
            if i < n and src[i] == quote:
                i += 1
                col += 1
            tokens.append(Token("STRING", "".join(buf), tok_line, tok_col))
            continue

        # Identifiers / keywords
        if ch.isalpha() or ch == "_":
            tok_line, tok_col = line, col
            start = i
            while i < n and (src[i].isalnum() or src[i] == "_"):
                i += 1
            val = src[start:i]
            col += i - start
            tokens.append(Token("IDENT", val, tok_line, tok_col))
            continue

        # Numbers (hex, binary, decimal, float with `_` separators)
        if ch.isdigit() or (ch == "." and i + 1 < n and src[i + 1].isdigit()):
            tok_line, tok_col = line, col
            start = i
            if ch == "0" and i + 1 < n and src[i + 1] in "xXbB":
                i += 2
                while i < n and (src[i] in "0123456789abcdefABCDEF_"):
                    i += 1
            else:
                while i < n and (src[i].isdigit() or src[i] == "_"):
                    i += 1
                if i < n and src[i] == "." and (i + 1 >= n or src[i + 1] != "."):
                    i += 1
                    while i < n and (src[i].isdigit() or src[i] == "_"):
                        i += 1
                if i < n and src[i] in "eE":
                    i += 1
                    if i < n and src[i] in "+-":
                        i += 1
                    while i < n and (src[i].isdigit() or src[i] == "_"):
                        i += 1
            val = src[start:i]
            col += i - start
            tokens.append(Token("NUMBER", val, tok_line, tok_col))
            continue

        # Multi-character operators
        tok_line, tok_col = line, col
        two = src[i : i + 2]
        three = src[i : i + 3]
        if three == "...":
            tokens.append(Token("OP", "...", tok_line, tok_col))
            i += 3
            col += 3
        elif two in ("::", "==", "~=", "<=", ">=", "..", "//", "->", "+=", "-=", "*=", "/=", "%=", "^="):
            tokens.append(Token("OP", two, tok_line, tok_col))
            i += 2
            col += 2
        else:
            tokens.append(Token("OP", ch, tok_line, tok_col))
            i += 1
            col += 1

    return tokens


# ---------------------------------------------------------------------------
# Static analysis helpers on token stream
# ---------------------------------------------------------------------------

def _collect_local_constants(tokens: Sequence[Token]) -> dict[str, str]:
    """Collect simple `local IDENT [: type] = <STRING|NUMBER|vise.native.resolve(...)>` bindings."""
    consts: dict[str, str] = {}
    n = len(tokens)
    i = 0
    while i < n:
        if tokens[i].kind == "IDENT" and tokens[i].value == "local":
            if i + 1 < n and tokens[i + 1].kind == "IDENT":
                var_name = tokens[i + 1].value
                j = i + 2
                # Skip optional Luau type annotation `: string` / `: number`
                if j < n and tokens[j].kind == "OP" and tokens[j].value == ":":
                    j += 1
                    while j < n and tokens[j].value not in ("=", "\n", ";", ","):
                        if tokens[j].value == "=":
                            break
                        j += 1
                if j < n and tokens[j].kind == "OP" and tokens[j].value == "=":
                    val_idx = j + 1
                    if val_idx < n:
                        tok = tokens[val_idx]
                        if tok.kind == "STRING":
                            consts[var_name] = tok.value
                        elif tok.kind == "NUMBER" and HEX64_RE.fullmatch(tok.value.replace("_", "")):
                            consts[var_name] = tok.value.replace("_", "")
                        elif (
                            val_idx + 7 < n
                            and tokens[val_idx].value == "vise"
                            and tokens[val_idx + 1].value == "."
                            and tokens[val_idx + 2].value == "native"
                            and tokens[val_idx + 3].value == "."
                            and tokens[val_idx + 4].value == "resolve"
                            and tokens[val_idx + 5].value == "("
                            and tokens[val_idx + 6].kind in ("STRING", "NUMBER")
                            and tokens[val_idx + 7].value == ")"
                        ):
                            arg = tokens[val_idx + 6]
                            # The underscores of a number are separators, those of a name belong to it.
                            consts[var_name] = arg.value if arg.kind == "STRING" else arg.value.replace("_", "")
        i += 1
    return consts


def _is_type_brace(tokens: Sequence[Token], idx: int) -> bool:
    """Heuristic: return True if `{` at `idx` is part of a Luau type annotation."""
    if idx <= 0:
        return False
    prev = tokens[idx - 1]
    # `type Foo = { ... }` or `export type Foo = { ... }`
    if prev.kind == "OP" and prev.value == "=":
        # Look back on the same line for `type` keyword
        line = tokens[idx].line
        k = idx - 2
        while k >= 0 and tokens[k].line == line:
            if tokens[k].kind == "IDENT" and tokens[k].value == "type":
                return True
            k -= 1
    # `: { ... }` or `-> { ... }` or `| { ... }` or `& { ... }`
    if prev.kind == "OP" and prev.value in (":", "->", "|", "&", "::"):
        return True
    return False


def _detect_callback_context(tokens: Sequence[Token], fn_idx: int) -> Optional[str]:
    """If `function` at `fn_idx` is a callback to `on_tick`/`on_frame`/`on_hud`/`on_menu`/`on_unload`,
    return that callback name, else None."""
    # Pattern 1: `vise.on_tick(function(...)` or `vise.ui.on_hud(function(...)`
    # Look immediately before `function` for `(` preceded by `on_tick` / `on_frame` / `on_hud` / `on_menu` / `on_unload`
    if fn_idx >= 2 and tokens[fn_idx - 1].value == "(":
        callee = tokens[fn_idx - 2]
        if callee.kind == "IDENT" and callee.value in (
            "on_tick", "on_frame", "on_hud", "on_menu", "on_unload"
        ):
            return callee.value
    # Pattern 2: `pcall(unload_register, function()` where `unload_register` is an unload hook
    if fn_idx >= 3 and tokens[fn_idx - 1].value == ",":
        prev_id = tokens[fn_idx - 2]
        if prev_id.kind == "IDENT" and "unload" in prev_id.value.lower():
            return "on_unload"
    # Pattern 3: `local function on_tick(...)` or `function M.on_tick(...)`
    if fn_idx + 1 < len(tokens) and tokens[fn_idx + 1].kind == "IDENT":
        name = tokens[fn_idx + 1].value
        if name in ("on_tick", "on_frame", "on_hud", "on_menu", "on_unload"):
            return name
        if (
            fn_idx + 3 < len(tokens)
            and tokens[fn_idx + 2].value in (".", ":")
            and tokens[fn_idx + 3].kind == "IDENT"
            and tokens[fn_idx + 3].value in ("on_tick", "on_frame", "on_hud", "on_menu", "on_unload")
        ):
            return tokens[fn_idx + 3].value
    return None


def _hot_contexts_from_stack(block_stack: Sequence[str]) -> list[str]:
    """Return ordered deduplicated active hot contexts from the current block stack."""
    active: list[str] = []
    for ctx in block_stack:
        if ctx in ALL_HOT_CONTEXTS and ctx not in active:
            active.append(ctx)
    return active


def _extract_native_arg_token(
    tokens: Sequence[Token], start_idx: int
) -> tuple[Optional[Token], bool]:
    """Return `(first_arg_token, is_simple_literal_or_ident)` starting at first arg position."""
    n = len(tokens)
    if start_idx >= n:
        return None, False
    tok = tokens[start_idx]
    # Check if followed by `.` or `[` or `:` or `(` (complex expression like `entry.hash`)
    if tok.kind == "IDENT" and start_idx + 1 < n and tokens[start_idx + 1].value in (".", "[", ":", "("):
        return tok, False
    return tok, True


def analyze_script(
    path: pathlib.Path,
    rel_path: str,
    catalog: NativeCatalog,
    *,
    cap_bytes: int = WATCHER_CAP_BYTES,
    warn_headroom_pct: float = DEFAULT_WARN_HEADROOM_PCT,
) -> ScriptProfile:
    """Run all single-file static profiling passes on a `.luau` script."""
    raw_bytes = path.read_bytes()
    size_bytes = len(raw_bytes)
    headroom_bytes = cap_bytes - size_bytes
    headroom_pct = round((headroom_bytes / cap_bytes) * 100.0, 2) if cap_bytes > 0 else 0.0
    utilization_pct = round((size_bytes / cap_bytes) * 100.0, 2) if cap_bytes > 0 else 0.0
    if size_bytes > cap_bytes:
        budget_status = "over_budget"
    elif headroom_pct < warn_headroom_pct:
        budget_status = "tight"
    else:
        budget_status = "ok"

    budget = BudgetMetrics(
        size_bytes=size_bytes,
        cap_bytes=cap_bytes,
        headroom_bytes=headroom_bytes,
        headroom_pct=headroom_pct,
        utilization_pct=utilization_pct,
        status=budget_status,
    )

    text = raw_bytes.decode("utf-8", errors="replace")
    tokens = tokenize_luau(text)
    local_consts = _collect_local_constants(tokens)

    native_calls: list[NativeCallRecord] = []
    alloc_hotspots: list[AllocationHotspot] = []
    requires: list[RequireRef] = []
    persistent_mutations: list[PersistentMutation] = []
    on_unload_lines: list[int] = []

    # Track aliases for prompt_helpers / list_menu_helpers if required under a custom local name
    prompt_aliases: set[str] = {"Prompt"}
    list_menu_aliases: set[str] = {"ListMenu"}

    # Block stack for accurate loop & callback context tracking
    # Entries: "if", "while", "for", "do", "repeat", "function", "on_tick", "on_frame", "on_hud", "on_menu", "on_unload"
    block_stack: list[str] = []
    # Pending `do` consumed by an open `while` / `for` header
    expecting_loop_do = 0

    n = len(tokens)
    i = 0
    while i < n:
        tok = tokens[i]
        hot_ctx = _hot_contexts_from_stack(block_stack)
        in_hot = bool(hot_ctx)

        # ---- Scope / block tracking ----
        if tok.kind == "IDENT":
            val = tok.value
            if val == "function":
                cb = _detect_callback_context(tokens, i)
                block_stack.append(cb if cb else "function")
            elif val in ("while", "for"):
                block_stack.append(val)
                expecting_loop_do += 1
            elif val == "do":
                if expecting_loop_do > 0:
                    expecting_loop_do -= 1
                else:
                    block_stack.append("do")
            elif val == "repeat":
                block_stack.append("repeat")
            elif val == "until":
                # Pop back to matching `repeat`
                for idx_s in range(len(block_stack) - 1, -1, -1):
                    if block_stack[idx_s] == "repeat":
                        del block_stack[idx_s:]
                        break
            elif val == "if":
                prev = tokens[i - 1] if i > 0 else None
                is_expr = prev is not None and prev.value in _IF_EXPR_PREV_VALUES
                if not is_expr:
                    block_stack.append("if")
            elif val == "end":
                if block_stack:
                    block_stack.pop()

        # ---- Pass 3 (per-file): `require(...)` extraction ----
        if (
            tok.kind == "IDENT"
            and tok.value == "require"
            and i + 1 < n
            and tokens[i + 1].value == "("
        ):
            # Avoid matching `foo.require(...)` or `foo:require(...)`
            if i == 0 or tokens[i - 1].value not in (".", ":"):
                arg_idx = i + 2
                if arg_idx < n and tokens[arg_idx].kind == "STRING":
                    mod_name = tokens[arg_idx].value
                    requires.append(RequireRef(line=tok.line, module_name=mod_name, resolved_path=None))
                    # Record local alias if `local Alias = require("prompt_helpers")`
                    if (
                        i >= 3
                        and tokens[i - 1].value == "="
                        and tokens[i - 2].kind == "IDENT"
                    ):
                        alias = tokens[i - 2].value
                        if mod_name == "prompt_helpers" or mod_name.endswith("/prompt_helpers"):
                            prompt_aliases.add(alias)
                        elif mod_name == "list_menu_helpers" or mod_name.endswith("/list_menu_helpers"):
                            list_menu_aliases.add(alias)
                elif arg_idx < n and tokens[arg_idx].value != ")":
                    requires.append(
                        RequireRef(
                            line=tok.line,
                            module_name=tokens[arg_idx].value,
                            resolved_path=None,
                            is_dynamic=True,
                        )
                    )

        # ---- Pass 4: `vise.on_unload` detection ----
        # Handles: `vise.on_unload(...)`, `(vise :: any).on_unload`, `vise["on_unload"]`
        if tok.kind == "IDENT" and tok.value == "on_unload":
            if i >= 2 and tokens[i - 1].value == ".":
                prev2 = tokens[i - 2]
                if prev2.value == "vise" or prev2.value == ")":
                    on_unload_lines.append(tok.line)
        elif (
            tok.kind == "STRING"
            and tok.value == "on_unload"
            and i >= 2
            and tokens[i - 1].value == "["
            and tokens[i - 2].value == "vise"
        ):
            on_unload_lines.append(tok.line)

        # ---- Pass 4: Persistent-state UI mutators (`Prompt.at`, `Prompt.on`, `ListMenu.open`) ----
        if (
            tok.kind == "IDENT"
            and (i == 0 or tokens[i - 1].value != "function")
            and i + 3 < n
            and tokens[i + 1].value in (".", ":")
            and tokens[i + 2].kind == "IDENT"
            and tokens[i + 3].value == "("
        ):
            obj_name = tok.value
            method_name = tokens[i + 2].value
            if obj_name in prompt_aliases and method_name in ("at", "on"):
                persistent_mutations.append(
                    PersistentMutation(
                        line=tok.line,
                        mutator=f"Prompt.{method_name}",
                        detail=f"{obj_name}.{method_name}(...)",
                    )
                )
            elif obj_name in list_menu_aliases and method_name == "open":
                persistent_mutations.append(
                    PersistentMutation(
                        line=tok.line,
                        mutator="ListMenu.open",
                        detail=f"{obj_name}.open(...)",
                    )
                )

        # ---- Pass 2: Native calls (`vise.native.call` / `vise.native.resolve`) ----
        if (
            tok.kind == "IDENT"
            and tok.value == "vise"
            and i + 4 < n
            and tokens[i + 1].value == "."
            and tokens[i + 2].value == "native"
            and tokens[i + 3].value == "."
            and tokens[i + 4].kind == "IDENT"
            and tokens[i + 4].value in ("call", "resolve")
        ):
            method = tokens[i + 4].value  # "call" | "resolve"
            arg_start: Optional[int] = None
            if i + 5 < n and tokens[i + 5].value == "(":
                # Direct: `vise.native.call(target, ...)`
                arg_start = i + 6
            elif i + 5 < n and tokens[i + 5].value == ",":
                # Indirect via pcall/xpcall: `pcall(vise.native.call, target, ...)`
                arg_start = i + 6

            if arg_start is not None:
                arg_tok, is_simple = _extract_native_arg_token(tokens, arg_start)
                raw_target = "<dynamic>"
                resolved_name: Optional[str] = None
                resolved_hash: Optional[str] = None
                rva: Optional[str] = None
                resolution = "dynamic"

                if arg_tok is not None and is_simple:
                    candidate: Optional[str] = None
                    if arg_tok.kind == "STRING":
                        candidate = arg_tok.value
                        raw_target = arg_tok.value
                    elif arg_tok.kind == "NUMBER":
                        cleaned = arg_tok.value.replace("_", "")
                        if HEX64_RE.fullmatch(cleaned):
                            candidate = cleaned
                            raw_target = cleaned
                    elif arg_tok.kind == "IDENT":
                        raw_target = arg_tok.value
                        if arg_tok.value in local_consts:
                            candidate = local_consts[arg_tok.value]

                    if candidate is not None:
                        src_kind, entry = catalog.resolve(candidate)
                        if entry is not None:
                            resolution = src_kind
                            resolved_name = entry["name"]
                            resolved_hash = entry["hash"]
                            rva = entry.get("rva") or None
                        else:
                            resolution = "unknown"
                elif arg_tok is not None:
                    raw_target = f"{arg_tok.value}..."

                native_calls.append(
                    NativeCallRecord(
                        line=tok.line,
                        col=tok.col,
                        kind=method,
                        raw_target=raw_target,
                        resolved_name=resolved_name,
                        resolved_hash=resolved_hash,
                        rva=rva,
                        resolution=resolution,
                        in_hot_context=in_hot,
                        hot_contexts=list(hot_ctx),
                    )
                )

                # Check if this native call mutates persistent state (Pass 4)
                mut_label: Optional[str] = None
                if resolved_name and resolved_name in PERSISTENT_STATE_NATIVES:
                    mut_label = PERSISTENT_STATE_NATIVES[resolved_name]
                elif resolved_hash and resolved_hash.upper() in PERSISTENT_STATE_NATIVE_HASHES:
                    mut_label = PERSISTENT_STATE_NATIVE_HASHES[resolved_hash.upper()]
                if mut_label is not None and method == "call":
                    persistent_mutations.append(
                        PersistentMutation(
                            line=tok.line,
                            mutator=mut_label,
                            detail=resolved_name or raw_target,
                        )
                    )

        # ---- Pass 2: Per-tick / hot-loop allocation pressure ----
        if in_hot:
            # `buffer.create(...)`
            if (
                tok.kind == "IDENT"
                and tok.value == "buffer"
                and i + 3 < n
                and tokens[i + 1].value == "."
                and tokens[i + 2].value == "create"
                and tokens[i + 3].value == "("
            ):
                alloc_hotspots.append(
                    AllocationHotspot(
                        line=tok.line,
                        col=tok.col,
                        kind="buffer.create",
                        hot_contexts=list(hot_ctx),
                    )
                )
            # `string.format(...)`
            elif (
                tok.kind == "IDENT"
                and tok.value == "string"
                and i + 3 < n
                and tokens[i + 1].value == "."
                and tokens[i + 2].value == "format"
                and tokens[i + 3].value == "("
            ):
                alloc_hotspots.append(
                    AllocationHotspot(
                        line=tok.line,
                        col=tok.col,
                        kind="string.format",
                        hot_contexts=list(hot_ctx),
                    )
                )
            # Table literal allocation `{ ... }` (excluding Luau type annotations)
            elif tok.kind == "OP" and tok.value == "{" and not _is_type_brace(tokens, i):
                alloc_hotspots.append(
                    AllocationHotspot(
                        line=tok.line,
                        col=tok.col,
                        kind="table_alloc",
                        hot_contexts=list(hot_ctx),
                    )
                )

        i += 1

    # ---- Pass 4: Compute Unload Hygiene Score ----
    distinct_mutators = sorted({m.mutator for m in persistent_mutations})
    has_on_unload = len(on_unload_lines) > 0
    if not distinct_mutators:
        hygiene_score = 100
        hygiene_status = "clean"
    elif has_on_unload:
        hygiene_score = 100
        hygiene_status = "clean"
    else:
        hygiene_score = max(0, 100 - 30 * len(distinct_mutators))
        hygiene_status = "missing_unload_handler"

    hygiene = UnloadHygiene(
        score=hygiene_score,
        status=hygiene_status,
        has_on_unload=has_on_unload,
        on_unload_lines=sorted(set(on_unload_lines)),
        persistent_mutations=persistent_mutations,
        distinct_mutators=distinct_mutators,
    )

    return ScriptProfile(
        path=rel_path,
        abs_path=str(path.resolve()),
        budget=budget,
        native_calls=native_calls,
        alloc_hotspots=alloc_hotspots,
        requires=requires,
        hygiene=hygiene,
    )


# ---------------------------------------------------------------------------
# Pass 3: Module Dependency Graph & Cycle Detector
# ---------------------------------------------------------------------------

def _resolve_module_file(
    module_name: str,
    caller_path: pathlib.Path,
    search_roots: Sequence[pathlib.Path],
) -> Optional[pathlib.Path]:
    """Resolve a Luau `require("...")` module name to a local `.luau` file."""
    clean = module_name.strip().replace("\\", "/")
    if not clean or ".." in clean.split("/"):
        return None
    rel_candidates = [clean] if clean.endswith(".luau") else [f"{clean}.luau"]

    candidate_dirs: list[pathlib.Path] = []
    # Prefer `<root>/lib/` (VISE's official sandboxed require layout)
    for root in search_roots:
        lib_dir = root / "lib"
        if lib_dir.is_dir():
            candidate_dirs.append(lib_dir)
    # Also check caller's sibling `lib/` and caller's own directory, then search roots directly
    caller_dir = caller_path.parent
    if (caller_dir / "lib").is_dir():
        candidate_dirs.append(caller_dir / "lib")
    candidate_dirs.append(caller_dir)
    for root in search_roots:
        candidate_dirs.append(root)

    seen_dirs: set[pathlib.Path] = set()
    for d in candidate_dirs:
        try:
            rd = d.resolve()
        except OSError:
            continue
        if rd in seen_dirs:
            continue
        seen_dirs.add(rd)
        for rel in rel_candidates:
            cand = rd / rel
            if cand.is_file():
                return cand
    return None


def _canonicalize_cycle(cycle: list[str]) -> tuple[str, ...]:
    """Rotate a cycle `[a, b, c, a]` so the lexicographically smallest node is first."""
    body = cycle[:-1]
    if not body:
        return tuple(cycle)
    min_idx = min(range(len(body)), key=lambda idx: body[idx])
    rotated = body[min_idx:] + body[:min_idx]
    return tuple(rotated + [rotated[0]])


def _find_cycles(nodes: Sequence[str], edges: dict[str, list[str]]) -> list[list[str]]:
    """Find all elementary cycles in the directed dependency graph."""
    found: set[tuple[str, ...]] = set()
    # DFS path-based cycle enumeration (small-to-medium module graphs)
    for start in nodes:
        stack: list[tuple[str, list[str]]] = [(start, [start])]
        visited_in_search: set[tuple[str, str]] = set()
        while stack:
            curr, path = stack.pop()
            for nxt in edges.get(curr, []):
                if nxt == start:
                    found.add(_canonicalize_cycle(path + [start]))
                elif nxt not in path and nxt > start:
                    edge_key = (curr, nxt)
                    if edge_key not in visited_in_search:
                        visited_in_search.add(edge_key)
                        stack.append((nxt, path + [nxt]))
    return [list(c) for c in sorted(found)]


def _compute_max_depth(nodes: Sequence[str], edges: dict[str, list[str]]) -> int:
    """Compute maximum acyclic require chain depth across the graph."""
    memo: dict[str, int] = {}

    def dfs(node: str, active: set[str]) -> int:
        if node in memo:
            return memo[node]
        if node in active:
            return 0
        active.add(node)
        best = 0
        for nxt in edges.get(node, []):
            best = max(best, 1 + dfs(nxt, active))
        active.remove(node)
        memo[node] = best
        return best

    return max((dfs(n, set()) for n in nodes), default=0)


def build_dependency_graph(
    scripts: list[ScriptProfile],
    base_dir: pathlib.Path,
    extra_lib_dirs: Sequence[pathlib.Path] = (),
) -> DependencyGraph:
    """Resolve `require(...)` references across scripts and build the directed graph."""
    abs_to_rel: dict[str, str] = {s.abs_path: s.path for s in scripts}
    search_roots: list[pathlib.Path] = list(extra_lib_dirs) + [base_dir]
    if DEFAULT_SCRIPTS_DIR.is_dir() and DEFAULT_SCRIPTS_DIR.resolve() not in {
        r.resolve() for r in search_roots if r.exists()
    }:
        search_roots.append(DEFAULT_SCRIPTS_DIR)

    nodes_set: set[str] = {s.path for s in scripts}
    edges: dict[str, list[str]] = {s.path: [] for s in scripts}
    reverse_edges: dict[str, list[str]] = {s.path: [] for s in scripts}
    missing_modules: list[dict[str, object]] = []

    for script in scripts:
        caller_path = pathlib.Path(script.abs_path)
        seen_targets: set[str] = set()
        for req in script.requires:
            if req.is_dynamic:
                continue
            resolved = _resolve_module_file(req.module_name, caller_path, search_roots)
            if resolved is None:
                missing_modules.append({
                    "caller": script.path,
                    "line": req.line,
                    "module": req.module_name,
                })
                continue
            res_abs = str(resolved.resolve())
            if res_abs in abs_to_rel:
                target_rel = abs_to_rel[res_abs]
            else:
                try:
                    target_rel = resolved.resolve().relative_to(base_dir.resolve()).as_posix()
                except ValueError:
                    target_rel = resolved.as_posix()
                nodes_set.add(target_rel)
                edges.setdefault(target_rel, [])
                reverse_edges.setdefault(target_rel, [])

            req.resolved_path = target_rel
            if target_rel not in seen_targets:
                seen_targets.add(target_rel)
                edges[script.path].append(target_rel)
                reverse_edges.setdefault(target_rel, []).append(script.path)

    nodes = sorted(nodes_set)
    for k in edges:
        edges[k].sort()
    for k in reverse_edges:
        reverse_edges[k].sort()

    cycles = _find_cycles(nodes, edges)
    max_depth = _compute_max_depth(nodes, edges)

    return DependencyGraph(
        nodes=nodes,
        edges=edges,
        reverse_edges=reverse_edges,
        cycles=cycles,
        missing_modules=missing_modules,
        max_depth=max_depth,
    )


# ---------------------------------------------------------------------------
# Discovery & top-level profiling entry point
# ---------------------------------------------------------------------------

def discover_luau_files(paths: Sequence[pathlib.Path]) -> list[pathlib.Path]:
    """Collect `.luau` files from files or directories in deterministic sorted order."""
    found: list[pathlib.Path] = []
    seen: set[pathlib.Path] = set()
    for p in paths:
        if p.is_file():
            if p.suffix == ".luau":
                rp = p.resolve()
                if rp not in seen:
                    seen.add(rp)
                    found.append(rp)
        elif p.is_dir():
            for child in sorted(p.rglob("*.luau")):
                if child.is_file():
                    rp = child.resolve()
                    if rp not in seen:
                        seen.add(rp)
                        found.append(rp)
    found.sort()
    return found


def _choose_base_dir(paths: Sequence[pathlib.Path]) -> pathlib.Path:
    if len(paths) == 1 and paths[0].is_dir():
        return paths[0].resolve()
    resolved = [p.resolve() if p.is_dir() else p.resolve().parent for p in paths]
    if not resolved:
        return REPO_ROOT
    common = resolved[0]
    for p in resolved[1:]:
        while common != common.parent and common not in p.parents and common != p:
            common = common.parent
    return common


def profile_paths(
    paths: Sequence[pathlib.Path],
    *,
    natives_path: pathlib.Path = DEFAULT_NATIVES_PATH,
    cap_bytes: int = WATCHER_CAP_BYTES,
    warn_headroom_pct: float = DEFAULT_WARN_HEADROOM_PCT,
    min_headroom_pct: float = 0.0,
    lib_dir: Optional[pathlib.Path] = None,
) -> ProfileReport:
    """Profile all `.luau` files under `paths` and return a complete `ProfileReport`."""
    catalog = load_native_catalog(natives_path)
    files = discover_luau_files(paths)
    base_dir = _choose_base_dir(paths)

    scripts: list[ScriptProfile] = []
    for f in files:
        try:
            rel = f.relative_to(base_dir).as_posix()
        except ValueError:
            rel = f.as_posix()
        scripts.append(
            analyze_script(
                f,
                rel,
                catalog,
                cap_bytes=cap_bytes,
                warn_headroom_pct=warn_headroom_pct,
            )
        )

    extra_libs = [lib_dir] if lib_dir is not None else []
    graph = build_dependency_graph(scripts, base_dir, extra_lib_dirs=extra_libs)

    errors: list[dict[str, object]] = []
    warnings: list[dict[str, object]] = []

    for s in scripts:
        # Budget checks
        if s.budget.status == "over_budget":
            errors.append({
                "check": "budget",
                "path": s.path,
                "message": (
                    f"{s.path} is {s.budget.size_bytes} B, exceeding the {s.budget.cap_bytes} B "
                    f"watcher cap by {-s.budget.headroom_bytes} B"
                ),
            })
        elif s.budget.headroom_pct < min_headroom_pct:
            errors.append({
                "check": "budget",
                "path": s.path,
                "message": (
                    f"{s.path} headroom {s.budget.headroom_pct:.2f}% is below required "
                    f"--min-headroom {min_headroom_pct:.2f}%"
                ),
            })
        elif s.budget.status == "tight":
            warnings.append({
                "check": "budget",
                "path": s.path,
                "message": (
                    f"{s.path} has tight watcher headroom: {s.budget.size_bytes}/{s.budget.cap_bytes} B "
                    f"({s.budget.headroom_pct:.2f}% / {s.budget.headroom_bytes} B remaining)"
                ),
            })

        # Unknown natives
        for unk in s.unknown_natives:
            errors.append({
                "check": "native",
                "path": s.path,
                "line": unk.line,
                "message": f"Unknown native `{unk.raw_target}` at {s.path}:{unk.line}",
            })

        # Hot-loop resolve calls (always a strong warning: hoist to load time)
        for hr in s.hot_resolves:
            warnings.append({
                "check": "hot-resolve",
                "path": s.path,
                "line": hr.line,
                "message": (
                    f"`vise.native.resolve({hr.raw_target})` called inside hot context "
                    f"({', '.join(hr.hot_contexts)}) at {s.path}:{hr.line}; hoist to load time"
                ),
            })

        # Hot-loop buffer.create pressure
        hot_bufs = [h for h in s.alloc_hotspots if h.kind == "buffer.create"]
        if hot_bufs:
            warnings.append({
                "check": "hot-alloc",
                "path": s.path,
                "line": hot_bufs[0].line,
                "message": (
                    f"{len(hot_bufs)} `buffer.create` call(s) inside hot loop/callback "
                    f"(first at {s.path}:{hot_bufs[0].line})"
                ),
            })

        # Unload hygiene
        if s.hygiene.status == "missing_unload_handler":
            warnings.append({
                "check": "unload-hygiene",
                "path": s.path,
                "message": (
                    f"{s.path} mutates persistent state ({', '.join(s.hygiene.distinct_mutators)}) "
                    f"without registering `vise.on_unload` (hygiene score: {s.hygiene.score}/100)"
                ),
            })

    # Graph errors
    for cycle in graph.cycles:
        errors.append({
            "check": "require-cycle",
            "path": cycle[0],
            "message": f"Circular require chain detected: {' -> '.join(cycle)}",
        })
    for missing in graph.missing_modules:
        errors.append({
            "check": "missing-module",
            "path": missing["caller"],
            "line": missing["line"],
            "message": (
                f"Missing local module `{missing['module']}` required by "
                f"{missing['caller']}:{missing['line']}"
            ),
        })
    if graph.max_depth > MAX_REQUIRE_DEPTH:
        errors.append({
            "check": "require-depth",
            "path": "<graph>",
            "message": (
                f"Require depth {graph.max_depth} exceeds VISE max_require_depth ({MAX_REQUIRE_DEPTH})"
            ),
        })

    return ProfileReport(
        schema="vise.luau_prof.v1",
        natives_build=catalog.build,
        natives_count=len(catalog.by_name),
        cap_bytes=cap_bytes,
        warn_headroom_pct=warn_headroom_pct,
        min_headroom_pct=min_headroom_pct,
        scripts=scripts,
        graph=graph,
        errors=errors,
        warnings=warnings,
    )


# ---------------------------------------------------------------------------
# Human-readable formatters
# ---------------------------------------------------------------------------

def format_budget_table(report: ProfileReport) -> str:
    lines: list[str] = []
    lines.append(
        f"=== Watcher Size & Headroom Budget (cap: {report.cap_bytes:,} B, "
        f"warn < {report.warn_headroom_pct:.1f}%) ==="
    )
    ordered = sorted(report.scripts, key=lambda s: s.budget.size_bytes, reverse=True)
    for s in ordered:
        b = s.budget
        tag = {"ok": "OK  ", "tight": "WARN", "over_budget": "OVER"}[b.status]
        lines.append(
            f"  [{tag}] {s.path:<42s} {b.size_bytes:6d} / {b.cap_bytes} B "
            f"({b.utilization_pct:5.1f}% used, {b.headroom_pct:5.1f}% / {b.headroom_bytes:+6d} B headroom)"
        )
    summary = report.summary()
    lines.append(
        f"Total: {summary['scripts_scanned']} scripts, {summary['total_bytes']:,} B, "
        f"{summary['over_budget_count']} over cap, {summary['tight_headroom_count']} tight headroom."
    )
    return "\n".join(lines)


def format_dependency_tree(graph: DependencyGraph) -> str:
    lines: list[str] = []
    lines.append("=== require(...) Module Dependency Graph ===")
    # Scripts that require at least one module
    callers = [n for n in graph.nodes if graph.edges.get(n)]
    missing_by_caller: dict[str, list[dict[str, object]]] = collections.defaultdict(list)
    for m in graph.missing_modules:
        missing_by_caller[str(m["caller"])].append(m)

    all_roots = sorted(set(callers) | set(missing_by_caller.keys()))
    if not all_roots:
        lines.append("  (no require() edges found)")
    else:
        def render_children(node: str, prefix: str, trail: set[str]) -> None:
            deps = graph.edges.get(node, [])
            misses = missing_by_caller.get(node, [])
            total = len(deps) + len(misses)
            idx = 0
            for dep in deps:
                idx += 1
                branch = "└── " if idx == total else "├── "
                ext = "    " if idx == total else "│   "
                if dep in trail:
                    lines.append(f"{prefix}{branch}{dep} [CYCLE]")
                else:
                    lines.append(f"{prefix}{branch}{dep}")
                    render_children(dep, prefix + ext, trail | {dep})
            for miss in misses:
                idx += 1
                branch = "└── " if idx == total else "├── "
                lines.append(f"{prefix}{branch}{miss['module']} [MISSING @ line {miss['line']}]")

        for root in all_roots:
            lines.append(f"  {root}")
            render_children(root, "  ", {root})

    # Reverse dependents summary (most reused libraries)
    libs = [(node, len(refs)) for node, refs in graph.reverse_edges.items() if refs]
    if libs:
        libs.sort(key=lambda x: (-x[1], x[0]))
        lines.append("\nShared libraries (fan-in):")
        for lib, count in libs:
            lines.append(f"  {lib:<42s} required by {count} script(s)")

    if graph.cycles:
        lines.append("\nCircular require chains:")
        for cyc in graph.cycles:
            lines.append(f"  [CYCLE] {' -> '.join(cyc)}")
    else:
        lines.append(f"\nCycles: none (max require depth: {graph.max_depth}/{MAX_REQUIRE_DEPTH})")

    if graph.missing_modules:
        lines.append("\nMissing local modules:")
        for m in graph.missing_modules:
            lines.append(f"  [MISSING] {m['caller']}:{m['line']} -> require(\"{m['module']}\")")

    return "\n".join(lines)


def format_full_report(report: ProfileReport) -> str:
    s = report.summary()
    parts: list[str] = []
    parts.append(
        f"VISE Luau Static Profiler (natives build {report.natives_build}, "
        f"{report.natives_count:,} catalog entries)"
    )
    parts.append(
        f"Scanned {s['scripts_scanned']} scripts | {s['total_bytes']:,} B total | "
        f"{s['total_native_calls']} native calls ({s['hot_native_calls']} hot, "
        f"{s['unknown_natives']} unknown) | {s['total_hot_allocs']} hot allocs | "
        f"avg unload hygiene {s['avg_hygiene_score']:.1f}/100"
    )
    parts.append("")
    parts.append(format_budget_table(report))

    parts.append("\n=== Native Call & Hot-Loop Allocation Hotspots ===")
    hot_scripts = sorted(
        report.scripts,
        key=lambda sc: (len(sc.hot_native_calls), len(sc.alloc_hotspots), len(sc.native_calls)),
        reverse=True,
    )
    for sc in hot_scripts:
        ac = sc.alloc_counts()
        if not sc.native_calls and not sc.alloc_hotspots:
            continue
        parts.append(
            f"  {sc.path:<42s} natives={len(sc.native_calls):3d} (hot={len(sc.hot_native_calls):2d}, "
            f"unk={len(sc.unknown_natives)}) | hot-allocs: "
            f"buf={ac['buffer.create']} fmt={ac['string.format']} tbl={ac['table_alloc']}"
        )

    parts.append("")
    parts.append(format_dependency_tree(report.graph))

    parts.append("\n=== Cleanup & Unload Hygiene ===")
    mutating = [sc for sc in report.scripts if sc.hygiene.distinct_mutators]
    if not mutating:
        parts.append("  No persistent-state mutators detected.")
    else:
        for sc in sorted(mutating, key=lambda x: (x.hygiene.score, x.path)):
            h = sc.hygiene
            tag = "OK  " if h.status == "clean" else "WARN"
            parts.append(
                f"  [{tag}] {sc.path:<42s} score={h.score:3d}/100 "
                f"on_unload={'yes' if h.has_on_unload else 'NO ':3s} "
                f"mutators={', '.join(h.distinct_mutators)}"
            )

    if report.errors:
        parts.append(f"\nErrors ({len(report.errors)}):")
        for err in report.errors:
            parts.append(f"  [ERROR] [{err['check']}] {err['message']}")
    if report.warnings:
        parts.append(f"\nWarnings ({len(report.warnings)}):")
        for warn in report.warnings:
            parts.append(f"  [WARN]  [{warn['check']}] {warn['message']}")

    return "\n".join(parts)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="vise-luau-prof.py",
        description="Static profiler, native-call hotspot analyzer & dependency graph tool for VISE Luau scripts.",
    )
    parser.add_argument(
        "paths",
        nargs="*",
        help="Luau files or directories to profile (default: scripts/).",
    )
    parser.add_argument(
        "--natives",
        type=pathlib.Path,
        default=DEFAULT_NATIVES_PATH,
        help="Path to profiles/natives.1.0.2.1.json.",
    )
    parser.add_argument(
        "--lib-dir",
        type=pathlib.Path,
        default=None,
        help="Optional extra directory for resolving require(...) modules.",
    )
    parser.add_argument(
        "--cap-bytes",
        type=int,
        default=WATCHER_CAP_BYTES,
        help=f"Watcher source byte cap (default: {WATCHER_CAP_BYTES}).",
    )
    parser.add_argument(
        "--warn-headroom",
        type=float,
        default=DEFAULT_WARN_HEADROOM_PCT,
        help=f"Headroom %% threshold below which a warning is emitted (default: {DEFAULT_WARN_HEADROOM_PCT}).",
    )
    parser.add_argument(
        "--min-headroom",
        type=float,
        default=0.0,
        help="Minimum required headroom %% (fails with exit code 1 if any script falls below).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON output.",
    )
    parser.add_argument(
        "--budget",
        action="store_true",
        help="Budget mode: show watcher size & headroom table and enforce budget exit codes.",
    )
    parser.add_argument(
        "--graph",
        action="store_true",
        help="Graph mode: show require(...) dependency tree, cycles, and missing modules.",
    )
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Treat warnings (tight headroom, hot resolves/buffers, missing vise.on_unload) as errors.",
    )
    return parser


def compute_exit_code(report: ProfileReport, *, budget_only: bool, graph_only: bool, strict: bool) -> int:
    if budget_only:
        budget_errors = [e for e in report.errors if e["check"] == "budget"]
        budget_warnings = [w for w in report.warnings if w["check"] == "budget"]
        if budget_errors or (strict and budget_warnings):
            return 1
        return 0
    if graph_only:
        graph_errors = [
            e for e in report.errors if e["check"] in ("require-cycle", "missing-module", "require-depth")
        ]
        return 1 if graph_errors else 0
    if report.errors:
        return 1
    if strict and report.warnings:
        return 1
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    target_paths = [pathlib.Path(p) for p in args.paths] if args.paths else [DEFAULT_SCRIPTS_DIR]
    for p in target_paths:
        if not p.exists():
            print(f"error: path does not exist: {p}", file=sys.stderr)
            return 2

    report = profile_paths(
        target_paths,
        natives_path=args.natives,
        cap_bytes=args.cap_bytes,
        warn_headroom_pct=args.warn_headroom,
        min_headroom_pct=args.min_headroom,
        lib_dir=args.lib_dir,
    )

    if args.json:
        if args.graph and not args.budget:
            payload: object = {
                "schema": report.schema,
                "graph": report.graph.to_dict(),
                "errors": [
                    e for e in report.errors
                    if e["check"] in ("require-cycle", "missing-module", "require-depth")
                ],
            }
        elif args.budget and not args.graph:
            payload = {
                "schema": report.schema,
                "cap_bytes": report.cap_bytes,
                "warn_headroom_pct": report.warn_headroom_pct,
                "min_headroom_pct": report.min_headroom_pct,
                "scripts": [
                    {"path": s.path, "budget": s.budget.to_dict()} for s in report.scripts
                ],
                "errors": [e for e in report.errors if e["check"] == "budget"],
                "warnings": [w for w in report.warnings if w["check"] == "budget"],
            }
        else:
            payload = report.to_dict()
        print(json.dumps(payload, indent=2))
    elif args.budget and not args.graph:
        print(format_budget_table(report))
    elif args.graph and not args.budget:
        print(format_dependency_tree(report.graph))
    else:
        print(format_full_report(report))

    return compute_exit_code(
        report,
        budget_only=args.budget and not args.graph,
        graph_only=args.graph and not args.budget,
        strict=args.strict,
    )


if __name__ == "__main__":
    sys.exit(main())
