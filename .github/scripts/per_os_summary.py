#!/usr/bin/env python3
"""Write per-OS test report blocks (Windows / Linux / macOS) to stdout.

Reads the JSON produced by tests/summarize.py (test_summary.json) so the CI
release job can append clearly separated per-platform sections to the job
summary. A platform with no report still gets a block saying so.
"""
import json
import sys

BLOCKS = [
    ("Windows", "windows-latest"),
    ("Linux", "ubuntu-latest"),
    ("macOS", "macos-latest"),
]


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "test_summary.json"
    try:
        data = json.load(open(path, encoding="utf-8"))
    except Exception as exc:  # noqa: BLE001 - reporter must not crash the job
        print(f"_Unable to read {path}: {exc}_\n")
        return
    by_platform = {p.get("platform"): p for p in data.get("platforms", [])}
    for title, key in BLOCKS:
        p = by_platform.get(key)
        print(f"## 🧪 Test report — {title}")
        print()
        if not p or not p.get("total"):
            print("_No test report was produced by this run._")
            print()
            continue
        print("| Platform | Tests | Passed | Failed | Skipped |")
        print("| --- | ---: | ---: | ---: | ---: |")
        print(f"| {p['platform']} | {p['total']} | {p['passed']} | "
              f"{p['failed']} | {p['skipped']} |")
        print()
        issues = p.get("issues") or []
        if issues:
            print("#### Failing tests")
            print()
            for issue in issues:
                detail = f" — {issue['detail']}" if issue.get("detail") else ""
                print(f"- **`{issue['test']}`** — {issue['message']}{detail}")
            print()
        else:
            print("_No failing tests._")
            print()


if __name__ == "__main__":
    main()
