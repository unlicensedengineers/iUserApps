#!/usr/bin/env python3
"""Packs what a release of the apps offers, into build/release:

    Apps_Windows-BUILD.zip          the Zandex desktop and the apps
    Zandex-Setup-BUILD.msi          the same with a setup (release/setup.wxs)
    Apps_Linux-BUILD.zip            the apps

    python release/pack.py windows --build 12 [--no-setup]
    python release/pack.py linux --build 12

It takes the desktop from build/windows (windows/compositor/build.py) and the
apps from build/apps (release/build-apps.py). On Windows both share System/,
and the setup has every app with an app.json as a program of its own.
The setup needs WiX 5: dotnet tool install wix --version 5.0.2, then
wix extension add WixToolset.UI.wixext/5.0.2 (or WIX_EXE names wix.exe; WIX is WiX 3's folder on some PCs).
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path
from xml.sax.saxutils import quoteattr

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
ROOT = Path(os.environ.get("ZANDEX_REPO") or REPO.parent.parent).resolve()   # the Zandex repository
BUILD = ROOT / "build"
OUT = BUILD / "release"


def make_zip(folder: Path, target: Path, top: str) -> None:
    """Every file under one folder `top`, programs still executable on Linux."""
    target.unlink(missing_ok=True)
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in sorted(p for p in folder.rglob("*") if p.is_file()):
            archive.write(path, f"{top}/{path.relative_to(folder).as_posix()}")
    print(target, f"{target.stat().st_size / 1e6:.1f} MB")


def stage(name: str) -> Path:
    folder = OUT / "stage" / name
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    return folder


def bundles(folder: Path) -> list[tuple[str, str]]:
    """The programs with an app.json, and their names: ("files", "Files")."""
    out = []
    for manifest in sorted(folder.glob("Apps/*/app.json")):
        text = manifest.read_text(encoding="utf-8")
        name, launch = (re.search(rf'^\s*"{key}":\s*("[^"]*")', text, re.M) for key in ("name", "launch"))
        if not name or not launch:
            sys.exit(f"{manifest}: no name or launch")
        out.append((json.loads(launch[1]).removesuffix(".app"), json.loads(name[1])))
    return out


def copy_apps(apps: Path, folder: Path, suffix: str) -> list[tuple[str, str]]:
    """The programs people start, with Apps/ and System/ (not the tests' and demo's)."""
    if not (apps / "Apps").is_dir():
        sys.exit("no apps: run release/build-apps.py first")
    found = bundles(apps)
    for program, _ in found:
        shutil.copy2(apps / f"{program}{suffix}", folder)
    for part in ("Apps", "System"):
        shutil.copytree(apps / part, folder / part, dirs_exist_ok=True)
    shutil.copy2(ROOT / "LICENSE", folder / "LICENSE.txt")
    print("apps:", ", ".join(name for _, name in found))
    return found


def programs_fragment(found: list[tuple[str, str]]) -> str:
    """A component and a Start menu entry for each app, for setup.wxs."""
    lines = ['<Wix xmlns="http://wixtoolset.org/schemas/v4/wxs">', "  <Fragment>",
             '    <ComponentGroup Id="Programs" Directory="INSTALLFOLDER">']
    for program, name in found:
        ident = re.sub(r"\W", "_", program).capitalize()
        lines += [f'      <Component Id="{ident}Program">',
                  f'        <File Id="{ident}Exe" Source="$(var.Stage)\\{program}.exe" KeyPath="yes">',
                  f'          <Shortcut Id="{ident}Link" Name={quoteattr("Zandex " + name)} Directory="ProgramMenuFolder" '
                  'WorkingDirectory="INSTALLFOLDER" />', "        </File>", "      </Component>"]
    return "\n".join(lines + ["    </ComponentGroup>", "  </Fragment>", "</Wix>", ""])


def windows(build: int, setup: bool) -> None:
    desktop = BUILD / "windows"
    if not (desktop / "ZandexDesktop.exe").exists():
        sys.exit("no desktop: run windows/compositor/build.py first")
    folder = stage("windows")
    found = copy_apps(BUILD / "apps/windows", folder, ".exe")
    shutil.copy2(desktop / "ZandexDesktop.exe", folder)
    shutil.copytree(desktop / "data/Assets", folder / "System/Assets", dirs_exist_ok=True)   # (it has more: cursors, more fonts)
    make_zip(folder, OUT / f"Apps_Windows-{build}.zip", "Zandex")
    if not setup:
        return
    wix = os.environ.get("WIX_EXE") or shutil.which("wix")
    if not wix:
        sys.exit("WiX is not installed (see the top of this file)")
    programs = OUT / "stage/programs.wxs"
    programs.write_text(programs_fragment(found), encoding="utf-8")
    target = OUT / f"Zandex-Setup-{build}.msi"
    command = [wix, "build", str(HERE / "setup.wxs"), str(programs), "-arch", "x64", "-ext", "WixToolset.UI.wixext",
               "-pdbtype", "none", "-d", f"Version=0.1.{build}", "-d", f"Stage={folder}", "-o", str(target)]
    # (the extension is looked up from the folder it was added in)
    subprocess.run(command, check=True, cwd=os.environ.get("WIX_FOLDER") or None)
    print(target, f"{target.stat().st_size / 1e6:.1f} MB")


def linux(build: int) -> None:
    folder = stage("linux")
    copy_apps(BUILD / "apps/linux", folder, "")
    for font in (BUILD / "fonts").glob("Noto*"):
        shutil.copy2(font, folder / "System/Assets/fonts")
    make_zip(folder, OUT / f"Apps_Linux-{build}.zip", "Zandex")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("os", choices=["windows", "linux"])
    parser.add_argument("--build", type=int, required=True, help="1 to 65535 (a setup's version has no more)")
    parser.add_argument("--no-setup", action="store_true")
    options = parser.parse_args()
    if not 1 <= options.build <= 65535:
        parser.error("--build is out of range")
    OUT.mkdir(parents=True, exist_ok=True)
    if options.os == "windows":
        windows(options.build, not options.no_setup)
    else:
        linux(options.build)


if __name__ == "__main__":
    main()
