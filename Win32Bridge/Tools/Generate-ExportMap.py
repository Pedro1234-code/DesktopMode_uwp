"""Generate a static Win32Bridge export map against the Windows 7 x64 index."""

import argparse
from collections import Counter, defaultdict
from html import escape
from pathlib import Path
import json
import re


ROOT = Path(__file__).resolve().parents[1]
STATES = {"direct": "#329d79", "alias": "#4b80c9", "typed": "#dda244",
          "limited": "#a66b37", "diagnostic": "#9a6acd", "unknown": "#273548"}
LABELS = {"direct": "Direct binding", "alias": "Alias / forwarder to binding",
          "typed": "Generated typed stub", "limited": "Existing stub / conditional",
          "diagnostic": "Release x64 diagnostic stub", "unknown": "No binding identified"}

# These resolver branches and tables are scoped to their guest DLL families.
SINGLE = {
    "advapi32.dll": ("Advapi32Shims.cpp", "ResolveAdvapi32Import"),
    "comdlg32.dll": ("Comdlg32Shims.cpp", "ResolveComdlg32Import"),
    "gdi32.dll gdi32full.dll msimg32.dll": ("GDI/Gdi32Shims.cpp", "ResolveGdi32Import"),
    "mpr.dll": ("MprShims.cpp", "ResolveMprImport"),
    "shell32.dll": ("Shell32Shims.cpp", "ResolveShell32Import"),
    "user32.dll": ("User32Shims.cpp", "ResolveUser32Import"),
    "version.dll": ("VersionShims.cpp", "ResolveVersionImport"),
    "windowscodecs.dll": ("WindowsCodecs.cpp", "ResolveWindowsCodecsImport"),
    "shlwapi.dll shcore.dll": ("MemoryStreams.cpp", "ResolveMemoryStreamImport"),
}


def source(file):
    return (ROOT / "Bridge" / file).read_text(encoding="utf-8-sig")


def resolver(file, name):
    return source(file).split(f"{name}(const ImportedSymbol& symbol)", 1)[1]


