#!/usr/bin/env python3
"""Zandex's desktop for Windows (README.md): the graphics compositor's own
sources (outside/iUserApps/graphics-compositor/src) built as a Windows
program, with the Zandex kernel's side of it written in src/.

    python windows/compositor/build.py [--clean]

Needs llvm-mingw (clang for Windows; LLVM_MINGW names its folder, else the one
in D:/Tools/llvm-mingw). Output: build/windows/ZandexDesktop.exe and its data/.
"""
import argparse
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
APPS = HERE.parent.parent
# The Zandex repository (assets, build/): this one's place in it, or ZANDEX_REPO.
ROOT = Path(os.environ.get("ZANDEX_REPO") or APPS.parent.parent).resolve()
COMPOSITOR = APPS / "graphics-compositor"
ILIBCXX = APPS / "outside/ilibcxx"
OUT = ROOT / "build/windows"
INC = OUT / "include"
OBJ = OUT / "obj"

# Not built: the GPU backend, screenshots and screen capture (Windows has its
# own; src/capture_stub.cpp stands in).
LEFT_OUT = {"gl_backend.cpp", "capture.cpp", "screenshot.cpp"}


def toolchain() -> Path:
    named = os.environ.get("LLVM_MINGW")
    found = [Path(named)] if named else sorted(Path("D:/Tools/llvm-mingw").glob("llvm-mingw-*"))
    for folder in reversed(found):
        if (folder / "bin/clang++.exe").exists():
            return folder / "bin"
    sys.exit("llvm-mingw not found; set LLVM_MINGW to its folder")


