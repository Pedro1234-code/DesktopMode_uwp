"""Generate NT 6.1 guest stubs using the export index and ReactOS .spec files."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import runpy


ROOT = Path(__file__).resolve().parents[1]
FUNCTION_KINDS = {"stdcall", "cdecl", "fastcall", "varargs", "thiscall"}

# An export name and a prototype do not establish a safe return value.
# Only entries with a reviewed failure contract belong here.
TYPED = {
    ("kernel32.dll", "GetSystemRegistryQuota"): ("BOOL", "DWORD*, DWORD*", "FALSE"),
    ("kernel32.dll", "GetNumaProcessorNode"): ("BOOL", "UCHAR, UCHAR*", "FALSE"),
    ("kernel32.dll", "GetFirmwareEnvironmentVariableA"): ("DWORD", "LPCSTR, LPCSTR, void*, DWORD", "0"),
    ("kernel32.dll", "GetFirmwareEnvironmentVariableW"): ("DWORD", "LPCWSTR, LPCWSTR, void*, DWORD", "0"),
}


def read_specs(root, libraries):
    names = defaultdict(set)
    ordinals = defaultdict(set)
    if not root.is_dir():
        raise ValueError(f"ReactOS directory not found: {root}")
    for path in sorted(root.rglob("*.spec")):
        candidates = [path.stem.lower() + extension for extension in (".dll", ".drv", ".cpl", ".ocx")]
        matches = [library for library in candidates if library in libraries]
        if len(matches) != 1:
            continue
        library = matches[0]
        for line in path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
            fields = line.split("#", 1)[0].split()
            if len(fields) < 3 or not (fields[0] == "@" or fields[0].isdecimal()):
                continue
            ordinal, kind, *parts = fields
            flags = []
            while parts and parts[0].startswith("-"):
                flags.append(parts.pop(0))
            architectures = next((flag.split("=", 1)[1].split(",") for flag in flags if flag.startswith("-arch=")), None)
            if "-i386" in flags or (architectures is not None and not set(architectures) & {"x86_64", "amd64", "win64"}):
                continue
            if not parts:
                continue
            name = parts[0].split("(", 1)[0]
            # A ReactOS 'stub' declaration alone does not establish code vs data.
            if kind in FUNCTION_KINDS:
                classification = "function"
            elif kind in {"extern", "equate"}:
                classification = "data"
            else:
                classification = "unknown"
            if name != "@":
                names[library, name].add(classification)
            if ordinal.isdecimal() and ("-noname" in flags or name == "@"):
                ordinals[library, int(ordinal)].add(classification)
    return names, ordinals


def legacy_stub_ordinals(index):
    explicit = r'RecordStubCall\(BridgeGetCurrentProcessId\(\),\s*L"([^"]+)",\s*L"([^"]+)"'
    named = set()
    for path in (ROOT / "Bridge").rglob("*"):
        if path.suffix in {".cpp", ".inl"} and not path.name.startswith("Generated"):
            named.update(re.findall(explicit, path.read_text(encoding="utf-8-sig", errors="replace")))
    optional = (ROOT / "Bridge/OptionalApiStubs.inl").read_text(encoding="utf-8-sig")
    named.update(re.findall(r'^\s*X\(L"([^"]+)",\s*\w+,\s*(\w+),', optional, re.M))
    return [
        f'{{ L{json.dumps(library)}, L{json.dumps(name)}, {index[library, name]["ordinal"]} }},'
        for library, name in sorted(named)
        if (library, name) in index and 0 < index[library, name]["ordinal"] <= 65535
    ]


def generate(reference, reactos, pe_kinds=None):
    audit = runpy.run_path(str(ROOT / "Tools/Generate-ExportMap.py"))
    bindings = audit["extract_bindings"](include_generated=False)
    aliases = audit["read_aliases"]()
    image_evidence = json.loads(pe_kinds.read_text(encoding="utf-8")) if pe_kinds else {}
    modules = {}
    image_kinds = {}
    for path in sorted(reference.glob("*.json")):
        library = path.stem.lower()
        reference_module = json.loads(path.read_text(encoding="utf-8-sig"))
        modules[library] = reference_module["exports"]
        evidence = image_evidence.get(library)
        if evidence and evidence["md5"] == str(reference_module.get("md5")).lower():
            for kind in ("function", "data"):
                for ordinal in evidence.get(kind, ()):
                    image_kinds[library, ordinal] = kind
    if not modules:
        raise ValueError(f"No export JSON files found in {reference}")
    names, ordinals = read_specs(reactos, modules)
    if not names:
        raise ValueError("No matching ReactOS export specifications found")

    canonical = runpy.run_path(str(ROOT / "Tools/Audit-GuestImports.py"))["canonical"]
    index = {}
    for library, exports in modules.items():
        for entry in exports:
            if entry["name"]:
                index[library, entry["name"]] = entry
            index[library, f'#{entry["ordinal"]}'] = entry

    def forward_target(library, symbol):
        seen = set()
        while (library, symbol) not in seen and len(seen) < 32:
            seen.add((library, symbol))
            entry = index.get((library, symbol))
            forwarder = entry.get("forwarder") if entry else None
            if not forwarder:
                # A reference ordinal can identify a named export even when
                # the Bridge only registers the destination by name.
                return library, (entry.get("name") or symbol) if entry else symbol
            module, separator, symbol = forwarder.rpartition(".")
            if not separator or not module or not symbol:
                return None
            module = module.lower()
            library = canonical(module if "." in module else module + ".dll")
        return None

    def direct_target(key):
        seen = set()
        while key not in seen and len(seen) < 32:
            seen.add(key)
            library, symbol = key
            entries = bindings.get(library, {})
            binding = entries.get((False, symbol)) or entries.get((True, symbol.lower()))
            if binding == "direct":
                return key
            if binding or key not in aliases:
                return None
            host, name = aliases[key]
            key = canonical(host), name
        return None

    def kinds_of(key):
        library, symbol = key
        spec = (ordinals.get((library, int(symbol[1:]))) if symbol.startswith("#") and symbol[1:].isdigit()
                else names.get(key))
        entry = index.get(key)
        binary = image_kinds.get((library, entry["ordinal"])) if entry else None
        if binary == "data":
            return {"data"}
        if binary == "function" and (not spec or "data" not in spec):
            return {"function"}
        return spec

    def alias_fields(symbol):
        if symbol.startswith("#") and symbol[1:].isdigit():
            return 'L"", ' + symbol[1:]
        return f"L{json.dumps(symbol)}, 0"

    counts = {}
    typed = []
    diagnostic = []
    forwarders = []
    for library, exports in modules.items():
        rows = {(entry["ordinal"], entry["name"] or "", entry.get("forwarder")) for entry in exports}
        counts[library] = Counter()
        for ordinal, name, forwarder in sorted(rows, key=lambda row: (row[1], row[0], row[2] or "")):
            symbol = name or f"#{ordinal}"
            current = audit["classify_export"](library, symbol, bindings, aliases)
            contract = TYPED.get((library, name))
            target = forward_target(library, symbol) if forwarder else None
            bound_target = direct_target(target) if target and kinds_of(target) != {"data"} else None
            if current != "unknown":
                category = current
            elif bound_target:
                target_library, target_symbol = bound_target
                forwarders.append(f'{{ L{json.dumps(library)}, {alias_fields(symbol)}, '
                                  f'L{json.dumps(target_library)}, {alias_fields(target_symbol)} }},')
                category = "alias"
            elif contract:
                result_type, parameters, failure = contract
                typed.append(f'X(L"{library}", {result_type}, {name}, {ordinal}, ({parameters}), '
                             f'BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return {failure};)')
                category = "typed"
            else:
                kinds = kinds_of(target) if target else (None if forwarder else kinds_of((library, symbol)))
                if kinds == {"function"} and 0 < ordinal <= 65535 and all(32 <= ord(char) < 127 for char in library + name):
                    diagnostic.append(f'X({len(diagnostic)}, L{json.dumps(library)}, '
                                      f'L{json.dumps(name)}, {ordinal})')
                    category = "diagnostic"
                else:
                    category = "data" if kinds == {"data"} else ("forwarder" if forwarder else "unknown")
            counts[library][category] += 1
    return typed, diagnostic, forwarders, legacy_stub_ordinals(index), counts


def report(counts):
    def row(library, values):
        real = values["direct"] + values["alias"]
        total = values.total()
        diagnostic = real + values["limited"] + values["typed"] + values["diagnostic"]
        coverage = f"{100 * diagnostic / total:.1f}%" if total else "—"
        columns = [library, total, real, values["limited"], values["typed"], values["diagnostic"],
                   values["forwarder"], values["data"], values["unknown"], coverage]
        return "| " + " | ".join(map(str, columns)) + " |"

    return [
        "# NT 6.1 generated stub coverage", "",
        "Static source audit. The generator uses ReactOS specifications and AMD64 unwind and section evidence from PE images whose hashes match the NT 6.1 reference. Diagnostic coverage reflects Release x64 defaults and includes existing limited or conditional bindings. Runtime resolution and application behavior can differ.", "",
        "| Library | Exports | Binding | Existing limited | Generated typed | Diagnostic only | Pending forwarder | Data | Unclassified | Diagnostic coverage |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        row("**Total**", sum(counts.values(), Counter())),
        *(row(f"`{library}`", values) for library, values in counts.items()),
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, default=ROOT / "exports_ref/exports/nt61_x64")
    parser.add_argument("--reactos", type=Path, default=ROOT / "reactos-master")
    parser.add_argument("--pe-kinds", type=Path, default=ROOT / "Tools/nt61-pe-export-kinds.json")
    parser.add_argument("--check", action="store_true", help="Check generated files without writing")
    args = parser.parse_args()
    typed, diagnostic, forwarders, ordinals, counts = generate(args.reference, args.reactos, args.pe_kinds)
    header = "// Generated by Tools/Generate-ApiStubs.py."
    outputs = {
        ROOT / "Bridge/GeneratedTypedApiStubs.inl": [header, *typed],
        ROOT / "Bridge/GeneratedDiagnosticApiStubs.inl": [header, *diagnostic],
        ROOT / "Bridge/GeneratedReferenceForwarders.inl": [header, *forwarders],
        ROOT / "Bridge/GeneratedLegacyStubOrdinals.inl": [header, *ordinals],
        ROOT / "GENERATED-STUBS.md": report(counts),
    }
    stale = []
    for path, lines in outputs.items():
        contents = "\n".join(lines) + "\n"
        if args.check:
            if not path.is_file() or path.read_text(encoding="utf-8") != contents:
                stale.append(str(path))
        else:
            path.write_text(contents, encoding="utf-8")
    if stale:
        parser.exit(1, "Stale generated files: " + ", ".join(stale) + "\n")
    print(f"{len(typed)} typed stubs, {len(diagnostic)} diagnostic stubs and "
          f"{len(forwarders)} reference forwarders across {len(counts)} libraries")


if __name__ == "__main__":
    main()
