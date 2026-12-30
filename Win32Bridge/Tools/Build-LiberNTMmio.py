"""Build LiberNT's Wine-derived MMIO unit as an app-local AMD64 guest DLL."""
import argparse
from pathlib import Path
import os
import re
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
tools = runpy.run_path(str(ROOT / "Tools/Build-LiberNTGraphics.py"))
read, between, write = (tools[f] for f in ("read", "between", "write"))


def build(tree, out):
    if os.environ.get("VSCMD_ARG_TGT_ARCH") != "x64":
        raise SystemExit("Use the x64 Visual Studio developer shell.")
    src = tree / "dll/win32/winmm"
    unit, header = read(src / "mmio.c"), read(src / "winemm.h")
    functions = re.findall(r"^LIBERNT_MMIO\((\w+)\)$", read(ROOT / "Bridge/LiberNTMmio.inc"), re.M)
    expected = re.findall(r"^@ stdcall (mmio\w+)\(", read(src / "winmm.spec"), re.M)
    if not functions or sorted(functions) != sorted(expected):
        raise ValueError("Review MMIO family and winmm.spec before building")
    # Keep the upstream notice, data structures and implementation. Replace
    # internal headers and the WINMM process initializer with the SDK shim.
    internal = between(unit, "#ifdef __REACTOS__", "static WINE_MMIO *MMIOList;")
    structs = between(header, "struct IOProcList\n", "/* function prototypes */")
    unit = unit.replace(internal, '#include "compat.h"\n' + structs)
    with tempfile.TemporaryDirectory(prefix="Bridge-mmio-") as folder:
        work = Path(folder)
        write(work / "mmio.c", unit)
        write(work / "mmio.def", "EXPORTS\n" + "\n".join(functions) + "\n")
        dll = "libernt-mmio.dll"
        subprocess.run(["cl.exe", "/nologo", "/LD", "/O2", "/MD", "/W3", "/utf-8", "/DNDEBUG",
                        "/D_CRT_SECURE_NO_WARNINGS", "/I" + str(ROOT / "Tools/LiberNTMmio"),
                        "mmio.c", "/Fe" + dll, "/link", "/Brepro", "/def:mmio.def", "/opt:ref"], cwd=work, check=True)
        audit = runpy.run_path(str(ROOT / "Tools/Audit-GuestImports.py"))
        covered = audit["x64_checker"](ROOT / "Bridge")
        missing = [s for s in audit["imports"](work / dll) if not covered(s["library"], s["name"])]
        if missing:
            raise ValueError(f"Unverified MMIO dependencies: {missing}")
        out.mkdir(parents=True, exist_ok=True)
        for file in (dll, "libernt-mmio.lib"):
            shutil.copy2(work / file, out / file)
        print(f"{dll}: {len(functions)} named exports")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT / "reactos-master")
    parser.add_argument("--out", type=Path, default=Path(tempfile.gettempdir()) / "Bridge-mmio-x64")
    args = parser.parse_args()
    build(args.source.resolve(), args.out.resolve())
