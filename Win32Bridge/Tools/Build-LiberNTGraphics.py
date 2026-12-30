"""Prepare the x64 LiberNT USER/GDI guest providers from a local source tree.

Run from an x64 VS developer shell. No checkout changes or OS build required.
"""
import argparse
import json
from pathlib import Path
import os
import re
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PORT = ROOT / "Tools/LiberNTGraphics"
PROVIDERS = ("libernt-user32", "libernt-gdi32", "bridgewin32u")


def read(path):
    return path.read_text(encoding="utf-8-sig")


def write(path, data):
    path.write_bytes(data.encode("utf-8"))


def between(text, start, end):
    if text.count(start) != 1 or text.count(end) != 1:
        raise ValueError(f"LiberNT source changed near {start!r} or {end!r}")
    i = text.index(start)
    return text[i:text.index(end, i)]


def inventory(root, destination):
    """Conservative source inventory, including inactive preprocessor branches."""
    tree = root / "subsystems/win/win32k"
    service_pattern = r"\bNt(?:User|Gdi)\w+"
    declared = set(re.findall(service_pattern, read(tree / "win32u/win32u.spec")))
    adapted = set(re.findall(service_pattern, read(PORT / "services.h")))
    report = {"private_services": sorted(adapted)}
    for dll, targets in (("user32", ["user/user32"]), ("gdi32", ["gdi/gdi32", "gdi/gdi32/wine"])):
        sources = set()
        for subdir in targets:
            folder = tree / subdir
            cmake = read(folder / "CMakeLists.txt")
            for name in re.findall(r"(?:^|\s)([\w./$}{]+\.c)(?=[\s)])", cmake, re.M):
                if name.startswith("$" + "{CMAKE_CURRENT_BINARY_DIR}") or name == "objects/efloat.c":
                    continue  # generated stubs and the i386-only math unit
                sources.add(folder / name.replace("$" + "{REACTOS_SOURCE_DIR}", str(root.resolve())))
        spec = tree / targets[0] / (dll + ".spec")
        services, state = {}, {}
        for file in sorted(sources | {spec}):
            name = file.relative_to(tree).as_posix()
            # Some of the older C files have non-UTF8 comments. All tokens
            # in this inventory are ASCII. Keep the actual build strict.
            text = file.read_text(encoding="utf-8-sig", errors="replace")
            if file == spec:
                text = re.sub(r"[;#].*", "", text)
            else:
                text = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
            for symbol in set(re.findall(service_pattern, text)):
                services.setdefault(symbol, []).append(name)
            refs = sorted(set(re.findall(
                r"\b(?:NtCurrentPeb|NtCurrentTeb|CsrClient\w+|GetWin32ClientInfo|gSharedInfo|"
                r"gpsi|GdiSharedHandleTable|GdiHandleTable|GdiTebBatch)\b", text)))
            if refs:
                state[name] = refs
        report[dll] = {"sources": len(sources), "service_references": services,
                       "shared_state_references": state,
                       "outside_win32u_spec": sorted(services.keys() - declared),
                       "without_private_adapter": sorted(services.keys() - adapted)}
        print(f"{dll}: {len(sources)} C files, {len(services)} distinct service names, "
              f"{len(state)} files referencing shared state")
    write(destination, json.dumps(report, sort_keys=True, indent=2) + "\n")


def text_unit(user):
    # Use the USER32 build of the shared layout worker. Keep the Unicode
    # entry points from font.c, including DrawTextW's DT_TABSTOP decoding.
    text = read(user.parent / "rtl/text.c")
    text = text.replace('#include <wine/debug.h>', '''#include <limits.h>
#include <wchar.h>
#include <string.h>
#define strlenW(str) ((int)wcslen(str))
#define strrchrW wcsrchr
#define TRACE(...) ((void)0)''')
    text = text.replace(between(text, "#ifndef NDEBUG", " *            DrawText functions"),
                        "#define NDEBUG\n#include <assert.h>\n/*\n")
    text = text.replace("if (!str) return 0;", "if (!str || !rect || i_count < -1) return 0;")
    # The worker takes an int character count. Pointer differences below
    # measure positions within that string or the bounded line buffer.
    for expr in ("lastSlash - str", "lastSlash-str", "p - str", "start_str - str_on_entry", "s - str"):
        text = text.replace(expr, "(int)(" + expr + ")")
    text = text.replace("len_ellipsis >= max_len", "(unsigned)len_ellipsis >= max_len")
    text = text.replace("int num_fit;", "int num_fit = 0;")
    text = text.replace("num_fit >= j_in_seg", "num_fit >= (int)j_in_seg")
    text = text.replace("tabwidth = tm.tmAveCharWidth * tabstop;",
                        "if (tabstop <= 0 || tm.tmAveCharWidth <= 0 || "
                        "tabstop > INT_MAX / tm.tmAveCharWidth) return 0;\n"
                        "        tabwidth = tm.tmAveCharWidth * tabstop;")
    text = text.replace("(count + 4) * sizeof (WCHAR)", "((size_t)count + 4) * sizeof (WCHAR)")
    font = read(user / "windows/font.c")
    for name in ("DrawTextExW", "DrawTextW"):
        start = font.index("INT WINAPI " + name + "(")
        text += "\n" + font[start:font.index("\n}", start) + 2] + "\n"
    return text