def extract_bindings(include_generated=True):
    bindings = defaultdict(dict)

    def add(libraries, name, state="direct", insensitive=False):
        for library in libraries.split():
            key = (insensitive, name.lower() if insensitive else name)
            # A later generic table must not erase a known limited entry.
            if bindings[library].get(key) != "limited":
                bindings[library][key] = state

    def scan(libraries, code, state="direct"):
        exact = r'\b(?:symbol|named)\.name\s*==\s*L"([^"]+)"'
        folded = r'(?:_wcsicmp\(symbol\.name\.c_str\(\),\s*L"([^"]+)"\)\s*==\s*0|(?:IsName|Name)\(symbol\.name,\s*L"([^"]+)"\))'
        for match in re.finditer(f"{exact}|{folded}", code):
            name = next(group for group in match.groups() if group is not None)
            tail = code[match.end():].split(";", 1)[0]
            category = "limited" if re.search(r'&\w+Stub\b|\bFind\w+Procedure\(|&&\s*Find\w+\(', tail) else state
            add(libraries, name, category, insensitive=match.group(1) is None)
        for name in re.findall(r'\{\s*L"([^"]+)"\s*,\s*reinterpret_cast', code):
            add(libraries, name, state)
        for arguments in re.findall(r'^\s*(?:NATIVE_EXPORT|KERNEL_EXTRA|CRT_\w+)\(((?:"[^"]+"\s*,\s*)+)', code, re.M):
            for name in re.findall(r'"([^"]+)"', arguments):
                add(libraries, name, state)

    def branches(file, name, libraries, stop=None, state="direct"):
        code = resolver(file, name)
        if stop:
            code = code.split(stop, 1)[0]
        scopes = list(re.finditer(r'(?:if|else if)\s*\(_wcsicmp\(symbol\.library\.c_str\(\),\s*L"([^" ]+)"\)\s*==\s*0', code))
        for index, scope in enumerate(scopes):
            library = scope[1]
            if library in libraries:
                end = scopes[index + 1].start() if index + 1 < len(scopes) else len(code)
                scan(library, code[scope.end():end], "limited" if library == "imm32.dll" else state)

    for libraries, (file, name) in SINGLE.items():
        scan(libraries, resolver(file, name))
    scan("shlwapi.dll shcore.dll", resolver("FileStreams.cpp", "ResolveFileStreamImport"))
    branches("CommonControlsShims.cpp", "ResolveCommonControlsImport", {"comctl32.dll"})
    branches("CommonControlsShims.cpp", "ResolveCommonControlsImport", {"uxtheme.dll"}, state="limited")
    for name in ("ImageList_Create", "ImageList_Add", "ImageList_AddMasked", "ImageList_Replace",
                 "ImageList_GetImageInfo", "ImageList_GetImageRect", "ImageList_Draw",
                 "ImageList_LoadImage", "ImageList_LoadImageA", "ImageList_LoadImageW",
                 "ImageList_DrawEx", "ImageList_DrawIndirect"):
        add("comctl32.dll", name, "limited", insensitive=True)
    for name in ("SHGetFolderPathA", "SHGetFolderPathW"):
        add("shfolder.dll", name, "limited", insensitive=True)
    for name in ("SHGetFolderPathA", "SHGetFolderPathW", "SHGetFolderPathAndSubDirA",
                 "SHGetFolderPathAndSubDirW", "SHGetFolderPathEx", "SHGetKnownFolderPath",
                 "SHGetKnownFolderIDList", "SHGetKnownFolderItem", "SHGetFolderLocation",
                 "SHGetSpecialFolderPathA", "SHGetSpecialFolderPathW", "SHGetSpecialFolderLocation",
                 "SHGetPathFromIDList", "SHGetPathFromIDListA", "SHGetPathFromIDListW",
                 "SHGetPathFromIDListEx", "SHILCreateFromPath", "ILCreateFromPathA", "ILCreateFromPathW"):
        add("shell32.dll", name, "limited", insensitive=True)
    for name in ("CreateBitmap", "CreateBitmapIndirect", "CreateBrushIndirect", "CreatePenIndirect",
                 "GetObjectA", "GetObjectW", "GetCurrentObject", "SetArcDirection", "AngleArc", "RoundRect",
                 "WidenPath", "CreateHatchBrush", "ExtCreatePen", "CreatePatternBrush",
                 "GetBitmapBits", "SetBitmapBits", "CreateCompatibleBitmap", "CreateDiscardableBitmap",
                 "GetObjectType", "FillRgn", "PaintRgn", "FrameRgn", "InvertRgn",
                 "CreateDIBPatternBrush", "CreateDIBPatternBrushPt", "GetNearestColor", "RealizePalette",
                 "UpdateColors", "CreateDIBitmap", "GetDIBits", "SetDIBits", "StretchDIBits", "SetDIBitsToDevice",
                 "AnimatePalette"):
        add("gdi32.dll", name, "limited", insensitive=True)
    registry = resolver("Advapi32Shims.cpp", "ResolveAdvapi32Import")
    kernel_registry = registry.split("kernelRegistryExports[] =", 1)[1].split("};", 1)[0]
    for name in re.findall(r'\{L"([^"]+)"', kernel_registry):
        add("advapi32.dll kernel32.dll kernelbase.dll", name, insensitive=True)
    branches("CryptoShims.cpp", "ResolveCryptoImport", {"bcrypt.dll", "advapi32.dll", "imm32.dll", "crypt32.dll"})
    branches("Win32Shims.cpp", "ResolveAuxiliaryImport", {"winmm.dll", "winspool.drv", "shlwapi.dll", "dwmapi.dll",
             "sensapi.dll", "dbghelp.dll", "wintrust.dll", "wininet.dll"}, "#include")
    branches("DirectX/GraphicsShims.cpp", "ResolveGraphicsImport", {"dxgi.dll", "d3d11.dll", "d3dcompiler_47.dll", "d2d1.dll", "dwrite.dll"})
    scan("user32.dll", resolver("Win32Shims.cpp", "ResolveRuntimeImportDirect").split("ImportResolution ResolveRuntimeImport(", 1)[0].replace("canonical.name", "symbol.name"))
    for name in ("CallWindowProcA", "CallWindowProcW", "GetGUIThreadInfo", "SetCaretBlinkTime"):
        add("user32.dll", name, "limited", insensitive=True)
    for name in ("PrintDlgW", "PrintDlgExW"):
        add("comdlg32.dll", name, "limited", insensitive=True)
    for library, names in {"winspool.drv": ("OpenPrinterW", "GetPrinterDriverW", "ClosePrinter"),
                           "wintrust.dll": ("WinVerifyTrust",)}.items():
        for name in names:
            add(library, name, "limited", insensitive=True)

    kernel = resolver("Kernel32Shims.cpp", "ResolveKernel32Import")
    for name in re.findall(r'wcscmp\(name, L"([^"]+)"\) == 0', kernel.split("if (symbol.importedByOrdinal", 1)[0]):
        add("psapi.dll", name)
        add("kernel32.dll kernelbase.dll ntdll.dll", "K32" + name)
    scan("kernel32.dll kernelbase.dll ntdll.dll", kernel)
    for name in ("GetCompressedFileSizeA", "GetCompressedFileSizeW", "SetFileTime", "HeapSetInformation",
                 "CreateThreadpoolWork", "SuspendThread", "TerminateThread",
                 "MoveFileWithProgressA", "MoveFileWithProgressW", "GetLongPathNameA", "GetLongPathNameW",
                 "GetShortPathNameA", "GetShortPathNameW"):
        add("kernel32.dll kernelbase.dll", name, "limited", insensitive=True)
    scan("kernel32.dll kernelbase.dll", resolver("ExtendedKernelShims.inl", "ResolveExtendedKernelImport"))
    add("kernel32.dll kernelbase.dll", "SearchPathA", "limited")
    for name in ("FindFirstVolumeA", "FindFirstVolumeW", "FindNextVolumeA", "FindNextVolumeW",
                 "GetVolumeNameForVolumeMountPointA", "GetVolumeNameForVolumeMountPointW",
                 "GetVolumePathNamesForVolumeNameA", "GetVolumePathNamesForVolumeNameW",
                 "FindFirstChangeNotificationA"):
        add("kernel32.dll kernelbase.dll", name, "limited")
    for name in ("NormalizeString", "IsNormalizedString", "IdnToAscii", "IdnToUnicode", "IdnToNameprepUnicode"):
        add("normaliz.dll", name)
    for operation in ("GetPrivateProfileInt", "GetPrivateProfileString", "GetPrivateProfileSection",
                      "GetPrivateProfileSectionNames", "GetPrivateProfileStruct", "WritePrivateProfileString",
                      "WritePrivateProfileSection", "WritePrivateProfileStruct", "GetProfileInt",
                      "GetProfileString", "GetProfileSection", "WriteProfileString", "WriteProfileSection"):
        for suffix in ("A", "W"):
            add("kernel32.dll kernelbase.dll", operation + suffix, "limited")
    for name in ("CreateThreadpoolWait", "RegisterWaitForSingleObject", "RegisterWaitForSingleObjectEx",
                 "TrySubmitThreadpoolCallback", "QueueUserWorkItem", "CreateThreadpoolTimer",
                 "GetThreadGroupAffinity", "ReOpenFile"):
        add("kernel32.dll kernelbase.dll", name, "limited")
    native = resolver("NativeGuestShims.inl", "ResolveNativeGuestImport")
    advapi, ntdll = native.split("#define NATIVE_EXPORT", 1)
    scan("advapi32.dll", advapi)
    scan("ntdll.dll", ntdll)
    add("ntdll.dll", "RtlCreateHeap", "limited")
    for prefix in ("Nt", "Zw"):
        for name in ("OpenKeyEx", "CreateKey", "QueryKey", "EnumerateKey", "RenameKey",
                     "NotifyChangeKey", "NotifyChangeMultipleKeys", "CreateFile",
                     "QueryAttributesFile", "QueryFullAttributesFile", "QueryDirectoryFile",
                     "DeleteFile", "FlushBuffersFile", "CreateSection", "OpenSection",
                     "MapViewOfSection", "UnmapViewOfSection", "QuerySection",
                     "AllocateVirtualMemory", "FreeVirtualMemory", "ProtectVirtualMemory",
                     "QueryVirtualMemory", "QueryObject", "SetInformationObject", "DuplicateObject",
                     "CreateThreadEx", "SuspendThread", "TerminateThread",
                     "QuerySystemInformation", "QuerySystemInformationEx",
                     "QueryInformationProcess", "QueryInformationThread",
                     "SetInformationProcess", "SetInformationThread"):
            add("ntdll.dll", prefix + name, "limited")
    for name in ("RtlRegisterWait", "TpAllocWait", "RtlQueueWorkItem", "TpAllocWork", "TpSimpleTryPost",
                 "TpAllocTimer", "RtlCreateUserThread", "RtlCreateEnvironmentEx",
                 "RtlDosSearchPath_Ustr", "RtlDosPathNameToRelativeNtPathName_U",
                 "RtlDosPathNameToRelativeNtPathName_U_WithStatus"):
        add("ntdll.dll", name, "limited")
    add("advapi32.dll", "LookupAccountSidW", "limited")
    for name in ("RegCopyTreeA", "RegCopyTreeW", "RegRenameKey"):
        add("advapi32.dll", name, "limited", insensitive=True)

    ole, automation = resolver("OleShims.cpp", "ResolveOleImport").split('else if (Name(symbol.library, L"oleaut32.dll"))', 1)
    ole, properties = ole.split('else if (Name(symbol.library, L"propsys.dll")', 1)
    scan("propsys.dll", properties)
    scan("ole32.dll combase.dll", ole)
    scan("oleaut32.dll", automation)
    for name in re.findall(r'^BRIDGE_AUTOMATION_EXPORT\((\w+)\)', source("AutomationExports.inl"), re.M):
        add("oleaut32.dll", name)

    scan("msvcrt.dll", resolver("CRT/MsvcrtShims.cpp", "ResolveMsvcrtImport"))
    for file in ("CrtDataExports", "CrtStartup", "CrtFileShims", "CrtStdioShims", "CrtFormattingShims",
                 "CrtScanningShims", "CrtConsoleProcess", "CrtHeapShims", "CrtLocaleExports", "CrtSpawnShims"):
        scan("msvcrt.dll", source(f"CRT/{file}.inl"))
    for name in re.findall(r'^\s*CRT_EH_EXPORT\("([^"]+)"', source("CRT/CrtExceptions.cpp"), re.M):
        add("msvcrt.dll", name)

    # Explicit ordinal handlers. Only ordinal-only rows can match these keys.
    for ordinal in (17, 345, 380, 381, 410, 411, 412, 413):
        add("comctl32.dll", f"#{ordinal}")
    add("shell32.dll", "#165")
    for library, name in re.findall(r'^\s*X\(L"([^"]+)",\s*\w+,\s*(\w+),',
                                    source("OptionalApiStubs.inl"), re.M):
        add(library, name, "limited")
    if include_generated:
        for library, name in re.findall(r'^\s*X\(L"([^"]+)",\s*\w+,\s*(\w+),',
                                        source("GeneratedTypedApiStubs.inl"), re.M):
            add(library, name, "typed")
    return bindings


