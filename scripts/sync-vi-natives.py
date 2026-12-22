#!/usr/bin/env python3
"""Sync VISE's GTA VI 1.0.2.1 native catalog with ragetools/vi-natives.

Cross-references every entry in ragetools/vi-natives (vi-natives.json) against
verified 1.0.2.1 handler RVAs (handlers.tsv) and generates:
  - profiles/natives.1.0.2.1.json  (vise.native_map.v1 runtime catalog)
  - sdk/include/vise_natives.hpp   (header-only C++20 namespace constants)
  - sdk/luau/vise.d.luau           (Luau LSP type definitions & autocomplete)
"""

from __future__ import annotations

import argparse
import collections
import csv
import json
import re
import sys
from dataclasses import dataclass
from pathlib import Path

BUILD_ID = "1.0.2.1"
SCHEMA_ID = "vise.native_map.v1"
MAX_NATIVE_MAP_JSON_BYTES = 16 * 1024 * 1024

# Binary-proven 1.0.2.1 name corrections where upstream ragetools/vi-natives
# had shifted names relative to the actual CVehicleModelInfo +0x1DC type checks.
# Applied as the primary name in both JSON and C++/Luau headers.
BINARY_VERIFIED_NAME_OVERRIDES: dict[int, tuple[str, str]] = {
    0x53852E42645E00E9: ("VEHICLE", "IS_THIS_MODEL_A_CAR"),       # impl 0x0213BDB0: [model+0x1DC] == 0 (CAR)
    0x6241EB3F464A92E9: ("VEHICLE", "IS_THIS_MODEL_A_HELI"),      # impl 0x0213BD70: [model+0x1DC] == 5 (HELI)
    0xB9874E62FB539C94: ("VEHICLE", "_IS_THIS_MODEL_A_JETSKI"),   # impl 0x0213BD20: [model+0x1DC] in 9..11 && ([+0x408]>>7)
}

# Existing VISE canonical names preserved in profiles/natives.1.0.2.1.json for
# backward compatibility with CTest suites and existing Luau scripts.
# sdk/include/vise_natives.hpp exposes BOTH the upstream ragetools name and the
# compatibility alias for every entry in this table.
COMPAT_JSON_NAME_OVERRIDES: dict[int, tuple[str, str]] = {
    0x3C0878C4D64CF2F8: ("MAP", "_GET_WAYPOINT_COORDS"),
    0xB97496400434A90C: ("WEAPON", "_SET_PED_INFINITE_AMMO_ALL"),
    0x494358BE0455E1F9: ("WEAPON", "_SET_PED_INFINITE_AMMO_CLIP"),
    0x88C97E5E37D82C5F: ("PLAYER", "SET_PLAYER_WANTED_LEVEL"),
}

# Names checked by hosts/test-host/native_registry_tests.cpp.
REQUIRED_CTEST_NAMES: tuple[str, ...] = (
    "PLAYER::PLAYER_PED_ID",
    "ENTITY::GET_ENTITY_COORDS",
    "CLOCK::GET_CLOCK_HOURS",
    "WEAPON::_SET_PED_INFINITE_AMMO_ALL",
    "MAP::_GET_WAYPOINT_COORDS",
    "VEHICLE::SET_VEHICLE_FORWARD_SPEED",
    "MISC::SET_TIME_SCALE",
)

# Primary gameplay/scripting namespaces included in Luau LSP string-literal
# autocomplete unions so VS Code / luau-lsp stays fast while covering key APIs.
LUAU_AUTOCOMPLETE_NAMESPACES: tuple[str, ...] = (
    "PLAYER",
    "ENTITY",
    "PED",
    "VEHICLE",
    "WEAPON",
    "CLOCK",
    "CAMERA",
    "MAP",
    "MISC",
    "STREAMING",
    "TASK",
    "HUD",
    "GRAPHICS",
    "AUDIO",
    "FIRE",
    "LAW",
    "OBJECT",
    "PAD",
)

# Confidence tags considered high-confidence for Luau LSP autocomplete unions.
HIGH_CONFIDENCE_EXACT: frozenset[str] = frozenset(
    {
        "corroborated",
        "verified-high",
        "verified-medium",
        "verified-descriptive",
        "inferred-high",
        "rage.tools hash-proven",
        "rage.tools hash-rdr3-community",
        "rage.tools exe-ghidra-consensus-3",
        "rage.tools exe-ghidra-consensus",
        "rage.tools exe-ghidra-adjudicated",
        "rage.tools exe-ghidra-official",
        "rage.tools exe-ghidra-medium-official",
        "rage.tools exe-ghidra",
        "rage.tools exe-behaviour",
        "rage.tools exe-behaviour+list",
        "rage.tools model-verified",
        "rage.tools context+layout",
        "rage.tools context+layout+scripthook-vi",
        "rage.tools context+layout+model",
        "rage.tools layout",
        "rage.tools layout+scripthook-vi",
        "rage.tools iter1-high",
        "rage.tools iter1-official",
        "rage.tools iter2-high",
        "rage.tools iter2-official",
        "rage.tools r1-high",
        "rage.tools r1-official",
        "rage.tools r2-official",
    }
)

# C++20 keywords and alternative tokens.
CPP_KEYWORDS: frozenset[str] = frozenset(
    {
        "alignas", "alignof", "and", "and_eq", "asm", "atomic_cancel",
        "atomic_commit", "atomic_noexcept", "auto", "bitand", "bitor", "bool",
        "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t",
        "class", "compl", "concept", "const", "consteval", "constexpr",
        "constinit", "const_cast", "continue", "co_await", "co_return",
        "co_yield", "decltype", "default", "delete", "do", "double",
        "dynamic_cast", "else", "enum", "explicit", "export", "extern",
        "false", "float", "for", "friend", "goto", "if", "inline", "int",
        "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
        "nullptr", "operator", "or", "or_eq", "private", "protected", "public",
        "reflexpr", "register", "reinterpret_cast", "requires", "return",
        "short", "signed", "sizeof", "static", "static_assert", "static_cast",
        "struct", "switch", "synchronized", "template", "this", "thread_local",
        "throw", "true", "try", "typedef", "typeid", "typename", "union",
        "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while",
        "xor", "xor_eq",
    }
)

# Well-known Win32 <Windows.h> preprocessor macros that must never be used raw
# as unqualified C++ identifiers in a public header.
WIN32_MACROS: frozenset[str] = frozenset(
    {
        "ABSOLUTE", "CALLBACK", "CDECL", "CONST", "CREATE_EVENT", "DELETE",
        "DIFFERENCE", "DOMAIN", "ERROR", "FALSE", "FAR", "FASTCALL", "IGNORE",
        "IN", "INFINITE", "INTERFACE", "MAX", "MEMORY", "MIN", "NEAR",
        "NO_ERROR", "NULL", "OPAQUE", "OPTIONAL", "OUT", "OVERFLOW", "PASCAL",
        "RELATIVE", "RGB", "SMALL", "STRICT", "TEXT", "TRANSPARENT", "TRUE",
        "UNDERFLOW", "VOID", "WAIT", "WINAPI",
        "CreateDialog", "CreateEvent", "CreateFile", "CreateFont", "CreateMutex",
        "CreateProcess", "CreateSemaphore", "CreateThread", "CreateWindow",
        "DeleteFile", "DrawText", "FindResource", "FormatMessage", "GetClassName",
        "GetCurrentTime", "GetMessage", "GetObject", "GetProp", "GetUserName",
        "LoadImage", "MessageBox", "PlaySound", "PostMessage", "SendMessage",
        "SetEvent", "SetPort", "SetProp", "Yield", "max", "min",
    }
)

IDENT_INVALID_RE = re.compile(r"[^A-Za-z0-9_]")


@dataclass(frozen=True)
class SyncedNative:
    hash_val: int
    rva_val: int
    upstream_ns: str
    upstream_name: str
    json_ns: str
    json_name: str
    confidence: str

    @property
    def hash_hex(self) -> str:
        return f"0x{self.hash_val:016X}"

    @property
    def rva_hex(self) -> str:
        return f"0x{self.rva_val:08X}"

    @property
    def json_full_name(self) -> str:
        return f"{self.json_ns}::{self.json_name}"

    @property
    def upstream_full_name(self) -> str:
        return f"{self.upstream_ns}::{self.upstream_name}"


def parse_hex_int(raw: str, bits: int, label: str) -> int:
    text = raw.strip()
    if not text.startswith(("0x", "0X")):
        raise ValueError(f"Expected 0x hex string for {label}, got {raw!r}")
    val = int(text, 16)
    if val <= 0 or val >= (1 << bits):
        raise ValueError(f"Out-of-range {bits}-bit value for {label}: {raw!r}")
    return val


def sanitize_cpp_identifier(name: str) -> str:
    cleaned = IDENT_INVALID_RE.sub("_", name)
    if not cleaned:
        cleaned = "_UNNAMED"
    if cleaned[0].isdigit():
        cleaned = f"_{cleaned}"
    if cleaned in CPP_KEYWORDS or cleaned.lower() in CPP_KEYWORDS or cleaned in WIN32_MACROS:
        cleaned = f"{cleaned}_"
    return cleaned


def load_handlers_tsv(path: Path) -> dict[int, int]:
    handlers: dict[int, int] = {}
    with path.open("r", encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle, delimiter="\t")
        if not reader.fieldnames or "hash" not in reader.fieldnames or "rva" not in reader.fieldnames:
            raise ValueError(f"{path} is missing required 'hash'/'rva' columns")
        for row in reader:
            h = parse_hex_int(row["hash"], 64, "handlers.tsv hash")
            rva = parse_hex_int(row["rva"], 32, "handlers.tsv rva")
            if h in handlers and handlers[h] != rva:
                raise ValueError(f"Conflicting RVA in handlers.tsv for 0x{h:016X}")
            handlers[h] = rva
    return handlers


def load_and_crossref(
    vi_natives_path: Path, handlers: dict[int, int]
) -> tuple[list[SyncedNative], dict[str, int]]:
    with vi_natives_path.open("r", encoding="utf-8") as handle:
        raw = json.load(handle)

    if not isinstance(raw, dict):
        raise ValueError("vi-natives.json root must be a namespace-keyed object")

    stats = {
        "upstream_namespaces": len(raw),
        "upstream_total": 0,
        "skipped_not_in_handlers": 0,
        "rva_mismatches": 0,
        "disambiguated_names": 0,
        "compat_overrides": 0,
    }

    # First pass: collect every entry that exists in handlers.tsv.
    candidates: list[tuple[int, int, str, str, str]] = []
    seen_hashes: set[int] = set()
    for ns, entries in sorted(raw.items()):
        if not isinstance(entries, dict):
            raise ValueError(f"Namespace {ns!r} must map hash -> object")
        for hash_str, info in sorted(entries.items()):
            stats["upstream_total"] += 1
            h = parse_hex_int(hash_str, 64, f"{ns} hash")
            if h in seen_hashes:
                raise ValueError(f"Duplicate hash 0x{h:016X} in vi-natives.json")
            seen_hashes.add(h)

            if h not in handlers:
                stats["skipped_not_in_handlers"] += 1
                continue

            rva = handlers[h]
            research = info.get("research") or {}
            if isinstance(research, dict) and research.get("rva"):
                research_rva = parse_hex_int(str(research["rva"]), 32, f"{ns} research.rva")
                if research_rva != rva:
                    stats["rva_mismatches"] += 1

            raw_name = str(info.get("name", "")).strip()
            if not raw_name:
                raw_name = f"_0x{h:016X}"
            if h in BINARY_VERIFIED_NAME_OVERRIDES:
                ns, raw_name = BINARY_VERIFIED_NAME_OVERRIDES[h]
            confidence = str(info.get("confidence", "")).strip()
            candidates.append((h, rva, ns, raw_name, confidence))

    # Disambiguate any duplicate upstream NS::NAME deterministically.
    upstream_counts = collections.Counter((ns, name) for _, _, ns, name, _ in candidates)
    used_upstream_names: set[tuple[str, str]] = set()
    used_json_names: set[tuple[str, str]] = set()

    synced: list[SyncedNative] = []
    for h, rva, ns, raw_name, confidence in candidates:
        up_name = raw_name
        if upstream_counts[(ns, raw_name)] > 1 or (ns, up_name) in used_upstream_names:
            suffix = f"_{h & 0xFFFF:04X}"
            up_name = f"{raw_name}{suffix}"
            if (ns, up_name) in used_upstream_names:
                up_name = f"{raw_name}_{h & 0xFFFFFFFF:08X}"
            stats["disambiguated_names"] += 1
        used_upstream_names.add((ns, up_name))

        if h in COMPAT_JSON_NAME_OVERRIDES:
            json_ns, json_name = COMPAT_JSON_NAME_OVERRIDES[h]
            stats["compat_overrides"] += 1
        else:
            json_ns, json_name = ns, up_name

        if (json_ns, json_name) in used_json_names:
            json_name = f"{json_name}_{h & 0xFFFF:04X}"
            stats["disambiguated_names"] += 1
        used_json_names.add((json_ns, json_name))

        synced.append(
            SyncedNative(
                hash_val=h,
                rva_val=rva,
                upstream_ns=ns,
                upstream_name=up_name,
                json_ns=json_ns,
                json_name=json_name,
                confidence=confidence,
            )
        )

    synced.sort(key=lambda item: (item.json_ns, item.json_name, item.hash_val))
    return synced, stats


# Verified 1.0.2.1 signatures that supplement the published ABI audit.
VERIFIED_SIGNATURES = {
    0xA062B76B21937A68: "h,i32->b",
    0xCB46515410D66217: "h,i32->f32",
    0x8C63A2329E25363C: "h,i32,f32,b,b->",
}


