"""Test the default guest System32 policy in an isolated x64 Bridge process."""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

TOOLS = Path(__file__).resolve().parent
STAGED = TOOLS.parent / "GuestApps/Staged"
catalog = runpy.run_path(str(TOOLS / "Stage-LiberNTSystem.py"))
crt = runpy.run_path(str(TOOLS / "Test-LiberNTCrt.py"))


def test(work, name, case, images, labels, profile=None, system=None):
    root = Path(tempfile.mkdtemp(prefix=case + "-", dir=work))
    print(case, root, flush=True)
    windows = root / "drive_c/Windows"
    folder = windows / "System32"
    folder.mkdir(parents=True)
    for bundle, names in catalog["IMAGES"].items():
        for dll in names:
            shutil.copyfile((system or STAGED / bundle) / dll, folder / dll)
    target = windows / "test_apps" / name
    target.mkdir(parents=True)
    exe = target / (name + ".exe")
    if profile:
        (target / (exe.name + ".dll-overrides")).write_text(profile + "\n", encoding="ascii")
    if name in crt["TESTS"].values():
        lib = "ucrtbase" if name == "LiberNTUcrt" else "msvcrt"
        crt["compile_probe"](root, target, name, lib, internal=not images, v6=case == "v6")
        if case == "local":
            shutil.copyfile(folder / "ucrtbase.dll", target / "ucrtbase.dll")
        if case == "modified":
            dll = folder / "ucrtbase.dll"
            data = bytearray(dll.read_bytes())
            data[-1] ^= 1
            dll.write_bytes(data)
    elif name == "LiberNTControls":
        subprocess.run(["cl.exe", "/nologo", "/EHsc", "/MD", "/O2", "/DUNICODE", "/D_UNICODE",
                        "/DBRIDGE_EXPECT_GRAPHICS", "/DBRIDGE_EXPECT_SYSTEM",
                        TOOLS.parent / "GuestApps/Validation/LiberNTControls.cpp",
                        "/Fe" + str(exe), "user32.lib", "gdi32.lib", "/link", "/subsystem:windows",
                        "/delayLoad:comctl32.dll"], check=True, cwd=root)
    else:
        bundle = "LiberNTCrt" if name == "CrtValidation" else "LiberNTGraphics"
        shutil.copyfile(STAGED / bundle / exe.name, exe)
    if case == "missing-local":
        with (root / "runtime.log").open("wb") as log:
            status = subprocess.run([work / "HybridRuntime.exe", root, name], cwd=work,
                                    timeout=15, stdout=log, stderr=subprocess.STDOUT).returncode
        text = (root / "runtime.log").read_text(errors="replace")
        return (status == 5 and "error=126" in text and "DLL OVERRIDE ACTIVE:" not in text)
    ok = crt["execute"](work, root, name, images, labels, [] if images else ["ucrtbase.dll"])
    log = (root / "runtime.log").read_text(errors="replace").lower()
    prefix = "c:\\windows\\system32\\" if case != "local" else "c:\\windows\\test_apps\\liberntucrt\\"
    if case == "v6":
        # The Windows SDK import library can encode TaskDialogIndirect by ordinal.
        ok = (ok and any("comctl32.dll lacks " + key in log for key in ("#345.", "taskdialogindirect."))
              and "comctl32.dll loaded;" not in log)
    return ok and all("dll override active: " + prefix + dll + "." in log for dll in images)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, help="Reuse an isolated Bridge test host")
    parser.add_argument("--system", type=Path, help="Test MSBuild's staged System32 payload")
    opts = parser.parse_args()
    if os.environ.get("VSCMD_ARG_TGT_ARCH") != "x64":
        parser.error("Use the x64 Native Tools Command Prompt")
    catalog["stage"](check=True)
    work = opts.runtime or Path(tempfile.mkdtemp(prefix="Bridge-HybridRuntime-"))
    if not opts.runtime:
        runpy.run_path(str(TOOLS / "Test-HybridRuntime.py"))["compile_runtime"](work)
    ucrt = ["ucrtbase.dll"]
    graphics = ["libernt-user32.dll", "libernt-gdi32.dll", "bridgewin32u.dll"]
    file_io = ["Qualified System32 identity", "Win32 reads bytes from CRT file"]
    cases = [
        ("LiberNTUcrt", "api-set", ucrt, file_io),
        ("LiberNTMsvcrt", "legacy", ["msvcrt.dll"], file_io),
        ("CrtValidation", "dual", ucrt + ["msvcrt.dll"], ["CRT thread-local state", "Binary stdio"]),
        ("LiberNTGraphics", "graphics", graphics, ["Guest providers and service exports"]),
        ("LiberNTControls", "controls", graphics + ucrt + ["comctl32.dll", "libernt-mmio.dll"],
         ["ListView and Header class procedures", "Resize, WM_PRINTCLIENT", "Controls lifecycle"]),
        ("LiberNTUcrt", "v6", ucrt, file_io + ["Whole controls family fallback"]),
        ("LiberNTUcrt", "local", ucrt, file_io, "UCRTBASE.DLL"),
        ("LiberNTUcrt", "missing-local", [], [], "ucrtbase.dll"),
        ("LiberNTUcrt", "disabled", [], ["Internal CRT fallback"], "-ucrtbase.dll"),
        ("LiberNTUcrt", "modified", [], ["Internal CRT fallback"]),
    ]
    failed = [args[1] for args in cases if not test(work.resolve(), *args, system=opts.system)]
    if failed:
        raise SystemExit("Failed: " + ", ".join(failed))
    print(f"PASS: {len(cases)} guest System32 scenarios")
