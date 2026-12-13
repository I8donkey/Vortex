#!/usr/bin/env python3
"""Resolve the next VS Code extension version and write it to package.json.

Reads ``<dir>/package.json``, asks the Visual Studio Marketplace which versions
of the extension are already published, and bumps the patch component until the
candidate is unused. The resulting version is written back to the manifest and
printed on stdout so the workflow can capture it.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys
import urllib.request

GALLERY_QUERY_URL = (
    "https://marketplace.visualstudio.com/_apis/public/gallery/extensionquery"
)


def published_versions(publisher: str, name: str,
                       timeout: float = 30.0) -> set[str]:
    """Return every version currently listed on the Marketplace."""
    body = json.dumps({
        "filters": [{
            "criteria": [{"filterType": 7, "value": f"{publisher}.{name}"}],
            "pageNumber": 1,
            "pageSize": 1,
        }],
        "flags": 914,  # include version metadata
    }).encode("utf-8")
    request = urllib.request.Request(
        GALLERY_QUERY_URL,
        data=body,
        headers={
            "Accept":
            "application/json;api-version=7.2-preview.1;excludeUrls=true",
            "Content-Type": "application/json",
        },
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            payload = json.load(response)
    except Exception as exc:  # offline, blocked or rate limited
        print(
            f"warning: marketplace query failed ({exc}); "
            "assuming no version is published",
            file=sys.stderr,
        )
        return set()

    results = payload.get("results") or [{}]
    extensions = results[0].get("extensions") or []
    if not extensions:
        return set()
    return {v.get("version", "") for v in extensions[0].get("versions") or []}


def bump_patch(version: str) -> str:
    parts = version.split(".")
    while len(parts) < 3:
        parts.append("0")
    try:
        major, minor, patch = int(parts[0]), int(parts[1]), int(parts[2])
    except ValueError:
        return "0.0.1"
    return f"{major}.{minor}.{patch + 1}"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dir", default="vscode-vortex",
                        help="extension directory holding package.json")
    parser.add_argument("--published", default=None,
                        help="whitespace separated versions (offline mode)")
    parser.add_argument("--bump", action="store_true",
                        help="always bump the patch component first")
    args = parser.parse_args()

    manifest = pathlib.Path(args.dir) / "package.json"
    pkg = json.loads(manifest.read_text(encoding="utf-8"))
    version = pkg["version"]

    if args.published is not None:
        published = set(args.published.split())
    else:
        published = published_versions(pkg.get("publisher", ""),
                                       pkg.get("name", ""))

    if args.bump:
        version = bump_patch(version)
    while version in published:
        version = bump_patch(version)

    if version != pkg["version"]:
        pkg["version"] = version
        manifest.write_text(
            json.dumps(pkg, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    print(version)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
