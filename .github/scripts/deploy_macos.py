#!/usr/bin/env python3
"""Bundle non-system dylibs next to macOS executables.

Homebrew-built binaries reference libraries by absolute install names such as
/opt/homebrew/opt/xz/lib/liblzma.5.dylib or by @rpath/... . Copying the dylibs
into the release folder is not enough: dyld would still look at the old path.
This script:

  1. walks `otool -L` dependencies recursively,
  2. resolves @executable_path, @loader_path and @rpath references,
  3. copies every non-system dylib into the target directory,
  4. rewrites load commands to @executable_path/<basename>,
  5. ad-hoc re-signs the modified Mach-O files (required on Apple Silicon).

Usage:
    python3 deploy_macos.py <target-dir> [executable ...]

If no executable is given, all regular files in <target-dir> are processed.
All rewritten dependencies are expected to live directly in <target-dir>.
This script is intentionally best-effort: a warning never fails the build,
because a partially bundled app is still better than no artifact.
"""
import filecmp
import os
import re
import shutil
import subprocess
import sys

SYSTEM_PREFIXES = (
    "/usr/lib/",
    "/System/",
    "/Library/Apple/",
)


def run(args, check=True):
    return subprocess.run(args, check=check, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def is_system_dependency(name):
    return name.startswith(SYSTEM_PREFIXES)


def is_mach_o(path):
    """Return True when path starts with a 32/64-bit or universal Mach-O magic."""
    try:
        with open(path, "rb") as handle:
            magic = handle.read(4)
    except OSError:
        return False
    if len(magic) != 4:
        return False
    # Big-endian values as stored in the file for the common six formats.
    return magic in (
        b"\xfe\xed\xfa\xce", b"\xce\xfa\xed\xfe",
        b"\xfe\xed\xfa\xcf", b"\xcf\xfa\xed\xfe",
        b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca",
    )


def dependencies(path):
    try:
        out = run(["otool", "-L", path]).stdout
    except Exception as exc:  # noqa: BLE001
        print(f"  warning: otool failed for {path}: {exc}")
        return []
    deps = []
    for line in out.splitlines()[1:]:
        line = line.strip()
        if not line:
            continue
        old = line.split(" (compatibility")[0].strip()
        if old:
            deps.append(old)
    return deps


def rpaths(path):
    """Return LC_RPATH paths declared by a Mach-O file."""
    try:
        out = run(["otool", "-l", path]).stdout
    except Exception:  # noqa: BLE001
        return []
    paths = []
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if "cmd LC_RPATH" not in line:
            continue
        for following in lines[i + 1:i + 8]:
            match = re.search(r"^\s*path\s+(.*?)\s+\(offset\s+\d+\)",
                              following)
            if match:
                paths.append(match.group(1))
                break
    return paths


def expand_loader_tokens(value, loader, executable_dir):
    value = value.replace("@executable_path", executable_dir)
    value = value.replace("@loader_path", os.path.dirname(loader))
    return value


def resolve_dependency(name, loader, executable_dir, rpath_values):
    """Resolve an otool install name to an existing file, or return None."""
    candidates = []
    if name.startswith("@executable_path/"):
        candidates.append(os.path.join(
            executable_dir, name[len("@executable_path/"):]))
    elif name.startswith("@loader_path/"):
        candidates.append(os.path.join(
            os.path.dirname(loader), name[len("@loader_path/"):]))
    elif name.startswith("@rpath/"):
        suffix = name[len("@rpath/"):]
        for rpath in rpath_values:
            expanded = expand_loader_tokens(
                rpath, loader, executable_dir)
            candidates.append(os.path.join(expanded, suffix))
        # Release layouts often place all libraries next to the executable
        # even when the original RPaths pointed at build-tree directories.
        candidates.append(os.path.join(executable_dir, suffix))
    else:
        candidates.append(name)
        # Homebrew can change the library version after an upgrade. The
        # basename fallback still gives bundling a chance on the runner.
        if not os.path.isabs(name):
            candidates.append(os.path.join(executable_dir, name))

    for candidate in candidates:
        candidate = os.path.realpath(candidate)
        if os.path.isfile(candidate):
            return candidate
    return None


def change_install_name(path, old, new):
    run(["install_name_tool", "-change", old, new, path])


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    target = os.path.abspath(sys.argv[1])
    if not os.path.isdir(target):
        print(f"target directory not found: {target}")
        return 1

    explicit = sys.argv[2:]
    if explicit:
        roots = [p if os.path.isabs(p) else os.path.join(target, p)
                 for p in explicit]
    else:
        roots = [os.path.join(target, name) for name in os.listdir(target)
                 if os.path.isfile(os.path.join(target, name))]

    queue = list(roots)
    seen = set()
    touched = {os.path.abspath(p) for p in roots if os.path.isfile(p)}
    copied = set()
    unresolved = set()

    while queue:
        path = queue.pop()
        real = os.path.realpath(path)
        if real in seen or not os.path.isfile(path):
            continue
        seen.add(real)
        executable_dir = target
        rpath_values = rpaths(path)
        for old in dependencies(path):
            if is_system_dependency(old):
                continue
            resolved = resolve_dependency(
                old, path, executable_dir, rpath_values)
            if not resolved:
                unresolved.add((path, old))
                continue
            base = os.path.basename(resolved)
            dest = os.path.join(target, base)
            if os.path.realpath(resolved) != os.path.realpath(dest):
                if os.path.exists(dest):
                    # Never overwrite a different library with the same
                    # basename; doing so could silently break another dep.
                    if not filecmp.cmp(resolved, dest, shallow=False):
                        print(f"  warning: different library already exists: "
                              f"{dest} (needed by {old})")
                        continue
                else:
                    print(f"  copy {resolved} -> {dest}")
                    shutil.copy2(resolved, dest)
                    copied.add(dest)
            try:
                change_install_name(path, old, f"@executable_path/{base}")
                touched.add(os.path.abspath(path))
            except subprocess.CalledProcessError as exc:
                print(f"  warning: cannot rewrite {old} in {path}: "
                      f"{exc.stderr.strip()}")
                continue
            queue.append(dest)

    # A copied dylib's own identity should not keep pointing into Homebrew.
    for path in sorted(copied):
        base = os.path.basename(path)
        try:
            run(["install_name_tool", "-id", f"@executable_path/{base}", path])
            touched.add(path)
        except subprocess.CalledProcessError:
            # Executables are not dylibs; only copied libraries reach here.
            pass

    # Ad-hoc sign every Mach-O file that was copied or modified. `codesign`
    # is available on all GitHub macOS runners; ignore non-Mach-O files.
    for path in sorted(touched):
        if is_mach_o(path):
            run(["codesign", "--force", "--sign", "-", path], check=False)

    for path, old in sorted(unresolved):
        print(f"  warning: unresolved dependency of {path}: {old}")
    if unresolved:
        print(f"  {len(unresolved)} dependency reference(s) could not be "
              f"resolved; the archive may still require system packages.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
