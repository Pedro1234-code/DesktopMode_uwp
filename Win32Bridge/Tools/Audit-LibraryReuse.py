"""Rank x64 library candidates by direct dependency surface. No guest code is run."""
import argparse
import json
import runpy
import struct
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
audit = runpy.run_path(str(ROOT / "Tools/Audit-GuestImports.py"))
read_exports = runpy.run_path(str(ROOT / "Tools/Extract-ExportKinds.py"))["read_exports"]


def inspect(path, covered):
    with path.open("rb") as image:
        if audit["layout"](image.read(4096))[2] != 8:
            raise ValueError("Expected AMD64")
    groups = {"static": {}, "delay": {}}
    for item in audit["imports"](path):
        group = groups["delay" if item["delay"] else "static"]
        group.setdefault(item["library"].lower(), set()).add(item["name"])
    result = {"module": path.name.lower()}
    try:
        exports = read_exports(path.read_bytes())
        result["exports"] = dict(Counter(kind for kind, _ in exports.values()))
        result["forwarders"] = {name or f"#{ordinal}": target
                                for (ordinal, name), (_, target) in exports.items() if target}
    except (ValueError, struct.error) as error:
        result["export_error"] = str(error)
    for kind, libraries in groups.items():
        result[kind] = {
            dll: {"count": len(names),
                  "unconfirmed": sorted(name for name in names if not covered(dll, name))}
            for dll, names in sorted(libraries.items())
        }
    result["references"] = [
        str(directory.relative_to(ROOT)) for directory in
        (ROOT / "WineSource/wine-master/dlls" / path.stem.lower(),
         ROOT / "reactos-master/dll/win32" / path.stem.lower())
        if directory.is_dir()
    ]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=ROOT / "GuestApps/W7PE/Windows/System32")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    covered = audit["x64_checker"](ROOT / "Bridge")
    modules, skipped = [], {}
    for path in sorted(args.directory.glob("*.dll")):
        try:
            modules.append(inspect(path, covered))
        except (OSError, ValueError, struct.error) as error:
            skipped[path.name] = str(error)
    if not modules:
        parser.error("No readable x64 modules")
    if args.output:
        args.output.write_text(json.dumps({"modules": modules, "skipped": skipped}, indent=2),
                               encoding="utf-8")
    print(f"{len(modules)} analyzed, {len(skipped)} skipped")
    print("DLL   static   unconfirmed by source scan   delay   reference directories")
    rows = []
    for module in modules:
        static = module["static"].values()
        if static and module["references"] and module.get("exports", {}).get("function"):
            rows.append((sum(len(lib["unconfirmed"]) for lib in static),
                         sum(lib["count"] for lib in static), module["module"],
                         sum(lib["count"] for lib in module["delay"].values()),
                         len(module["references"])))
    for index, (unknown, count, name, delay, refs) in enumerate(sorted(rows)):
        if index < 12 or name in {"comctl32.dll", "shlwapi.dll", "version.dll", "comdlg32.dll"}:
            print(name, count, unknown, delay, refs)


if __name__ == "__main__":
    main()