def build_native_map_json(entries: list[SyncedNative]) -> str:
    payload = {
        "schema": SCHEMA_ID,
        "build": BUILD_ID,
        "source": (
            "ragetools/vi-natives (rage.tools/#/gta6/natives) + "
            "reditec/SparkIV & reditec/openrage + "
            "VISE 1.0.2.1 handlers.tsv RVA verification"
        ),
        "notes": (
            "GTA VI Xbox Series 1.0.2.1 native hashes, canonical rage.tools names, "
            "and binary-verified handler RVAs generated by scripts/sync-vi-natives.py."
        ),
        "natives": [
            {
                "hash": e.hash_hex,
                "name": e.json_full_name,
                "rva": e.rva_hex,
                **({"verified_x64_sig": VERIFIED_SIGNATURES[e.hash_val]} if e.hash_val in VERIFIED_SIGNATURES else {}),
            }
            for e in entries
        ],
    }
    text = json.dumps(payload, indent=2, ensure_ascii=True) + "\n"
    encoded = text.encode("utf-8")
    if len(encoded) > MAX_NATIVE_MAP_JSON_BYTES:
        raise ValueError(
            f"Generated JSON ({len(encoded)} bytes) exceeds {MAX_NATIVE_MAP_JSON_BYTES} byte limit"
        )
    return text


def validate_catalog(entries: list[SyncedNative]) -> None:
    seen_hashes: set[int] = set()
    seen_names: set[str] = set()
    for e in entries:
        if e.hash_val == 0 or e.rva_val == 0:
            raise ValueError(f"Zero hash or RVA in entry {e}")
        if e.hash_val in seen_hashes:
            raise ValueError(f"Duplicate hash {e.hash_hex}")
        if e.json_full_name in seen_names:
            raise ValueError(f"Duplicate JSON name {e.json_full_name}")
        seen_hashes.add(e.hash_val)
        seen_names.add(e.json_full_name)

    missing = [name for name in REQUIRED_CTEST_NAMES if name not in seen_names]
    if missing:
        raise ValueError(f"Missing required CTest native names: {missing}")


