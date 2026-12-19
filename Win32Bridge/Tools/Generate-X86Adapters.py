"""Generate PE32 stdcall adapters for reviewed scalar and fixed-layout APIs."""
import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1] / "Bridge"
OUT = ROOT / "X86" / "GeneratedScalarAdapters.inl"
TYPES = set("BOOL BYTE DWORD int UINT LONG ULONG WORD SHORT LANGID LCID COLORREF".split())
# Exact pointer types only. Negative sizes are input-only. Each object has
# the same wire size and field offsets on i386 and AMD64.
FIXED = {
    "PLARGE_INTEGER": 8, "LPFILETIME": 8, "const FILETIME*": -8,
    "LPSYSTEMTIME": 16, "const SYSTEMTIME*": -16, "LPWORD": 2,
    "LPMEMORYSTATUSEX": 64, "LPTIME_ZONE_INFORMATION": 172,
    "LPPOINT": 8, "LPRECT": 16, "const RECT*": -16, "LPCPINFO": 20, "LPSIZE": 8,
}
HANDLES = {"HWND": "WindowHandle", "HDC": "DcHandle"}
OBJECT_RESULTS = {"HGDIOBJ", "HPEN", "HBRUSH", "HBITMAP"}
OPTIONAL_OUTPUTS = {"MoveToEx", "SetBrushOrgEx", "SetWindowOrgEx", "OffsetWindowOrgEx",
                    "SetViewportOrgEx", "OffsetViewportOrgEx", "SetWindowExtEx", "SetViewportExtEx"}
NULLABLE = {("SetFocus", 1), ("GetTopWindow", 1), ("GetWindowDC", 1),
            ("CreateCompatibleDC", 1), ("GetNextDlgGroupItem", 2), ("GetNextDlgTabItem", 2),
            ("SetActiveWindow", 1), ("ShowCaret", 1), ("HideCaret", 1)}
# Names require review for semantic dependencies (CPU features, process state,
# token namespaces etc.) even when the C++ types happen to be integers.
GROUPS = {
    "KERNEL": (
        ["Kernel32Shims.cpp", "Kernel32CoreShims.inl", "Kernel32LocaleShims.inl",
         "ExtendedKernelShims.inl", "ConsoleShims.inl"],
        """GetLogicalDrives GetSystemDefaultLangID GetUserDefaultLangID GetUserDefaultUILanguage
        GetVersion MulDiv IsDebuggerPresent GetThreadLocale GetActiveProcessorCount
        GetMaximumProcessorCount GetActiveProcessorGroupCount GetMaximumProcessorGroupCount
        AreFileApisANSI GetUserDefaultLCID IsValidCodePage IsValidLocale ConvertDefaultLocale
        GetSystemDefaultLCID IsDBCSLeadByteEx IsDBCSLeadByte GetErrorMode SetErrorMode
        GetThreadErrorMode SetConsoleCP SetConsoleOutputCP QueryPerformanceCounter
        QueryPerformanceFrequency GetSystemTime GetLocalTime GetSystemTimeAsFileTime
        GetSystemTimePreciseAsFileTime GetTimeZoneInformation GlobalMemoryStatusEx GetCPInfo
        FileTimeToSystemTime SystemTimeToFileTime FileTimeToLocalFileTime LocalFileTimeToFileTime
        FileTimeToDosDateTime DosDateTimeToFileTime CompareFileTime"""),
    "USER": (
        ["User32Shims.cpp", "User32CompatibilityShims.inl", "Win32Shims.cpp"],
        """GetSystemMetrics GetSystemMetricsForDpi GetDpiForSystem GetDoubleClickTime
        GetCaretBlinkTime InSendMessage DestroyCaret SetCaretPos ShowCursor GetMessageTime
        GetMessagePos GetQueueStatus GetInputState IsClipboardFormatAvailable CountClipboardFormats
        EnumClipboardFormats GetClipboardSequenceNumber GetDialogBaseUnits MapVirtualKeyW
        GetAsyncKeyState GetKeyState ReleaseCapture EndMenu GetCursorPos GetCaretPos
        AdjustWindowRect AdjustWindowRectEx SetRectEmpty SetRect CopyRect IsRectEmpty
        OffsetRect InflateRect EqualRect IntersectRect UnionRect SubtractRect PtInRect
        GetDpiForWindow ShowWindowAsync ShowOwnedPopups CloseWindow OpenIcon GetDlgItem
        GetNextDlgGroupItem GetNextDlgTabItem GetDlgCtrlID IsWindowVisible IsWindowEnabled
        IsZoomed EnableWindow SetFocus GetFocus SetCapture GetCapture GetParent ScreenToClient
        MapDialogRect CheckDlgButton IsDlgButtonChecked CheckRadioButton DrawMenuBar ClientToScreen
        SetDlgItemInt IsChild GetWindow GetTopWindow GetActiveWindow GetLastActivePopup
        BringWindowToTop ShowCaret HideCaret SetWindowContextHelpId GetWindowContextHelpId
        GetClipboardOwner GetOpenClipboardWindow GetWindowDC GetScrollPos SetScrollRange
        ShowScrollBar SetScrollPos GetAncestor SetForegroundWindow GetForegroundWindow IsIconic
        SetActiveWindow"""),
    "GDI": (
        ["GDI/Gdi32Shims.cpp", "GDI/Gdi32CompatibilityShims.inl"],
        """GetBkColor GetTextColor GetBkMode LineTo SetPixelV GetPixel GetDeviceCaps
        CreateCompatibleBitmap CreatePen CreateHatchBrush GetCurrentObject
        BitBlt StretchBlt PatBlt Arc ArcTo Pie Chord RoundRect
        MoveToEx SetBrushOrgEx SetWindowOrgEx OffsetWindowOrgEx SetViewportOrgEx
        OffsetViewportOrgEx SetWindowExtEx SetViewportExtEx
        CreateCompatibleDC GetWindowOrgEx GetViewportOrgEx SetStretchBltMode SetROP2 GetROP2
        SetTextAlign GetTextAlign GetCurrentPositionEx GetBrushOrgEx GetClipBox GetDCOrgEx
        IntersectClipRect ExcludeClipRect SaveDC RestoreDC GetArcDirection GetPolyFillMode
        SetPolyFillMode SetArcDirection BeginPath EndPath AbortPath CloseFigure FillPath
        StrokePath StrokeAndFillPath FlattenPath WidenPath SelectClipPath GetWindowExtEx
        GetViewportExtEx SetMapMode GetMapMode SetGraphicsMode GetGraphicsMode GetNearestColor"""),
}
DEFINITION = re.compile(r"\b(\w+)\s+WINAPI\s+(?:Win32Bridge::Bridge::)?Bridge(\w+)\s*\(([^;()]*)\)\s*\{")


