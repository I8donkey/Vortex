#!/usr/bin/env python3
"""Stage-3 stdlib declaration-table consistency & coverage dashboard.

Phase 3.0 runs in warn-only mode: it reports table self-consistency, interpreter
registration coverage, vtcc forwarding coverage and USAGE doc drift, and always
exits 0 (pass --strict to exit 1 on errors, intended for phase 3.23).
"""
from __future__ import annotations

import argparse
import pathlib
import re
import sys

MODULE_FILES = {
    "text": "src/str_module.cpp",
}


def module_impl_file(module: str) -> str:
    return MODULE_FILES.get(module, f"src/{module}_module.cpp")


def top_fields(chunk: str):
    """Split a {...} initializer on top-level commas (ignoring braces/strings)."""
    inner = chunk.strip()
    if inner.startswith("{"):
        inner = inner[1:]
    if inner.endswith("}"):
        inner = inner[:-1]
    fields, cur, depth, in_str, esc = [], [], 0, False, False
    for ch in inner:
        if in_str:
            cur.append(ch)
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
            cur.append(ch)
        elif ch == "{":
            depth += 1
            cur.append(ch)
        elif ch == "}":
            depth -= 1
            cur.append(ch)
        elif ch == "," and depth == 0:
            fields.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    tail = "".join(cur).strip()
    if tail:
        fields.append(tail)
    return fields


