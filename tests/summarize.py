#!/usr/bin/env python3
"""Turn Vortex JUnit XML reports into a Markdown test summary.

Usage:
    python3 tests/summarize.py --reports <dir> [--out-md FILE] [--out-json FILE]
                               [--failures-only]

The report directory is searched recursively for files named report-*.xml
(CI uploads one per platform, e.g. dist/test-report-ubuntu-latest/).

Exit code is always 0: this script is a reporter, not a gate.
"""
import argparse
import glob
import json
import os
import sys
import xml.etree.ElementTree as ET


def find_reports(root):
    patterns = [
        os.path.join(root, "report-*.xml"),
        os.path.join(root, "**", "report-*.xml"),
    ]
    found = []
    for pat in patterns:
        found.extend(glob.glob(pat, recursive=True))
    return sorted(set(found))


def platform_of(path):
    parent = os.path.basename(os.path.dirname(path))
    if parent.startswith("test-report-"):
        return parent[len("test-report-"):]
    stem = os.path.basename(path)
    if stem.startswith("report-") and stem.endswith(".xml"):
        return stem[len("report-"):-len(".xml")]
    return parent or "local"


def parse_report(path):
    platform = platform_of(path)
    try:
        root = ET.parse(path).getroot()
    except Exception as exc:  # noqa: BLE001 - a corrupt report must not hide the rest
        return {"platform": platform, "total": 0, "passed": 0, "failed": 0,
                "skipped": 0, "issues": [
                    {"platform": platform, "test": "<report>",
                     "message": "unreadable report", "detail": str(exc)}]}

    suites = [root] if root.tag == "testsuite" else root.findall("testsuite")
    total = failed = skipped = 0
    for suite in suites:
        total += int(suite.get("tests") or 0)
        failed += int(suite.get("failures") or 0)
        skipped += int(suite.get("skipped") or 0)

    issues = []
    for case in root.iter("testcase"):
        failure = case.find("failure")
        if failure is None:
            failure = case.find("error")
        if failure is None:
            continue
        detail = (failure.text or "").strip().replace("\r", " ").replace("\n", " ")
        issues.append({
            "platform": platform,
            "test": case.get("name") or "?",
            "message": (failure.get("message") or "").strip() or "failed",
            "detail": detail[:400],
        })

    return {"platform": platform, "total": total, "passed": total - failed - skipped,
            "failed": failed, "skipped": skipped, "issues": issues}


def render(results, failures_only=False):
    lines = []
    if not failures_only:
        lines += ["### \U0001F9EA Test status", ""]
        if results:
            lines += ["| Platform | Tests | Passed | Failed | Skipped |",
                      "| --- | ---: | ---: | ---: | ---: |"]
            for r in results:
                lines.append(f"| {r['platform']} | {r['total']} | {r['passed']} | "
                             f"{r['failed']} | {r['skipped']} |")
        else:
            lines.append("_No test reports were produced by this run._")
        lines.append("")

    issues = [i for r in results for i in r["issues"]]
    if not failures_only:
        lines += ["#### Known issues / failing tests", ""]
    if issues:
        for issue in issues:
            detail = f" — {issue['detail']}" if issue["detail"] else ""
            lines.append(f"- **[{issue['platform']}] `{issue['test']}`** — "
                         f"{issue['message']}{detail}")
    elif not failures_only:
        lines.append("- None \U0001F389")
    return "\n".join(lines).rstrip() + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reports", default=".")
    ap.add_argument("--out-md", default="")
    ap.add_argument("--out-json", default="")
    ap.add_argument("--failures-only", action="store_true")
    args = ap.parse_args()

    results = [parse_report(p) for p in find_reports(args.reports)]
    text = render(results, failures_only=args.failures_only)

    if args.out_md:
        with open(args.out_md, "w", encoding="utf-8") as fh:
            fh.write(text)
    if args.out_json:
        payload = {"platforms": results,
                   "totals": {
                       "tests": sum(r["total"] for r in results),
                       "failed": sum(r["failed"] for r in results),
                       "skipped": sum(r["skipped"] for r in results),
                   }}
        with open(args.out_json, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, ensure_ascii=False, indent=2)
    sys.stdout.write(text)


if __name__ == "__main__":
    main()
