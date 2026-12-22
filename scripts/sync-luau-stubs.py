#!/usr/bin/env python3
"""Audit and sync VISE Luau LSP stubs and VS Code snippets against the C++ runtime.

Zero external dependencies (Python 3.11+ stdlib only).

Checks performed in `--check` mode:
  1. Extracts all `vise.*` functions, subtables, global functions (`WAIT`),
     `vise.version()` / `vise.stats()` return fields, `vise.ui.window` options,
     and `vise.ui.push_color` target names from `plugins/luau/src/plugin.cpp`.
  2. Extracts friendly key names from `plugins/luau/src/input_keys.cpp` (when present)
     and verifies `ViseKeyCode` covers them.
  3. Verifies `sdk/luau/vise.d.luau` declares every runtime export with zero missing
     or stale/extra entries.
  4. Verifies every `"NAMESPACE::NAME"` in `sdk/luau/vise.d.luau` exists in
     `profiles/natives.1.0.2.1.json`, has no duplicates, and every `ViseNative_<NS>`
     type is wired into `ViseKnownNativeName`.
  5. Verifies `sdk/vscode/vise-luau.code-snippets` is valid JSON and all referenced
     `vise.*` runtime calls and `"NAMESPACE::NAME"` natives are valid.

Optional generator:
  `--write-namespace-ref <path>` emits a compact Luau namespace reference stub
  listing all verified namespaces and counts from `profiles/natives.1.0.2.1.json`
  without bloating `sdk/luau/vise.d.luau`.

Usage:
  python3 scripts/sync-luau-stubs.py --check
  python3 scripts/sync-luau-stubs.py --check --json
  python3 scripts/sync-luau-stubs.py --write-namespace-ref sdk/luau/vise_namespaces.d.luau
"""

from __future__ import annotations

import argparse
import collections
import dataclasses
import json
import pathlib
import re
import sys
from typing import Any


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_PLUGIN_CPP = REPO_ROOT / "plugins" / "luau" / "src" / "plugin.cpp"
DEFAULT_INPUT_KEYS_CPP = REPO_ROOT / "plugins" / "luau" / "src" / "input_keys.cpp"
DEFAULT_NATIVES_JSON = REPO_ROOT / "profiles" / "natives.1.0.2.1.json"
DEFAULT_VISE_D_LUAU = REPO_ROOT / "sdk" / "luau" / "vise.d.luau"
DEFAULT_SNIPPETS_JSON = REPO_ROOT / "sdk" / "vscode" / "vise-luau.code-snippets"
DEFAULT_VSCODE_DIR = REPO_ROOT / "sdk" / "vscode"
DEFAULT_CREATE_MOD_SH = REPO_ROOT / "scripts" / "create-vise-mod.sh"
DEFAULT_CREATE_MOD_PS1 = REPO_ROOT / "scripts" / "create-vise-mod.ps1"
DEFAULT_CORE_CONFIG_CPP = REPO_ROOT / "core" / "src" / "core_config.cpp"
DEFAULT_LUAU_CONFIG_HPP = REPO_ROOT / "plugins" / "luau" / "src" / "luau_config.hpp"

NATIVE_NAME_RE = re.compile(r'"([A-Z][A-Z0-9_]*::[A-Z0-9_]+)"')
CPP_NATIVE_REF_RE = re.compile(r"\bvise::natives::([A-Z][A-Z0-9_]*::[A-Z0-9_]+)\b")
# Globals plugin.cpp replaces with a stub that only raises an error naming the replacement;
# vise.d.luau leaves them out so luau-lsp flags any use.
REMOVED_GLOBALS = frozenset({"print"})
VISE_CALL_RE = re.compile(
    r"\bvise\.([a-z_][a-z0-9_]*)(?:\.([a-z_][a-z0-9_]*))?(?:\.([a-z_][a-z0-9_]*))?"
)
VISE_BUILTIN_NATIVE_NAMES: frozenset[str] = frozenset(
    {
        "VISE::_SHOW_HINT",
        "VISE::_SET_INTERACTION_PROMPT_TEXT",
        "VISE::_SET_TEXT_LABEL",
        "VISE::_CLEAR_TEXT_LABEL",
        "VISE::_GET_TEXT_LABEL",
        "VISE::_ADD_TEXT_MESSAGE",
        "VISE::_LOAD_OUTFIT_COLLECTION",
        "VISE::_REQUEST_MODEL_OUTFIT",
        "VISE::_GET_OUTFIT_COLLECTION_ITEM",
        "VISE::_CREATE_VEHICLE",
        "VISE::_CREATE_PED",
        "VISE::_CREATE_OBJECT",
        "VISE::_GIVE_ITEM_TO_PED",
        "VISE::_SHOW_OBJECTIVE",
        "VISE::_CLEAR_OBJECTIVE",
        "VISE::_START_GPS_ROUTE",
        "VISE::_START_GPS_ROUTE_TO_BLIP",
        "VISE::_SET_ENTITY_CAN_BREAK",
        "VISE::_ADD_CASH",
        "VISE::_GET_BANK_BALANCE",
        "VISE::_LX_BANK",
        "VISE::_BANK_CREDIT",
        "VISE::_BANK_ROOM",
        "VISE::_BANK_DEBIT",
        "VISE::_FLOW_RUN",
        "VISE::_IS_MISSION_ACTIVE",
        "VISE::_FLOW_STATUS",
        "VISE::_STORY_SAVE_WRITE_COUNT",
        "VISE::_FLOW_IS_RUNNING",
        "VISE::_FLOW_ACTIVE_COUNT",
        "VISE::_FLOW_ACTIVE_NODE",
        "VISE::_FLOW_REFRESH",
        "VISE::_FLOW_PASS_NODE",
        "VISE::_SHOW_SUBTITLE",
        "VISE::_CLEAR_SUBTITLE",
        "VISE::_WARDROBE_ITEM_COUNT",
        "VISE::_WARDROBE_GET_ITEM",
        "VISE::_WARDROBE_HAS_ITEM",
        "VISE::_WARDROBE_ADD_ITEM",
        "VISE::_ITEM_INFO_FIND",
        "VISE::_ITEM_INFO_COUNT",
        "VISE::_ITEM_INFO_HASH_AT",
        "VISE::_GAME_IMAGE_BASE",
        "VISE::_ITEM_INFO_ADD",
        "VISE::_WARDROBE_GRANT",
        "VISE::_WARDROBE_GRANT_V",
        "VISE::_ITEM_INFO_PRELOAD",
        "VISE::_WARDROBE_SLOT_OF",
        "VISE::_ITEM_SET_ADD_LIKE",
        "VISE::_ITEM_SET_ADD_SECTION",
        "VISE::_TEXT_SET",
        "VISE::_ITEM_SET_NAME",
        "VISE::_STORE_ITEM_ADD",
        "VISE::_ITEM_SET_ADD_TO_NODE",
        "VISE::_STORE_ITEM_INFO",
        "VISE::_STORE_OPEN_SECTION",
        "VISE::_STORE_KIT_LOADED",
        "VISE::_STORE_ITEM_SHOW",
        "VISE::_GAME_MEMORY",
        "VISE::_STORE_RACKS_WATCH",
        "VISE::_STORE_COUNTER_OPEN",
        "VISE::_PHONE_NOTIFY",
        "VISE::_SMS_SEND",
        "VISE::_SMS_SET_REPLIES",
        "VISE::_SMS_POLL_REPLY",
        "VISE::_SMS_CLEAR_THREAD",
        "VISE::_PHONE_INCOMING_CALL",
        "VISE::_PHONE_CALL_STATE",
        "VISE::_PHONE_END_CALL",
        "VISE::_SOCIAL_REGISTER_PROFILE",
        "VISE::_SOCIAL_ADD_POST",
        "VISE::_SOCIAL_ADD_COMMENT",
        "VISE::_SOCIAL_SET_LIKE",
        "VISE::_SOCIAL_POLL_EVENT",
        "VISE::_SOCIAL_CLEAR",
        "VISE::_SOCIAL_SNAPSHOT",
        "VISE::_SOCIAL_REMOVE",
        "VISE::_SOCIAL_SET_IMAGE",
        "VISE::_SOCIAL_SET_INTERACT",
    }
)


