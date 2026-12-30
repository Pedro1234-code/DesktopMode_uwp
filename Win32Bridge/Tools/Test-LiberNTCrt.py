"""Build and run full LiberNT CRT guest images in the isolated Bridge x64 host."""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "Tools"
TESTS = {"ucrtbase": "LiberNTUcrt", "msvcrt": "LiberNTMsvcrt"}


def build(build_dir):
    args = ["cmake", "-S", ROOT / "reactos-master", "-B", build_dir, "-G", "Ninja",
            "-DCMAKE_TOOLCHAIN_FILE=toolchain-msvc.cmake", "-DARCH=amd64", "-DCMAKE_BUILD_TYPE=Release"]
    for kind in ("BISON", "FLEX"):
        program = shutil.which("win_" + kind.lower())
        if program:
            args.append(f"-D{kind}_EXECUTABLE={program}")
    subprocess.run(args, check=True)
    subprocess.run(["cmake", "--build", build_dir, "--target", *TESTS, "-j", "6"], check=True)


def compile_probe(root, target, name, crt, internal=False, v6=False):
    dll = crt + ".dll"
    imported = "api-ms-win-crt-string-l1-1-0.dll" if crt == "ucrtbase" else dll
    (root / "probe.def").write_text(f"LIBRARY {imported}\nEXPORTS\n iswctype\n", encoding="ascii")
    subprocess.run(["lib.exe", "/nologo", "/machine:x64", "/def:probe.def", "/out:probe.lib"],
                   cwd=root, check=True)
    subprocess.run(["cl.exe", "/nologo", "/MD", "/O1", "/GS-", "/Zl", "/Oi-", "/DUNICODE", "/D_UNICODE",
                    *(["/DTEST_UCRT"] if crt == "ucrtbase" else []),
                    *(["/DTEST_V6_IMPORT", "comctl32.lib"] if v6 else []),
                    *(["/DTEST_INTERNAL"] if internal else []),
                    ROOT / "GuestApps/Validation/LiberNTCrt.c", "/Fe" + str(target / (name + ".exe")),
                    "/link", "/entry:Probe", "/nodefaultlib", "/subsystem:windows", "kernel32.lib",
                    "probe.lib"], cwd=root, check=True)


def probe(work, build_dir, crt, name, package):
    root = Path(tempfile.mkdtemp(prefix=name + "-", dir=work))
    tests = root / "drive_c/Windows/test_apps"
    target = tests / name
    target.mkdir(parents=True)
    dll = crt + ".dll"
    src = build_dir / "dll/win32" / crt / dll
    exports = runpy.run_path(str(TOOLS / "Extract-ExportKinds.py"))["read_exports"](src.read_bytes())
    generated = src.with_name(crt + "_stubs.c").read_text(encoding="utf-8")
    print(dll, len(exports), "exports,", generated.count("SPEC_STUB_TEXT "),
          "generated stubs", root, flush=True)
    shutil.copyfile(src, target / dll)
    (target / (name + ".exe.dll-overrides")).write_text(dll + "\n", encoding="ascii")
    compile_probe(root, target, name, crt)
    for item in target.iterdir():
        shutil.copyfile(item, package / item.name)
    return execute(work, root, name, [dll], ["Win32 reads bytes from CRT file"])


def execute(work, root, name, providers, required, forbidden=()):
    tests = root / "drive_c/Windows/test_apps"
    with (root / "runtime.log").open("wb") as output:
        try:
            status = subprocess.run([work / "HybridRuntime.exe", root, name], cwd=work,
                                    timeout=15, stdout=output, stderr=subprocess.STDOUT).returncode
        except subprocess.TimeoutExpired:
            status = "timeout"
    log = tests / "logs" / (name + ".log")
    events = log.read_text(encoding="ascii") if log.exists() else ""
    runtime = (root / "runtime.log").read_text(errors="replace")
    print(events, "exit", status, flush=True)
    for line in runtime.splitlines():
        if any(key in line for key in ("IMPORT MISSING", "OVERRIDE ACTIVE", "RUN FAILED", "DLL FAILED:")):
            print(line)
    if status == "timeout":
        print("Check", root / "pending.log")
    active = {line.split(" [event=")[0].rsplit("\\", 1)[-1].rstrip(".").lower()
              for line in runtime.splitlines() if line.startswith("DLL OVERRIDE ACTIVE: ")}
    return (status == 0 and all(" PASS " + label in events for label in required)
            and " FAIL " not in events and set(providers) <= active and not active.intersection(forbidden)
            and "STUB CALL:" not in runtime and "IMPORT MISSING:" not in runtime)