def read_aliases(filename="GeneratedExportAliases.inl"):
    aliases = {}
    pattern = r'\{\s*L"([^"]+)",\s*L"([^"]*)",\s*(\d+),\s*L"([^"]+)",\s*L"([^"]*)",\s*(\d+)\s*\}'
    for dll, name, ordinal, host, target, target_ordinal in re.findall(pattern, source(filename)):
        key = (dll.lower(), f"#{ordinal}" if int(ordinal) else name)
        aliases.setdefault(key, (host.lower(), f"#{target_ordinal}" if int(target_ordinal) else target))
    return aliases


def classify_export(library, name, bindings, aliases):
    visited = set()
    while (library, name) not in visited and len(visited) <= 32:
        entries = bindings.get(library, {})
        state = entries.get((False, name)) or entries.get((True, name.lower()))
        if state:
            return "alias" if visited and state == "direct" else state
        key = (library, name)
        if key not in aliases:
            break
        visited.add(key)
        library, name = aliases[key]
    return "unknown"


def read_reference_modules(reference, supplement=None):
    modules = {path.stem.lower(): json.loads(path.read_text(encoding="utf-8-sig"))
               for path in sorted(reference.glob("*.json"))}
    if not modules:
        raise ValueError(f"No export reference JSON found in {reference}")
    if supplement is None and reference.resolve() == (ROOT / "exports_ref/exports/nt61_x64").resolve():
        default_supplement = ROOT / "Tools/nt61-w7pe-exports.json"
        if default_supplement.is_file():
            supplement = default_supplement
    if supplement is not None:
        extra = json.loads(supplement.read_text(encoding="utf-8-sig"))
        for library, metadata in extra.items():
            modules.setdefault(library.lower(), metadata)
    return dict(sorted(modules.items()))


