#!/usr/bin/env python3
"""Builds the apps for the system this runs on (host/CMakeLists.txt) into
build/apps/windows or build/apps/linux, as a release has them, and runs the
runtime's test.

    python release/build-apps.py

Needs what outside/ilibcxx/host/README.md names: Clang 18 or later, CMake and
Ninja; on Windows Visual Studio's C++ tools, found by themselves (and its
Ninja), on Linux SDL's development packages.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
ROOT = Path(os.environ.get("ZANDEX_REPO") or REPO.parent.parent).resolve()   # the Zandex repository
WINDOWS = os.name == "nt"
NAME = "windows" if WINDOWS else "linux"


def visual_studio() -> dict:
    """The environment of its x64 command prompt."""
    where = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    found = subprocess.run([str(where), "-latest", "-products", "*", "-property", "installationPath"],
                           capture_output=True, text=True).stdout.strip() if where.exists() else ""
    if not found:
        sys.exit("Visual Studio's C++ tools are not installed")
    prompt = Path(found) / "VC/Auxiliary/Build/vcvars64.bat"
    lines = subprocess.run(f'cmd /d /s /c ""{prompt}" >nul && set"', capture_output=True, text=True, check=True).stdout
    env = dict(line.split("=", 1) for line in lines.splitlines() if "=" in line[1:])
    path = next(key for key in env if key.upper() == "PATH")
    env[path] += os.pathsep + str(Path(found) / "Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja")
    return env


def main() -> None:
    env = visual_studio() if WINDOWS else dict(os.environ)
    path = next(value for key, value in env.items() if key.upper() == "PATH")
    folder = os.environ.get("CLANG_BIN")
    clang = shutil.which("clang", path=folder or path)
    if not clang:
        sys.exit("clang not found; put it on the PATH or name its folder in CLANG_BIN")
    clang = Path(clang)
    build = ROOT / f"build/host-{NAME}"
    configure = ["cmake", "-S", str(REPO / "host"), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCMAKE_C_COMPILER={clang.as_posix()}",
                 f"-DCMAKE_CXX_COMPILER={clang.with_name(clang.name.replace('clang', 'clang++')).as_posix()}",
                 f"-DZANDEX_ASSETS_DIR={(ROOT / 'assets').as_posix()}",
                 f"-DZANDEX_HOST_BIN={(ROOT / 'build/apps' / NAME).as_posix()}"]
    if WINDOWS:   # nothing of Visual Studio's to install beside them
        configure.append("-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded")
    cmake = shutil.which("cmake", path=path) or "cmake"
    ninja = shutil.which("ninja", path=path)
    if ninja:
        configure.append(f"-DCMAKE_MAKE_PROGRAM={Path(ninja).as_posix()}")
    subprocess.run([cmake, *configure[1:]], check=True, env=env)
    subprocess.run([cmake, "--build", str(build)], check=True, env=env)
    subprocess.run([shutil.which("ctest", path=path) or "ctest", "--test-dir", str(build), "--output-on-failure"], check=True, env=env)


if __name__ == "__main__":
    main()
