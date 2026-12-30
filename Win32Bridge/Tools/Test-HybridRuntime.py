"""Isolated x64 guest integration checks. Run from a VS x64 Native Tools prompt."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "Tools"
STAGED = ROOT / "GuestApps" / "Staged"


def command(args, work):
    subprocess.run([str(a) for a in args], cwd=work, check=True)


def compile_runtime(work):
    # No shell, app package, project output, precompiled headers or diagnostic
    # stubs. Missing contracts must be visible even in the integration test.
    project = ET.parse(ROOT / "Win32Bridge.vcxproj")
    cpp, cx = [], []
    for node in project.findall(".//{*}ClCompile"):
        name = node.get("Include", "")
        if not name.startswith("Bridge\\") or "*" in name:
            continue
        (cpp if node.findtext("{*}CompileAsWinRT") == "false" else cx).append(ROOT / name)
    compiler = ["cl.exe", "/nologo", "/c", "/std:c++17", "/utf-8", "/Od", "/Gy", "/MD",
                "/DNDEBUG", "/MP4", "/bigobj", "/EHsc", "/W1", "/DUNICODE", "/D_UNICODE",
                "/DWINAPI_FAMILY=WINAPI_FAMILY_APP", "/I" + str(ROOT)]
    refs = Path(os.environ["WindowsSdkDir"]) / "UnionMetadata" / os.environ["WindowsSDKVersion"]
    store = Path(os.environ["VCToolsInstallDir"]) / "lib/x86/store/references"
    cx_flags = ["/ZW", "/AI" + str(refs), "/AI" + str(store)]
    command(compiler + cx_flags + ["/d2FH4-"] + cx, work)
    command(compiler + cpp, work)
    runner = TOOLS / "Test-HybridRuntime.cpp"
    command(compiler + cx_flags + [runner], work)
    command(["link.exe", "/nologo", "/incremental:no", "/opt:ref", "/subsystem:console",
             "/out:HybridRuntime.exe", "/winmd:no", *[s.stem + ".obj" for s in cx + cpp + [runner]],
             "WindowsApp.lib", "runtimeobject.lib", "d2d1.lib", "dwrite.lib", "windowscodecs.lib",
             "ole32.lib", "oleaut32.lib", "bcrypt.lib", "d3d11.lib", "dxgi.lib"], work)


def run_probes(work):
    command(["cl.exe", "/nologo", "/EHsc", "/MD", "/O1", "/Gy", "/std:c++17", "/d2FH4-",
             "/DUNICODE", "/D_UNICODE", "/DBRIDGE_HYBRID_AUTOMATIC",
             ROOT / "GuestApps/Validation/SystemValidation.cpp", "/FeHybridSystem.exe",
             "/link", "/opt:ref", "/subsystem:windows", "user32.lib", "gdi32.lib",
             "shlwapi.lib", "ole32.lib"], work)
    failed = []
    for name, bundle, minimum in (("HybridSystem", None, 6), ("LiberNTGraphics", "LiberNTGraphics", 3),
                                  ("LiberNTControls", "LiberNTCombined", 2)):
        root = Path(tempfile.mkdtemp(prefix=name + "-", dir=work))
        tests = root / "drive_c/Windows/test_apps"
        target = tests / name
        target.mkdir(parents=True)
        source = STAGED / bundle if bundle else work
        exe = name + ".exe"
        shutil.copyfile(source / exe, target / exe)
        if bundle:
            profile = exe + ".dll-overrides"
            shutil.copyfile(source / profile, target / profile)
            for dll in (target / profile).read_text(encoding="ascii").splitlines():
                if Path(dll).name != dll or not dll.lower().endswith(".dll"):
                    raise ValueError("Unexpected profile entry")
                shutil.copyfile(source / dll, target / dll)
        with (root / "runtime.log").open("wb") as output:
            try:
                result = subprocess.run([work / "HybridRuntime.exe", root, name], cwd=work,
                                        stdout=output, stderr=subprocess.STDOUT, timeout=12).returncode
            except subprocess.TimeoutExpired:
                result = "timeout"
        log = tests / "logs" / (name + ".log")
        events = log.read_text(encoding="utf-8") if log.exists() else ""
        print(f"{name} exit={result} in {root}\n{events}", flush=True)
        if result != 0 or events.count(" PASS ") < minimum or " FAIL " in events:
            failed.append(name)
    if failed:
        raise SystemExit("Failed checks: " + ", ".join(failed))


if __name__ == "__main__":
    if os.environ.get("VSCMD_ARG_TGT_ARCH") != "x64":
        raise SystemExit("Use the x64 Native Tools Command Prompt for Visual Studio.")
    work = Path(tempfile.mkdtemp(prefix="Bridge-HybridRuntime-"))
    print(work, flush=True)
    compile_runtime(work)
    run_probes(work)