def build_cpp_header(entries: list[SyncedNative]) -> tuple[str, int, int]:
    by_ns: dict[str, list[tuple[str, int, str | None]]] = collections.defaultdict(list)
    used_in_ns: dict[str, set[str]] = collections.defaultdict(set)

    for e in entries:
        ns_ident = sanitize_cpp_identifier(e.upstream_ns)
        name_ident = sanitize_cpp_identifier(e.upstream_name)
        if name_ident in used_in_ns[ns_ident]:
            name_ident = f"{name_ident}_{e.hash_val & 0xFFFF:04X}"
        used_in_ns[ns_ident].add(name_ident)
        by_ns[ns_ident].append((name_ident, e.hash_val, None))

    compat_alias_count = 0
    for e in entries:
        if e.hash_val not in COMPAT_JSON_NAME_OVERRIDES:
            continue
        c_ns, c_name = COMPAT_JSON_NAME_OVERRIDES[e.hash_val]
        ns_ident = sanitize_cpp_identifier(c_ns)
        alias_ident = sanitize_cpp_identifier(c_name)
        if alias_ident in used_in_ns[ns_ident]:
            continue
        used_in_ns[ns_ident].add(alias_ident)
        by_ns[ns_ident].append(
            (alias_ident, e.hash_val, f"VISE compatibility alias for {e.upstream_full_name}")
        )
        compat_alias_count += 1

    sorted_namespaces = sorted(by_ns.keys())
    lines: list[str] = [
        "#pragma once",
        "",
        "// Auto-generated by scripts/sync-vi-natives.py — do not edit manually.",
        f"// Target build : GTA VI {BUILD_ID}",
        f"// Catalog size : {len(entries)} binary-verified natives across {len(sorted_namespaces)} namespaces",
        "// Upstream     : ragetools/vi-natives (https://rage.tools/#/gta6/natives)",
        "//                & reditec (SparkIV / OpenRage) with 1.0.2.1 handler RVA verification",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace vise::natives {",
        "",
        f'inline constexpr const char* kBuild = "{BUILD_ID}";',
        f"inline constexpr std::size_t kNativeCount = {len(entries)}u;",
        f"inline constexpr std::size_t kNamespaceCount = {len(sorted_namespaces)}u;",
        "",
    ]

    for ns in sorted_namespaces:
        lines.append(f"namespace {ns} {{")
        ns_entries = sorted(by_ns[ns], key=lambda item: (item[0], item[1]))
        for ident, hash_val, comment in ns_entries:
            if comment:
                lines.append(
                    f"inline constexpr std::uint64_t {ident} = 0x{hash_val:016X}ULL; // {comment}"
                )
            else:
                lines.append(f"inline constexpr std::uint64_t {ident} = 0x{hash_val:016X}ULL;")
        lines.append(f"}} // namespace {ns}")
        lines.append("")

    lines.append("} // namespace vise::natives")
    lines.append("")
    return "\n".join(lines), len(sorted_namespaces), compat_alias_count


def is_high_confidence(entry: SyncedNative) -> bool:
    return (
        entry.confidence in HIGH_CONFIDENCE_EXACT
        or entry.hash_val in COMPAT_JSON_NAME_OVERRIDES
        or entry.json_full_name in REQUIRED_CTEST_NAMES
    )


SEVERITY_BADGE: dict[str, str] = {
    "critical_crash_hazard": "CRITICAL",
    "high_abi_mismatch": "HIGH",
    "medium_behavior_stub": "MEDIUM",
    "info_any_upgrade": "ABI",
}


def load_abi_patches(patches_json: Path | None) -> dict[int, dict[str, object]]:
    """Load binary-verified ABI signatures and hazard annotations keyed by native hash."""
    if patches_json is None or not patches_json.is_file():
        return {}
    doc = json.loads(patches_json.read_text(encoding="utf-8"))
    by_hash: dict[int, dict[str, object]] = {}
    for patch in doc.get("patches", []):
        raw_hash = patch.get("hash")
        if not isinstance(raw_hash, str):
            continue
        try:
            h_val = int(raw_hash, 16)
        except ValueError:
            continue
        by_hash[h_val] = patch
    return by_hash


def _format_luau_patch_comment(patch: dict[str, object]) -> str:
    sev = str(patch.get("severity", ""))
    badge = SEVERITY_BADGE.get(sev, "ABI")
    sig = str(patch.get("verified_x64_sig", "")).replace('"', "'").strip()
    cats = patch.get("categories", [])
    cat_str = ""
    if isinstance(cats, list) and cats:
        cat_str = ", ".join(str(c).replace('"', "'") for c in cats[:2])
    parts: list[str] = [f"[{badge}]"]
    if sig:
        parts.append(f"sig: {sig}")
    if cat_str and sev in ("critical_crash_hazard", "high_abi_mismatch", "medium_behavior_stub"):
        parts.append(f"({cat_str})")
    return " -- " + " ".join(parts)


def build_luau_definitions(
    entries: list[SyncedNative],
    patches_by_hash: dict[int, dict[str, object]] | None = None,
) -> tuple[str, int]:
    ns_groups: dict[str, list[tuple[str, int]]] = collections.defaultdict(list)
    patches = dict(patches_by_hash or {})
    for key, signature in VERIFIED_SIGNATURES.items():
        patches[key] = {**patches.get(key, {}), "verified_x64_sig": signature}

    for e in entries:
        ns_groups[e.json_ns].append((e.json_full_name, e.hash_val))

    total_autocomplete = 0
    total_annotated = 0
    all_namespaces = sorted(ns_groups.keys())
    lines: list[str] = [
        "-- Auto-generated by scripts/sync-vi-natives.py — do not edit manually.",
        "-- VISE Luau Language Server (luau-lsp) global type definitions.",
        f"-- Target build: GTA VI {BUILD_ID} ({len(entries)} binary-verified natives across {len(all_namespaces)} namespaces).",
        "-- Includes binary-verified ABI signatures and hazard annotations from docs/ragetools-pr-patches.json.",
        "--",
        '-- VS Code setup (.vscode/settings.json):',
        '--   "luau-lsp.types.definitionFiles": ["sdk/luau/vise.d.luau"]',
        "",
        "-- Opaque 16-byte binary native entity/ped/vehicle/object handle returned by",
        "-- 'h' / 'handle' native signatures.",
        "type ViseHandle = string",
        "",
        "-- Common VISE ABI 1.1 native marshaling signatures ('<args>-><rets>').",
        "-- Slot tokens: i32, u32, b/bool, f32, i64, u64, h/handle, v3/vec3,",
        "-- str/string (text: a Luau string as an argument; a string, or nil, as a return);",
        "-- arguments only: buf/buffer (a non-empty Luau buffer, passed as the address of its bytes),",
        "-- sbuf (the same, for a script struct: the address is 8 bytes past a 16-byte boundary).",
        "type ViseNativeSignature =",
        '    | "->"',
        '    | "->b"',
        '    | "->i32"',
        '    | "->u32"',
        '    | "->f32"',
        '    | "->u64"',
        '    | "->h"',
        '    | "->v3"',
        '    | "b->"',
        '    | "i32->"',
        '    | "f32->"',
        '    | "h->"',
        '    | "h->b"',
        '    | "h->i32"',
        '    | "h->f32"',
        '    | "h->v3"',
        '    | "h,b->"',
        '    | "h,b->h"',
        '    | "h,b->v3"',
        '    | "h,i32->"',
        '    | "h,f32->"',
        '    | "h,f32,b->"',
        '    | "h,v3,b,b,b,f32->"',
        '    | "i32->h"',
        '    | "i32->v3"',
        '    | "i32,i32,i32,b->"',
        '    | "u64->"',
        '    | "u64->b"',
        '    | "v3->"',
        '    | "buf->"',
        '    | "buf->i32"',
        '    | "h,buf->b"',
        '    | "h,buf,i32->b"',
        '    | "str->"',
        '    | "->str"',
        '    | "i32->b"',
        '    | "u32->b"',
        '    | "u32,str->b"',
        '    | "u64,v3,f32->i32"',
        '    | "buf,i32->u32"',
        "    | string",
        "",
    ]

    ns_type_names: list[str] = []
    for ns in all_namespaces:
        items = sorted(ns_groups[ns], key=lambda pair: pair[0])
        if not items:
            continue
        total_autocomplete += len(items)
        type_name = f"ViseNative_{ns}"
        ns_type_names.append(type_name)
        lines.append(f"-- Verified {ns} natives ({len(items)} entries)")
        lines.append(f"type {type_name} =")
        for full_name, h_val in items:
            patch = patches.get(h_val)
            if patch is not None:
                total_annotated += 1
                lines.append(f'    | "{full_name}"{_format_luau_patch_comment(patch)}')
            else:
                lines.append(f'    | "{full_name}"')
        lines.append("")

    lines.append(
        f"-- Full-catalog union of all {total_autocomplete} verified GTA VI {BUILD_ID} natives "
        f"({len(ns_type_names)} namespaces, {total_annotated} ABI-annotated)."
    )
    lines.append("type ViseKnownNativeName =")
    for tn in ns_type_names:
        lines.append(f"    | {tn}")
    lines.append("")

    lines.extend(
        [
            "-- VISE host-provided built-in natives (hud_hint, interaction_text, text_labels,",
            "-- text_messages, outfit_collections, model_outfits, outfit_items, vehicle_create,",
            "-- ped_create, objective_text, phone_comms).",
            "type ViseBuiltinNativeName =",
            *(f'    | "{name}"' for name in VISE_BUILTIN_NATIVE_NAMES),
            "",
            "-- Any canonical 'NAMESPACE::NAME' in profiles/natives.1.0.2.1.json,",
            "-- VISE built-in native ('VISE::...'), or 64-bit hex hash literal ('0x...').",
            "type ViseNativeTarget = ViseKnownNativeName | ViseBuiltinNativeName | string",
            "",
            "-- RGBA color table accepted by vise.ui.window({ bg = ... }).",
            "-- Accepts either array form { r, g, b, a? } or keyed form { r = ..., g = ..., b = ..., a = ... }.",
            "type ViseUiColor =",
            "    { r: number, g: number, b: number, a: number? }",
            "    | { number }",
            "",
            "-- Named or numeric (0..5) UI style color target for vise.ui.push_color.",
            "type ViseUiColorTarget =",
            '    | "window_bg"',
            '    | "text"',
            '    | "button"',
            '    | "button_hover"',
            '    | "border"',
            '    | "title_bg"',
            "    | number",
            "",
            "-- Optional window geometry, behavior flags, and background color.",
            "type ViseUiWindowOptions = {",
            "    x: number?,",
            "    y: number?,",
            "    w: number?,",
            "    h: number?,",
            "    no_title: boolean?,",
            "    no_resize: boolean?,",
            "    no_move: boolean?,",
            "    no_bg: boolean?,",
            "    auto_resize: boolean?,",
            "    bg: ViseUiColor?,",
            "}",
            "",
            "type ViseNativeApi = {",
            "    -- Returns true when the host exposes the ABI 1.1 native invocation bridge.",
            "    available: () -> boolean,",
            '    -- Resolves a canonical native name to an uppercase "0x%016llX" hex string or nil.',
            "    resolve: (name: ViseNativeTarget) -> string?,",
            "    -- Returns true iff handle is a 16-byte string containing at least one non-zero byte.",
            "    handle_valid: (handle: any) -> boolean,",
            "    -- Invokes a native by canonical name or 64-bit hex hash on an active script tick.",
            "    -- Disallowed during script init or UI callbacks (raises a pcall-catchable error).",
            "    call: (target: ViseNativeTarget, sig: ViseNativeSignature, ...any) -> ...any,",
            "    -- Invokes a typed interface virtual slot through the ABI 1.1 marshaler.",
            "    interface_call: (",
            "        type_id: number,",
            "        method_slot: number,",
            "        sig: ViseNativeSignature,",
            "        ...any",
            "    ) -> ...any,",
            "}",
            "",
            "-- Win32 virtual-key code (0..255) or case-insensitive friendly key name",
            "-- (matches plugins/luau/src/input_keys.cpp).",
            "type ViseKeyCode =",
            "    | number",
            '    | "A" | "B" | "C" | "D" | "E" | "F" | "G" | "H" | "I" | "J" | "K" | "L" | "M"',
            '    | "N" | "O" | "P" | "Q" | "R" | "S" | "T" | "U" | "V" | "W" | "X" | "Y" | "Z"',
            '    | "0" | "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9"',
            '    | "F1" | "F2" | "F3" | "F4" | "F5" | "F6" | "F7" | "F8" | "F9" | "F10" | "F11" | "F12"',
            '    | "F13" | "F14" | "F15" | "F16" | "F17" | "F18" | "F19" | "F20" | "F21" | "F22" | "F23" | "F24"',
            '    | "SPACE" | "SPACEBAR" | "SHIFT" | "LSHIFT" | "RSHIFT"',
            '    | "CTRL" | "CONTROL" | "LCTRL" | "LCONTROL" | "RCTRL" | "RCONTROL"',
            '    | "ALT" | "MENU" | "LALT" | "LMENU" | "RALT" | "RMENU"',
            '    | "ENTER" | "RETURN" | "ESC" | "ESCAPE" | "TAB" | "BACKSPACE" | "BACK"',
            '    | "PAUSE" | "CAPSLOCK" | "CAPS"',
            '    | "UP" | "DOWN" | "LEFT" | "RIGHT" | "HOME" | "END"',
            '    | "PAGEUP" | "PGUP" | "PAGEDOWN" | "PGDN" | "INSERT" | "INS" | "DELETE" | "DEL"',
            '    | "NUMPAD0" | "NUMPAD1" | "NUMPAD2" | "NUMPAD3" | "NUMPAD4"',
            '    | "NUMPAD5" | "NUMPAD6" | "NUMPAD7" | "NUMPAD8" | "NUMPAD9"',
            '    | "NUM0" | "NUM1" | "NUM2" | "NUM3" | "NUM4"',
            '    | "NUM5" | "NUM6" | "NUM7" | "NUM8" | "NUM9"',
            '    | "MULTIPLY" | "ADD" | "SUBTRACT" | "DECIMAL" | "DIVIDE"',
            '    | "LMB" | "MOUSE1" | "RMB" | "MOUSE2" | "MMB" | "MOUSE3"',
            '    | "XBUTTON1" | "MOUSE4" | "XBUTTON2" | "MOUSE5"',
            '    | "SEMICOLON" | "EQUALS" | "PLUS" | "COMMA" | "MINUS" | "PERIOD"',
            '    | "SLASH" | "GRAVE" | "TILDE" | "LBRACKET" | "BACKSLASH" | "RBRACKET" | "APOSTROPHE"',
            '    | "-" | "=" | "[" | "]" | ";" | "\'" | "," | "." | "/" | "\\\\" | "`"',
            "    | string",
            "",
            "type ViseMemoryApi = {",
            "    -- Copies `size` bytes (1..4096) at `address` into a new buffer. `address` is the hex string",
            '    -- a `u64` native return gives ("0x..."), or a number. Returns nil when any of the bytes is',
            "    -- not readable (a null, unmapped or wrong address): the read is checked and cannot crash",
            "    -- the game. A stale address whose memory is still mapped reads whatever is there now.",
            "    read: (address: string | number, size: number) -> buffer?,",
            "    -- Reads the NUL-terminated text at `address`, or nil when the memory stops being readable",
            "    -- before the text ends. Text with no NUL in its first 4096 bytes is cut to those bytes.",
            "    -- The same checked read a `str` native return uses.",
            "    read_string: (address: string | number) -> string?,",
            "}",
            "",
            "-- Gamepad button names for vise.input.pad_is_down / pad_just_pressed (case-insensitive).",
            "-- Xbox and PlayStation names for the same position are interchangeable.",
            "type VisePadButton =",
            '    | "A" | "B" | "X" | "Y" | "CROSS" | "CIRCLE" | "SQUARE" | "TRIANGLE"',
            '    | "LB" | "RB" | "L1" | "R1" | "LEFT_SHOULDER" | "RIGHT_SHOULDER"',
            '    | "LT" | "RT" | "L2" | "R2" | "LEFT_TRIGGER" | "RIGHT_TRIGGER"',
            '    | "LS" | "RS" | "L3" | "R3" | "LEFT_STICK" | "RIGHT_STICK"',
            '    | "START" | "OPTIONS" | "MENU" | "BACK" | "VIEW" | "SELECT" | "SHARE" | "CREATE"',
            '    | "GUIDE" | "PS" | "HOME" | "TOUCHPAD"',
            '    | "DPAD_UP" | "DPAD_DOWN" | "DPAD_LEFT" | "DPAD_RIGHT"',
            "    | string",
            "",
            "-- Gamepad axis names for vise.input.pad_axis (case-insensitive).",
            'type VisePadAxis = "LX" | "LY" | "RX" | "RY" | "LT" | "RT" | string',
            "",
            "-- Active controller family returned by vise.input.pad_type().",
            'type VisePadType = "dualsense" | "dualshock" | "xbox" | "nintendo" | "generic" | "none"',
            "",
            "-- Active gamepad backend returned by vise.input.pad_backend().",
            'type VisePadBackend = "sdl3" | "xinput" | "gameinput" | "evdev" | "none"',
            "",
            "type ViseInputApi = {",
            "    -- Polls a Win32 virtual-key code (0..255). Returns false when unavailable or out of range.",
            "    is_key_down: (vk: number) -> boolean,",
            '    -- Polls whether a key (numeric VK 0..255 or friendly name like "F7", "SPACE", "NUMPAD5")',
            "    -- is currently held while the host process is foreground (Win32 and Linux evdev). Returns false when offline/invalid;",
            "    -- an unknown key name also logs a warning once per script.",
            "    is_down: (vk_or_name: ViseKeyCode) -> boolean,",
            "    -- Rising-edge key press detector (true once per press per script tick, Win32 and Linux evdev).",
            "    -- Accepts numeric VK 0..255 or friendly key name. Returns false when offline/invalid.",
            "    just_pressed: (vk_or_name: ViseKeyCode) -> boolean,",
            "    -- True while a gamepad is connected via SDL3, XInput, or the game's GameInput devices",
            "    -- (false when disconnected/offline).",
            "    pad_connected: () -> boolean,",
            "    -- True while a gamepad button is held. LT / RT count as held past the trigger threshold.",
            '    -- Accepts both Xbox ("A", "LB") and PlayStation ("CROSS", "L1", "TOUCHPAD") names.',
            "    -- Unknown names (logged once per script) and no gamepad answer false.",
            "    pad_is_down: (button: VisePadButton) -> boolean,",
            "    -- Rising-edge gamepad press detector (true for one script tick per press, per script).",
            "    pad_just_pressed: (button: VisePadButton) -> boolean,",
            "    -- Stick position in -1..1 with the dead zone removed (up and right are positive), or trigger",
            "    -- pull in 0..1. Unknown names (logged once per script) and no gamepad answer 0.",
            "    pad_axis: (axis: VisePadAxis) -> number,",
            '    -- Active controller family ("dualsense", "dualshock", "xbox", "nintendo", "generic", or "none").',
            "    pad_type: () -> VisePadType,",
            '    -- Display name of the active controller (e.g. "DualSense Wireless Controller"), or nil if disconnected.',
            "    pad_name: () -> string?,",
            '    -- Active gamepad backend ("sdl3", "xinput", "gameinput", "evdev", or "none").',
            "    pad_backend: () -> VisePadBackend,",
            "}",
            "",
            "type ViseEventsApi = {",
            "    -- Subscribes to a named event from other Luau scripts or native C/C++ plugins (ABI 1.3).",
            "    -- Returns a unique subscription token; cleaned up automatically when the script reloads or unloads.",
            "    on: (name: string, callback: (payload: any) -> ()) -> number,",
            "    -- Unsubscribes a previously registered listener token owned by this script.",
            "    off: (token: number) -> boolean,",
            "    -- Broadcasts a JSON-serializable payload (nil, boolean, finite number, string, or table)",
            "    -- to active Luau subscribers and native C/C++ plugin listeners over the ABI 1.3 host event bus.",
            "    -- Returns the number of Luau listeners invoked.",
            "    emit: (name: string, payload: any?) -> number,",
            "}",
            "",
            "type ViseTimerApi = {",
            "    -- Schedules a one-shot callback after delay_ms milliseconds on the script tick thread.",
            "    -- Returns a positive integer timer_id; automatically cleaned up on script reload/unload.",
            "    after: (delay_ms: number, fn: () -> ()) -> number,",
            "    -- Schedules a recurring callback every interval_ms milliseconds (clamped min 1 ms).",
            "    -- Returns a positive integer timer_id; automatically cleaned up on script reload/unload.",
            "    every: (interval_ms: number, fn: () -> ()) -> number,",
            "    -- Cancels an active timer owned by this script; returns true if found and removed.",
            "    cancel: (timer_id: number) -> boolean,",
            "    -- Cancels all active timers owned by this script; returns the count cancelled.",
            "    clear: () -> number,",
            "}",
            "",
            "-- JSON-serializable value persisted by vise.storage.",
            "type ViseStorageValue = boolean | number | string | { [any]: any }",
            "",
            "type ViseStorageApi = {",
            "    -- Reads a persisted value for key from this script's sandboxed KV store, or nil if absent.",
            "    get: (key: string) -> any,",
            "    -- Persists a JSON-serializable value under key (or removes key when value is nil).",
            "    -- Stored atomically in <scripts_dir>/.data/<script_stem>.json for flat scripts, or",
            "    -- <scripts_dir>/.data/<package_id>.json for package entries (default 64 KiB cap; configurable via vise.ini max_storage_bytes).",
            "    set: (key: string, value: ViseStorageValue?) -> boolean,",
            "    -- Removes a key from this script's KV store; returns true if the key existed.",
            "    remove: (key: string) -> boolean,",
            "    -- Clears all keys in this script's KV store.",
            "    clear: () -> boolean,",
            "    -- Returns a sorted array of all stored keys for this script.",
            "    keys: () -> { string },",
            "}",
            "",
            "type ViseMenuApi = {",
            "    -- Replaces pages for this script (staged during init). Combined menus (<= 32 KiB) go to",
            "    -- %LOCALAPPDATA%\\VISE\\custom_menu.json (Windows) or $TMPDIR/VISE/custom_menu.json (Linux) for vise-menu's Extensions bridge.",
            "    sync: (json_str: string) -> boolean,",
            "    -- Polls %LOCALAPPDATA%\\VISE\\custom_menu_cmd.json (Windows) or $TMPDIR/VISE/custom_menu_cmd.json (Linux, <= 32 KiB) for the latest",
            "    -- command or nil. Live publishers receive commands only for their own pages.",
            "    poll_cmd: () -> string?,",
            "}",
            "",
            "type ViseEngineAudioLoop = {",
            "    -- Relative path to a .wav or .opus loop file inside the scripts directory.",
            "    path: string,",
            "    -- Nominal RPM center for this band (strictly ascending positive values).",
            "    rpm: number,",
            "}",
            "",
            "type ViseEngineAudioOptions = {",
            "    -- 1 to 4 looping layers in strictly ascending RPM order.",
            "    loops: { ViseEngineAudioLoop },",
            "    -- Optional pitch=1 reference RPM override; when omitted each band pitches",
            "    -- around its own recorded loop.rpm.",
            "    ref_rpm: number?,",
            "    -- Optional PAD control hash (uint32 or JOAAT name) polled via",
            "    -- PAD::GET_CONTROL_NORMAL(0, hash) for throttle presence scaling.",
            "    throttle_control: (number | string)?,",
            "    -- Master volume scale in [0, 4], default 1.",
            "    volume: number?,",
            "    -- Spatial full-volume radius in metres (> 0, default 3).",
            "    near: number?,",
            "    -- Spatial silence distance in metres (> near, default 60).",
            "    far: number?,",
            "}",
            "",
            "type ViseAudioApi = {",
            "    -- Plays a WAV or Ogg Opus (.opus) file from a path relative to the runner's",
            "    -- scripts directory. Returns true when Windows PlaySoundW accepted it; false",
            "    -- on Linux, a missing/invalid path, or any other extension. An .opus file is",
            "    -- decoded with the Opus decoder that ships with Windows (mono or stereo, at",
            "    -- most 4 MiB and three minutes) and is false when it is not valid or there",
            "    -- is no decoder. Playback is asynchronous and a new call replaces the sound",
            "    -- already playing.",
            "    play: (path: string) -> boolean,",
            "    -- Plays a .wav or .opus file (as play takes them) at a place in the world,",
            "    -- heard from where listener() put this script's ears: panned left or right,",
            "    -- quieter and duller with distance and behind. Full volume within opts.near",
            "    -- metres (2), silent from opts.far (40), times opts.volume (1, at most 4).",
            "    -- Many sounds play at once (32 over every script) and play does not stop",
            "    -- them. Returns the sound's id, or nil when it cannot play: a bad file, no",
            "    -- XAudio2 or sound device (Linux: always nil), or 32 already playing.",
            "    play_at: (path: string, x: number, y: number, z: number, opts: { volume: number?, near: number?, far: number? }?) -> number?,",
            "    -- Moves a playing sound (follow a speaker each tick). False once it has ended.",
            "    move: (id: number, x: number, y: number, z: number) -> boolean,",
            "    -- Stops a sound. True when it was still playing.",
            "    stop: (id: number) -> boolean,",
            "    -- True while the sound plays.",
            "    playing: (id: number) -> boolean,",
            "    -- Where this script hears from, usually the camera each tick: heading in",
            "    -- radians as the game gives it (0 faces +Y, pi/2 faces -X). Until it is set,",
            "    -- play_at sounds play centred at their volume.",
            "    listener: (x: number, y: number, z: number, heading: number) -> (),",
            "    -- Registers a script audio bank via AUDIO::_REGISTER_SCRIPT_AUDIO_BANK",
            "    -- (string name hashed with JOAAT32, \"0x...\" hex, or uint32). Auto-unregisters",
            "    -- on script unload. Must be called inside vise.on_tick.",
            "    bank_register: (name: string | number) -> boolean,",
            "    -- Polls AUDIO::_IS_SCRIPT_AUDIO_BANK_LOADED for a registered audio bank.",
            "    -- Must be called inside vise.on_tick.",
            "    bank_loaded: (name: string | number) -> boolean,",
            "    -- Unregisters a script audio bank via AUDIO::_UNREGISTER_SCRIPT_AUDIO_BANK.",
            "    -- Must be called inside vise.on_tick.",
            "    bank_unregister: (name: string | number) -> boolean,",
            "    -- Binds 1 to 4 looping .wav / .opus engine layers to a vehicle handle and",
            "    -- drives pitch, equal-power crossfade, throttle presence, and 3D position",
            "    -- each tick from VEHICLE::GET_VEHICLE_ENVEFF_SCALE (engine RPM). Up to 4",
            "    -- active binds per script, sharing the 32-voice XAudio2 budget. Automatically",
            "    -- unbound on script unload. Returns the bind id, or nil on failure.",
            "    engine_bind: (vehicle: ViseHandle | number, opts: ViseEngineAudioOptions) -> number?,",
            "    -- Unbinds and stops all looping voices for an active engine_bind id.",
            "    engine_unbind: (id: number) -> boolean,",
            "}",
            "",
            "type ViseUiApi = {",
            "    -- Returns true when the host has bound an overlay UI bridge.",
            "    available: () -> boolean,",
            "    -- Registers a render-thread callback invoked while the overlay menu is open (init only).",
            "    on_menu: (callback: () -> ()) -> (),",
            "    -- Registers a render-thread callback invoked every rendered frame (init only).",
            "    on_hud: (callback: () -> ()) -> (),",
            "    -- Opens a floating ImGui window and invokes body while open; always balances end_window.",
            "    window: (title: string, body: () -> (), opts: ViseUiWindowOptions?) -> (),",
            "    -- Renders a line of text inside an active UI callback.",
            "    text: (value: string) -> (),",
            "    -- Renders a clickable button; returns true on the frame it is clicked.",
            "    button: (label: string) -> boolean,",
            "    -- Renders a checkbox; returns (next_checked, changed).",
            "    checkbox: (label: string, checked: boolean) -> (boolean, boolean),",
            "    -- Renders a float slider; returns (next_value, changed).",
            "    slider_float: (",
            "        label: string,",
            "        value: number,",
            "        min_value: number,",
            "        max_value: number",
            "    ) -> (number, boolean),",
            "    -- Renders an integer slider; returns (next_value, changed).",
            "    slider_int: (",
            "        label: string,",
            "        value: number,",
            "        min_value: number,",
            "        max_value: number",
            "    ) -> (number, boolean),",
            "    -- Draws a horizontal separator line.",
            "    separator: () -> (),",
            "    -- Places the next widget on the same horizontal line.",
            "    same_line: () -> (),",
            "    -- Pushes a style color onto the UI color stack (auto-balanced on window exit/error).",
            "    push_color: (",
            "        target: ViseUiColorTarget,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number",
            "    ) -> (),",
            "    -- Pops count (default 1) colors from the UI color stack.",
            "    pop_color: (count: number?) -> (),",
            "    -- Draws a filled screen-space rectangle on the HUD overlay.",
            "    draw_rect: (",
            "        x: number,",
            "        y: number,",
            "        w: number,",
            "        h: number,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number,",
            "        rounding: number?",
            "    ) -> (),",
            "    -- Draws screen-space text on the HUD overlay.",
            "    -- Optional font_id selects a font from load_font; omitted uses the active font.",
            "    draw_text: (",
            "        x: number,",
            "        y: number,",
            "        text: string,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number,",
            "        font_id: number?",
            "    ) -> (),",
            "    -- Draws a screen-space line on the HUD overlay.",
            "    draw_line: (",
            "        x1: number,",
            "        y1: number,",
            "        x2: number,",
            "        y2: number,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number,",
            "        thickness: number?",
            "    ) -> (),",
            "    -- Draws a cached image (png/jpg/jpeg/bmp/gif) from a path relative to the",
            "    -- runner's scripts directory. Returns true when the image was drawn.",
            "    draw_image: (",
            "        path: string,",
            "        x: number,",
            "        y: number,",
            "        w: number,",
            "        h: number,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number",
            "    ) -> boolean,",
            "    -- Loads a .ttf or .otf under scripts/ at size_px (6..128). Returns a handle, or nil.",
            "    -- Same path and rounded size returns the same handle. Safe at top level and in UI callbacks.",
            "    load_font: (path: string, size_px: number) -> number?,",
            "    -- Pushes a loaded font. False when the handle is not ready yet. Auto-popped if leaked.",
            "    push_font: (font_id: number) -> boolean,",
            "    -- Pops one font pushed by this callback. No-op when the stack is empty.",
            "    pop_font: () -> (),",
            "    -- Measures text in pixels. font_id nil or 0 uses the active font. 0, 0 when unavailable.",
            "    measure_text: (text: string, font_id: number?) -> (number, number),",
            "    -- Creates a live streaming RGBA8 texture canvas (1..1024 per axis, up to 16 active).",
            "    -- Returns a positive integer handle, or nil when unavailable or over limit.",
            "    -- Safe at top level, on tick, and in UI callbacks; auto-destroyed on script reload/unload.",
            "    canvas_create: (width: number, height: number) -> number?,",
            "    -- Streams RGBA8 pixel bytes from a Luau buffer into a live canvas owned by this script.",
            "    -- Optional stride_bytes defaults to tightly packed width * 4. Safe from tick or UI callbacks.",
            "    canvas_update: (id: number, pixels: buffer, stride_bytes: number?) -> boolean,",
            "    -- Draws a live canvas owned by this script onto the HUD overlay (requires active UI callback).",
            "    -- Optional RGBA tint channels default to (1, 1, 1, 1).",
            "    canvas_draw: (",
            "        id: number,",
            "        x: number,",
            "        y: number,",
            "        w: number,",
            "        h: number,",
            "        r: number?,",
            "        g: number?,",
            "        b: number?,",
            "        a: number?",
            "    ) -> boolean,",
            "    -- Destroys a live canvas owned by this script immediately.",
            "    canvas_destroy: (id: number) -> boolean,",
            "    -- Returns the current overlay viewport dimensions (width, height) in pixels, or (0, 0) offline.",
            "    viewport_size: () -> (number, number),",
            "    -- Pushes a scissor clip rectangle onto the active HUD draw list (auto-balanced on exit/error).",
            "    push_clip_rect: (x: number, y: number, w: number, h: number) -> (),",
            "    -- Pops one scissor clip rectangle pushed by this callback.",
            "    pop_clip_rect: () -> (),",
            "    -- Draws an outlined screen-space rectangle on the HUD overlay.",
            "    draw_rect_outline: (",
            "        x: number,",
            "        y: number,",
            "        w: number,",
            "        h: number,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number,",
            "        rounding: number?,",
            "        thickness: number?",
            "    ) -> (),",
            "    -- Hardware linear gradient. direction 0 fades left to right, 1 fades top to",
            "    -- bottom. Channels are 0..1. False when the overlay has no gradient (the",
            "    -- caller should fill with draw_rect). Requires an active HUD callback.",
            "    draw_rect_gradient: (",
            "        x: number,",
            "        y: number,",
            "        w: number,",
            "        h: number,",
            "        r0: number,",
            "        g0: number,",
            "        b0: number,",
            "        a0: number,",
            "        r1: number,",
            "        g1: number,",
            "        b1: number,",
            "        a1: number,",
            "        direction: number?",
            "    ) -> boolean,",
            "    -- Text in the overlay typeface at size_px (positive). weight is 0 regular,",
            "    -- 1 semibold, 2 bold. align is 0 left, 1 center, 2 right. False when the",
            "    -- overlay cannot draw at that size. Requires an active HUD callback.",
            "    draw_text_px: (",
            "        x: number,",
            "        y: number,",
            "        text: string,",
            "        size_px: number,",
            "        r: number,",
            "        g: number,",
            "        b: number,",
            "        a: number,",
            "        weight: number?,",
            "        align: number?",
            "    ) -> boolean,",
            "    -- Pixel size of text at size_px and weight (same codes as draw_text_px).",
            "    -- Returns 0, 0 when the overlay cannot measure. Requires an active HUD callback.",
            "    measure_text_px: (text: string, size_px: number, weight: number?) -> (number, number),",
            "    -- One rectangle of the static game atlas (UV 0..1). The host keeps that",
            "    -- picture and uploads it once. False when it is not ready or this call is",
            "    -- outside a HUD callback. Tint channels default to 1.",
            "    draw_game_atlas: (",
            "        x: number,",
            "        y: number,",
            "        w: number,",
            "        h: number,",
            "        u0: number,",
            "        v0: number,",
            "        u1: number,",
            "        v1: number,",
            "        r: number?,",
            "        g: number?,",
            "        b: number?,",
            "        a: number?",
            "    ) -> boolean,",
            "}",
            "",
            "type ViseVersionInfo = {",
            "    version: string,",
            "    abi_major: number,",
            "    abi_minor: number,",
            "    engine: string,",
            "}",
            "",
            'type VisePlatform = "windows" | "linux" | "unknown"',
            "",
            "type ViseRuntimeStats = {",
            "    uptime_ms: number,",
            "    ticks: number,",
            "    scripts_loaded: number,",
            "    active_listeners: number,",
            "    active_timers: number,",
            "    storage_keys: number,",
            "    last_tick_us: number,",
            "    max_tick_us: number,",
            "}",
            "",
            "type VisePerfScriptStats = {",
            "    name: string,",
            "    ticks: number,",
            "    last_ms: number,",
            "    avg_ms: number,",
            "    max_ms: number,",
            "    total_ms: number,",
            "    memory_kb: number,",
            "    handlers: number,",
            "    timers: number,",
            "}",
            "",
            "type VisePerfStats = {",
            "    ticks: number,",
            "    total_last_ms: number,",
            "    total_avg_ms: number,",
            "    total_max_ms: number,",
            "    scripts: { VisePerfScriptStats },",
            "}",
            "",
            '-- Calendar fields for vise.time.now(fields) and vise.time.date("*t" / "!*t").',
            "type ViseDateFields = {",
            "    year: number,",
            "    month: number,",
            "    day: number,",
            "    hour: number?,",
            "    min: number?,",
            "    sec: number?,",
            "    wday: number?,",
            "    yday: number?,",
            "    isdst: boolean?,",
            "}",
            "",
            "type ViseTimeApi = {",
            "    -- Returns the current Unix time in seconds, or the Unix time of the date in `fields`, read",
            "    -- as UTC (hour defaults to 12). Raises an error for a date before 1970.",
            "    now: (fields: ViseDateFields?) -> number,",
            "    -- Formats a Unix time (default now) with strftime codes, local time unless `format` starts",
            '    -- with "!" (UTC). "*t" / "!*t" return the fields as a table. Default format "%c".',
            "    -- Raises an error for a time that cannot be shown: before 1970 in local time on every",
            "    -- system; in UTC, before 1970 or after 3000 on Windows only.",
            '    date: ((format: "*t" | "!*t", time: number?) -> ViseDateFields) & ((format: string?, time: number?) -> string),',
            "    -- Returns seconds on a high-resolution steady clock with an unspecified start; the",
            "    -- difference between two calls is real time passed, waits included (not CPU time).",
            "    clock: () -> number,",
            "    -- Returns `a - b` in seconds, fractions kept. Times must be finite and within 10^15",
            "    -- seconds of 1970, date fields within 10^6; anything else raises an error.",
            "    diff: (a: number, b: number) -> number,",
            "}",
            "",
            "type ViseHotApi = {",
            "    -- Registers the function that returns this script's state when a saved edit replaces it",
            "    -- (nil clears it). It runs once per edit, without natives; keep it free of side effects.",
            "    -- What it returns is copied: nil, booleans, numbers, strings, buffers and tables of them,",
            "    -- shared tables, shared buffers and cycles included, metatables dropped, up to 4 MiB.",
            "    keep: (provider: (() -> any)?) -> (),",
            "    -- At top level, after a reload: the copy of what the previous version's keep function",
            "    -- returned. Nil on a fresh load, after the first take(), and outside top-level init.",
            "    take: () -> any,",
            "}",
            "",
            "type ViseExportsApi = {",
            '    -- Offers `fn` to every script under `name` (1..128 bytes, e.g. "inventory.add_item").',
            "    -- Raises if another script provides the name; providing it again replaces your function.",
            "    -- A new version of the same file takes over its names when it finishes loading.",
            "    -- `fn` runs at once on the caller's tick and cannot vise.wait.",
            "    provide: (name: string, fn: (...any) -> ...any) -> (),",
            "    -- Stops providing `name`. Returns false if this script did not provide it.",
            "    revoke: (name: string) -> boolean,",
            "    -- True when some running script provides `name`.",
            "    has: (name: string) -> boolean,",
            "    -- Calls the function provided under `name` and returns its results. Arguments and results",
            "    -- are copied like vise.events payloads (nil, booleans, numbers, strings, plain tables),",
            "    -- up to 16 of each and 1,024 values in all for the arguments and for the results.",
            "    -- Raises \"vise.exports.call('<name>') failed: ...\" when it errors; catch with pcall.",
            "    call: (name: string, ...any) -> ...any,",
            "    -- Every provided name, sorted.",
            "    list: () -> { string },",
            "}",
            "",
            "type VisePerfApi = {",
            "    -- Returns a live per-script frame-time profiling snapshot sorted by avg_ms descending.",
            "    stats: () -> VisePerfStats,",
            "    -- Resets accumulated per-script and runtime frame-time counters without affecting vise.stats().",
            "    reset: () -> (),",
            "    -- Returns monotonic milliseconds since the Luau runtime started (for sub-section benchmarking).",
            "    now_ms: () -> number,",
            "}",
            "",
            "-- Named or numeric (0..5) notice kind for vise.gameui.notice.",
            "type ViseGameUiNoticeKind =",
            '    | "tip"',
            '    | "toast"',
            '    | "banner"',
            '    | "big"',
            '    | "card"',
            '    | "choice"',
            "    | number",
            "",
            "-- Picture key or page handle returned by vise.gameui (64-bit decimal/hex string or number).",
            "type ViseGameUiKey = string | number",
            "",
            "-- vise.gameui.game_atlas(): a rectangle is { x, y, w, h } in atlas pixels, at indices 1 to 4.",
            "type ViseGameUiAtlasRect = { number }",
            "",
            "type ViseGameUiAtlasFont = {",
            "    face: string,",
            "    size: number,",
            "    line: number,",
            "    ascent: number,",
            "    descent: number,",
            "    pad: number,",
            "    cap_top: number,",
            "    cap: number,",
            "    -- seven numbers a glyph: code, x, y, w, h, xoff, advance",
            "    glyphs: { number },",
            "}",
            "",
            "type ViseGameUiAtlas = {",
            "    key: string,",
            "    name: string,",
            "    hash: number,",
            "    width: number,",
            "    height: number,",
            "    fonts: { ViseGameUiAtlasFont },",
            "    shapes: { [string]: ViseGameUiAtlasRect },",
            "    icons: { [string]: ViseGameUiAtlasRect },",
            "}",
            "",
            "type ViseGameUiPhoneCallStateName = \"idle\" | \"ringing\" | \"connected\" | \"ended\"",
            "",
            "type ViseGameUiPhoneCallState = {",
            "    state: ViseGameUiPhoneCallStateName,",
            "    active_id: number,",
            "    screen_registered: boolean,",
            "    applied: boolean,",
            "    is_on_call: boolean,",
            "    can_launch: boolean,",
            "}",
            "",
            'type ViseGameUiPhoneFocusKind = "none" | "vise_app" | "native_overlay" | "stock_app"',
            "",
            "type ViseGameUiPhoneState = {",
            "    home_active: boolean,",
            "    home_fill_active: boolean,",
            "    native_overlay_busy: boolean,",
            "    focused_app_id: number,",
            "    focused_app_kind: ViseGameUiPhoneFocusKind,",
            "    focused_tile_id: number,",
            "    focused_slot: number,",
            "    home_fill_generation: number,",
            "    home_clear_generation: number,",
            "    home_change_generation: number,",
            "    overlay_token: number,",
            "    overlay_label: string?,",
            "}",
            "",
            "type ViseGameUiPhoneApp = {",
            "    id: number, tile_id: number, label_hash: number, slot: number,",
            "    custom: boolean, locked: boolean, display_name: string?,",
            "}",
            "type ViseGameUiPhoneHome = {",
            "    free_slots: number, page_index: number, page_count: number,",
            '    overflow_mode: "none" | "cycle" | "pager", -- "pager": more than one page; "cycle" is no longer reported',
            "}",
            "type ViseGameUiPhoneMessage = { slot: number, message_hash: number, thread_hash: number, state: number }",
            "",
            "type ViseGameUiPhoneApi = {",
            "    -- Up to 32 apps. Apps past the free slots go on pages (Down on the bottom row, Up on the top row).",
            "    app_add: (id: string, label: string?, icon_key: ViseGameUiKey?, stock_id: number?) -> (number | boolean, string?),",
            "    app_remove: (id: number) -> (boolean, string?),",
            "    app_poll: (id: number) -> (number | boolean, string?),",
            "    home_apps: () -> ({ViseGameUiPhoneApp} | boolean, string?),",
            "    unlocked_apps: () -> ({ViseGameUiPhoneApp} | boolean, string?),",
            "    home_status: () -> (ViseGameUiPhoneHome | boolean, string?),",
            "    selected_app: () -> (ViseGameUiPhoneApp | boolean, string?),",
            "    open_app: (id_or_name: number | string) -> (boolean, string?),",
            "    messages: () -> ({ViseGameUiPhoneMessage} | boolean, string?),",
            '    -- Unavailable on 1.0.2.1; returns (false, "not_supported").',
            "    reminders: () -> (boolean, string?),",
            "    app_lock: (id: number, locked: boolean) -> (boolean, string?),",
            "    app_dot: (id: number, on: boolean) -> (boolean, string?),",
            "    label_watch: (hash: number, on: boolean?) -> (boolean, string?),",
            "    label_show: (hash: number, shown: number) -> (boolean, string?),",
            "    label_rows: (hash: number, on: boolean?, header: boolean?) -> (boolean, string?),",
            "    -- Takes the phone's Select events with this parameter from the game (a stock row",
            "    -- then does nothing) and counts them; on = false lets go. Game-wide: hold only while",
            "    -- your screen is up.",
            "    select_watch: (hash: number, on: boolean?) -> (boolean, string?),",
            "    -- Presses of a watched parameter since the last poll.",
            "    select_poll: (hash: number) -> (number | boolean, string?),",
            "    reminder_add: (title: string, body: string?) -> (number | boolean, string?),",
            "    message_send: (thread: string, body: string) -> (number | boolean, string?),",
            "    feed_post: (author: string, body: string?, picture_key: ViseGameUiKey?) -> (number | boolean, string?),",
            "    wallpaper_set: (picture_key: ViseGameUiKey) -> (boolean, string?),",
            "    picture_set: (picture_key: ViseGameUiKey) -> (boolean, string?),",
            "    -- Returns true while the in-game phone home screen is currently open (safe on UI & tick threads).",
            "    is_open: () -> boolean,",
            "    -- Returns normalized (0..1) phone screen rect (x, y, w, h), or nil when bridge is unavailable.",
            "    screen_rect: () -> (number?, number?, number?, number?),",
            "    -- Updates the normalized (0..1) phone screen rect calibration for custom resolutions/aspect ratios.",
            "    set_screen_rect: (x: number, y: number, w: number, h: number) -> (boolean, string?),",
            "    -- Registers or updates a callable contact row in the phone Contacts app (main list and All Contacts).",
            "    -- Consumes Select/Call before the stock controller indexes its array and optionally arms UiCallScreen.",
            "    contact_add: (name: string, subtitle: string?, icon_key: ViseGameUiKey?, choices: { string }?, arm_call: boolean?, id: number?) -> (number | boolean, string?),",
            "    -- Removes a callable contact row registered by this script.",
            "    contact_remove: (id: number) -> (boolean, string?),",
            "    -- Removes every callable contact row registered by this script.",
            "    contact_clear: () -> (boolean, string?),",
            "    -- Polls one pending callable contact event ({ kind, contact_id, choice, call_id }) or nil when empty.",
            "    contact_poll: (id: number) -> ({ kind: string, contact_id: number, choice: number, call_id: number } | boolean | nil, string?),",
            "    -- Queues a 0-based in-call choice selection for a callable contact without touching the stock controller.",
            "    contact_choose: (id: number, index: number) -> (boolean, string?),",
            "    -- Applies caller/status/icon/background/on-call fields to the native UiCallScreen (0xDD4396C6).",
            "    -- Returns (id) when applied live, (id, \"unavailable\") when armed while UiCallScreen is closed, or (false, reason).",
            "    call_show: (caller_name: string, status_text: string?, icon_key: ViseGameUiKey?, background_key: ViseGameUiKey?, state: (\"ringing\" | \"connected\")?) -> (number | boolean, string?),",
            "    -- Updates an active native UiCallScreen call override owned by this script.",
            "    call_update: (id: number, caller_name: string?, status_text: string?, icon_key: ViseGameUiKey?, background_key: ViseGameUiKey?, state: (\"ringing\" | \"connected\")?) -> (boolean, string?),",
            "    -- Restores UiCallScreen fields and clears the active call override (id omitted ends this script's active call).",
            "    call_end: (id: number?) -> (boolean, string?),",
            "    -- Returns a lock-free snapshot of the native UiCallScreen state (safe on UI & tick threads).",
            "    call_state: () -> (ViseGameUiPhoneCallState | boolean, string?),",
            "    -- Returns a thread-safe snapshot of phone home lifecycle, grid clear/fill generations, focus state,",
            "    -- and native/Luau overlay occupancy (safe on UI & tick threads).",
            "    screen_state: () -> (ViseGameUiPhoneState | boolean, string?),",
            "    -- Claims (active = true) or releases (active = false) overlay occupancy over the phone home screen.",
            "    -- Auto-resets on phone close, home-grid clear/fill, core restart, and script unload.",
            "    -- Home pages don't turn while it is claimed; releasing it lets them turn again at once.",
            "    overlay_set: (token: number?, active: boolean, label: string?) -> (boolean, string?),",
            "}",
            "",
            "type ViseGameUiPauseApi = {",
            "    row_add: (label: string) -> (number | boolean, string?),",
            "    row_remove: (id: number) -> (boolean, string?),",
            "}",
            "",
            "type ViseGameUiSettingsApi = {",
            "    section_add: (title: string) -> (number | boolean, string?),",
            "    section_remove: (id: number) -> (boolean, string?),",
            '    row_add: (section_id: number, label: string, kind: ("bool" | number)?, value: (boolean | number)?, on_change: ((value: boolean) -> ())?) -> (number | boolean, string?),',
            "    row_remove: (id: number) -> (boolean, string?),",
            "}",
            "",
            "type ViseGameUiRadioApi = {",
            "    station_add: (name: string, picture_key: ViseGameUiKey?) -> (number | boolean, string?),",
            "    station_remove: (id: number) -> (boolean, string?),",
            "    tile_set: (station_id: number, picture_key: ViseGameUiKey) -> (boolean, string?),",
            "}",
            "",
            "-- vise.gameui.map.style_add options; the colours are 0xRRGGBB, size is 0.5..2.0.",
            "type ViseGameUiMapStyle = {",
            "    parent: number?,",
            "    sprite: number?,",
            "    sprite_color: number?,",
            "    frame_color: number?,",
            "    size: number?,",
            "    category: number?,",
            "}",
            "",
            "-- vise.gameui.map.sprite_add options; shape and frame are mutually exclusive.",
            "type ViseGameUiMapSprite = {",
            "    image: string?,",
            "    rgba: string?,",
            "    width: number?,",
            "    height: number?,",
            "    shape: string?,",
            "    frame: string?,",
            "    fit: (\"inside\" | \"contain\" | \"cover\")?,",
            "    rim: number?,",
            "    rim_color: number?,",
            "    ground: number?,",
            "    mask_rgba: string?,",
            "    mask_width: number?,",
            "    mask_height: number?,",
            "}",
            "",
            "-- vise.gameui.map.row_add options.",
            "type ViseGameUiMapRow = {",
            "    label: string,",
            "    parent: number?,",
            "    image: string?,",
            "    glyph: boolean?,",
            "}",
            "",
            "type ViseGameUiMapApi = {",
            "    style_add: (name: string, style: ViseGameUiMapStyle) -> (number | boolean, string?),",
            "    style_remove: (style: number) -> (boolean, string?),",
            "    sprite_add: (name: string, sprite: ViseGameUiMapSprite) -> (number | boolean, string?),",
            "    sprite_remove: (sprite: number) -> (boolean, string?),",
            "    sprite_swap: (stock: string | number, sprite: number?) -> (boolean, string?),",
            "    row_add: (name: string, row: ViseGameUiMapRow) -> (number | boolean, string?),",
            "    row_remove: (id: number) -> (boolean, string?),",
            "}",
            "",
            "-- Native Game UI bridge (present when host integrates vise::gameui).",
            "type ViseGameUiApi = {",
            "    -- Changes when the host binds a different native table or clears the bridge.",
            "    generation: () -> number,",
            "    available: () -> boolean,",
            "    status: () -> string,",
            "    notice: (kind: ViseGameUiNoticeKind, title: string?, body: string?, picture_key: ViseGameUiKey?, seconds: number?, answers: { string }?) -> (number | boolean, string?),",
            "    cancel: (id: number) -> (boolean, string?),",
            "    hud: (native_type: number, title: string?, body: string?, picture_key: ViseGameUiKey?, seconds: number?, answers: { string }?) -> (number | boolean, string?),",
            "    hud_poll: (id: number) -> (number | boolean, string?),",
            "    prompt: (text: string) -> (number | boolean, string?),",
            "    prompt_pressed: (id: number) -> (boolean, string?),",
            "    prompt_hide: (id: number) -> (boolean, string?),",
            "    group: (heading: string?, choices: { string }) -> (number | boolean, string?),",
            "    group_poll: (id: number) -> (number | boolean, string?),",
            "    group_close: (id: number) -> (boolean, string?),",
            "    page: (title: string, body: string, buttons: { string }, priority: number?, background: number?) -> (string | boolean, string?),",
            "    page_update: (handle: ViseGameUiKey, title: string?, body: string, buttons: { string }?) -> (boolean, string?),",
            "    page_poll: (handle: ViseGameUiKey) -> (number | boolean, string?),",
            "    page_close: (handle: ViseGameUiKey) -> (boolean, string?),",
            "    picture_load: (path: string, name: string?) -> (string | boolean, string?),",
            "    picture_rgba: (name: string, width: number, height: number, pixels: buffer | string) -> (string | boolean, string?),",
            "    picture_release: (key: ViseGameUiKey) -> (boolean, string?),",
            "    picture_bind: (asset_key: ViseGameUiKey, picture_key: ViseGameUiKey?) -> (boolean, string?),",
            "    mission_flag: () -> (boolean?, string?),",
            "    save_get: (name: string) -> (number | boolean, string?, string?),",
            "    save_set: (name: string, generation: number, payload: string) -> (boolean, string?),",
            "    -- The UI kit's atlas of the game's own font and button icons, built once a session from the",
            "    -- game's files: nil, \"building\" while it runs; nil, reason when it can't be built (docs/ui/pictures.md).",
            "    game_atlas: () -> (ViseGameUiAtlas?, string?),",
            "    -- Ask the game to load one of its own texture sets, or one single UI picture by its key",
            "    -- (vise.mm3_64 of the name): true once loaded, false while loading (docs/ui/pictures.md).",
            "    texture_set: (key: ViseGameUiKey) -> (boolean?, string?),",
            "    texture_set_release: (key: ViseGameUiKey) -> (boolean, string?),",
            "    -- Accepting a custom row in the native Phone app queues its contact ID.",
            "    -- Poll returns 0 when there is no selection to consume.",
            "    phone_contact_add: (name: string, subtitle: string?, picture_key: ViseGameUiKey?, id: number?) -> (number | boolean, string?),",
            "    phone_contact_remove: (id: number) -> (boolean, string?),",
            "    phone_contact_poll: (id: number) -> (number | boolean, string?),",
            "    text_key: (text: string) -> (number | boolean, string?),",
            "    text_key_release: (hash: number) -> (boolean, string?),",
            "    -- Serves UTF-8 text (1..255 bytes, no controls) under a caller-chosen hash, or replaces it.",
            "    -- The hash is cleared when this script unloads.",
            "    text_set: (hash: number, text: string) -> (boolean, string?),",
            "    -- Stops serving a hash this script set.",
            "    text_clear: (hash: number) -> (boolean, string?),",
            "    -- text_set for a hash the game has words under too: ours are shown instead until",
            "    -- text_clear or unload. A screen reads its words when it builds.",
            "    text_override: (hash: number, text: string) -> (boolean, string?),",
            "    phone: ViseGameUiPhoneApi,",
            "    pause: ViseGameUiPauseApi,",
            "    settings: ViseGameUiSettingsApi,",
            "    radio: ViseGameUiRadioApi,",
            "    map: ViseGameUiMapApi,",
            "}",
            "",
            "type ViseSpawnKind = \"ped\" | \"vehicle\" | \"any\"",
            "",
            "type ViseSpawnRequest = {",
            "    kind: \"ped\" | \"vehicle\" | \"unknown\",",
            "    source: \"vise_native\" | \"game_hook\" | \"unknown\",",
            "    model: string,",
            "    original_model: string,",
            "    x: number,",
            "    y: number,",
            "    z: number,",
            "    heading: number,",
            "}",
            "",
            "type ViseSpawnFilterDecision =",
            "    | nil",
            "    | boolean",
            "    | \"allow\"",
            "    | \"block\"",
            "    | string",
            "    | number",
            "    | { action: (\"allow\" | \"block\" | \"replace\")?, model: (string | number)? }",
            "",
            "type ViseSpawnFilterFn = (req: ViseSpawnRequest) -> ViseSpawnFilterDecision",
            "",
            "type ViseSpawnRule = {",
            "    kind: ViseSpawnKind?,",
            "    action: \"block\" | \"replace\",",
            "    model: (string | number | { string | number })?,",
            "    match: (string | number | { string | number })?,",
            "    replace_with: (string | number | { string | number })?,",
            "    replace: (string | number | { string | number })?,",
            "    chance: number?,",
            "    priority: number?,",
            "}",
            "",
            "type ViseSpawnStats = {",
            "    active_filters: number,",
            "    quarantined_filters: number,",
            "    enabled: boolean,",
            "    game_ped_hook_active: boolean,",
            "    game_vehicle_hook_active: boolean,",
            "    ped_seen: number,",
            "    ped_blocked: number,",
            "    ped_replaced: number,",
            "    vehicle_seen: number,",
            "    vehicle_blocked: number,",
            "    vehicle_replaced: number,",
            "    filter_faults: number,",
            "    filter_timeouts: number,",
            "    recursion_skips: number,",
            "}",
            "",
            "type ViseSpawnApi = {",
            "    available: () -> boolean,",
            "    is_enabled: () -> boolean,",
            "    set_enabled: (enabled: boolean) -> boolean,",
            "    stats: () -> ViseSpawnStats?,",
            "    add_rule: (rule: ViseSpawnRule) -> (number | boolean, string?),",
            "    on_ped: (fn: ViseSpawnFilterFn, priority: number?) -> (number | boolean, string?),",
            "    on_vehicle: (fn: ViseSpawnFilterFn, priority: number?) -> (number | boolean, string?),",
            "    on_spawn: (fn: ViseSpawnFilterFn, kind: ViseSpawnKind?, priority: number?) -> (number | boolean, string?),",
            "    remove: (token: number) -> boolean,",
            "    clear: () -> number,",
            "}",
            "",
            "type ViseStoryMission = {",
            "    node: number,",
            "    title: string?,",
            "    id: string?,",
            "    category: \"Story\" | \"Contact\" | \"Character\" | \"Task\",",
            "    chapter: number,",
            "    self_start: boolean,",
            "}",
            "",
            "type ViseStoryFlowStatus =",
            "    \"idle\" | \"queued\" | \"running\" | \"completed\" | \"blocked\" | \"unavailable\" | \"faulted\"",
            "",
            "type ViseStoryApi = {",
            "    -- Queues a story flow jump during a script tick. Use a numeric flow node, 0x hash,",
            "    -- content ID or unique title. True means queued. The game may advance story progress.",
            "    run_flow: (hash_or_name: number | string) -> (boolean?, string?),",
            "    -- Returns the title mission flag or a running VISE story jump on 1.0.2.1.",
            "    is_mission_active: () -> (boolean?, string?),",
            "    -- All 266 Xbox Series 1.0.2.1 nodes in story order. Untitled nodes omit title.",
            "    list_missions: () -> { ViseStoryMission },",
            "    -- Returns the latest request's state and node, or nil, nil and a status message.",
            "    flow_status: () -> (ViseStoryFlowStatus?, number?, string?),",
            "    -- True while a VISE story flow is running. Requires a script tick.",
            "    flow_is_running: () -> (boolean?, string?),",
            "    -- How many story nodes are active. Requires a script tick.",
            "    flow_active_count: () -> (number?, string?),",
            "    -- Active node hash at a 0-based index, or 0 when the index is past the end.",
            "    flow_active_node: (index: number) -> (number?, string?),",
            "    -- Refreshes the story flow snapshot. Requires a script tick.",
            "    flow_refresh: () -> (boolean?, string?),",
            "    -- Passes a node with result_code 0..4 (default 0). False means the game refused.",
            "    flow_pass_node: (node_hash: number, result_code: number?) -> (boolean?, string?),",
            "}",
            "",
            "type ViseSubtitleApi = {",
            "    -- Bottom-center subtitle. duration_ms <= 0 uses the native default (4000, clamped to 30000).",
            "    -- Returns the handle, or 0 when the text was refused. Requires a script tick.",
            "    show: (text: string, duration_ms: number?) -> (number?, string?),",
            "    -- Clears a handle this script showed. Omitted, nil, or 0 clears this script's latest handle.",
            "    clear: (handle: number?) -> (boolean?, string?),",
            "}",
            "",
            "type ViseWardrobeApi = {",
            "    -- Clothing item count. Omit ped, or pass 0, for the local inventory.",
            "    -- A ped is a u32, a hex string, or a 16-byte handle. Requires a script tick.",
            "    count: (ped: (number | string)?) -> (number?, string?),",
            "    -- One argument reads the local inventory at a 0-based index.",
            "    -- Two arguments read `ped` at `index`.",
            "    get: (ped_or_index: number | string, index: number?) -> (number?, string?),",
            "    has: (item_hash: number, ped: (number | string)?) -> (boolean?, string?),",
            "    -- slot_hash 0 uses the native default slot. Pass 0 explicitly to name a ped without a slot.",
            "    add: (item_hash: number, slot_hash: number?, ped: (number | string)?) -> (boolean?, string?),",
            "}",
            "",
            "type ViseAnimFlags = {",
            "    LOOP: number,",
            "    HOLD_LAST_FRAME: number,",
            "    UPPER_BODY: number,",
            "    SECONDARY: number,",
            "    ADDITIVE: number,",
            "    UPPER_BODY_ONLY: number,",
            "    BLOCK_IK: number,",
            "}",
            "",
            "type ViseAnimIkFlags = {",
            "    DISABLE_LEG_IK: number,",
            "    DISABLE_ARM_IK: number,",
            "    DISABLE_HEAD_IK: number,",
            "    DISABLE_TORSO_IK: number,",
            "    DISABLE_ALL: number,",
            "}",
            "",
            "type ViseAnimPlayOptions = {",
            "    blend_in: number?,",
            "    blend_out: number?,",
            "    rate: number?,",
            "    duration_ms: number?,",
            "    start_phase: number?,",
            "    weight: number?,",
            "    loop: boolean?,",
            "    hold_last_frame: boolean?,",
            "    upper_body: boolean?,",
            "    secondary: boolean?,",
            "    movable: boolean?,",
            "    additive: boolean?,",
            "    block_ik: boolean?,",
            "    flags: number?,",
            "    secondary_flags: number?,",
            "    ik_flags: number?,",
            "    filter: (string | number)?,",
            "    pos: { x: number?, y: number?, z: number? }?,",
            "    rot: { x: number?, y: number?, z: number? }?,",
            "    auto_request: boolean?,",
            "    timeout: number?,",
            "}",
            "",
            "type ViseAnimPlayResult = {",
            '    status: "playing" | "queued" | "unavailable",',
            "    dict_hash: number,",
            "    clip_hash: number,",
            "}",
            "",
            "type ViseAnimClipEntry = {",
            "    name: string,",
            "    hash32: number,",
            "    duration: number,",
            "}",
            "",
            "type ViseAnimCustomAsset = {",
            "    kind: string,",
            "    name: string,",
            "    hash32: number,",
            "    str_index: number,",
            "    addon: boolean,",
            "    path: string,",
            "    clips: { ViseAnimClipEntry },",
            "}",
            "",
            "type ViseAnimPoseQuat = {",
            "    x: number?,",
            "    y: number?,",
            "    z: number?,",
            "    w: number?,",
            "}",
            "",
            "type ViseAnimPoseVec3 = {",
            "    x: number?,",
            "    y: number?,",
            "    z: number?,",
            "}",
            "",
            "type ViseAnimPoseOptions = {",
            "    rot: ViseAnimPoseQuat?,",
            "    pos: ViseAnimPoseVec3?,",
            "    -- Local XYZ scale. A number is uniform on x, y, and z. The float4 w lane stays as stored.",
            "    scale: (ViseAnimPoseVec3 | number)?,",
            "    weight: number?,",
            "    additive: boolean?,",
            "    -- Milliseconds. 0 (the default) stays until clear or unload.",
            "    ttl: number?,",
            "}",
            "",
            "type ViseAnimPoseApi = {",
            '    -- Bone is a lowercase JOAAT32 name ("skel_r_upperarm") or a u32 hash.',
            "    -- Ped is a non-zero number or a hex string. Options need rot, pos, or scale.",
            '    -- False plus "anim pose service unavailable" when the host has not bound vise.anim_pose.v1.',
            "    set: (ped: number | string, bone: number | string, opts: ViseAnimPoseOptions?) -> (boolean, string?),",
            "    clear: (ped: number | string) -> (boolean, string?),",
            "    -- Drops every override this script published.",
            "    clear_all: () -> (boolean, string?),",
            "    is_available: () -> boolean,",
            "}",
            "",
            "type ViseAnimGraphSignal = {",
            "    -- JOAAT32 from the MoVE definition table.",
            "    hash: number,",
            '    -- "bool", "float", "int", "hash", "request", or "type_<n>".',
            "    kind: string?,",
            "    -- Set only when the registration payload carried a name. A mounted .mrf does not.",
            "    name: string?,",
            "}",
            "",
            "type ViseAnimGraphAsset = {",
            "    kind: string,",
            "    name: string,",
            "    hash32: number,",
            "    str_index: number,",
            "    addon: boolean,",
            "    path: string,",
            "    clips: { ViseAnimClipEntry },",
            "    -- Header name hash at .mrf +0x14. Present once the file parsed.",
            "    name_hash: number?,",
            "    -- MoVE container version. 19 for a parsed v19 graph.",
            "    version: number?,",
            "    -- Sum of StateMachine child counts. Omitted when the file has no StateMachine.",
            "    state_count: number?,",
            "    signal_count: number?,",
            "    signals: { ViseAnimGraphSignal }?,",
            "}",
            "",
            "type ViseAnimGraphApi = {",
            "    list: () -> { ViseAnimGraphAsset },",
            "    -- File stem, or a hex hash of hash32 or the MoVE name_hash. Nil when nothing is mounted under that key.",
            "    -- A non-string raises.",
            "    info: (name_or_hash: string) -> ViseAnimGraphAsset?,",
            "    has: (graph: string | number) -> boolean,",
            "    send_signal: (ped: number | string, signal: string | number) -> boolean,",
            "    trigger_event: (ped: number | string, event_hash: string | number) -> boolean,",
            "    set_bool: (ped: number | string, key: string | number, value: boolean, scope: number?) -> boolean,",
            "    set_float: (ped: number | string, key: string | number, value: number, scope: number?) -> boolean,",
            "    set_int: (ped: number | string, key: string | number, value: number, scope: number?) -> boolean,",
            "    set_hash: (ped: number | string, key: string | number, value: string | number, scope: number?) -> boolean,",
            "    get_bool: (ped: number | string, key: string | number) -> boolean,",
            "    get_float: (ped: number | string, key: string | number) -> number | boolean,",
            "    get_int: (ped: number | string, key: string | number) -> number | boolean,",
            "    get_hash: (ped: number | string, key: string | number) -> number | boolean,",
            "    request_transition: (ped: number | string, state: string | number, force: boolean?) -> boolean,",
            "}",
            "",
            "type ViseAnimApi = {",
            "    flags: ViseAnimFlags,",
            "    ik_flags: ViseAnimIkFlags,",
            "    pose: ViseAnimPoseApi,",
            "    graph: ViseAnimGraphApi,",
            "    hash: (value: string | number) -> number,",
            "    dict_exists: (dict: string | number) -> boolean,",
            "    request_dict: (dict: string | number) -> boolean,",
            "    has_dict_loaded: (dict: string | number) -> boolean,",
            "    release_dict: (dict: string | number) -> boolean,",
            "    play: (entity: number | string, dict: string | number, clip: string | number, opts: ViseAnimPlayOptions?) -> ViseAnimPlayResult,",
            "    stop: (entity: number | string, dict: (string | number)?, clip: (string | number)?, blend_out: number?) -> boolean,",
            "    is_playing: (entity: number | string, dict: string | number, clip: string | number, task_flag: number?) -> boolean,",
            "    list_custom: () -> { ViseAnimCustomAsset },",
            "}",
            "",
            "type ViseVehicleAddon = {",
            "    id: string,",
            "    name: string,",
            "    -- Internal model id. The session index uses the same text as `id`.",
            "    model: string,",
            "    -- model_hash64(id): sixteen lowercase hex digits. A u64 does not fit in a Luau number.",
            "    hash: string,",
            "    maker: string,",
            "    category: string,",
            "    -- Generic path of the addons.tsv file this record was read from.",
            "    path: string,",
            "}",
            "",
            "type ViseVehicleAddonsApi = {",
            "    -- Vehicle Forge add-ons from VehicleForge/addons.tsv under mods/stream (or [vfs] stream_dir",
            "    -- in vise-vfs.ini), falling back in a live Windows game session to %LOCALAPPDATA%/VehicleForge/addons.tsv.",
            "    -- The legacy VehicleSDKStudio/addons.tsv file is used only when the current index is absent.",
            "    list: () -> { ViseVehicleAddon },",
            "    -- Model id, display name, sixteen hex digits, a 0x hash, or an exact integer up to 2^53.",
            "    has: (model_or_hash: string | number) -> boolean,",
            "}",
            "",
            "type ViseShopObservedCollection = {",
            "    -- Collection slot, 0..4.",
            "    collection_id: number,",
            "    -- Monotonic id of this observation. The last table entry is the newest retained one.",
            "    sequence: number,",
            "    -- Packed 9-bit filter mask. 0 matches every vise.shop registration.",
            "    filter_hash: number,",
            "    -- Stock item count when the collection was created.",
            "    item_count: number,",
            "    -- 48 raw filter bytes, each 0..255, in the order the game passed them.",
            "    filter_bytes: { number },",
            "    -- Stock item hashes sampled from the collection, at most 16.",
            "    sample_hashes: { number },",
            "}",
            "",
            "type ViseShopItemOptions = {",
            "    -- 0 (the default) injects into every weapon or shop collection.",
            "    -- A non-zero value must be fully present in the collection's packed filter bits.",
            "    filter_mask: number?,",
            "    -- -1 (the default) keeps the stock price.",
            "    price: number?,",
            "    -- Defaults to true. Forces _ITEMDATABASE_IS_ITEM_BLOCKED to report the item as unblocked.",
            "    force_unlock: boolean?,",
            "    -- Optional category. A string is hashed with the same JOAAT32 vise.joaat uses.",
            "    category: (number | string)?,",
            "}",
            "",
            "type ViseShopApi = {",
            "    -- True once the 1.0.2.1 shop prologues have been verified.",
            "    -- Hooks stay unpatched until the first add_item from any script.",
            "    is_available: () -> boolean,",
            "    -- Registers one item for this script. A string is a JOAAT32 name, not a hex literal.",
            "    -- Registrations are removed on hot-reload and unload. False plus a status",
            "    -- when the hash is refused or the catalog bridge is not bound.",
            "    add_item: (item_hash: number | string, opts: ViseShopItemOptions?) -> (boolean, string?),",
            "    remove_item: (item_hash: number | string) -> (boolean, string?),",
            "    -- Drops every item this script registered.",
            "    clear: () -> (boolean, string?),",
            "    -- How many shop collections are retained in the 16-entry ring (0..16).",
            "    observed_count: () -> number,",
            "    -- Newest retained shop collections, oldest of that window first, at most 16.",
            "    -- Empty when the catalog bridge has no snapshot entry.",
            "    observed_collections: () -> { ViseShopObservedCollection },",
            "}",
            "",
            "type ViseWheelItemOptions = {",
            "    -- Required. A string is a JOAAT32 name, not a hex literal. 0 is refused.",
            "    item_id: number | string,",
            "    -- 0 (the default) clones weaponspec_tool_camera_default (0xA6023444).",
            "    template_id: (number | string)?,",
            "    icon_hash: (number | string)?,",
            "    model_hash: (number | string)?,",
            "    -- Optional display name. Empty keeps the template name.",
            "    -- A custom name is stored as text label VISE_WHEEL_ plus eight uppercase hex digits of the item id.",
            "    name: string?,",
            "}",
            "",
            "type ViseWheelItem = {",
            "    item_id: number,",
            "    template_id: number,",
            "    icon_hash: number,",
            "    model_hash: number,",
            "    name_label: number,",
            "    name: string?,",
            "}",
            "",
            "type ViseItemApi = {",
            "    -- True once the 1.0.2.1 wheel catalogs can be read.",
            "    is_available: () -> boolean,",
            "    -- Clones one template row into the four wheel catalogs. The same id again is success",
            "    -- and does not change the first registration. False plus a status when refused",
            "    -- or the bridge is not bound. Rows stay until VISE shuts down.",
            "    register_wheel_item: (opts: ViseWheelItemOptions) -> (boolean, string?),",
            "    is_registered: (item_id: number | string) -> boolean,",
            "    list_registered: () -> { ViseWheelItem },",
            "}",
            "",
            "type ViseWeaponAmmoSlot = {",
            "    slot_hash: number,",
            "    -- 0 when the slot has no ammo entry, as on Combat Knife.",
            "    ammo_hash: number,",
            "}",
            "",
            "type ViseWeaponEntry = {",
            "    hash: number,",
            "    group_hash: number,",
            "    -- Known GROUP_* name. Nil when the live hash is not in the verified table.",
            "    group: string?,",
            "    -- Ammo hash of slot 0, or 0 when the weapon has no ammo.",
            "    default_ammo: number,",
            "    ammo_slots: { ViseWeaponAmmoSlot },",
            "}",
            "",
            "type ViseWeaponCatalog = {",
            "    available: boolean,",
            "    count: number,",
            "    capacity: number,",
            "    weapons: { ViseWeaponEntry },",
            "}",
            "",
            "type ViseAmmoEntry = {",
            "    hash: number,",
            "    -- Inner kind byte at ammo inner +0x20. Nil when that byte cannot be read.",
            "    kind: number?,",
            "}",
            "",
            "type ViseAmmoCatalog = {",
            "    available: boolean,",
            "    count: number,",
            "    capacity: number,",
            "    ammo: { ViseAmmoEntry },",
            "}",
            "",
            "type ViseWeaponRegisterOptions = {",
            "    -- Required new weapon hash (CWeaponInfo key). A string is a JOAAT32 name",
            "    -- hashed with vise.joaat (not a hex literal); a number is the u32 hash. 0 is refused.",
            "    name: number | string,",
            "    -- Optional new weaponspec/item hash (weaponspec catalog key and item hash).",
            "    -- Defaults to the name hash. A string is hashed with JOAAT32.",
            "    spec: (number | string)?,",
            "    -- Required stock weapon or weaponspec hash/name to clone. Pass a",
            '    -- weaponspec name string (for example "weaponspec_melee_machete_default")',
            "    -- to also auto-detect its stock icon key for the icon swap.",
            "    template: number | string,",
            "    -- Optional display name (1..255 UTF-8 bytes, no control characters), served",
            "    -- for the new weaponspec label, the item UI name label and dropped pickups.",
            "    label: string?,",
            "    -- Optional icon. A plain string is the icon texture name (hashed with MM3-64",
            '    -- x64-128, the texture-pool key); a "0x..." string or number is an explicit',
            "    -- 64-bit key; false keeps the template icon.",
            "    icon: (string | number | boolean)?,",
            "    -- Optional stock icon texture name/key to swap inside the cloned item UI raw",
            "    -- records. When omitted, a weaponspec template name string is used automatically.",
            "    template_icon: (string | number | boolean)?,",
            "    -- Optional, default true. Dropped pickups are native and carry the new",
            "    -- weapon/spec hash, label and icon; false is refused on 1.0.2.1.",
            "    droppable: boolean?,",
            "}",
            "",
            "type ViseWeaponRegistration = {",
            "    weapon_hash: number,",
            "    spec_hash: number,",
            "    -- Same as spec_hash: the ITEMDATABASE item hash for this weapon.",
            "    item_hash: number,",
            "    template_weapon_hash: number,",
            "    template_spec_hash: number,",
            "    -- Display name (nil when the template label is kept).",
            "    label: string?,",
            "    -- Text hash holding the item name label (0 when no label was given).",
            "    label_text: number,",
            "    -- Icon texture name passed in the request (nil when none).",
            "    icon: string?,",
            '    -- New icon texture key as "0x..." text (nil when the template icon is kept).',
            "    icon_key: string?,",
            '    -- Stock icon key that the cloned UI records held (as "0x..." text; nil when not known).',
            "    template_icon_key: string?,",
            "    -- Number of 8-byte stock icon keys replaced in the cloned item UI raw records.",
            "    icon_swapped: number,",
            "    droppable: boolean,",
            "}",
            "",
            "type ViseWeaponApi = {",
            "    -- True when the live 1.0.2.1 weapon and ammo catalogs can be read.",
            "    is_available: () -> boolean,",
            "    catalog: () -> ViseWeaponCatalog,",
            "    -- Weapon hash, or a name hashed with the same JOAAT32 vise.joaat uses.",
            "    -- Nil when the catalog is unavailable or the weapon is absent.",
            "    find: (key: number | string) -> ViseWeaponEntry?,",
            "    ammo_catalog: () -> ViseAmmoCatalog,",
            "    -- Nil when the catalog is unavailable, the weapon is absent, or it has no ammo.",
            "    default_ammo: (key: number | string) -> number?,",
            "    -- True once the weapon registration bridge and 1.0.2.1 catalogs are available.",
            "    can_register: () -> boolean,",
            "    -- Registers a new standalone weapon: clones a stock template's CWeaponInfo and",
            "    -- weaponspec rows under the new weapon/spec hashes, publishes both sorted",
            "    -- catalogs, clones the template item record/UI data, serves the label and swaps",
            "    -- the icon key. Returns (true, registration) on success, or (false, reason).",
            "    -- The same request again is success and keeps the first registration. Rows stay",
            "    -- until VISE shuts down. Call from a script tick on the game script thread.",
            "    register: (opts: ViseWeaponRegisterOptions) -> (boolean, ViseWeaponRegistration | string?),",
            "    -- Hash of a registered weapon or weaponspec/item; a string is hashed with JOAAT32.",
            "    is_registered: (key: number | string) -> boolean,",
            "    registered_count: () -> number,",
            "    list_registered: () -> { ViseWeaponRegistration },",
            "}",
            "",
            "type ViseMod = {",
            "    -- Package id; equals the `packages/<id>/` folder name.",
            "    id: string,",
            "    -- Display name from the manifest (`id` when the manifest omits it).",
            "    name: string,",
            "    -- Free-form version string from the manifest (empty when omitted).",
            "    version: string,",
            '    -- Package-relative entry path, for example "scripts/main.luau".',
            "    entry: string,",
            "}",
            "",
            "type ViseApi = {",
            "    -- Read-only package identity; nil for flat scripts (absent outside packages).",
            "    mod: ViseMod?,",
            "    -- Writes a UTF-8 message (max 256 bytes) to the VISE host log sink.",
            "    log: (message: string) -> (),",
            "    -- Registers a coroutine tick handler during script initialization (up to 8 per script).",
            "    on_tick: (callback: (dt_seconds: number) -> ()) -> (),",
            "    -- Registers a cleanup handler (up to 8 per script, at any time). Handlers run once, newest first,",
            "    -- when the script is replaced by a reload, removed from the scripts folder, or released at shutdown.",
            "    -- Natives work for \"reload\" and \"removed\" (both run on the script tick), not for \"shutdown\".",
            "    on_unload: (callback: (reason: \"reload\" | \"removed\" | \"shutdown\") -> ()) -> (),",
            "    -- Yields the current tick handler for 0..60000 ms of positive host tick time.",
            "    wait: (ms: number) -> (),",
            "    -- Computes the case-insensitive ASCII Jenkins One-At-A-Time uint32 hash (RAGE convention).",
            "    joaat: (text: string) -> number,",
            "    -- Computes the case-sensitive literal Jenkins One-At-A-Time uint32 hash (parEnumData keys).",
            "    joaat_lit: (text: string) -> number,",
            '    -- Computes the GTA VI 1.0.2.1 lowercase MurmurHash3-x64-128 low 64-bit hash (seed = 0),',
            '    -- returned as an exact uppercase "0x%016llX" hex string (lossless for u64 native args).',
            "    mm3_64: (text: string) -> string,",
            "    -- Returns VISE runtime version, ABI major/minor, and script engine identifier.",
            "    version: () -> ViseVersionInfo,",
            '    -- Returns the host platform identifier ("windows", "linux", or "unknown").',
            "    platform: () -> VisePlatform,",
            "    -- Returns a live snapshot of runtime tick, script, listener, timer, and storage telemetry.",
            "    stats: () -> ViseRuntimeStats,",
            "    time: ViseTimeApi,",
            "    perf: VisePerfApi,",
            "    hot: ViseHotApi,",
            "    exports: ViseExportsApi,",
            "    native: ViseNativeApi,",
            "    memory: ViseMemoryApi,",
            "    input: ViseInputApi,",
            "    events: ViseEventsApi,",
            "    timer: ViseTimerApi,",
            "    storage: ViseStorageApi,",
            "    audio: ViseAudioApi,",
            "    menu: ViseMenuApi,",
            "    ui: ViseUiApi,",
            "    gameui: ViseGameUiApi,",
            "    story: ViseStoryApi,",
            "    subtitle: ViseSubtitleApi,",
            "    wardrobe: ViseWardrobeApi,",
            "    anim: ViseAnimApi,",
            "    vehicle_addons: ViseVehicleAddonsApi,",
            "    shop: ViseShopApi,",
            "    item: ViseItemApi,",
            "    weapon: ViseWeaponApi,",
            "    spawn: ViseSpawnApi,",
            "}",
            "",
            "-- Yields the current tick handler for 0..60000 ms of positive host tick time.",
            "-- Alias for vise.wait(ms); WAIT(0) yields until the next tick.",
            "declare function WAIT(ms: number): ()",
            "",
            "-- Sandboxed module loader: require(\"name\") resolves <scripts_dir>/lib/<name>.luau;",
            "-- inside a package, require(\"@/name\") resolves <package>/scripts/lib/<name>.luau.",
            "-- Caches loaded modules per VM, rejects path traversal, and guards circular requires.",
            "declare function require(module_name: string): any",
            "",
            "-- Read-only global VISE runtime API table.",
            "declare vise: ViseApi",
            "",
        ]
    )
    return "\n".join(lines), total_autocomplete


def write_text_lf(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(content)


DEFAULT_VI_NATIVES_PATH = Path(r"F:\temp\gta6_re\vi-natives.json")
DEFAULT_HANDLERS_PATH = Path(r"F:\temp\gta6_re\handlers.tsv")

CPP_CONST_RE = re.compile(
    r"^\s*inline\s+constexpr\s+std::uint64_t\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(0x[0-9A-Fa-f]{16})ULL;"
)
CPP_NS_OPEN_RE = re.compile(r"^\s*namespace\s+([A-Za-z_][A-Za-z0-9_]*)\s*\{")
CPP_NS_CLOSE_RE = re.compile(r"^\s*\}\s*//\s*namespace\s+([A-Za-z_][A-Za-z0-9_]*)")
LUAU_NATIVE_NAME_RE = re.compile(r'"([A-Z][A-Z0-9_]*::[A-Z0-9_]+)"')

# VISE host-provided built-in natives (not in profiles/natives.*.json).
VISE_BUILTIN_NATIVE_NAMES: tuple[str, ...] = (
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
    "VISE::_FLOW_STATUS",
    "VISE::_FLOW_IS_RUNNING",
    "VISE::_FLOW_ACTIVE_COUNT",
    "VISE::_FLOW_ACTIVE_NODE",
    "VISE::_FLOW_REFRESH",
    "VISE::_FLOW_PASS_NODE",
    "VISE::_IS_MISSION_ACTIVE",
    "VISE::_STORY_SAVE_WRITE_COUNT",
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
)


def verify_committed_outputs(
    out_json: Path,
    out_hpp: Path,
    out_luau: Path,
) -> tuple[int, int, int]:
    """Standalone CI verification when external RE inputs are absent."""
    for path in (out_json, out_hpp, out_luau):
        if not path.is_file():
            raise FileNotFoundError(f"Missing committed native artifact: {path}")

    json_text = out_json.read_text(encoding="utf-8")
    if len(json_text.encode("utf-8")) > MAX_NATIVE_MAP_JSON_BYTES:
        raise ValueError(f"{out_json} exceeds {MAX_NATIVE_MAP_JSON_BYTES} bytes")

    doc = json.loads(json_text)
    if doc.get("schema") != SCHEMA_ID:
        raise ValueError(f"{out_json}: unexpected schema {doc.get('schema')!r}")
    if doc.get("build") != BUILD_ID:
        raise ValueError(f"{out_json}: unexpected build {doc.get('build')!r}")

    raw_natives = doc.get("natives")
    if not isinstance(raw_natives, list) or len(raw_natives) < 6829:
        raise ValueError(
            f"{out_json}: expected >= 6829 natives, found {len(raw_natives) if isinstance(raw_natives, list) else type(raw_natives).__name__}"
        )

    entries: list[SyncedNative] = []
    json_names: set[str] = set()
    for item in raw_natives:
        if not isinstance(item, dict):
            raise ValueError(f"{out_json}: native entry must be an object")
        h = parse_hex_int(str(item.get("hash", "")), 64, "natives JSON hash")
        rva = parse_hex_int(str(item.get("rva", "")), 32, "natives JSON rva")
        full_name = str(item.get("name", ""))
        if "::" not in full_name:
            raise ValueError(f"{out_json}: invalid canonical name {full_name!r}")
        ns, name = full_name.split("::", 1)
        if not ns or not name:
            raise ValueError(f"{out_json}: invalid canonical name {full_name!r}")
        json_names.add(full_name)
        entries.append(
            SyncedNative(
                hash_val=h,
                rva_val=rva,
                upstream_ns=ns,
                upstream_name=name,
                json_ns=ns,
                json_name=name,
                confidence="",
            )
        )

    validate_catalog(entries)

    # Verify deterministic JSON serialization matches the committed file.
    if json_text != build_native_map_json(entries):
        raise ValueError(f"{out_json} is not canonically formatted/sorted")

    # Verify sdk/include/vise_natives.hpp contains every hash and compat alias.
    hpp_text = out_hpp.read_text(encoding="utf-8")
    if f'inline constexpr const char* kBuild = "{BUILD_ID}";' not in hpp_text:
        raise ValueError(f"{out_hpp}: missing or mismatched kBuild")
    if f"inline constexpr std::size_t kNativeCount = {len(entries)}u;" not in hpp_text:
        raise ValueError(f"{out_hpp}: missing or mismatched kNativeCount ({len(entries)}u)")

    hpp_hashes: set[int] = set()
    hpp_by_ns_name: dict[tuple[str, str], int] = {}
    current_ns: str | None = None
    const_count = 0
    for line in hpp_text.splitlines():
        m_open = CPP_NS_OPEN_RE.match(line)
        if m_open:
            current_ns = m_open.group(1)
            continue
        if CPP_NS_CLOSE_RE.match(line):
            current_ns = None
            continue
        m_const = CPP_CONST_RE.match(line)
        if m_const:
            ident = m_const.group(1)
            h_val = int(m_const.group(2), 16)
            hpp_hashes.add(h_val)
            const_count += 1
            if current_ns is not None:
                hpp_by_ns_name[(current_ns, ident)] = h_val

    json_hashes = {e.hash_val for e in entries}
    missing_in_hpp = json_hashes - hpp_hashes
    if missing_in_hpp:
        sample = [f"0x{h:016X}" for h in sorted(missing_in_hpp)[:5]]
        raise ValueError(f"{out_hpp}: missing {len(missing_in_hpp)} hashes from JSON (e.g. {sample})")
    extra_in_hpp = hpp_hashes - json_hashes
    if extra_in_hpp:
        sample = [f"0x{h:016X}" for h in sorted(extra_in_hpp)[:5]]
        raise ValueError(f"{out_hpp}: contains {len(extra_in_hpp)} hashes absent from JSON (e.g. {sample})")

    for compat_hash, (c_ns, c_name) in COMPAT_JSON_NAME_OVERRIDES.items():
        if compat_hash in json_hashes:
            key = (sanitize_cpp_identifier(c_ns), sanitize_cpp_identifier(c_name))
            if hpp_by_ns_name.get(key) != compat_hash:
                raise ValueError(f"{out_hpp}: missing compat alias {key[0]}::{key[1]} -> 0x{compat_hash:016X}")

    for bin_hash, (b_ns, b_name) in BINARY_VERIFIED_NAME_OVERRIDES.items():
        if bin_hash in json_hashes:
            key = (sanitize_cpp_identifier(b_ns), sanitize_cpp_identifier(b_name))
            if hpp_by_ns_name.get(key) != bin_hash:
                raise ValueError(f"{out_hpp}: mismatched binary-verified name {key[0]}::{key[1]} -> 0x{bin_hash:016X}")

    # Verify sdk/luau/vise.d.luau declarations and full-catalog native autocomplete names.
    luau_text = out_luau.read_text(encoding="utf-8")
    for marker in (
        "declare vise: ViseApi",
        "declare function WAIT(ms: number): ()",
        "declare function require(module_name: string): any",
        "type ViseVersionInfo =",
        "type ViseRuntimeStats =",
        "type ViseTimerApi =",
        "type ViseNativeSignature =",
        "type ViseBuiltinNativeName =",
        "type ViseGameUiApi =",
        "type ViseNative_PLAYER =",
    ):
        if marker not in luau_text:
            raise ValueError(f"{out_luau}: missing required declaration marker {marker!r}")

    luau_names = set(LUAU_NATIVE_NAME_RE.findall(luau_text))
    if not luau_names:
        raise ValueError(f"{out_luau}: no native names found in autocomplete union")
    unknown_luau_names = luau_names - json_names - set(VISE_BUILTIN_NATIVE_NAMES)
    if unknown_luau_names:
        sample = sorted(unknown_luau_names)[:5]
        raise ValueError(
            f"{out_luau}: contains {len(unknown_luau_names)} names absent from {out_json.name} (e.g. {sample})"
        )
    missing_luau_names = (json_names | set(VISE_BUILTIN_NATIVE_NAMES)) - luau_names
    if missing_luau_names:
        sample = sorted(missing_luau_names)[:5]
        raise ValueError(
            f"{out_luau}: missing {len(missing_luau_names)} catalog or built-in natives (e.g. {sample})"
        )

    return len(entries), const_count, len(luau_names)


def load_entries_from_native_map_json(out_json: Path) -> list[SyncedNative]:
    """Reconstruct SyncedNative records from the committed profiles/natives.1.0.2.1.json."""
    doc = json.loads(out_json.read_text(encoding="utf-8"))
    entries: list[SyncedNative] = []
    for item in doc.get("natives", []):
        full_name = item["name"]
        ns, short_name = full_name.split("::", 1)
        h_val = int(item["hash"], 16)
        rva_val = int(item["rva"], 16)
        entries.append(
            SyncedNative(
                hash_val=h_val,
                rva_val=rva_val,
                upstream_ns=ns,
                upstream_name=short_name,
                json_ns=ns,
                json_name=short_name,
                confidence="verified-high",
            )
        )
    return entries


def main(argv: list[str]) -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description="Sync VISE GTA VI 1.0.2.1 natives with ragetools/vi-natives."
    )
    parser.add_argument(
        "--vi-natives",
        type=Path,
        default=DEFAULT_VI_NATIVES_PATH,
        help="Path to ragetools/vi-natives vi-natives.json",
    )
    parser.add_argument(
        "--handlers",
        type=Path,
        default=DEFAULT_HANDLERS_PATH,
        help="Path to 1.0.2.1 handlers.tsv with verified handler RVAs",
    )
    parser.add_argument(
        "--patches-json",
        type=Path,
        default=repo_root / "docs" / "ragetools-pr-patches.json",
        help="Path to binary-verified ABI audit patches JSON for Luau annotations",
    )
    parser.add_argument(
        "--out-json",
        type=Path,
        default=repo_root / "profiles" / "natives.1.0.2.1.json",
        help="Output path for vise.native_map.v1 JSON catalog",
    )
    parser.add_argument(
        "--out-hpp",
        type=Path,
        default=repo_root / "sdk" / "include" / "vise_natives.hpp",
        help="Output path for C++20 native hash header",
    )
    parser.add_argument(
        "--out-luau",
        type=Path,
        default=repo_root / "sdk" / "luau" / "vise.d.luau",
        help="Output path for Luau LSP declaration file",
    )
    parser.add_argument(
        "--luau-only",
        action="store_true",
        help="Regenerate only sdk/luau/vise.d.luau from committed profiles/natives.1.0.2.1.json and patches JSON.",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify existing output files match generated output without writing.",
    )
    parser.add_argument(
        "--standalone",
        action="store_true",
        help="Verify committed repo outputs against each other without external RE inputs (requires --check).",
    )
    args = parser.parse_args(argv)

    patches_by_hash = load_abi_patches(args.patches_json)

    if args.luau_only:
        entries = load_entries_from_native_map_json(args.out_json)
        luau_text, luau_autocomplete_count = build_luau_definitions(entries, patches_by_hash)
        if args.check:
            if not args.out_luau.exists() or args.out_luau.read_text(encoding="utf-8") != luau_text:
                print(f"ERROR: Out-of-date generated file: {args.out_luau}", file=sys.stderr)
                return 1
            print(f"OK: {args.out_luau} is up to date ({luau_autocomplete_count} natives).")
            return 0
        write_text_lf(args.out_luau, luau_text)
        print(
            f"Generated {args.out_luau} ({luau_autocomplete_count} verified natives, "
            f"{len(luau_text.encode('utf-8')):,} bytes)."
        )
        return 0

    using_default_inputs = (
        args.vi_natives == DEFAULT_VI_NATIVES_PATH and args.handlers == DEFAULT_HANDLERS_PATH
    )
    inputs_present = args.vi_natives.is_file() and args.handlers.is_file()

    if args.check and (args.standalone or (using_default_inputs and not inputs_present)):
        n_natives, n_consts, n_luau = verify_committed_outputs(
            args.out_json, args.out_hpp, args.out_luau
        )
        print(
            f"OK: All 3 committed native artifacts verified (standalone CI check; "
            f"{n_natives} natives, {n_consts} C++ constants, {n_luau} Luau names)."
        )
        return 0

    handlers = load_handlers_tsv(args.handlers)
    entries, stats = load_and_crossref(args.vi_natives, handlers)
    validate_catalog(entries)

    json_text = build_native_map_json(entries)
    hpp_text, cpp_ns_count, compat_alias_count = build_cpp_header(entries)
    luau_text, luau_autocomplete_count = build_luau_definitions(entries, patches_by_hash)

    outputs = [
        (args.out_json, json_text),
        (args.out_hpp, hpp_text),
        (args.out_luau, luau_text),
    ]

    if args.check:
        mismatched = []
        for path, expected in outputs:
            if not path.exists() or path.read_text(encoding="utf-8") != expected:
                mismatched.append(str(path))
        if mismatched:
            print(f"ERROR: Out-of-date generated files: {mismatched}", file=sys.stderr)
            return 1
        print(f"OK: All {len(outputs)} generated files are up to date ({len(entries)} natives).")
        return 0

    for path, content in outputs:
        write_text_lf(path, content)

    print(
        f"Synced {len(entries)} verified 1.0.2.1 natives across {cpp_ns_count} namespaces "
        f"(upstream={stats['upstream_total']}, skipped_not_in_handlers={stats['skipped_not_in_handlers']}, "
        f"rva_mismatches={stats['rva_mismatches']}, disambiguated={stats['disambiguated_names']}, "
        f"compat_overrides={stats['compat_overrides']}, cpp_compat_aliases={compat_alias_count}, "
        f"luau_autocomplete={luau_autocomplete_count})."
    )
    print(f"  JSON : {args.out_json} ({len(json_text.encode('utf-8')):,} bytes)")
    print(f"  C++20: {args.out_hpp} ({len(hpp_text.encode('utf-8')):,} bytes)")
    print(f"  Luau : {args.out_luau} ({len(luau_text.encode('utf-8')):,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