def read_diagnostic_stubs():
    literal = r'L("(?:\\.|[^"\\])*")'
    row_pattern = re.compile(rf'^X\(\d+, {literal}, {literal}, (\d+)\)$', re.M)
    paths = (ROOT / "Bridge/Generated/DiagnosticStubs").glob("DiagnosticStubShard*.cpp")
    return {
        (json.loads(library), json.loads(name), int(ordinal))
        for path in paths
        for library, name, ordinal in row_pattern.findall(path.read_text(encoding="utf-8-sig"))
    }


def count_exports(reference, bindings, aliases, supplement=None):
    forwarders = read_aliases("GeneratedReferenceForwarders.inl")
    diagnostic = read_diagnostic_stubs()

    def classify(library, name, ordinal):
        key = (library, name or f"#{ordinal}")
        state = classify_export(*key, bindings, aliases)
        if state == "unknown" and key in forwarders:
            target = forwarders[key]
            if classify_export(*target, bindings, aliases) == "direct":
                return "alias"
        if state == "unknown" and (library, name or "", ordinal) in diagnostic:
            return "diagnostic"
        return state

    rows = {}
    for library, data in read_reference_modules(reference, supplement).items():
        entries = {(entry["ordinal"], entry["name"]) for entry in data["exports"]}
        rows[library] = Counter(classify(library, name, ordinal)
                                for ordinal, name in entries)
    if not rows:
        raise ValueError(f"No export reference JSON found in {reference}")
    return rows