@dataclasses.dataclass
class PluginExports:
    globals_funcs: set[str] = dataclasses.field(default_factory=set)
    top_level_funcs: set[str] = dataclasses.field(default_factory=set)
    namespaces: dict[str, set[str]] = dataclasses.field(default_factory=dict)
    version_fields: set[str] = dataclasses.field(default_factory=set)
    stats_fields: set[str] = dataclasses.field(default_factory=set)
    ui_color_targets: set[str] = dataclasses.field(default_factory=set)
    ui_window_options: set[str] = dataclasses.field(default_factory=set)
    gameui_notice_kinds: set[str] = dataclasses.field(default_factory=set)

    def all_vise_paths(self) -> set[str]:
        paths = {f"vise.{fn}" for fn in self.top_level_funcs}
        for ns, funcs in self.namespaces.items():
            for fn in funcs:
                paths.add(f"vise.{ns}.{fn}")
        return paths


@dataclasses.dataclass
class LuauStubInfo:
    declared_globals: set[str] = dataclasses.field(default_factory=set)
    has_declare_vise: bool = False
    top_level_funcs: set[str] = dataclasses.field(default_factory=set)
    namespaces: dict[str, set[str]] = dataclasses.field(default_factory=dict)
    version_fields: set[str] = dataclasses.field(default_factory=set)
    stats_fields: set[str] = dataclasses.field(default_factory=set)
    ui_color_targets: set[str] = dataclasses.field(default_factory=set)
    ui_window_options: set[str] = dataclasses.field(default_factory=set)
    gameui_notice_kinds: set[str] = dataclasses.field(default_factory=set)
    key_codes: set[str] = dataclasses.field(default_factory=set)
    native_blocks: dict[str, list[str]] = dataclasses.field(default_factory=dict)
    known_native_union: set[str] = dataclasses.field(default_factory=set)

    def all_vise_paths(self) -> set[str]:
        paths = {f"vise.{fn}" for fn in self.top_level_funcs}
        for ns, funcs in self.namespaces.items():
            for fn in funcs:
                paths.add(f"vise.{ns}.{fn}")
        return paths


@dataclasses.dataclass
class AuditIssue:
    severity: str  # "error" | "warning"
    category: str
    message: str


@dataclasses.dataclass
class AuditReport:
    issues: list[AuditIssue] = dataclasses.field(default_factory=list)
    runtime_vise_count: int = 0
    stub_vise_count: int = 0
    stub_native_count: int = 0
    catalog_native_count: int = 0
    snippets_checked: int = 0

    @property
    def errors(self) -> list[AuditIssue]:
        return [i for i in self.issues if i.severity == "error"]

    @property
    def warnings(self) -> list[AuditIssue]:
        return [i for i in self.issues if i.severity == "warning"]

    def to_dict(self) -> dict[str, Any]:
        return {
            "ok": len(self.errors) == 0,
            "runtime_vise_count": self.runtime_vise_count,
            "stub_vise_count": self.stub_vise_count,
            "stub_native_count": self.stub_native_count,
            "catalog_native_count": self.catalog_native_count,
            "snippets_checked": self.snippets_checked,
            "error_count": len(self.errors),
            "warning_count": len(self.warnings),
            "issues": [dataclasses.asdict(i) for i in self.issues],
        }


def _extract_cpp_function_body(cpp_text: str, signature_pattern: str) -> str:
    """Extract the brace-balanced body of a C++ function matching signature_pattern."""
    m = re.search(signature_pattern, cpp_text)
    if not m:
        raise ValueError(f"Could not locate C++ function matching: {signature_pattern}")
    brace_start = cpp_text.find("{", m.end() - 1)
    if brace_start < 0:
        raise ValueError(f"Could not locate opening brace for: {signature_pattern}")
    depth = 0
    i = brace_start
    n = len(cpp_text)
    in_string = False
    in_char = False
    in_line_comment = False
    in_block_comment = False
    while i < n:
        ch = cpp_text[i]
        nxt = cpp_text[i + 1] if i + 1 < n else ""
        if in_line_comment:
            if ch == "\n":
                in_line_comment = False
        elif in_block_comment:
            if ch == "*" and nxt == "/":
                in_block_comment = False
                i += 1
        elif in_string:
            if ch == "\\":
                i += 1
            elif ch == '"':
                in_string = False
        elif in_char:
            if ch == "\\":
                i += 1
            elif ch == "'":
                in_char = False
        else:
            if ch == "/" and nxt == "/":
                in_line_comment = True
                i += 1
            elif ch == "/" and nxt == "*":
                in_block_comment = True
                i += 1
            elif ch == '"':
                in_string = True
            elif ch == "'":
                in_char = True
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return cpp_text[brace_start + 1 : i]
        i += 1
    raise ValueError(f"Unbalanced braces in C++ function matching: {signature_pattern}")