def put(path: Path, text: str) -> None:
    """Writes only what changed, so nothing is rebuilt for nothing."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8", newline="\n")


# The C headers make their own system calls in assembly; here they go through
# _syscall_impl (src/kernel.cpp), as syscall.hpp's do.
CALLS = {
    "instantos/settings.h": ("uint64_t is__syscall", "nr, a, b, c, d, e"),
    "instantos/audio.h": ("uint64_t ia__syscall", "nr, a, b, c, d, e"),
    "instantos/accounts.h": ("uint64_t ac__syscall", "nr, a, b, c, d, 0"),
    "instantos/capture.h": ("uint64_t isc__syscall", "nr, a, b, c, d, e"),
    "instantos/clipboard.h": ("int64_t ic__syscall", "IC__SYS_CLIPBOARD, op, a, b, c, d"),
    "zandex/abi.h": ("int64_t zdex__syscall", "number, a1, a2, a3, a4, a5"),
}


def headers() -> None:
    for shim in (COMPOSITOR / "mlibc/shim").glob("*.hpp"):
        put(INC / shim.name, shim.read_text(encoding="utf-8"))
    names = ["resizer.hpp", "anti_aliasing.hpp", "service_protocol.hpp", "svg_renderer.hpp", "time.hpp", "timezone.hpp",
             "stb_image.h", "stb_image_write.h", "stb_truetype.h", "syscall.hpp"]
    names += [f"ui/{p.name}" for p in (ILIBCXX / "include/ui").glob("*.hpp")]
    names += [f"instantos/{n}.h" for n in ("audio", "paths", "clipboard", "settings", "accounts", "capture")]
    names += [f"zandex/{p.name}" for p in (ILIBCXX / "include/zandex").glob("*.h")]
    for name in names:
        text = (ILIBCXX / "include" / name).read_text(encoding="utf-8")
        if name in CALLS:
            declared, arguments = CALLS[name]
            pattern = re.compile(r"(static inline " + re.escape(declared) + r"\([^)]*\) \{\n).*?\n\}\n", re.S)
            declaration = ("#ifdef __cplusplus\nextern \"C\"\n#endif\nuint64_t _syscall_impl(uint64_t, uint64_t, uint64_t, "
                           "uint64_t, uint64_t, uint64_t);\n")
            result = declared.split()[0]
            text, n = pattern.subn(lambda m: declaration + m.group(1) + f"    return ({result})_syscall_impl({arguments});\n}}\n",
                                   text)
            if n != 1:
                sys.exit(f"{name}: its system call function is not where it was")
        put(INC / name, text)


def newest_dependency(depfile: Path) -> float:
    text = depfile.read_text(encoding="utf-8", errors="replace").replace("\\\n", " ").replace("\\ ", "\0")
    paths = text.split(": ", 1)[1].split()
    return max(os.path.getmtime(p.replace("\0", " ")) for p in paths)


def compile_one(job):
    source, obj, command = job
    dep = obj.with_suffix(".d")
    try:
        if obj.exists() and dep.exists() and obj.stat().st_mtime > max(newest_dependency(dep), Path(__file__).stat().st_mtime):
            return source, 0, ""
    except OSError:
        pass
    run = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return source, run.returncode, run.stderr


def copy_changed(source, target) -> None:
    """Fonts in use by a running desktop cannot be written; they rarely change."""
    a, b = os.stat(source), Path(target)
    if not b.exists() or b.stat().st_size != a.st_size or b.stat().st_mtime < a.st_mtime:
        shutil.copy2(source, target)


def copy_data() -> None:
    data = OUT / "data"
    assets = ROOT / "assets"
    for kind in ("icons", "cursors", "fonts", "images", "backgrounds"):
        folder = assets / kind
        if folder.is_dir():
            shutil.copytree(folder, data / "Assets" / kind, dirs_exist_ok=True, copy_function=copy_changed)
    for font in glob.glob(str(ROOT / "build/fonts/Noto*")):
        copy_changed(font, data / "Assets/fonts" / Path(font).name)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--clean", action="store_true")
    options = parser.parse_args()
    if options.clean:
        shutil.rmtree(INC, ignore_errors=True)
        shutil.rmtree(OBJ, ignore_errors=True)
    OBJ.mkdir(parents=True, exist_ok=True)
    tools = toolchain()
    headers()

    common = ["-O2", "-D_GNU_SOURCE", "-DUNICODE", "-D_UNICODE", "-D_WIN32_WINNT=0x0A00", "-DINSTANTOS_MLIBC", "-DZANDEX_HOSTED",
              "-fno-rtti", "-fno-exceptions", "-std=c++23", "-isystem", str(INC), "-MMD"]
    sources = [p for p in sorted((COMPOSITOR / "src").glob("*.cpp")) if p.name not in LEFT_OUT]
    sources += [ILIBCXX / "src/ui" / f"{n}.cpp" for n in ("canvas", "font", "image", "theme", "app", "shadow", "wallpaper")]
    sources += [ILIBCXX / "src/svg_renderer.cpp"]
    ours = sorted((HERE / "src").glob("*.cpp"))
    jobs = []
    for source in sources + ours:
        obj = OBJ / f"{source.parent.parent.name}_{source.parent.name}_{source.stem}.o"
        command = [str(tools / "clang++.exe"), *common]
        if source in ours:
            command += ["-Wall", "-Wextra", "-I", str(COMPOSITOR / "src")]
        if source.name == "main.cpp" and source not in ours:
            command += ["-Dmain=zandex_compositor_main"]
        jobs.append((source, obj, command + ["-c", str(source), "-o", str(obj)]))
    failed = False
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        for source, code, text in pool.map(compile_one, jobs):
            if text:
                print(text, file=sys.stderr)
            if code:
                print(f"FAILED {source.name}", file=sys.stderr)
                failed = True
    if failed:
        sys.exit(1)
    exe = OUT / "ZandexDesktop.exe"
    # One that runs keeps its file under another name.
    for old in OUT.glob("ZandexDesktop.old*.exe"):
        try:
            old.unlink()
        except OSError:
            pass
    if exe.exists():
        exe.rename(OUT / f"ZandexDesktop.old{int(time.time())}.exe")
    subprocess.run([str(tools / "clang++.exe"), "-static", "-mwindows", "-o", str(exe), *[str(j[1]) for j in jobs],
                    "-lgdi32", "-luser32", "-lshell32", "-lole32", "-luuid", "-lshlwapi", "-ldwmapi", "-liphlpapi", "-lws2_32",
                    "-ladvapi32", "-lwindowscodecs", "-lpsapi", "-lsynchronization", "-lpowrprof", "-lpropsys", "-lsecur32", "-lpthread"], check=True)
    copy_data()
    print(exe)


if __name__ == "__main__":
    main()