def report(rows, total):
    def row(name, counts):
        size = counts.total()
        percent = f'{100 * (counts["direct"] + counts["alias"]) / size:.1f}%' if size else '—'
        resolution = f'{100 * (size - counts["unknown"]) / size:.1f}%' if size else '—'
        return "| " + " | ".join([name, *(str(counts[state]) for state in STATES), str(size), percent, resolution]) + " |"

    return "\n".join([
        "# Win32Bridge export map", "", "![Export map by library](export-map.svg)", "",
        "The catalog combines the Windows 7 x64 baseline at `exports_ref/exports/nt61_x64` with additional AMD64 modules inventoried from the full Windows 7 image in `Tools/nt61-w7pe-exports.json`. Each unique name and ordinal pair counts once. Named exports are checked by name and entries without a name are checked by ordinal.", "",
        "The generator scans explicit resolver branches and tables in source. Direct bindings include bridge adapters and explicit host bindings. Aliases include ReactOS redirects and NT 6.1 forwarders to identified bindings. Binding % counts only these two categories. Release x64 resolution % also includes generated typed stubs, existing stubs or conditional entries, and diagnostic stubs. These estimates describe import binding coverage. Diagnostic stubs apply to static imports and log the call before raising `STATUS_NOT_IMPLEMENTED`. Runtime resolution can differ, and entries without a static match may resolve through guest DLLs. See the [generated stub inventory](GENERATED-STUBS.md) for pending forwarders, data exports, and unclassified entries.", "",
        "After regenerating stubs and reference aliases with `python Win32Bridge/Tools/Generate-ApiStubs.py`, regenerate this map with the command below.", "",
        "Regenerate with Python 3.10 or later from the repository root. `python Win32Bridge/Tools/Generate-ExportMap.py`", "",
        "| Library | Direct | Alias / forwarder | Generated typed stub | Existing stub / conditional | Diagnostic stub | No binding identified | Total | Binding % | Release x64 resolution % |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        row("**Total**", total), *(row(f"`{name}`", counts) for name, counts in rows.items()), "",
    ])