def prepare(root, work):
    tree = root / "subsystems/win/win32k"
    user = tree / "user/user32"
    gdi = tree / "gdi/gdi32"
    objects = gdi / "objects"
    services = read(PORT / "services.h")
    spec = read(tree / "win32u/win32u.spec")
    for name in sorted(set(re.findall(r"\bNt(?:Gdi|User)\w+", services))):
        if not re.search(r"^\s*@ stdcall " + name + r"\(", spec, re.M):
            raise ValueError(f"Review missing win32u service: {name}")
    arc_types = between(read(tree / "include/ntgdityp.h"), "typedef enum _ARCTYPE", "} ARCTYPE")
    if re.findall(r"GdiType\w+", arc_types) != re.findall(r"GdiType\w+", services):
        raise ValueError("Review LiberNT ARCTYPE values")
    # Keep the original DC entry points, without the process-wide setup, CSR
    # connection or kernel callback table writes in the rest of dllmain.c.
    dc = between(read(user / "misc/dllmain.c"), "HDC\nWINAPI\nUser32GetDC(", "BOOLEAN gfFirstThread")
    write(work / "dc.c", '#include "user32.h"\nstatic const BOOL gfWin32kLockdown = FALSE;\n' + dc)

    # The client owns no UserApiHook. Export its actual implementation directly.
    # DrawState/GrayString are excluded until mirrored text and layout are supported.
    draw = read(user / "windows/draw.c")
    draw = draw.replace(between(draw, "BOOL\nWINAPI\nIntGrayString(", "BOOL WINAPI\nRealDrawFrameControl("), "")
    draw = draw.replace(between(draw, "BOOL WINAPI\nDrawFrameControl(", "BOOL WINAPI\nDrawEdge("), "")
    draw = draw.replace(between(draw, "BOOL WINAPI\nGrayStringA(", "BOOL WINAPI\nInvertRect("), "")
    draw = draw[:draw.index("BOOL WINAPI\nDrawStateA(")]
    draw = draw.replace("UINT cx, cy;", "UINT cx = 1, cy = 1;")
    write(work / "draw.c", draw)
    write(work / "text.c", text_unit(user))
    coord = between(read(objects / "coord.c"), "/* Windows converts xform1", "int\nWINAPI\nGetMapMode(")
    write(work / "coord.c", '#include "precomp.h"\n' + coord)
    path = read(objects / "path.c")
    # No MiniGDI miter-limit state is available yet.
    path = path.replace(between(path, "BOOL\nWINAPI\nSetMiterLimit(", "BOOL\nWINAPI\nStrokeAndFillPath("), "")
    write(work / "path.c", path)
    write(work / "debug.h", "/* No debug dependencies in linedda.c. */\n")
    write(work / "linedda.c", read(objects / "linedda.c"))
    write(work / "arc.c", read(objects / "arc.c"))
    write(work / "rect.c", read(user / "windows/rect.c"))
    for file in work.glob("*.c"):
        if re.search(r"\b(?:NtCurrent(?:Peb|Teb)|CsrClient\w*|KernelCallbackTable|__readgs\w+)\b", read(file)):
            raise ValueError(f"Review host state access in {file.name}")
    exports = read(ROOT / "Bridge/LiberNTGraphics.inc")
    for kind, provider, source in (("USER", PROVIDERS[0], user), ("GDI", PROVIDERS[1], gdi)):
        names = re.findall(r"^LIBERNT_" + kind + r"\((\w+)\)$", exports, re.M)
        if not names or len(names) != len(set(names)):
            raise ValueError(f"Invalid export list for {provider}")
        definitions = read(source / (source.name + ".spec"))
        aliases = {"DrawFrameControl": "RealDrawFrameControl"}
        for name in names:
            match = re.search(r"^\S+ stdcall " + name + r"\([^)]*\)(?:[ \t]+(\w+))?", definitions, re.M)
            if not match:
                raise ValueError(f"Review {source.name}.spec for {name}")
            target = match[1]
            if target and target.startswith("User32"):
                aliases[name] = target
            if target and target.startswith("NtUser") and not re.search(
                    r"ALIAS\(\w+, " + target + ", " + name + ",", services):
                raise ValueError(f"Review direct service alias {name} -> {target}")
        lines = [name + ("=" + aliases[name] if name in aliases else "") for name in names]
        write(work / (provider + ".def"), "EXPORTS\n" + "\n".join(lines) + "\n")
        print(f"{provider}: {len(names)} exports")