def suite(work, package):
    name = "CrtValidation"
    root = Path(tempfile.mkdtemp(prefix=name + "-", dir=work))
    print(root, flush=True)
    target = root / "drive_c/Windows/test_apps" / name
    target.mkdir(parents=True)
    command = ["cl.exe", "/nologo", "/O2", "/MD", "/std:c++17", "/EHsc", "/d2FH4-",
               "/DNOMINMAX", "/DUNICODE", "/D_UNICODE", "/DBRIDGE_HYBRID_AUTOMATIC",
               ROOT / "GuestApps/Validation/CrtValidation.cpp", "/Fe" + str(target / (name + ".exe")),
               "/link", "/subsystem:windows", "user32.lib", "gdi32.lib"]
    subprocess.run(command, cwd=root, check=True)
    providers = [crt + ".dll" for crt in TESTS]
    for dll in providers:
        shutil.copyfile(package / dll, target / dll)
    (target / (name + ".exe.dll-overrides")).write_text("\n".join(providers) + "\n", encoding="ascii")
    for item in target.iterdir():
        if item.suffix != ".dll":
            shutil.copyfile(item, package / item.name)
    return execute(work, root, name, providers, ["Heap and alignment", "Formatting and scanning",
        "Binary stdio", "C++ exceptions and unwind", "RTTI and dynamic_cast",
        "Legacy MSVCRT exception objects", "Locale and Unicode", "CRT thread-local state"])


def controls(work, package, fallback=False):
    name = "LiberNTControls"
    root = Path(tempfile.mkdtemp(prefix=name + "-", dir=work))
    print(root, flush=True)
    target = root / "drive_c/Windows/test_apps" / name
    source = ROOT / "GuestApps/Staged/LiberNTCombined"
    shutil.copytree(source, target)
    profile = target / (name + ".exe.dll-overrides")
    providers = [line for line in profile.read_text(encoding="ascii").splitlines()
                 if line and line != "ucrtbase.dll"]
    if not fallback:
        providers.append("ucrtbase.dll")
    profile.write_text("\n".join(providers) + "\n", encoding="ascii")
    shutil.copyfile(package / "ucrtbase.dll", target / "ucrtbase.dll")
    # Also test fallback with the DLL present but unselected.
    ok = execute(work, root, name, providers, ["ListView and Header class procedures",
                 "Resize, WM_PRINTCLIENT", "Label edit and cancel", "Controls lifecycle"],
                 ["ucrtbase.dll"] if fallback else [])
    return ok, profile


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path(tempfile.gettempdir()) / "wbcrt64")
    parser.add_argument("--built", action="store_true", help="Use existing LiberNT CMake output")
    parser.add_argument("--runtime", type=Path, help="Reuse an existing isolated test host folder")
    parser.add_argument("--controls", action="store_true", help="Test the staged combined controls against UCRT")
    parser.add_argument("--stage", action="store_true", help="Stage passing local x64 guest bundles for the shell")
    opts = parser.parse_args()
    if os.environ.get("VSCMD_ARG_TGT_ARCH") != "x64":
        parser.error("Run from a VS x64 Native Tools prompt")
    if not opts.built:
        build(opts.build)
    work = opts.runtime or Path(tempfile.mkdtemp(prefix="Bridge-HybridRuntime-"))
    if not opts.runtime:
        runpy.run_path(str(TOOLS / "Test-HybridRuntime.py"))["compile_runtime"](work)
    work = work.resolve()
    package = Path(tempfile.mkdtemp(prefix="CrtBundle-", dir=work))
    results = [probe(work, opts.build.resolve(), crt, name, package) for crt, name in TESTS.items()]
    results.append(suite(work, package))
    if opts.controls:
        ok, profile = controls(work, package)
        results.append(ok)
        results.append(controls(work, package, fallback=True)[0])
    if all(results) and opts.stage:
        staged = ROOT / "GuestApps/Staged"
        shutil.copytree(package, staged / "LiberNTCrt", dirs_exist_ok=True)
        if opts.controls:
            shutil.copyfile(package / "ucrtbase.dll", staged / "LiberNTCombined/ucrtbase.dll")
            shutil.copyfile(profile, staged / "LiberNTCombined" / profile.name)
        if (staged / "LiberNTCombined/comctl32.dll").exists():
            runpy.run_path(str(TOOLS / "Stage-LiberNTSystem.py"))["stage"]()
        print("Staged", staged / "LiberNTCrt")
    raise SystemExit(0 if all(results) else 1)