def tiles(items, x, y, width, height):
    if len(items) == 1:
        yield items[0], (x, y, width, height)
        return
    total = sum(counts.total() for _, counts in items)
    size = 0
    split = 0
    while split < len(items) - 1 and (not split or size + items[split][1].total() <= total / 2):
        size += items[split][1].total()
        split += 1
    ratio = size / total
    if width >= height:
        cut = width * ratio
        yield from tiles(items[:split], x, y, cut, height)
        yield from tiles(items[split:], x + cut, y, width - cut, height)
    else:
        cut = height * ratio
        yield from tiles(items[:split], x, y, width, cut)
        yield from tiles(items[split:], x, y + cut, width, height - cut)


def svg(rows, total):
    ranked = sorted(((name, counts) for name, counts in rows.items() if counts.total()),
                    key=lambda item: (-item[1].total(), item[0]))
    active = [(name, counts) for name, counts in ranked if counts.total() > counts["unknown"] + counts["diagnostic"]]
    remaining = [(name, counts) for name, counts in ranked if counts.total() == counts["unknown"] + counts["diagnostic"]]
    slots = max(12, 44 - len(active))
    main = active + remaining[:slots]
    if remaining[slots:]:
        main.append((f'{len(remaining[slots:])} other libraries',
                     sum((counts for _, counts in remaining[slots:]), Counter())))
    main.sort(key=lambda item: (-item[1].total(), item[0]))
    matched = total["direct"] + total["alias"]
    output = [
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1100 655" role="img" aria-labelledby="title desc">',
        '<title id="title">Win32Bridge export map</title>',
        '<desc id="desc">Library tile areas scale with export counts. Colored bands partition the exports by binding status.</desc>',
        '<rect width="1100" height="655" rx="12" fill="#111a25"/>',
        '<g font-family="Segoe UI, system-ui, sans-serif" fill="#f1f5f9">',
        '<text x="22" y="37" font-size="25" font-weight="700">Win32Bridge export map</text>',
        f'<text x="22" y="62" font-size="15" fill="#c0ccda">Windows 7 x64 · {matched:,} bindings · {total["diagnostic"]:,} diagnostic stubs · {total.total():,} exports across {len(rows)} libraries</text>',
    ]
    for index, (state, color) in enumerate(STATES.items()):
        x = 22 + index % 3 * 350
        y = 77 + index // 3 * 20
        output.append(f'<rect x="{x}" y="{y}" width="12" height="12" rx="2" fill="{color}"/>')
        output.append(f'<text x="{x + 18}" y="{y + 11}" font-size="13">{LABELS[state]}</text>')
    for (name, counts), (x, y, width, height) in tiles(main, 18, 124, 1064, 512):
        width, height = width * 0.98, height * 0.98
        size = counts.total()
        summary = ', '.join(f'{LABELS[state]} {counts[state]}' for state in STATES)
        output.append(f'<g><title>{escape(name)} | {size} exports | {summary}</title>')
        bar_x = x
        for state, color in STATES.items():
            bar_width = width * counts[state] / size
            if bar_width:
                output.append(f'<rect x="{bar_x:.2f}" y="{y:.2f}" width="{bar_width:.2f}" height="{height:.2f}" fill="{color}"/>')
            bar_x += bar_width
        if width >= len(name) * 6.6 + 12 and height >= 25:
            output.append(f'<text x="{x + 6:.2f}" y="{y + 17:.2f}" font-size="12" font-weight="650" paint-order="stroke" stroke="#111a25" stroke-width="2.5">{escape(name)}</text>')
            if height >= 42:
                identified = size - counts["unknown"]
                output.append(f'<text x="{x + 6:.2f}" y="{y + 34:.2f}" font-size="11" paint-order="stroke" stroke="#111a25" stroke-width="2.5">{identified:,} / {size:,}</text>')
        output.append('</g>')
    return "\n".join([*output, '</g></svg>', ''])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, default=ROOT / "exports_ref/exports/nt61_x64")
    parser.add_argument("--supplement", type=Path, help="Use a different supplemental Windows 7 image catalog")
    args = parser.parse_args()
    rows = count_exports(args.reference, extract_bindings(), read_aliases(), args.supplement)
    total = sum(rows.values(), Counter())
    (ROOT / "EXPORT-MAP.md").write_text(report(rows, total), encoding="utf-8")
    (ROOT / "export-map.svg").write_text(svg(rows, total), encoding="utf-8")
    print(f"{len(rows)} libraries, {total.total():,} exports, {dict(total)}")


if __name__ == "__main__":
    main()