def generate():
    manual = (ROOT / "X86/GuestX86Imports.h").read_text(encoding="utf-8")
    lines = ["// Generated by Tools/Generate-X86Adapters.py. Define the desired X86_* macros before inclusion."]
    seen = set()
    for group, (files, names) in GROUPS.items():
        lines.append(f"#ifdef X86_{group}")
        definitions = {}
        for file in files:
            source = (ROOT / file).read_text(encoding="utf-8-sig")
            for result, name, params in DEFINITION.findall(source):
                definitions.setdefault(name, []).append((result, params.strip()))
        for name in sorted(names.split()):
            if name in seen or f'L"{name}"' in manual:
                raise ValueError(f"Duplicate gate for {name}")
            seen.add(name)
            if len(definitions.get(name, [])) != 1:
                raise ValueError(f"Expected one definition for Bridge{name}")
            result, params = definitions[name][0]
            args, converted, layout = [], [], []
            for arg in params.split(",") if params else ():
                match = re.fullmatch(r"((?:const\s+)?\w+\*?)(?:\s+\w+)?", arg.strip())
                if not match:
                    raise ValueError(f"Unsupported argument for {name}: {arg}")
                t = match[1]
                args.append(t)
                i = len(layout) + 1
                if t in TYPES:
                    converted.append(f"static_cast<{t}>(a[{i}])")
                    layout.append(0)
                elif t in FIXED:
                    converted.append(f"static_cast<{t}>(buffers[{i-1}])")
                    layout.append(FIXED[t])
                elif t in HANDLES:
                    converted.append(f"static_cast<{t}>(buffers[{i-1}])")
                    layout.append(("Optional" if (name, i) in NULLABLE else "") + HANDLES[t])
                elif t == "POINT":
                    converted.append(f"POINT{{LONG(a[{i}]), LONG(a[{i+1}])}}")
                    layout.extend([0, 0])
                else:
                    raise ValueError(f"Unsupported argument for {name}: {arg}")
            if result not in TYPES | {"void"} | HANDLES.keys() | OBJECT_RESULTS or len(layout) > 12:
                raise ValueError(f"Unsupported ABI for {name}")
            signature = f"{result} (WINAPI*)({', '.join(args)})"
            call = f"static_cast<{signature}>(&Bridge{name})({', '.join(converted)})"
            if result == "void":
                call = f"({call}, 0u)"
            elif result in HANDLES or result in OBJECT_RESULTS:
                call = f"reinterpret_cast<ULONG_PTR>({call})"
            kind = "ObjectHandle" if result in OBJECT_RESULTS else HANDLES.get(result, 0)
            optional = 0
            if name in OPTIONAL_OUTPUTS:
                if args[-1] not in ("LPPOINT", "LPSIZE"):
                    raise ValueError(f"Unexpected optional output for {name}")
                optional = 1 << (len(args) - 1)
            sizes = ", ".join(map(str, layout or [0]))
            lines.append(f'X86_{group}(L"{name}", {len(layout)}, ({call}), {kind}, {optional}, {sizes})')
        lines.append("#endif")
    return ("\n".join(lines) + "\n").encode()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    options = parser.parse_args()
    data = generate()
    if not OUT.exists() or OUT.read_bytes().replace(b"\r\n", b"\n") != data:
        if options.check:
            raise SystemExit("Stale PE32 adapters. Run Tools/Generate-X86Adapters.py")
        OUT.write_bytes(data)
    print(sum(line.startswith(b'X86_') for line in data.splitlines()), "PE32 adapters")