def extract_plugin_exports(cpp_text: str) -> PluginExports:
    """Parse plugins/luau/src/plugin.cpp and extract all Luau runtime exports."""
    exports = PluginExports()

    install_body = _extract_cpp_function_body(cpp_text, r"int\s+Script::install_api\s*\(")

    # Track nested lua_createtable blocks via a stack of pending subtable frames.
    # Depth 0 = outside `vise`; depth 1 = root `vise`; depth >= 2 = subtable (e.g. `vise.gameui`, `vise.gameui.phone`).
    # Each stack frame holds `(funcs, child_namespaces)` so arbitrarily nested subtables get prefixed cleanly.
    table_stack: list[tuple[set[str], dict[str, set[str]]]] = []
    last_pushed_cfunc: str | None = None
    last_pushed_subtable: tuple[set[str], dict[str, set[str]]] | None = None
    last_pushed_nil = False

    for raw_line in install_body.splitlines():
        line = raw_line.split("//", 1)[0].strip()
        if not line:
            continue

        if re.search(r"\blua_createtable\s*\(", line):
            table_stack.append((set(), {}))
            last_pushed_cfunc = None
            last_pushed_subtable = None
            last_pushed_nil = False
            continue

        if re.search(r"\blua_pushnil\s*\(", line):
            last_pushed_nil = True
            last_pushed_cfunc = None
            last_pushed_subtable = None
            continue

        m_cfunc = re.search(r'\blua_pushcfunction\s*\([^,]+,\s*[^,]+,\s*"([^"]+)"\s*\)', line)
        if m_cfunc:
            last_pushed_cfunc = m_cfunc.group(1)
            last_pushed_subtable = None
            last_pushed_nil = False
            continue

        m_global = re.search(r'\blua_setglobal\s*\([^,]+,\s*"([^"]+)"\s*\)', line)
        if m_global:
            gname = m_global.group(1)
            if not last_pushed_nil and gname != "vise" and gname not in REMOVED_GLOBALS:
                exports.globals_funcs.add(gname)
            elif gname == "vise" and table_stack:
                root_funcs, root_children = table_stack.pop()
                exports.top_level_funcs.update(root_funcs)
                for ns_path, funcs in root_children.items():
                    exports.namespaces[ns_path] = funcs
            last_pushed_subtable = None
            last_pushed_nil = False
            continue

        m_field = re.search(r'\blua_setfield\s*\([^,]+,\s*-2,\s*"([^"]+)"\s*\)', line)
        if m_field:
            fname = m_field.group(1)
            if table_stack:
                if last_pushed_subtable is not None:
                    sub_funcs, sub_children = last_pushed_subtable
                    parent_funcs, parent_children = table_stack[-1]
                    parent_children[fname] = sub_funcs
                    for child_path, child_funcs in sub_children.items():
                        parent_children[f"{fname}.{child_path}"] = child_funcs
                elif last_pushed_cfunc is not None:
                    table_stack[-1][0].add(fname)
                elif len(table_stack) >= 2:
                    # Fallback if lua_setreadonly was omitted before lua_setfield
                    sub_funcs, sub_children = table_stack.pop()
                    parent_funcs, parent_children = table_stack[-1]
                    parent_children[fname] = sub_funcs
                    for child_path, child_funcs in sub_children.items():
                        parent_children[f"{fname}.{child_path}"] = child_funcs
            last_pushed_cfunc = None
            last_pushed_subtable = None
            last_pushed_nil = False
            continue

        if re.search(r"\blua_setreadonly\s*\(", line):
            # Signals that the current top table is being finalized; if depth >= 2, pop it
            # so the next lua_setfield attaches it to its parent with prefix `fname`.
            last_pushed_cfunc = None
            if len(table_stack) >= 2:
                last_pushed_subtable = table_stack.pop()
            continue

    # Extract vise.version() return table fields
    version_body = _extract_cpp_function_body(cpp_text, r"int\s+Script::version\s*\(")
    for m in re.finditer(r'\blua_setfield\s*\([^,]+,\s*-2,\s*"([^"]+)"\s*\)', version_body):
        exports.version_fields.add(m.group(1))

    # Extract vise.stats() return table fields
    stats_body = _extract_cpp_function_body(cpp_text, r"int\s+Script::stats\s*\(")
    for m in re.finditer(r'\blua_setfield\s*\([^,]+,\s*-2,\s*"([^"]+)"\s*\)', stats_body):
        exports.stats_fields.add(m.group(1))

    # Extract parse_ui_color_target string names
    color_body = _extract_cpp_function_body(cpp_text, r"uint32_t\s+parse_ui_color_target\s*\(")
    for m in re.finditer(r'key\s*==\s*"([^"]+)"', color_body):
        exports.ui_color_targets.add(m.group(1))

    # Extract Script::ui_window option keys
    win_body = _extract_cpp_function_body(cpp_text, r"int\s+Script::ui_window\s*\(")
    for m in re.finditer(r'read_opt_table_(?:float|bool)\s*\([^,]+,\s*\d+,\s*"([^"]+)"', win_body):
        exports.ui_window_options.add(m.group(1))
    if "read_opt_bg_color" in win_body:
        exports.ui_window_options.add("bg")

    if re.search(r"bool\s+read_gameui_kind\s*\(", cpp_text):
        kind_body = _extract_cpp_function_body(cpp_text, r"bool\s+read_gameui_kind\s*\(")
        for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*VISE_GAMEUI_NOTICE_', kind_body):
            exports.gameui_notice_kinds.add(m.group(1))

    return exports


