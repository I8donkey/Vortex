#!/usr/bin/env python3
"""Build a Qt Installer Framework (QIF) installer from the staged release tree.

The staging directory produced by the CI build step looks like::

    <staged>/vortex/...   -> installed as <TargetDir>/bin/...
    <staged>/vmake/...    -> installed as <TargetDir>/vmake/...

Usage:
    python3 make_installer.py --staged staged --version v0.1.0 \
        --os windows --outdir dist/installer-windows-latest

The Qt Installer Framework binaries are resolved in this order:

  1. ``--qif-bin`` (an executable, a ``bin`` directory, or a directory that
     contains ``Tools/QtInstallerFramework/*/bin``),
  2. the ``QIF_BIN`` environment variable (same forms),
  3. ``binarycreator`` on ``PATH``.

Templates live in ``packaging/`` at the repository root. They use ``{{NAME}}``
placeholders so QIF's own ``@TargetDir@``-style variables are left intact.

Exit code is non-zero when no installer could be produced, so CI surfaces the
problem instead of silently shipping a release without installers.
"""
import argparse
import datetime
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TEMPLATE_DIR = os.path.join(REPO_ROOT, "packaging")

# Rendered per platform: (editor executable name inside bin/, create shortcuts).
PLATFORM_INFO = {
    "windows": ("vortex_editor.exe", True),
    "linux": ("vortex-editor", True),
    "macos": ("", False),
}
OUTPUT_NAME = {
    "windows": "Vortex-{tag}-win64-setup.exe",
    "linux": "Vortex-{tag}-linux-x64.run",
    "macos": "Vortex-{tag}-macos.dmg",
}


def log(msg):
    print("[installer] " + msg, flush=True)


def qif_version(tag):
    """QIF requires a numeric ``x.y.z`` version, so ``v0.1.0-rc1`` -> ``0.1.0``."""
    numbers = [int(part) for part in re.findall(r"\d+", tag or "")]
    numbers = (numbers + [0, 0, 0])[:3]
    return ".".join(str(n) for n in numbers)


def safe_tag(tag):
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", (tag or "").strip())
    return cleaned or "0.0.0"


def _binary_names():
    return ("binarycreator.exe", "binarycreator")


def _looks_like_binary(path):
    return any(path.endswith(name) for name in _binary_names())


def _candidates(root):
    """Expand a directory/env value into possible binarycreator locations."""
    if not root:
        return []
    root = os.path.expanduser(os.path.expandvars(root))
    if os.path.isfile(root) and _looks_like_binary(root):
        return [root]
    found = []
    for name in _binary_names():
        found.append(os.path.join(root, name))
        found.append(os.path.join(root, "bin", name))
    for pattern in (
            os.path.join(root, "Tools", "QtInstallerFramework", "*", "bin"),
            os.path.join(root, "*", "bin"),
            os.path.join(root, "*", "*", "bin")):
        for directory in glob.glob(pattern):
            for name in _binary_names():
                found.append(os.path.join(directory, name))
    return found


def find_binarycreator(explicit):
    for candidate in _candidates(explicit) + _candidates(os.environ.get("QIF_BIN")):
        if os.path.isfile(candidate):
            return candidate
    for name in _binary_names():
        located = shutil.which(name)
        if located:
            return located
    return None


def render(template_path, output_path, replacements):
    with open(template_path, "r", encoding="utf-8") as handle:
        text = handle.read()
    for key, value in replacements.items():
        text = text.replace("{{" + key + "}}", str(value))
    os.makedirs(os.path.dirname(output_path), exist_ok=True)
    with open(output_path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)


def check_package_name(package_xml_path, expected):
    """Fail fast when package.xml's <Name> does not match its directory.

    QIF resolves a component's identifier from the <Name> element and runs
    ``installer.componentByName('<name>').name`` before loading its script.
    Without a matching <Name> the lookup returns null and the installer
    crashes at startup with
    "TypeError: Cannot read property 'name' of null".
    """
    import xml.etree.ElementTree as ET

    root = ET.parse(package_xml_path).getroot()
    node = root.find("Name")
    actual = (node.text or "").strip() if node is not None else ""
    if actual != expected:
        raise SystemExit(
            "error: " + package_xml_path + " <Name> is '" + actual +
            "', expected '" + expected + "'")


def copy_payload(source, destination):
    """Copy a staged directory into a QIF ``data/`` folder (symlinks kept)."""
    if not os.path.isdir(source):
        log("warning: missing staging directory " + source)
        return False
    os.makedirs(destination, exist_ok=True)
    shutil.copytree(source, destination, dirs_exist_ok=True, symlinks=True)
    return True