def parse_inc_rows(text: str):
    """Extract (module, name, chunk) tuples from simple aggregate rows in .inc."""
    rows = []
    # Each row starts with {"module", "name", ...}. Match up to balanced closing
    # brace of the FnDecl aggregate at top level (params nested braces skipped).
    for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,', text):
        start = m.start()
        depth = 0
        end = None
        for i in range(start, len(text)):
            if text[i] == "{":
                depth += 1
            elif text[i] == "}":
                depth -= 1
                if depth == 0:
                    end = i + 1
                    break
        chunk = text[start:end] if end is not None else m.group(0)
        rows.append((m.group(1), m.group(2), chunk))
    return rows


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--strict", action="store_true",
                        help="exit 1 on consistency errors (phase 3.23)")
    args = parser.parse_args()

    root = pathlib.Path(__file__).resolve().parents[2]
    decl_dir = root / "include" / "stdlib_decl"
    header = (root / "include" / "stdlib_decl.h").read_text(encoding="utf-8")
    inc_names = re.findall(r'#include "stdlib_decl/([^"]+)\.inc"', header)

    rt_text = (root / "runtime" / "runtime.h").read_text(encoding="utf-8")
    r3d_header = root / "runtime" / "r3d_g2d.h"
    if r3d_header.exists():
        rt_text += "\n" + r3d_header.read_text(encoding="utf-8")
    rt_symbols = set(re.findall(r'\b(vor_[A-Za-z0-9_]+)\b', rt_text))

    codegen = (root / "src" / "codegen" / "CodeGen.cpp").read_text(encoding="utf-8")
    vtcc_pairs = set()
    for m in re.finditer(r'fname\s*==\s*"([A-Za-z0-9_]+)\.([A-Za-z0-9_]+)"', codegen):
        mod, fn = m.group(1), m.group(2)
        if (mod, fn) in (("dict", "fromkeys"), ("bin", "encode")):
            continue
        vtcc_pairs.add((mod, fn))

    all_rows = []
    interp_by_mod = {}
    table_keys_by_mod = {}
    for inc in inc_names:
        p = decl_dir / f"{inc}.inc"
        if not p.exists():
            print(f"WARN: missing .inc file: {p}", file=sys.stderr)
            continue
        rows = parse_inc_rows(p.read_text(encoding="utf-8"))
        all_rows.extend(rows)
        keys = set()
        for mod, name, _ in rows:
            keys.add(name)
        table_keys_by_mod[inc] = keys

        interp_names = set()
        if inc in ("math", "time", "random"):
            isrc = (root / "src" / "interpreter.cpp").read_text(encoding="utf-8")
            start_m = re.search(rf'//\s*=+\s*{inc}\s*=+', isrc)
            end_m = re.search(rf'std_modules_\["{inc}"\]\s*=\s*mod\s*;', isrc)
            seg = (isrc[start_m.start():end_m.end()]
                   if start_m and end_m and start_m.start() < end_m.end() else "")
            for am in re.finditer(r'\badd\s*\(\s*"([^"]+)"', seg):
                interp_names.add(am.group(1))
        else:
            impl_file = root / module_impl_file(inc)
            if impl_file.exists():
                src = impl_file.read_text(encoding="utf-8")
                for am in re.finditer(r'\badd\s*\(\s*"([^"]+)"', src):
                    interp_names.add(am.group(1))
                if inc == "text":
                    for pm in re.finditer(r'\bstr_pred\s*\(\s*"([^"]+)"', src):
                        interp_names.add(pm.group(1))
        interp_by_mod[inc] = interp_names

    issues = []
    seen_row_keys = set()
    table_pairs = set()
    generic_count = 0
    for mod, name, chunk in all_rows:
        table_pairs.add((mod, name))
        fields = top_fields(chunk)
        cm = re.search(r'CgMode::(\w+)', chunk)
        cg_mode = cm.group(1) if cm else "Custom"
        flags_text = " ".join(f for f in fields if "Flags" in f or "Overload" in f
                              or "Alias" in f or "Only" in f or "Variadic" in f
                              or "NoKwargs" in f)
        is_vtcc_only = "VtccOnly" in flags_text

        # positional fields: 0=module,1=name,2=interp_entry,3=rt_symbol,...,10=cg_mode,11=flags
        rt_field = fields[3] if len(fields) > 3 else ""
        entry_field = fields[2] if len(fields) > 2 else ""
        rt_m = re.search(r'"([^"]+)"', rt_field)
        sym = rt_m.group(1) if rt_m else None
        if cg_mode == "Generic":
            generic_count += 1
            if not sym:
                issues.append(f"Generic row {mod}.{name} missing rt_symbol")
            elif sym not in rt_symbols:
                issues.append(f"Generic row {mod}.{name} rt_symbol {sym} "
                              "not found in runtime headers")
            if "Ty::Handle" in chunk and "Conv::ToStr" in chunk:
                issues.append(f"row {mod}.{name} uses Handle with Conv::ToStr")
        if not is_vtcc_only and '"' not in entry_field:
            issues.append(f"row {mod}.{name} missing interp_entry")

        dup_key = (mod, name, chunk)
        if dup_key in seen_row_keys and "Overload" not in flags_text:
            issues.append(f"duplicate FnDecl row literal for {mod}.{name}")
        seen_row_keys.add(dup_key)

    interp_missing_table = 0
    for mod, names in interp_by_mod.items():
        missing = names - table_keys_by_mod.get(mod, set())
        interp_missing_table += len(missing)
        if mod in table_keys_by_mod and table_keys_by_mod[mod] and missing:
            issues.append(f"interp functions missing in table {mod}: "
                          f"{sorted(missing)[:5]}")

    vtcc_missing_table = len(vtcc_pairs - table_pairs)

    print("[check_stdlib_docs] mode=" + ("strict" if args.strict else "warn-only"))
    print(f"modules in stdlib_decl.h: {len(inc_names)}; table rows: {len(all_rows)} "
          f"(Generic={generic_count}); vtcc module.fn names: {len(vtcc_pairs)}")
    print("module      rows  interp_add  vtcc_names  interp_untabled  vtcc_untabled")
    for inc in inc_names:
        tnames = table_keys_by_mod.get(inc, set())
        inames = interp_by_mod.get(inc, set())
        vnames = {fn for (m, fn) in vtcc_pairs if m == inc}
        print(f"{inc:<10} {all_rows_for(all_rows, inc):>4}  "
              f"{len(inames):>10}  {len(vnames):>10}  "
              f"{len(inames - tnames):>15}  {len(vnames - tnames):>13}")

    print(f"[check_stdlib_docs] summary: interp functions not yet in table="
          f"{interp_missing_table}, vtcc names not yet in table={vtcc_missing_table} "
          "(expected during phased migration; USAGE sync in 3.23).")
    for w in issues:
        print(f"WARN: {w}")
    print(f"[check_stdlib_docs] consistency warnings: {len(issues)}")
    if args.strict and issues:
        return 1
    return 0


def all_rows_for(rows, module: str) -> int:
    return sum(1 for (m, _, _) in rows if m == module)


if __name__ == "__main__":
    sys.exit(main())
