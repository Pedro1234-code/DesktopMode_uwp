"""Audit the staged combined profile and optionally compare a desktop reference.

No PE is executed. A registered name is only a source candidate. Diagnostic
entries permit binding on Release x64 but cannot implement an operation.
"""
import argparse
from collections import Counter
from pathlib import Path
import re
import runpy
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
BRIDGE = ROOT / "Bridge"
AUDIT = runpy.run_path(str(ROOT / "Tools/Audit-GuestImports.py"))
exports = runpy.run_path(str(ROOT / "Tools/Extract-ExportKinds.py"))["read_exports"]
APP = "LiberNTControls.exe"
PROFILE = APP + ".dll-overrides"
CONTROLS = "comctl32.dll"
SERVICES = "bridgewin32u.dll"


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def diagnostics():
    entries = set()
    for shard in (BRIDGE / "Generated/DiagnosticStubs").glob("DiagnosticStubShard*.cpp"):
        for library, name in re.findall(r'^X\(\d+, L"([^"]+)", L"([^"]+)"',
                                        shard.read_text(encoding="utf-8-sig"), re.M):
            entries.add((library.lower(), name))
    return entries


def audit(bundle, reference):
    covered = AUDIT["x64_checker"](BRIDGE)
    providers = {"USER": "libernt-user32.dll", "GDI": "libernt-gdi32.dll",
                 "MMIO": "libernt-mmio.dll"}
    files = {CONTROLS, SERVICES, *providers.values()}
    selected = (bundle / PROFILE).read_text(encoding="ascii").splitlines()
    if "ucrtbase.dll" in selected:
        files.add("ucrtbase.dll")
    require(set(selected) == files and len(selected) == len(files), "Incomplete or duplicate profile")
    project = ET.parse(ROOT.parent / "factoryos-10x-shell/factoryos-10x-shell.csproj")
    packaged = set()
    for node in project.findall(".//{*}Content"):
        link = node.findtext("{*}Link", "")
        if link == r"GuestRuntimeDefaults\Windows\test_apps\LiberNTCombined\%(Filename)%(Extension)":
            packaged.update(p.rsplit("\\", 1)[-1] for p in node.attrib["Include"].split(";"))
    if not (bundle / "ucrtbase.dll").exists():
        packaged.discard("ucrtbase.dll")
    require(packaged == files | {APP, PROFILE}, "Shell package and profile disagree")
    available = {}
    for dll in files:
        available[dll] = {name for (_, name), (kind, _) in exports((bundle / dll).read_bytes()).items()
                          if name and kind not in ("data", "forwarder")}
    require("InitCommonControlsEx" in available[CONTROLS], "Missing control initializer")
    routes = {}
    source = (BRIDGE / "LiberNTGraphics.inc").read_text(encoding="utf-8")
    for kind, name in re.findall(r"^LIBERNT_(USER|GDI)\((\w+)\)$", source, re.M):
        dll = providers[kind]
        require(name in available[dll], f"Missing provider export {dll}!{name}")
        routes[(kind.lower() + "32.dll", name)] = dll
    require(routes, "No graphics entries")
    source = (BRIDGE / "LiberNTMmio.inc").read_text(encoding="utf-8")
    mmio = set(re.findall(r"^LIBERNT_MMIO\((\w+)\)$", source, re.M))
    require(mmio and available[providers["MMIO"]] == mmio, "MMIO provider family mismatch")
    probe = (ROOT / "GuestApps/Validation/LiberNTControls.cpp").read_text(encoding="utf-8")
    checked_mmio = set(re.findall(r"^\s+CHECK_MMIO\((mmio\w+)\);", probe, re.M))
    require(checked_mmio and checked_mmio <= mmio, "Missing dynamic MMIO test exports")
    for name in mmio:
        routes["winmm.dll", name] = providers["MMIO"]
    stubs, required, missing = diagnostics(), set(), set()
    for module in sorted(files | {APP}):
        path = bundle / module
        require(AUDIT["layout"](path.read_bytes())[2] == 8, f"Not AMD64: {module}")
        bound = Counter()
        imports = AUDIT["imports"](path)
        if module == APP:
            static = {(AUDIT["canonical"](i["library"]), i["name"]) for i in imports if not i["delay"]}
            delayed = {(AUDIT["canonical"](i["library"]), i["name"]) for i in imports if i["delay"]}
            require({("user32.dll", "GetDC"), ("gdi32.dll", "BeginPath")} <= static,
                    "Graphics identity test requires both ordinary imports")
            require((CONTROLS, "ImageList_Create") in delayed and
                    not any(dll == CONTROLS for dll, _ in static),
                    "COMCTL32 must be delay-loaded after the explicit load and release test")
        for row in imports:
            dll = AUDIT["canonical"](row["library"])
            name = row["name"]
            if module in (CONTROLS, APP):
                require(dll not in files - {CONTROLS, "ucrtbase.dll"}, "Desktop reference was staged as guest")
                dll = routes.get((dll, name), dll)
            if dll in files:
                require(name in available[dll], f"{module} needs missing {dll}!{name}")
            elif not covered(dll, name):
                entry = (dll, name)
                (required if not row["delay"] and entry in stubs else missing).add(entry)
            bound[dll, name] += 1
        if module == CONTROLS:
            for provider in providers.values():
                count = sum(n for (dll, _), n in bound.items() if dll == provider)
                require(count, f"No routes into {provider}")
                print(f"{provider}: {count} routed imports")
            if reference:
                actual = Counter((AUDIT["canonical"](s["library"]), s["name"])
                                 for s in AUDIT["imports"](reference / module))
                require(bound == actual, f"Reference differs: {actual - bound}, {bound - actual}")
                for dll in files - {CONTROLS, "ucrtbase.dll"}:
                    require((bundle / dll).read_bytes() == (reference / dll).read_bytes(),
                            f"Reference provider mismatch: {dll}")
                print("Desktop reference IAT matches guest routing")
        print(f"{module}: {len(imports)} imports scanned")
    for dll, name in sorted(required):
        print(f"Diagnostic candidate: {dll}!{name}")
    require(not missing, f"No source or diagnostic candidates: {sorted(missing)}")
    require(not required, f"Regression to diagnostic-only imports: {sorted(required)}")
    print(f"PASS package and static audit. {len(required)} diagnostic candidates. Runtime unverified.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", type=Path, default=ROOT / "GuestApps/Staged/LiberNTCombined")
    parser.add_argument("--reference", type=Path)
    args = parser.parse_args()
    audit(args.bundle, args.reference)