def build(work, out, syntax):
    if os.environ.get("VSCMD_ARG_TGT_ARCH") != "x64":
        raise SystemExit("Use the x64 Native Tools Command Prompt for Visual Studio.")
    flags = ["cl.exe", "/nologo", "/MD", "/O1", "/Gy", "/W3", "/utf-8", "/DUNICODE",
             "/D_UNICODE", "/D__REACTOS__", "/D_CRT_SECURE_NO_WARNINGS", "/I.", "/I" + str(PORT)]
    if syntax:
        flags.append("/Zs")

    def run(*args):
        subprocess.run(flags + list(map(str, args)), cwd=work, check=True)

    for name, files in ((PROVIDERS[2], [PORT / "services.c"]),
                        (PROVIDERS[1], ["linedda.c", "coord.c", "path.c", "arc.c"]),
                        (PROVIDERS[0], ["rect.c", "dc.c", "draw.c", "text.c", PORT / "user.c"])):
        link = [] if name == PROVIDERS[2] else ["bridgewin32u.lib", "/def:" + name + ".def"]
        run("/LD", *files, *([] if syntax else [
            "/Fe" + name + ".dll", "/link", "/opt:ref", "user32.lib", "gdi32.lib", *link]))
    run("/EHsc", ROOT / "GuestApps/Validation/LiberNTGraphics.cpp",
        *([] if syntax else ["/link", "/subsystem:windows", "user32.lib", "gdi32.lib"]))
    if syntax:
        return
    imports = runpy.run_path(str(ROOT / "Tools/Audit-GuestImports.py"))["imports"]
    dlls = [name + ".dll" for name in PROVIDERS]
    for dll in dlls:
        dependencies = {entry["library"].lower() for entry in imports(work / dll)}
        if "win32u.dll" in dependencies or (dll != dlls[2] and dlls[2] not in dependencies):
            raise ValueError(f"Invalid graphics imports for {dll}: {dependencies}")
    write(work / "LiberNTGraphics.exe.dll-overrides", "\n".join(dlls) + "\n")
    out.mkdir(parents=True, exist_ok=True)
    for name in [*dlls, "LiberNTGraphics.exe", "LiberNTGraphics.exe.dll-overrides"]:
        shutil.copy2(work / name, out / name)
    print(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT / "reactos-master")
    parser.add_argument("--inventory", type=Path, help="Write the full USER/GDI source dependency inventory as JSON")
    destination = parser.add_mutually_exclusive_group()
    destination.add_argument("--out", type=Path, default=Path(tempfile.gettempdir()) / "Bridge-LiberNTGraphics-x64")
    destination.add_argument("--stage", action="store_true", help="Include the experiment in the next x64 shell package")
    parser.add_argument("--syntax", action="store_true", help="MSVC syntax checks only, no binaries")
    parser.add_argument("--check", action="store_true", help="Check sources and declarations without MSVC")
    args = parser.parse_args()
    args.source = args.source.resolve()
    if args.inventory:
        inventory(args.source, args.inventory)
    with tempfile.TemporaryDirectory(prefix="BridgeGraphics-") as temp:
        work = Path(temp)
        prepare(args.source, work)
        if not args.check:
            out = ROOT / "GuestApps/Staged/LiberNTGraphics" if args.stage else args.out
            build(work, out, args.syntax)


if __name__ == "__main__":
    main()