def build_macos_dmg(app_dir, output_path, volume_name):
    dmg = shutil.which("hdiutil")
    if not dmg:
        log("error: hdiutil not available, cannot create a .dmg")
        return False
    codesign = shutil.which("codesign")
    if codesign:
        # Ad-hoc signing is enough for a locally downloaded installer to run
        # after the user clears the quarantine flag.
        subprocess.run([codesign, "--force", "--deep", "--sign", "-", app_dir],
                       check=False)
    return subprocess.run(
        [dmg, "create", "-volname", volume_name, "-srcfolder", app_dir,
         "-ov", "-format", "UDZO", output_path], check=False).returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--staged", required=True,
                        help="directory holding the staged vortex/ and vmake/ trees")
    parser.add_argument("--version", required=True, help="release tag, e.g. v0.1.0")
    parser.add_argument("--os", required=True, choices=sorted(PLATFORM_INFO),
                        help="target platform")
    parser.add_argument("--outdir", required=True, help="where the installer is written")
    parser.add_argument("--qif-bin", default=None,
                        help="binarycreator executable or QIF install directory")
    args = parser.parse_args()

    platform = args.os
    editor_exe, shortcuts = PLATFORM_INFO[platform]
    tag = safe_tag(args.version)
    version = qif_version(args.version)

    binarycreator = find_binarycreator(args.qif_bin)
    if not binarycreator:
        log("error: binarycreator not found. Pass --qif-bin or set QIF_BIN "
            "(e.g. 'aqt install-tool <host> desktop tools_ifw').")
        return 1
    log("using " + binarycreator)

    if not os.path.isdir(os.path.join(args.staged, "vortex")):
        log("error: " + os.path.join(args.staged, "vortex") + " does not exist")
        return 1

    replacements = {
        "VERSION": version,
        "DATE": datetime.date.today().isoformat(),
        "EDITOR_EXE": editor_exe,
        "SHORTCUTS": "1" if shortcuts else "0",
    }

    os.makedirs(args.outdir, exist_ok=True)
    output_path = os.path.normpath(
        os.path.join(args.outdir, OUTPUT_NAME[platform].format(tag=tag)))

    with tempfile.TemporaryDirectory(prefix="vortex-installer-") as work:
        config_dir = os.path.join(work, "config")
        packages_dir = os.path.join(work, "packages")

        render(os.path.join(TEMPLATE_DIR, "config", "config.xml.in"),
               os.path.join(config_dir, "config.xml"), replacements)

        # Core component: interpreter, vtcc, vtpm, editor and bundled runtime.
        core_meta = os.path.join(packages_dir, "com.vortex-lang.core", "meta")
        render(os.path.join(TEMPLATE_DIR, "packages", "com.vortex-lang.core",
                            "meta", "package.xml.in"),
               os.path.join(core_meta, "package.xml"), replacements)
        check_package_name(os.path.join(core_meta, "package.xml"),
                           "com.vortex-lang.core")
        render(os.path.join(TEMPLATE_DIR, "packages", "com.vortex-lang.core",
                            "meta", "installscript.qs.in"),
               os.path.join(core_meta, "installscript.qs"), replacements)
        if not copy_payload(os.path.join(args.staged, "vortex"),
                            os.path.join(packages_dir, "com.vortex-lang.core",
                                         "data")):
            return 1

        # vmake component: the build tool plus its examples.
        vmake_meta = os.path.join(packages_dir, "com.vortex-lang.vmake", "meta")
        render(os.path.join(TEMPLATE_DIR, "packages", "com.vortex-lang.vmake",
                            "meta", "package.xml.in"),
               os.path.join(vmake_meta, "package.xml"), replacements)
        check_package_name(os.path.join(vmake_meta, "package.xml"),
                           "com.vortex-lang.vmake")
        copy_payload(os.path.join(args.staged, "vmake"),
                     os.path.join(packages_dir, "com.vortex-lang.vmake", "data"))

        target = output_path
        if platform == "macos":
            target = os.path.join(work, "Vortex Installer.app")

        result = subprocess.run(
            [binarycreator, "-c", os.path.join(config_dir, "config.xml"),
             "-p", packages_dir, "--offline-only", target], check=False)
        if result.returncode != 0:
            log("error: binarycreator failed with exit code " +
                str(result.returncode))
            return result.returncode

        if platform == "macos":
            if not os.path.isdir(target):
                log("error: binarycreator did not produce " + target)
                return 1
            if not build_macos_dmg(target, output_path, "Vortex " + version):
                log("error: hdiutil failed to create " + output_path)
                return 1

    if not os.path.isfile(output_path):
        log("error: expected installer " + output_path + " was not created")
        return 1

    log("created " + output_path +
        " (" + str(os.path.getsize(output_path)) + " bytes)")
    print("INSTALLER=" + output_path, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