def extract_input_key_names(cpp_text: str) -> set[str]:
    """Extract all accepted key names & symbols from plugins/luau/src/input_keys.cpp."""
    keys: set[str] = set()
    for array_name in ("kNamedKeys", "kExtraPunctuation"):
        m = re.search(rf"{array_name}\s*\{{\{{(.*?)\}}\}};", cpp_text, re.DOTALL)
        if not m:
            continue
        for entry in re.finditer(r'\{\s*"([^"]+)"\s*,', m.group(1)):
            keys.add(entry.group(1))

    m_switch = re.search(r"switch\s*\(\s*ch\s*\)\s*\{(.*?)\}", cpp_text, re.DOTALL)
    if m_switch:
        for raw_char in re.findall(r"case\s+'((?:\\.|[^'])+)'\s*:", m_switch.group(1)):
            decoded = raw_char.encode("utf-8").decode("unicode_escape")
            if len(decoded) == 1:
                keys.add(decoded)

    if re.search(r"ch\s*>=\s*'A'\s*&&\s*ch\s*<=\s*'Z'", cpp_text):
        keys.update(chr(c) for c in range(ord("A"), ord("Z") + 1))
    if re.search(r"ch\s*>=\s*'0'\s*&&\s*ch\s*<=\s*'9'", cpp_text):
        keys.update(chr(c) for c in range(ord("0"), ord("9") + 1))
    if re.search(r"num\s*>=\s*1\s*&&\s*num\s*<=\s*24", cpp_text):
        keys.update(f"F{i}" for i in range(1, 25))

    return keys


def _extract_luau_brace_type(stub_text: str, type_name: str) -> str | None:
    """Extract the `{ ... }` body of a Luau `type <type_name> = { ... }` declaration."""
    m = re.search(rf"\btype\s+{re.escape(type_name)}\s*=\s*\{{", stub_text)
    if not m:
        return None
    start = m.end() - 1
    depth = 0
    for i in range(start, len(stub_text)):
        ch = stub_text[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return stub_text[start + 1 : i]
    return None


def _extract_luau_union_block(stub_text: str, type_name: str) -> str | None:
    """Extract lines of a Luau union `type <type_name> = ...` until the next blank line or type/declare."""
    m = re.search(rf"^type\s+{re.escape(type_name)}\s*=", stub_text, re.MULTILINE)
    if not m:
        return None
    rest = stub_text[m.end() :]
    lines: list[str] = []
    for line in rest.splitlines():
        stripped = line.strip()
        if not stripped and lines:
            break
        if stripped.startswith(("type ", "declare ")):
            break
        lines.append(line)
    return "\n".join(lines)


def _extract_table_fields(block: str) -> dict[str, str]:
    """Extract top-level `field_name: type_expr` entries from a Luau table type body."""
    fields: dict[str, str] = {}
    depth = 0
    for raw_line in block.splitlines():
        line = raw_line.split("--", 1)[0].strip()
        if not line:
            continue
        if depth == 0:
            m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.+)$", line)
            if m:
                fields[m.group(1)] = m.group(2).rstrip(",").strip()
        depth += line.count("(") + line.count("{") - line.count(")") - line.count("}")
        if depth < 0:
            depth = 0
    return fields


def extract_luau_stub(stub_text: str) -> LuauStubInfo:
    """Parse sdk/luau/vise.d.luau and extract all declared APIs, structs, and natives."""
    info = LuauStubInfo()

    for m in re.finditer(r"^declare\s+function\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(", stub_text, re.MULTILINE):
        info.declared_globals.add(m.group(1))
    info.has_declare_vise = bool(re.search(r"^declare\s+vise\s*:\s*ViseApi\b", stub_text, re.MULTILINE))

    def _walk_api_namespace(ns_prefix: str, type_name: str) -> None:
        sub_block = _extract_luau_brace_type(stub_text, type_name)
        funcs: set[str] = set()
        if sub_block is not None:
            for sub_name, sub_rhs in _extract_table_fields(sub_block).items():
                if sub_rhs.startswith("("):
                    funcs.add(sub_name)
                elif re.match(r"^Vise[A-Za-z0-9_]+Api$", sub_rhs):
                    _walk_api_namespace(f"{ns_prefix}.{sub_name}", sub_rhs)
        info.namespaces[ns_prefix] = funcs

    vise_api_block = _extract_luau_brace_type(stub_text, "ViseApi")
    if vise_api_block is not None:
        fields = _extract_table_fields(vise_api_block)
        for name, rhs in fields.items():
            if rhs.startswith("("):
                info.top_level_funcs.add(name)
            elif re.match(r"^Vise[A-Za-z0-9_]+Api$", rhs):
                _walk_api_namespace(name, rhs)

    ver_block = _extract_luau_brace_type(stub_text, "ViseVersionInfo")
    if ver_block is not None:
        info.version_fields = set(_extract_table_fields(ver_block).keys())

    stats_block = _extract_luau_brace_type(stub_text, "ViseRuntimeStats")
    if stats_block is not None:
        info.stats_fields = set(_extract_table_fields(stats_block).keys())

    win_block = _extract_luau_brace_type(stub_text, "ViseUiWindowOptions")
    if win_block is not None:
        info.ui_window_options = set(_extract_table_fields(win_block).keys())

    color_union = _extract_luau_union_block(stub_text, "ViseUiColorTarget")
    if color_union is not None:
        info.ui_color_targets = set(re.findall(r'"([^"]+)"', color_union))

    notice_kind_union = _extract_luau_union_block(stub_text, "ViseGameUiNoticeKind")
    if notice_kind_union is not None:
        info.gameui_notice_kinds = set(re.findall(r'"([^"]+)"', notice_kind_union))

    keycode_union = _extract_luau_union_block(stub_text, "ViseKeyCode")
    if keycode_union is not None:
        decoded_keys: set[str] = set()
        for raw_key in re.findall(r'"((?:[^"\\]|\\.)*)"', keycode_union):
            decoded_keys.add(raw_key.replace("\\\\", "\\").replace('\\"', '"').replace("\\'", "'"))
        info.key_codes = decoded_keys

    for m in re.finditer(r"^type\s+ViseNative_([A-Z0-9_]+)\s*=", stub_text, re.MULTILINE):
        ns = m.group(1)
        block = _extract_luau_union_block(stub_text, f"ViseNative_{ns}")
        if block is not None:
            info.native_blocks[ns] = NATIVE_NAME_RE.findall(block)

    known_union = _extract_luau_union_block(stub_text, "ViseKnownNativeName")
    if known_union is not None:
        info.known_native_union = set(re.findall(r"\bViseNative_([A-Z0-9_]+)\b", known_union))

    return info


def load_native_catalog(natives_json_path: pathlib.Path) -> tuple[set[str], dict[str, list[str]]]:
    """Load canonical native names and namespace grouping from profiles/natives.*.json."""
    data = json.loads(natives_json_path.read_text(encoding="utf-8"))
    all_names: set[str] = set()
    by_ns: dict[str, list[str]] = collections.defaultdict(list)
    for entry in data.get("natives", []):
        name = entry.get("name", "")
        if "::" in name:
            all_names.add(name)
            ns = name.split("::", 1)[0]
            by_ns[ns].append(name)
    for ns in by_ns:
        by_ns[ns].sort()
    return all_names, dict(by_ns)


def _extract_scaffolder_settings_json(script_text: str, marker: str) -> dict[str, Any] | None:
    """Extract the embedded .vscode/settings.json template from create-vise-mod.{sh,ps1}."""
    idx = script_text.find(marker)
    if idx < 0:
        return None
    brace_start = script_text.find("{", idx)
    if brace_start < 0:
        return None
    depth = 0
    for i in range(brace_start, len(script_text)):
        ch = script_text[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                raw = script_text[brace_start : i + 1]
                return json.loads(raw)
    return None


def _extract_ini_bounds(
    core_config_cpp: pathlib.Path | None,
    luau_config_hpp: pathlib.Path | None,
) -> dict[str, tuple[int, int]]:
    """Extract integer min/max bounds for vise.ini keys from C++ config headers/sources."""
    bounds: dict[str, tuple[int, int]] = {}
    if core_config_cpp is not None and core_config_cpp.is_file():
        core_text = core_config_cpp.read_text(encoding="utf-8")
        m_tick_min = re.search(r"min_tick_hz\s*=\s*(\d+)u?", core_text)
        m_tick_max = re.search(r"max_tick_hz\s*=\s*(\d+)u?", core_text)
        if m_tick_min and m_tick_max:
            bounds["tick_hz"] = (int(m_tick_min.group(1)), int(m_tick_max.group(1)))
        m_poll_min = re.search(r"min_poll_interval_ms\s*=\s*(\d+)u?", core_text)
        m_poll_max = re.search(r"max_poll_interval_ms\s*=\s*(\d+)u?", core_text)
        if m_poll_min and m_poll_max:
            bounds["poll_interval_ms"] = (int(m_poll_min.group(1)), int(m_poll_max.group(1)))

    if luau_config_hpp is not None and luau_config_hpp.is_file():
        luau_text = luau_config_hpp.read_text(encoding="utf-8")

        def _parse_expr(name: str) -> int | None:
            m = re.search(rf"\b{name}\s*=\s*([^;]+);", luau_text)
            if not m:
                return None
            expr = m.group(1).strip()
            total = 1
            for part in expr.split("*"):
                part = part.strip().rstrip("uUlL")
                if not part.isdigit():
                    return None
                total *= int(part)
            return total

        for key, lo_name, hi_name in (
            ("max_scripts", "min_max_scripts", "upper_max_scripts"),
            ("max_source_bytes", "min_max_source_bytes", "upper_max_source_bytes"),
            ("max_storage_bytes", "min_max_storage_bytes", "upper_max_storage_bytes"),
        ):
            lo = _parse_expr(lo_name)
            hi = _parse_expr(hi_name)
            if lo is not None and hi is not None:
                bounds[key] = (lo, hi)

    return bounds


def audit_luau_stubs(
    *,
    plugin_cpp: pathlib.Path,
    vise_d_luau: pathlib.Path,
    natives_json: pathlib.Path,
    input_keys_cpp: pathlib.Path | None = None,
    snippets_json: pathlib.Path | None = None,
    vscode_dir: pathlib.Path | None = None,
    create_mod_sh: pathlib.Path | None = None,
    create_mod_ps1: pathlib.Path | None = None,
    core_config_cpp: pathlib.Path | None = None,
    luau_config_hpp: pathlib.Path | None = None,
) -> AuditReport:
    """Run full cross-audit of C++ runtime exports, vise.d.luau, natives catalog, and snippets."""
    report = AuditReport()

    exports = extract_plugin_exports(plugin_cpp.read_text(encoding="utf-8"))
    stub_text = vise_d_luau.read_text(encoding="utf-8")
    stub = extract_luau_stub(stub_text)
    catalog_names, _ = load_native_catalog(natives_json)

    runtime_paths = exports.all_vise_paths()
    stub_paths = stub.all_vise_paths()
    report.runtime_vise_count = len(runtime_paths)
    report.stub_vise_count = len(stub_paths)
    report.catalog_native_count = len(catalog_names)

    # 1. Global declarations
    if not stub.has_declare_vise:
        report.issues.append(
            AuditIssue("error", "global", "Missing `declare vise: ViseApi` in vise.d.luau")
        )
    for g in sorted(exports.globals_funcs - stub.declared_globals):
        report.issues.append(
            AuditIssue("error", "global", f"Global function `{g}` exported in plugin.cpp is missing from vise.d.luau")
        )
    for g in sorted(stub.declared_globals - exports.globals_funcs):
        report.issues.append(
            AuditIssue("error", "global", f"Global function `{g}` declared in vise.d.luau is not exported by plugin.cpp")
        )

    # 2. All vise.* API paths
    for path in sorted(runtime_paths - stub_paths):
        report.issues.append(
            AuditIssue("error", "api_missing", f"Runtime export `{path}` is missing from vise.d.luau")
        )
    for path in sorted(stub_paths - runtime_paths):
        report.issues.append(
            AuditIssue("error", "api_extra", f"Stub declaration `{path}` in vise.d.luau does not exist in plugin.cpp")
        )

    # 3. Structured return/option types
    def _check_field_set(label: str, runtime_set: set[str], stub_set: set[str]) -> None:
        for f in sorted(runtime_set - stub_set):
            report.issues.append(
                AuditIssue("error", "type_drift", f"{label}: runtime field `{f}` is missing from vise.d.luau")
            )
        for f in sorted(stub_set - runtime_set):
            report.issues.append(
                AuditIssue("error", "type_drift", f"{label}: stub field `{f}` does not exist in plugin.cpp")
            )

    _check_field_set("ViseVersionInfo", exports.version_fields, stub.version_fields)
    _check_field_set("ViseRuntimeStats", exports.stats_fields, stub.stats_fields)
    _check_field_set("ViseUiColorTarget", exports.ui_color_targets, stub.ui_color_targets)
    _check_field_set("ViseUiWindowOptions", exports.ui_window_options, stub.ui_window_options)
    if exports.gameui_notice_kinds:
        _check_field_set("ViseGameUiNoticeKind", exports.gameui_notice_kinds, stub.gameui_notice_kinds)

    # 4. Input key names & symbols (optional when input_keys.cpp is supplied and exists)
    if input_keys_cpp is not None and input_keys_cpp.is_file():
        runtime_keys = extract_input_key_names(input_keys_cpp.read_text(encoding="utf-8"))
        missing_keys = sorted(runtime_keys - stub.key_codes)
        if missing_keys:
            report.issues.append(
                AuditIssue(
                    "error",
                    "key_codes",
                    f"ViseKeyCode is missing {len(missing_keys)} key(s) from input_keys.cpp: "
                    + ", ".join(repr(k) for k in missing_keys[:8])
                    + (" ..." if len(missing_keys) > 8 else ""),
                )
            )
        extra_keys = sorted(stub.key_codes - runtime_keys)
        if extra_keys:
            report.issues.append(
                AuditIssue(
                    "error",
                    "key_codes",
                    f"ViseKeyCode has {len(extra_keys)} stale/extra key(s) not in input_keys.cpp: "
                    + ", ".join(repr(k) for k in extra_keys[:8])
                    + (" ..." if len(extra_keys) > 8 else ""),
                )
            )

    # 5. Native autocomplete blocks vs profiles/natives.1.0.2.1.json
    for entry in json.loads(natives_json.read_text(encoding="utf-8")).get("natives", []):
        sig = entry.get("verified_x64_sig")
        name = entry.get("name")
        if sig and f'"{name}" -- [ABI] sig: {sig}\n' not in stub_text:
            report.issues.append(AuditIssue("error", "native_signature", f"Missing signature for {name}: {sig}"))
    total_stub_natives = 0
    for ns, names in sorted(stub.native_blocks.items()):
        total_stub_natives += len(names)
        if ns not in stub.known_native_union:
            report.issues.append(
                AuditIssue(
                    "error",
                    "native_union",
                    f"`ViseNative_{ns}` is defined in vise.d.luau but not included in `ViseKnownNativeName`",
                )
            )
        counts = collections.Counter(names)
        for dup, cnt in sorted(counts.items()):
            if cnt > 1:
                report.issues.append(
                    AuditIssue("error", "native_duplicate", f"Duplicate native `{dup}` ({cnt}x) in `ViseNative_{ns}`")
                )
        for name in names:
            if not name.startswith(f"{ns}::"):
                report.issues.append(
                    AuditIssue("error", "native_namespace", f"Native `{name}` placed in wrong block `ViseNative_{ns}`")
                )
            if name not in catalog_names:
                report.issues.append(
                    AuditIssue("error", "native_unknown", f"Native `{name}` in vise.d.luau is absent from {natives_json.name}")
                )

    for ns in sorted(stub.known_native_union - set(stub.native_blocks.keys())):
        report.issues.append(
            AuditIssue(
                "error",
                "native_union",
                f"`ViseKnownNativeName` references undefined type `ViseNative_{ns}`",
            )
        )

    report.stub_native_count = total_stub_natives

    # 6. VS Code snippets audit (optional when snippets_json is supplied and exists)
    if snippets_json is not None and snippets_json.is_file():
        try:
            snippets_data = json.loads(snippets_json.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            report.issues.append(
                AuditIssue("error", "snippets_json", f"Invalid JSON in {snippets_json.name}: {exc}")
            )
            snippets_data = {}

        if isinstance(snippets_data, dict):
            valid_ns = set(exports.namespaces.keys())
            valid_top = set(exports.top_level_funcs)
            for title, entry in snippets_data.items():
                report.snippets_checked += 1
                body_lines = entry.get("body", []) if isinstance(entry, dict) else []
                body = "\n".join(str(line) for line in body_lines)

                for nat in NATIVE_NAME_RE.findall(body):
                    if nat not in catalog_names and nat not in VISE_BUILTIN_NATIVE_NAMES:
                        report.issues.append(
                            AuditIssue(
                                "error",
                                "snippet_native",
                                f"Snippet `{title}` references unknown native `{nat}`",
                            )
                        )

                for m in VISE_CALL_RE.finditer(body):
                    first, second, third = m.group(1), m.group(2), m.group(3)
                    if third is not None:
                        ns = f"{first}.{second}"
                        if ns not in valid_ns:
                            report.issues.append(
                                AuditIssue(
                                    "error",
                                    "snippet_api",
                                    f"Snippet `{title}` references unknown namespace `vise.{ns}.{third}`",
                                )
                            )
                        elif third not in exports.namespaces[ns]:
                            report.issues.append(
                                AuditIssue(
                                    "error",
                                    "snippet_api",
                                    f"Snippet `{title}` references unknown API `vise.{ns}.{third}`",
                                )
                            )
                    elif second is not None:
                        nested_ns = f"{first}.{second}"
                        if first not in valid_ns:
                            report.issues.append(
                                AuditIssue(
                                    "error",
                                    "snippet_api",
                                    f"Snippet `{title}` references unknown namespace `vise.{first}.{second}`",
                                )
                            )
                        elif second not in exports.namespaces[first] and nested_ns not in valid_ns:
                            report.issues.append(
                                AuditIssue(
                                    "error",
                                    "snippet_api",
                                    f"Snippet `{title}` references unknown API `vise.{first}.{second}`",
                                )
                            )
                    else:
                        if first not in valid_top and first not in valid_ns:
                            report.issues.append(
                                AuditIssue(
                                    "error",
                                    "snippet_api",
                                    f"Snippet `{title}` references unknown API `vise.{first}`",
                                )
                            )

    # 7. VS Code Modder Kit & scaffolder parity (optional when vscode_dir is supplied)
    if vscode_dir is not None and vscode_dir.is_dir():
        settings_path = vscode_dir / "settings.recommended.json"
        recommended_settings: dict[str, Any] | None = None
        if settings_path.is_file():
            try:
                loaded_settings = json.loads(settings_path.read_text(encoding="utf-8"))
                if not isinstance(loaded_settings, dict):
                    report.issues.append(
                        AuditIssue("error", "vscode_settings", "settings.recommended.json must be a JSON object")
                    )
                else:
                    recommended_settings = loaded_settings
                    defs = loaded_settings.get("luau-lsp.types.definitionFiles")
                    if not isinstance(defs, list) or "sdk/luau/vise.d.luau" not in defs:
                        report.issues.append(
                            AuditIssue(
                                "error",
                                "vscode_settings",
                                "settings.recommended.json must reference 'sdk/luau/vise.d.luau' in luau-lsp.types.definitionFiles",
                            )
                        )
            except json.JSONDecodeError as exc:
                report.issues.append(
                    AuditIssue("error", "vscode_settings", f"Invalid JSON in settings.recommended.json: {exc}")
                )

        # Verify CLI scaffolder .vscode/settings.json templates match settings.recommended.json keys
        if recommended_settings is not None:
            expected_keys = set(recommended_settings.keys())
            for label, script_path, marker in (
                ("create-vise-mod.sh", create_mod_sh, '.vscode/settings.json"'),
                ("create-vise-mod.ps1", create_mod_ps1, "$vscodeSettingsContent = @"),
            ):
                if script_path is None or not script_path.is_file():
                    continue
                try:
                    tpl = _extract_scaffolder_settings_json(script_path.read_text(encoding="utf-8"), marker)
                except json.JSONDecodeError as exc:
                    report.issues.append(
                        AuditIssue("error", "scaffolder_vscode", f"{label}: invalid embedded settings.json: {exc}")
                    )
                    continue
                if tpl is None:
                    report.issues.append(
                        AuditIssue("error", "scaffolder_vscode", f"{label}: could not locate embedded .vscode/settings.json template")
                    )
                    continue
                tpl_keys = set(tpl.keys())
                missing_sk = sorted(expected_keys - tpl_keys)
                extra_sk = sorted(tpl_keys - expected_keys)
                if missing_sk:
                    report.issues.append(
                        AuditIssue(
                            "error",
                            "scaffolder_vscode",
                            f"{label} .vscode/settings.json is missing key(s) from settings.recommended.json: {', '.join(missing_sk)}",
                        )
                    )
                if extra_sk:
                    report.issues.append(
                        AuditIssue(
                            "error",
                            "scaffolder_vscode",
                            f"{label} .vscode/settings.json has extra key(s) absent from settings.recommended.json: {', '.join(extra_sk)}",
                        )
                    )

        # Validate sdk/vscode/tasks.json
        tasks_path = vscode_dir / "tasks.json"
        if tasks_path.is_file():
            try:
                tasks_doc = json.loads(tasks_path.read_text(encoding="utf-8"))
                if not isinstance(tasks_doc, dict) or tasks_doc.get("version") != "2.0.0":
                    report.issues.append(
                        AuditIssue("error", "vscode_tasks", "tasks.json must be a version 2.0.0 tasks object")
                    )
                else:
                    for task in tasks_doc.get("tasks", []):
                        if not isinstance(task, dict):
                            continue
                        cmd_str = " ".join(
                            str(x)
                            for x in (
                                task.get("command", ""),
                                (task.get("linux") or {}).get("command", "") if isinstance(task.get("linux"), dict) else "",
                            )
                        )
                        args_list = task.get("args", [])
                        if "vise-offline-demo" in cmd_str and isinstance(args_list, list):
                            if "--scripts-dir" in args_list:
                                report.issues.append(
                                    AuditIssue(
                                        "error",
                                        "vscode_tasks",
                                        "tasks.json passes unsupported '--scripts-dir' to vise-offline-demo (must use '--watch')",
                                    )
                                )
                            if "--watch" not in args_list:
                                report.issues.append(
                                    AuditIssue(
                                        "error",
                                        "vscode_tasks",
                                        "tasks.json vise-offline-demo task is missing '--watch' flag",
                                    )
                                )
            except json.JSONDecodeError as exc:
                report.issues.append(
                    AuditIssue("error", "vscode_tasks", f"Invalid JSON in tasks.json: {exc}")
                )

        # Validate sdk/vscode/vise.ini.schema.json against C++ config bounds
        schema_path = vscode_dir / "vise.ini.schema.json"
        if schema_path.is_file():
            try:
                schema_doc = json.loads(schema_path.read_text(encoding="utf-8"))
                vise_props = (
                    schema_doc.get("properties", {})
                    .get("vise", {})
                    .get("properties", {})
                    if isinstance(schema_doc, dict)
                    else {}
                )
                expected_bounds = _extract_ini_bounds(core_config_cpp, luau_config_hpp)
                for key, (lo, hi) in sorted(expected_bounds.items()):
                    prop = vise_props.get(key)
                    if not isinstance(prop, dict):
                        report.issues.append(
                            AuditIssue("error", "vscode_schema", f"vise.ini.schema.json missing key '{key}'")
                        )
                        continue
                    if prop.get("minimum") != lo or prop.get("maximum") != hi:
                        report.issues.append(
                            AuditIssue(
                                "error",
                                "vscode_schema",
                                f"vise.ini.schema.json bounds for '{key}' are [{prop.get('minimum')}, {prop.get('maximum')}], "
                                f"expected [{lo}, {hi}] from C++ config",
                            )
                        )
                if luau_config_hpp is not None and luau_config_hpp.is_file():
                    luau_props = (
                        schema_doc.get("properties", {})
                        .get("luau", {})
                        .get("properties", {})
                        if isinstance(schema_doc, dict)
                        else {}
                    )
                    if not isinstance(luau_props, dict) or not luau_props:
                        report.issues.append(
                            AuditIssue(
                                "error",
                                "vscode_schema",
                                "vise.ini.schema.json missing '[luau]' section properties",
                            )
                        )
                    else:
                        for lkey in ("max_scripts", "max_source_bytes", "max_storage_bytes"):
                            if lkey not in expected_bounds:
                                continue
                            lo, hi = expected_bounds[lkey]
                            lprop = luau_props.get(lkey)
                            if not isinstance(lprop, dict):
                                report.issues.append(
                                    AuditIssue(
                                        "error",
                                        "vscode_schema",
                                        f"vise.ini.schema.json [luau] missing key '{lkey}'",
                                    )
                                )
                                continue
                            if lprop.get("minimum") != lo or lprop.get("maximum") != hi:
                                report.issues.append(
                                    AuditIssue(
                                        "error",
                                        "vscode_schema",
                                        f"vise.ini.schema.json [luau] bounds for '{lkey}' are [{lprop.get('minimum')}, {lprop.get('maximum')}], "
                                        f"expected [{lo}, {hi}] from C++ config",
                                    )
                                )
            except json.JSONDecodeError as exc:
                report.issues.append(
                    AuditIssue("error", "vscode_schema", f"Invalid JSON in vise.ini.schema.json: {exc}")
                )

        # Validate sdk/vscode/vise-cpp.code-snippets JSON & native references
        cpp_snips_path = vscode_dir / "vise-cpp.code-snippets"
        if cpp_snips_path.is_file():
            try:
                cpp_snips = json.loads(cpp_snips_path.read_text(encoding="utf-8"))
                if isinstance(cpp_snips, dict):
                    for title, entry in cpp_snips.items():
                        body_lines = entry.get("body", []) if isinstance(entry, dict) else []
                        body = "\n".join(str(line) for line in body_lines)
                        # Strip VS Code tabstop wrappers like ${3:ENTITY::GET_ENTITY_SPEED}
                        cleaned = re.sub(r"\$\{\d+:([^}]+)\}", r"\1", body)
                        for nat in CPP_NATIVE_REF_RE.findall(cleaned):
                            if nat not in catalog_names:
                                report.issues.append(
                                    AuditIssue(
                                        "error",
                                        "cpp_snippet_native",
                                        f"C++ snippet `{title}` references unknown native `vise::natives::{nat}`",
                                    )
                                )
            except json.JSONDecodeError as exc:
                report.issues.append(
                    AuditIssue("error", "cpp_snippets_json", f"Invalid JSON in vise-cpp.code-snippets: {exc}")
                )

    return report


def generate_namespace_reference(natives_json_path: pathlib.Path) -> str:
    """Generate a compact Luau namespace reference stub from profiles/natives.*.json."""
    data = json.loads(natives_json_path.read_text(encoding="utf-8"))
    build = data.get("build", "unknown")
    all_names, by_ns = load_native_catalog(natives_json_path)

    lines = [
        "-- Auto-generated by scripts/sync-luau-stubs.py — do not edit manually.",
        f"-- Compact GTA VI {build} native namespace reference ({len(all_names)} natives across {len(by_ns)} namespaces).",
        "-- Use alongside sdk/luau/vise.d.luau when inspecting available native namespaces.",
        "",
        "export type ViseNativeNamespace =",
    ]
    for ns in sorted(by_ns.keys()):
        lines.append(f'    | "{ns}" -- {len(by_ns[ns])} natives')
    lines.append("")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Audit sdk/luau/vise.d.luau and VS Code snippets against plugin.cpp and natives JSON."
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Audit vise.d.luau and snippets; exit non-zero on any drift.",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON audit report.",
    )
    parser.add_argument(
        "--write-namespace-ref",
        type=pathlib.Path,
        default=None,
        help="Write a compact Luau namespace reference stub to the given path.",
    )
    parser.add_argument("--plugin-cpp", type=pathlib.Path, default=DEFAULT_PLUGIN_CPP)
    parser.add_argument("--input-keys-cpp", type=pathlib.Path, default=DEFAULT_INPUT_KEYS_CPP)
    parser.add_argument("--natives-json", type=pathlib.Path, default=DEFAULT_NATIVES_JSON)
    parser.add_argument("--vise-d-luau", type=pathlib.Path, default=DEFAULT_VISE_D_LUAU)
    parser.add_argument("--snippets-json", type=pathlib.Path, default=DEFAULT_SNIPPETS_JSON)
    parser.add_argument("--vscode-dir", type=pathlib.Path, default=DEFAULT_VSCODE_DIR)
    parser.add_argument("--create-mod-sh", type=pathlib.Path, default=DEFAULT_CREATE_MOD_SH)
    parser.add_argument("--create-mod-ps1", type=pathlib.Path, default=DEFAULT_CREATE_MOD_PS1)
    parser.add_argument("--core-config-cpp", type=pathlib.Path, default=DEFAULT_CORE_CONFIG_CPP)
    parser.add_argument("--luau-config-hpp", type=pathlib.Path, default=DEFAULT_LUAU_CONFIG_HPP)
    args = parser.parse_args(argv)

    if args.write_namespace_ref is not None:
        content = generate_namespace_reference(args.natives_json)
        args.write_namespace_ref.parent.mkdir(parents=True, exist_ok=True)
        args.write_namespace_ref.write_text(content, encoding="utf-8")
        if not args.check:
            print(f"Wrote namespace reference stub to {args.write_namespace_ref}")
            return 0

    report = audit_luau_stubs(
        plugin_cpp=args.plugin_cpp,
        vise_d_luau=args.vise_d_luau,
        natives_json=args.natives_json,
        input_keys_cpp=args.input_keys_cpp,
        snippets_json=args.snippets_json,
        vscode_dir=args.vscode_dir,
        create_mod_sh=args.create_mod_sh,
        create_mod_ps1=args.create_mod_ps1,
        core_config_cpp=args.core_config_cpp,
        luau_config_hpp=args.luau_config_hpp,
    )

    if args.json:
        print(json.dumps(report.to_dict(), indent=2))
    else:
        if report.errors:
            for issue in report.issues:
                print(f"[{issue.severity.upper()}] ({issue.category}) {issue.message}", file=sys.stderr)
            print(
                f"FAIL: {len(report.errors)} error(s), {len(report.warnings)} warning(s) "
                f"(runtime={report.runtime_vise_count}, stub={report.stub_vise_count}, "
                f"natives={report.stub_native_count}/{report.catalog_native_count})",
                file=sys.stderr,
            )
        else:
            print(
                f"OK: vise.d.luau & snippets verified "
                f"({report.runtime_vise_count} vise.* exports, "
                f"{report.stub_native_count}/{report.catalog_native_count} natives, "
                f"{report.snippets_checked} snippets) - 0 error(s), {len(report.warnings)} warning(s)"
            )

    return 1 if report.errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
