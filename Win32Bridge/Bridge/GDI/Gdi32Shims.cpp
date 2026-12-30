#include "pch.h"
#include "Bridge\\GDI\\Gdi32Shims.h"

#include "Bridge\\GuestWindow.h"
#include "Bridge\\GuestWin32Abi.h"
#include "Bridge\\GDI\\DirectWriteText.h"
#include "Bridge\\Kernel32Shims.h"
#include "Bridge\\GDI\\MiniGdi.h"
#include "Bridge\\RuntimeDiagnostics.h"

#include "Bridge/GDI/RasterGraphics.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace Win32Bridge::Bridge;

namespace
{
    static_assert(
        MiniGdi::FontFaceNameCapacity == static_cast<std::size_t>(GuestAbi::LfFaceSize),
        "MiniGdi and guest LOGFONTW face-name capacities must agree.");

    bool IsGdiLibrary(const std::wstring& library)
    {
        return _wcsicmp(library.c_str(), L"gdi32.dll") == 0 ||
            _wcsicmp(library.c_str(), L"gdi32full.dll") == 0 ||
            _wcsicmp(library.c_str(), L"msimg32.dll") == 0 ||
            _wcsnicmp(library.c_str(), L"api-ms-win-gdi-", 15) == 0;
    }

    GuestWindowManager* CurrentManagerOrFail()
    {
        GuestWindowManager* manager = CurrentGuestWindowManager();
        if (!manager)
        {
            BridgeSetLastError(ERROR_INVALID_FUNCTION);
        }
        return manager;
    }

    HGDIOBJ ToGuestObject(MiniGdi::ObjectHandle object)
    {
        return reinterpret_cast<HGDIOBJ>(static_cast<ULONG_PTR>(object));
    }

    HDC ToGuestDc(MiniGdi::DcHandle dc)
    {
        return reinterpret_cast<HDC>(static_cast<ULONG_PTR>(dc));
    }

    MiniGdi::ObjectHandle FromGuestObject(HGDIOBJ object)
    {
        const ULONG_PTR value = reinterpret_cast<ULONG_PTR>(object);
        if (value == 0 || value > static_cast<ULONG_PTR>((std::numeric_limits<MiniGdi::ObjectHandle>::max)()))
        {
            return MiniGdi::InvalidObject;
        }
        return static_cast<MiniGdi::ObjectHandle>(value);
    }

    MiniGdi::DcHandle FromGuestDc(HDC dc)
    {
        const ULONG_PTR value = reinterpret_cast<ULONG_PTR>(dc);
        if (value == 0 || value > static_cast<ULONG_PTR>((std::numeric_limits<MiniGdi::DcHandle>::max)()))
        {
            return MiniGdi::InvalidDc;
        }
        return static_cast<MiniGdi::DcHandle>(value);
    }

    MiniGdi::Color ColorFromColorRef(COLORREF color)
    {
        return MiniGdi::MakeColor(
            static_cast<std::uint8_t>(color & 0xff),
            static_cast<std::uint8_t>((color >> 8) & 0xff),
            static_cast<std::uint8_t>((color >> 16) & 0xff));
    }

    COLORREF ColorRefFromColor(MiniGdi::Color color)
    {
        return static_cast<COLORREF>(MiniGdi::Red(color) |
            (static_cast<COLORREF>(MiniGdi::Green(color)) << 8) |
            (static_cast<COLORREF>(MiniGdi::Blue(color)) << 16));
    }

    int Win32BackgroundMode(MiniGdi::BackgroundMode mode)
    {
        return mode == MiniGdi::BackgroundMode::Transparent
            ? GuestAbi::BackgroundTransparent
            : GuestAbi::BackgroundOpaque;
    }

    bool MiniGdiBackgroundMode(int mode, MiniGdi::BackgroundMode* result)
    {
        if (!result)
        {
            return false;
        }

        switch (mode)
        {
        case GuestAbi::BackgroundOpaque:
            *result = MiniGdi::BackgroundMode::Opaque;
            return true;
        case GuestAbi::BackgroundTransparent:
            *result = MiniGdi::BackgroundMode::Transparent;
            return true;
        default:
            return false;
        }
    }

    MiniGdi::Font MakeDefaultMiniGdiFont();

    MiniGdi::Font MakeStockFont(bool fixedPitch, bool oem = false)
    {
        MiniGdi::Font font = MakeDefaultMiniGdiFont();
        const wchar_t* family = fixedPitch ? L"Consolas" : L"Segoe UI";
        for (std::size_t index = 0; index < MiniGdi::FontFaceNameCapacity; ++index)
            font.faceName[index] = L'\0';
        for (std::size_t index = 0;
            family[index] && index + 1 < MiniGdi::FontFaceNameCapacity; ++index)
            font.faceName[index] = family[index];
        font.width = fixedPitch ? 8 : 0;
        font.pitchAndFamily = fixedPitch ? 0x01 : 0x02;
        if (oem) font.charSet = 255;
        return font;
    }

    MiniGdi::ObjectHandle CreateStockObject(GuestWindowManager* manager, int object)
    {
        if (!manager)
        {
            return MiniGdi::InvalidObject;
        }

        MiniGdi::GdiContext& gdi = manager->Gdi();
        switch (object)
        {
        case MiniGdi::GdiContext::DcBrushIndex:
        case GuestAbi::BrushWhite:
            return gdi.CreateSolidBrush(MiniGdi::OpaqueWhite);
        case GuestAbi::BrushLtGray:
            return gdi.CreateSolidBrush(MiniGdi::MakeColor(192, 192, 192));
        case GuestAbi::BrushGray:
            return gdi.CreateSolidBrush(MiniGdi::MakeColor(128, 128, 128));
        case GuestAbi::BrushDkGray:
            return gdi.CreateSolidBrush(MiniGdi::MakeColor(64, 64, 64));
        case GuestAbi::BrushBlack:
            return gdi.CreateSolidBrush(MiniGdi::OpaqueBlack);
        case GuestAbi::BrushNull:
            return gdi.CreateNullBrush();
        case GuestAbi::PenWhite:
            return gdi.CreatePen(MiniGdi::OpaqueWhite);
        case MiniGdi::GdiContext::DcPenIndex:
        case GuestAbi::PenBlack:
            return gdi.CreatePen(MiniGdi::OpaqueBlack);
        case GuestAbi::PenNull:
            return gdi.CreateNullPen();
        case GuestAbi::FontOemFixed:
            return gdi.CreateFont(MakeStockFont(true, true));
        case GuestAbi::FontAnsiFixed:
        case GuestAbi::FontSystemFixed:
            return gdi.CreateFont(MakeStockFont(true));
        case GuestAbi::FontAnsiVariable:
        case GuestAbi::FontSystem:
        case GuestAbi::FontDeviceDefault:
        case GuestAbi::FontDefaultGui:
            return gdi.CreateFont(MakeStockFont(false));
        default:
            return MiniGdi::InvalidObject;
        }
    }

    bool HasValidDc(GuestWindowManager* manager, HDC dc, MiniGdi::DcHandle* resolvedDc)
    {
        if (!manager)
        {
            return false;
        }

        const MiniGdi::DcHandle value = FromGuestDc(dc);
        if (value == MiniGdi::InvalidDc || !manager->Gdi().HasDc(value))
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return false;
        }

        if (resolvedDc)
        {
            *resolvedDc = value;
        }
        return true;
    }

    bool IsSupportedCreatePenStyle(int style, bool* nullPen)
    {
        if (!nullPen)
        {
            return false;
        }

        *nullPen = false;
        switch (style & GuestAbi::PenStyleMask)
        {
        case GuestAbi::PenSolid:
        case GuestAbi::PenInsideFrame:
            return true;
        case GuestAbi::PenNullStyle:
            *nullPen = true;
            return true;
        default:
            // Dashed and alternate pens need a dash rasterizer; failing here
            // is preferable to silently drawing an incorrect solid line.
            return false;
        }
    }

    MiniGdi::Font MakeMiniGdiFont(
        int height,
        int width,
        int escapement,
        int orientation,
        int weight,
        DWORD italic,
        DWORD underline,
        DWORD strikeOut,
        DWORD charSet,
        DWORD outPrecision,
        DWORD clipPrecision,
        DWORD quality,
        DWORD pitchAndFamily,
        LPCWSTR faceName)
    {
        MiniGdi::Font font;
        font.height = height;
        font.width = width;
        font.escapement = escapement;
        font.orientation = orientation;
        font.weight = weight;
        font.italic = italic != 0;
        font.underline = underline != 0;
        font.strikeOut = strikeOut != 0;
        font.charSet = static_cast<std::uint8_t>(charSet);
        font.outPrecision = static_cast<std::uint8_t>(outPrecision);
        font.clipPrecision = static_cast<std::uint8_t>(clipPrecision);
        font.quality = static_cast<std::uint8_t>(quality);
        font.pitchAndFamily = static_cast<std::uint8_t>(pitchAndFamily);

        // CreateFontW permits a null face name.  When a name is supplied,
        // read at most LF_FACESIZE - 1 characters and always retain a final
        // terminator.  LOGFONTW has exactly LF_FACESIZE slots, so accepting a
        // non-terminated guest array must not turn later query APIs into an
        // unbounded string scan.
        if (faceName != nullptr)
        {
            for (std::size_t index = 0; index < MiniGdi::FontFaceNameCapacity; ++index)
            {
                font.faceName[index] = L'\0';
            }
            for (std::size_t index = 0; index + 1 < MiniGdi::FontFaceNameCapacity; ++index)
            {
                const wchar_t character = faceName[index];
                font.faceName[index] = character;
                if (character == L'\0')
                {
                    break;
                }
            }
        }
        return font;
    }

    std::size_t BoundedFaceNameLength(const MiniGdi::Font& font)
    {
        std::size_t length = 0;
        while (length < MiniGdi::FontFaceNameCapacity && font.faceName[length] != L'\0')
        {
            ++length;
        }
        return length;
    }

    GuestAbi::LogFontW ToGuestLogFont(const MiniGdi::Font& font)
    {
        GuestAbi::LogFontW result = {};
        result.lfHeight = font.height;
        result.lfWidth = font.width;
        result.lfEscapement = font.escapement;
        result.lfOrientation = font.orientation;
        result.lfWeight = font.weight;
        result.lfItalic = font.italic ? 1 : 0;
        result.lfUnderline = font.underline ? 1 : 0;
        result.lfStrikeOut = font.strikeOut ? 1 : 0;
        result.lfCharSet = font.charSet;
        result.lfOutPrecision = font.outPrecision;
        result.lfClipPrecision = font.clipPrecision;
        result.lfQuality = font.quality;
        result.lfPitchAndFamily = font.pitchAndFamily;

        // The stored face is already terminated by the creation path, but
        // bound this copy independently so a future Font producer cannot
        // cause GetObjectW to read or expose bytes beyond LF_FACESIZE.
        const std::size_t length = BoundedFaceNameLength(font);
        for (std::size_t index = 0; index < length; ++index)
        {
            result.lfFaceName[index] = font.faceName[index];
        }
        result.lfFaceName[GuestAbi::LfFaceSize - 1] = L'\0';
        return result;
    }

    MiniGdi::Font MakeDefaultMiniGdiFont()
    {
        MiniGdi::Font font;
        font.height = MiniGdi::DefaultTextGlyphHeight;
        font.width = MiniGdi::DefaultTextGlyphWidth;
        font.weight = 400;
        return font;
    }

    HFONT CreateGuestFont(GuestWindowManager* manager, const MiniGdi::Font& font)
    {
        const MiniGdi::ObjectHandle object = manager->Gdi().CreateFont(font);
        if (object == MiniGdi::InvalidObject)
        {
            BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }

        BridgeSetLastError(ERROR_SUCCESS);
        return reinterpret_cast<HFONT>(ToGuestObject(object));
    }
}

#include "Bridge/GDI/Gdi32CompatibilityShims.inl"

#include "Bridge/HostControls.h"
bool Win32Bridge::Bridge::TryHostControl(HDC dc, RECT* box, bool frame, UINT kind, UINT flags)
{
    struct PreserveError { DWORD saved = ::GetLastError(); ~PreserveError(){ ::SetLastError(saved); } } preserve;
    const auto w = static_cast<long long>(box->right) - box->left;
    const auto h = static_cast<long long>(box->bottom) - box->top;
    if (w < 4 || h < 4 || w > 4096 || h > 4096 || w*h > 1048576) return false;
    const auto state = DcState(dc);
    if (state.graphicsMode == GM_ADVANCED || state.viewportExtent.cx != state.windowExtent.cx ||
        state.viewportExtent.cy != state.windowExtent.cy) return false;
    auto manager = CurrentGuestWindowManager();
    if (!manager) return false;
    const auto id = FromGuestDc(dc);
    auto surface = manager->Gdi().GetSurface(id);
    MiniGdi::Region clip;
    if (!surface || !manager->Gdi().GetClipRegion(id, &clip)) return false;
    static const HostControls::Api api;
    static const bool reported = (RuntimeDiagnostics::Record(api.ready ?
        L"HOST CONTROLS: offscreen USER32/GDI32 probe passed." :
        L"HOST CONTROLS: using MiniGDI fallback."), true);
    (void)reported;
    if (!api.ready) return false;
    const int width = static_cast<int>(w), height = static_cast<int>(h);
    const POINT origin = LogicalToDevicePoint(state, box->left, box->top);
    if (origin.x > LONG_MAX-width || origin.y > LONG_MAX-height) return false;
    HostControls::Canvas canvas(api, width, height);
    if (!canvas.pixels) return false;
    for (int y=0; y<height; ++y) for (int x=0; x<width; ++x)
    {
        auto pixel = surface->PixelAt(origin.x+x, origin.y+y);
        canvas.pixels[y*width+x] = 0x7f000000u | (pixel ? *pixel & 0xffffffu : 0);
    }
    RECT local{0,0,width,height};
    const BOOL drawn = (frame ? api.frame : api.edge)(canvas.dc, &local, kind, flags);
    if (!api.flush() || !drawn || local.left < 0 || local.top < 0 ||
        local.right > width || local.bottom > height || local.left > local.right ||
        local.top > local.bottom) return false;
    for (int y=0; y<height; ++y) for (int x=0; x<width; ++x)
    {
        const int tx = origin.x+x, ty = origin.y+y;
        if (!clip.Contains({tx,ty})) continue;
        auto pixel = surface->PixelAt(tx,ty);
        const DWORD color = canvas.pixels[y*width+x];
        if (pixel && color != (0x7f000000u | (*pixel & 0xffffffu))) *pixel = color | 0xff000000u;
    }
    if (flags & (frame ? 0x2000u : BF_ADJUST))
        *box = {box->left+local.left, box->top+local.top, box->left+local.right, box->top+local.bottom};
    return true;
}

int Win32Bridge::Bridge::SaveGuestGdiState(HDC dc) { return BridgeSaveDC(dc); }
bool Win32Bridge::Bridge::RestoreGuestGdiState(HDC dc, int saved) { return BridgeRestoreDC(dc, saved) != FALSE; }

bool Win32Bridge::Bridge::CopyGuestBitmapPixels(HBITMAP bitmap, MiniGdi::Surface* image)
{
    auto manager = CurrentManagerOrFail();
    if (!manager || !image) return false;
    const auto surface = manager->Gdi().GetBitmapSurface(FromGuestObject(bitmap));
    if (!surface) return false;
    try { *image = *surface; return true; }
    catch (const std::bad_alloc&) { return false; }
}
bool Win32Bridge::Bridge::BridgeCopyRegion(
    HRGN region, MiniGdi::Region* geometry)
{
    return CopyRegionHandle(region, geometry);
}

bool Win32Bridge::Bridge::BridgeAssignRegion(
    HRGN region, const MiniGdi::Region& geometry)
{
    return AssignRegionHandle(region, geometry);
}

bool Win32Bridge::Bridge::BridgeDeleteRegion(HRGN region)
{
    return DeleteRegionHandle(region);
}

HBRUSH WINAPI Win32Bridge::Bridge::BridgeCreateSolidBrush(COLORREF color)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    const MiniGdi::ObjectHandle brush = manager->Gdi().CreateSolidBrush(ColorFromColorRef(color));
    if (brush == MiniGdi::InvalidObject)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HBRUSH>(ToGuestObject(brush));
}

HPEN WINAPI Win32Bridge::Bridge::BridgeCreatePen(int style, int width, COLORREF color)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    bool nullPen = false;
    if (!IsSupportedCreatePenStyle(style, &nullPen) || width < 0)
    {
        BridgeSetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }

    // A cosmetic pen with width zero is one pixel wide.  Cap a guest supplied
    // geometric width to the maximum surface dimension accepted by USER32.
    const int effectiveWidth = width == 0 ? 1 : (width > 2048 ? 2048 : width);
    const MiniGdi::ObjectHandle pen = nullPen
        ? manager->Gdi().CreateNullPen()
        : manager->Gdi().CreatePen(ColorFromColorRef(color), effectiveWidth, width,
            static_cast<unsigned>(style & GuestAbi::PenStyleMask));
    if (pen == MiniGdi::InvalidObject)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HPEN>(ToGuestObject(pen));
}

HFONT WINAPI Win32Bridge::Bridge::BridgeCreateFontW(
    int height,
    int width,
    int escapement,
    int orientation,
    int weight,
    DWORD italic,
    DWORD underline,
    DWORD strikeOut,
    DWORD charSet,
    DWORD outPrecision,
    DWORD clipPrecision,
    DWORD quality,
    DWORD pitchAndFamily,
    LPCWSTR faceName)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    return CreateGuestFont(
        manager,
        MakeMiniGdiFont(
            height,
            width,
            escapement,
            orientation,
            weight,
            italic,
            underline,
            strikeOut,
            charSet,
            outPrecision,
            clipPrecision,
            quality,
            pitchAndFamily,
            faceName));
}

HFONT WINAPI Win32Bridge::Bridge::BridgeCreateFontIndirectW(const GuestAbi::LogFontW* logFont)
{
    if (logFont == nullptr)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    HFONT result = CreateGuestFont(
        manager,
        MakeMiniGdiFont(
            logFont->lfHeight,
            logFont->lfWidth,
            logFont->lfEscapement,
            logFont->lfOrientation,
            logFont->lfWeight,
            logFont->lfItalic,
            logFont->lfUnderline,
            logFont->lfStrikeOut,
            logFont->lfCharSet,
            logFont->lfOutPrecision,
            logFont->lfClipPrecision,
            logFont->lfQuality,
            logFont->lfPitchAndFamily,
            logFont->lfFaceName));
    RuntimeDiagnostics::Record(
        L"FONT: CreateFontIndirectW " + std::to_wstring(logFont->lfHeight) +
        L"x" + std::to_wstring(logFont->lfWidth) +
        (result ? L" succeeded." : L" failed."));
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetTextMetricsW(HDC dc, GuestAbi::TextMetricW* metrics)
{
    if (metrics == nullptr)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }

    MiniGdi::Font font;
    if (!manager->Gdi().GetSelectedFont(resolvedDc, &font))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    MiniGdi::FontMetrics measured{};
    if (!manager->Gdi().GetSelectedFontMetrics(resolvedDc, &measured))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    GuestAbi::TextMetricW result = {};
    result.tmHeight = measured.height;
    result.tmAscent = measured.ascent;
    result.tmDescent = measured.descent;
    result.tmInternalLeading = measured.internalLeading;
    result.tmExternalLeading = measured.externalLeading;
    result.tmAveCharWidth = measured.averageWidth;
    result.tmMaxCharWidth = measured.maximumWidth;
    result.tmWeight = font.weight;
    result.tmOverhang = 0;
    result.tmDigitizedAspectX = 1;
    result.tmDigitizedAspectY = 1;
    result.tmFirstChar = L' ';
    result.tmLastChar = L'~';
    result.tmDefaultChar = L'?';
    result.tmBreakChar = L' ';
    result.tmItalic = font.italic ? 1 : 0;
    result.tmUnderlined = font.underline ? 1 : 0;
    result.tmStruckOut = font.strikeOut ? 1 : 0;
    result.tmPitchAndFamily = font.pitchAndFamily;
    result.tmCharSet = font.charSet;
    *metrics = result;

    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

int WINAPI Win32Bridge::Bridge::BridgeGetTextFaceW(
    HDC dc,
    int characterCapacity,
    LPWSTR faceName)
{
    if (characterCapacity < 0 || (characterCapacity != 0 && faceName == nullptr))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return 0;
    }

    MiniGdi::Font font;
    if (!manager->Gdi().GetSelectedFont(resolvedDc, &font))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }

    const std::size_t nameLength = BoundedFaceNameLength(font);
    if (characterCapacity == 0)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return static_cast<int>(nameLength);
    }

    const std::size_t copyCount = (std::min)(
        nameLength,
        static_cast<std::size_t>(characterCapacity - 1));
    for (std::size_t index = 0; index < copyCount; ++index)
    {
        faceName[index] = font.faceName[index];
    }
    faceName[copyCount] = L'\0';

    BridgeSetLastError(ERROR_SUCCESS);
    return static_cast<int>(copyCount);
}

namespace
{
    struct GuestLogPen { UINT style; POINT width; COLORREF color; };
    struct GuestLogFontA
    {
        BYTE attributes[offsetof(GuestAbi::LogFontW, lfFaceName)];
        char faceName[GuestAbi::LfFaceSize];
    };
    struct GuestDibSection
    {
        GuestBitmapObject bitmap;
        BITMAPINFOHEADER header;
        DWORD masks[3];
        HANDLE section;
        DWORD offset;
    };
    static_assert(sizeof(GuestLogPen) == 16 && sizeof(GuestLogFontA) == 60 &&
        sizeof(GuestDibSection) == 104, "GDI object x64 ABI");

    template<class T>
    int ReturnGdiObject(const T& object, int capacity, void* output)
    {
        constexpr int Size = sizeof(T);
        if (!output) return Size;
        if (capacity < Size) { BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
        if (!CopyGuestGdiBytes(output, &object, Size)) { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        return Size;
    }

    int QueryGdiObject(HGDIOBJ object, int capacity, void* output, bool ansi)
    {
        if (capacity < 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
        const auto manager = CurrentManagerOrFail();
        if (!manager) return 0;
        auto& gdi = manager->Gdi();
        const auto handle = FromGuestObject(object);
        MiniGdi::ObjectKind kind{};
        if (!gdi.ObjectType(handle, &kind))
        {
            const auto entries = GetGuestPaletteEntries(reinterpret_cast<ULONG_PTR>(object));
            if (entries) return ReturnGdiObject(static_cast<WORD>(entries->size()), capacity, output);
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return 0;
        }
        switch (kind)
        {
        case MiniGdi::ObjectKind::Pen:
        {
            MiniGdi::Pen pen{};
            if (!gdi.GetPen(handle, &pen)) return 0;
            const GuestLogPen result{pen.isNull ? 5u : pen.style, {pen.isNull ? 0 : pen.logicalWidth, 0},
                ColorRefFromColor(pen.color)};
            return ReturnGdiObject(result, capacity, output);
        }
        case MiniGdi::ObjectKind::Brush:
        {
            MiniGdi::Brush brush{};
            if (!gdi.GetBrush(handle, &brush)) return 0;
            const UINT style = brush.isNull ? 1u : brush.pattern ? (brush.dibPattern ? 5u : 3u) : brush.hatch >= 0 ? 2u : 0u;
            const auto hatch = brush.pattern ? static_cast<ULONG_PTR>(brush.patternSource) :
                brush.hatch >= 0 ? static_cast<ULONG_PTR>(brush.hatch) : 0;
            const GuestLogBrush result{style, brush.pattern ? static_cast<COLORREF>(brush.paletteIndexed) :
                ColorRefFromColor(brush.color), hatch};
            return ReturnGdiObject(result, capacity, output);
        }
        case MiniGdi::ObjectKind::Bitmap:
        {
            MiniGdi::BitmapFormat format{};
            auto* surface = gdi.GetBitmapSurface(handle);
            if (!surface || !gdi.GetBitmapFormat(handle, &format)) return 0;
            const auto pitch = static_cast<LONG>(surface->Indexed().Active() ? surface->Indexed().Pitch() :
                BitmapWordStride(surface->Width(), format.bitsPerPixel));
            void* dibBits = surface->Indexed().Active() ? static_cast<void*>(surface->Indexed().Bits()) :
                static_cast<void*>(surface->Data());
            const GuestBitmapObject result{0, surface->Width(), surface->Height(), pitch, 1,
                static_cast<WORD>(format.bitsPerPixel), format.dibHeight ? dibBits : nullptr};
            if (!format.dibHeight || capacity < static_cast<int>(sizeof(GuestDibSection)) || !output)
                return ReturnGdiObject(result, capacity, output);
            GuestDibSection section{};
            section.bitmap = result;
            section.header.biSize = sizeof(BITMAPINFOHEADER);
            section.header.biWidth = result.width;
            section.header.biHeight = format.dibHeight;
            section.header.biPlanes = 1;
            section.header.biBitCount = result.bitsPerPixel;
            section.header.biCompression = format.dibCompression;
            section.header.biSizeImage = static_cast<DWORD>(pitch) * surface->Height();
            section.masks[0] = format.redMask;
            section.masks[1] = format.greenMask;
            section.masks[2] = format.blueMask;
            return ReturnGdiObject(section, capacity, output);
        }
        case MiniGdi::ObjectKind::Font:
        {
            MiniGdi::Font font{};
            if (!gdi.GetFont(handle, &font)) return 0;
            const auto wide = ToGuestLogFont(font);
            if (!ansi) return ReturnGdiObject(wide, capacity, output);
            GuestLogFontA narrow{};
            memcpy(narrow.attributes, &wide, sizeof(narrow.attributes));
            int length = static_cast<int>(BoundedFaceNameLength(font));
            while (length > 0 && !BridgeWideCharToMultiByte(CP_ACP, 0, wide.lfFaceName, length,
                narrow.faceName, static_cast<int>(sizeof(narrow.faceName) - 1), nullptr, nullptr)) --length;
            return ReturnGdiObject(narrow, capacity, output);
        }
        }
        return 0;
    }

    int WINAPI BridgeGetObjectA(HGDIOBJ object, int capacity, void* output)
    {
        return QueryGdiObject(object, capacity, output, true);
    }

    HFONT WINAPI BridgeCreateFontIndirectA(const GuestLogFontA* input)
    {
        GuestLogFontA captured{};
        if (!CopyGuestGdiBytes(&captured, input, sizeof(captured)))
        { BridgeSetLastError(input ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER); return nullptr; }
        GuestAbi::LogFontW wide{};
        memcpy(&wide, captured.attributes, sizeof(captured.attributes));
        int count = 0;
        while (count < static_cast<int>(sizeof(captured.faceName)) && captured.faceName[count]) ++count;
        if (count)
        {
            const int converted = BridgeMultiByteToWideChar(CP_ACP, 0, captured.faceName, count,
                wide.lfFaceName, GuestAbi::LfFaceSize);
            if (converted <= 0) return nullptr;
            wide.lfFaceName[(std::min)(converted, GuestAbi::LfFaceSize - 1)] = 0;
        }
        return BridgeCreateFontIndirectW(&wide);
    }

    HBRUSH WINAPI BridgeCreateBrushIndirect(const GuestLogBrush* input)
    {
        GuestLogBrush captured{};
        if (!CopyGuestGdiBytes(&captured, input, sizeof(captured)))
        { BridgeSetLastError(input ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER); return nullptr; }
        if (!captured.style) return BridgeCreateSolidBrush(captured.color);
        if (captured.style == 2 && captured.hatch <= 5)
            return BridgeCreateHatchBrush(static_cast<int>(captured.hatch), captured.color);
        if (captured.style == 3)
            return BridgeCreatePatternBrush(reinterpret_cast<HBITMAP>(captured.hatch));
        if (captured.style == 5)
            return BridgeCreateDIBPatternBrush(reinterpret_cast<HGLOBAL>(captured.hatch), captured.color);
        if (captured.style == 6)
            return BridgeCreateDIBPatternBrushPt(reinterpret_cast<const void*>(captured.hatch), captured.color);
        if (captured.style == 1)
        {
            const auto manager = CurrentManagerOrFail();
            return manager ? reinterpret_cast<HBRUSH>(ToGuestObject(manager->Gdi().CreateNullBrush())) : nullptr;
        }
        BridgeSetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }

    HPEN WINAPI BridgeCreatePenIndirect(const GuestLogPen* input)
    {
        GuestLogPen captured{};
        if (!CopyGuestGdiBytes(&captured, input, sizeof(captured)))
        { BridgeSetLastError(input ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER); return nullptr; }
        return BridgeCreatePen(static_cast<int>(captured.style), captured.width.x, captured.color);
    }

    HGDIOBJ WINAPI BridgeGetCurrentObject(HDC dc, UINT requested)
    {
        const auto manager = CurrentManagerOrFail();
        if (!manager) return nullptr;
        MiniGdi::ObjectKind kind{};
        switch (requested)
        {
        case 1: kind = MiniGdi::ObjectKind::Pen; break;
        case 2: kind = MiniGdi::ObjectKind::Brush; break;
        case OBJ_PAL:
        {
            const auto* palette = manager->Gdi().GetPalette(FromGuestDc(dc));
            return palette ? reinterpret_cast<HGDIOBJ>(palette->handle) : nullptr;
        }
        case 6: kind = MiniGdi::ObjectKind::Font; break;
        case 7: kind = MiniGdi::ObjectKind::Bitmap; break;
        default: BridgeSetLastError(ERROR_NOT_SUPPORTED); return nullptr;
        }
        return ToGuestObject(manager->Gdi().GetCurrentObject(FromGuestDc(dc), kind));
    }

    DWORD WINAPI BridgeGetObjectType(HGDIOBJ object)
    {
        const auto manager = CurrentManagerOrFail();
        if (!manager) return 0;
        const auto token = reinterpret_cast<ULONG_PTR>(object);
        {
            std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
            if (g_regions.find(token) != g_regions.end()) return OBJ_REGION;
            if (token == MiniGdi::DefaultPaletteHandle || g_palettes.find(token) != g_palettes.end()) return OBJ_PAL;
            if (g_metafiles.find(token) != g_metafiles.end()) return OBJ_ENHMETAFILE;
            if (g_metafileRecordings.find(token) != g_metafileRecordings.end()) return OBJ_ENHMETADC;
        }
        const auto& gdi = manager->Gdi();
        const auto dc = FromGuestDc(reinterpret_cast<HDC>(object));
        if (gdi.HasDc(dc)) return gdi.IsMemoryDc(dc) ? OBJ_MEMDC : OBJ_DC;
        MiniGdi::ObjectKind kind{};
        if (gdi.ObjectType(FromGuestObject(object), &kind))
        {
            switch (kind)
            {
            case MiniGdi::ObjectKind::Pen: return OBJ_PEN;
            case MiniGdi::ObjectKind::Brush: return OBJ_BRUSH;
            case MiniGdi::ObjectKind::Font: return OBJ_FONT;
            case MiniGdi::ObjectKind::Bitmap: return OBJ_BITMAP;
            }
        }
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }

    COLORREF WINAPI BridgeGetBkColor(HDC dc)
    {
        const auto manager = CurrentManagerOrFail();
        MiniGdi::Color color{};
        return manager && manager->Gdi().GetBackgroundColor(FromGuestDc(dc), &color)
            ? ColorRefFromColor(color) : GuestAbi::ColorInvalid;
    }

    COLORREF WINAPI BridgeGetTextColor(HDC dc)
    {
        const auto manager = CurrentManagerOrFail();
        MiniGdi::Color color{};
        return manager && manager->Gdi().GetTextColor(FromGuestDc(dc), &color)
            ? ColorRefFromColor(color) : GuestAbi::ColorInvalid;
    }

    int WINAPI BridgeGetBkMode(HDC dc)
    {
        const auto manager = CurrentManagerOrFail();
        MiniGdi::BackgroundMode mode{};
        return manager && manager->Gdi().GetBackgroundMode(FromGuestDc(dc), &mode) ? Win32BackgroundMode(mode) : 0;
    }

    BOOL WINAPI BridgeGetBitmapDimensionEx(HBITMAP bitmap, LPSIZE size)
    {
        const auto manager = CurrentManagerOrFail();
        MiniGdi::BitmapFormat format{};
        if (!manager || !manager->Gdi().GetBitmapFormat(FromGuestObject(bitmap), &format)) return FALSE;
        const SIZE result{format.logicalDimensions.width, format.logicalDimensions.height};
        return CopyGuestGdiBytes(size, &result, sizeof(result));
    }

    BOOL WINAPI BridgeSetBitmapDimensionEx(HBITMAP bitmap, int width, int height, LPSIZE previous)
    {
        const auto manager = CurrentManagerOrFail();
        if (!manager) return FALSE;
        MiniGdi::BitmapFormat format{};
        auto& gdi = manager->Gdi();
        const auto handle = FromGuestObject(bitmap);
        if (!gdi.GetBitmapFormat(handle, &format)) return FALSE;
        const SIZE old{format.logicalDimensions.width, format.logicalDimensions.height};
        if (previous && !CopyGuestGdiBytes(previous, &old, sizeof(old))) return FALSE;
        return gdi.SetBitmapDimensions(handle, {width, height}, nullptr);
    }
}

BOOL Win32Bridge::Bridge::QueryGuestIconTitleFont(void* output, bool ansi)
{
    if (!output) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const auto font = BridgeGetStockObject(GuestAbi::FontDefaultGui);
    const int size = ansi ? sizeof(GuestLogFontA) : sizeof(GuestAbi::LogFontW);
    return font && QueryGdiObject(font, size, output, ansi) == size;
}

int WINAPI Win32Bridge::Bridge::BridgeGetObjectW(HGDIOBJ object, int capacity, void* output)
{
    return QueryGdiObject(object, capacity, output, false);
}

HGDIOBJ WINAPI Win32Bridge::Bridge::BridgeGetStockObject(int object)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    constexpr int DefaultBitmap = 21;
    constexpr int DefaultPalette = 15;
    if (object == DefaultPalette)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return reinterpret_cast<HGDIOBJ>(MiniGdi::DefaultPaletteHandle);
    }
    auto& gdi = manager->Gdi();
    auto stock = MiniGdi::InvalidObject;
    if (object == DefaultBitmap)
        stock = gdi.GetDefaultObject(MiniGdi::ObjectKind::Bitmap);
    else if (object >= 0 && object <= MiniGdi::GdiContext::DcPenIndex)
    {
        stock = gdi.StockObject(object);
        if (stock == MiniGdi::InvalidObject)
            stock = gdi.CacheStockObject(object, CreateStockObject(manager, object));
    }
    if (stock == MiniGdi::InvalidObject)
    {
        BridgeSetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return ToGuestObject(stock);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDeleteObject(HGDIOBJ object)
{
    if (BridgeDeleteRegion(reinterpret_cast<HRGN>(object)))
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (BridgeDeletePalette(object)) { BridgeSetLastError(ERROR_SUCCESS); return TRUE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    const MiniGdi::ObjectHandle resolved = FromGuestObject(object);
    if (!manager || resolved == MiniGdi::InvalidObject)
    {
        if (manager)
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
        }
        return FALSE;
    }

    if (!manager->Gdi().DeleteObject(resolved))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HGDIOBJ WINAPI Win32Bridge::Bridge::BridgeSelectObject(HDC dc, HGDIOBJ object)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    const MiniGdi::ObjectHandle resolvedObject = FromGuestObject(object);
    if (!manager || resolvedObject == MiniGdi::InvalidObject || !HasValidDc(manager, dc, &resolvedDc))
    {
        if (manager && resolvedObject == MiniGdi::InvalidObject)
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
        }
        return nullptr;
    }

    MiniGdi::ObjectKind kind;
    if (!manager->Gdi().ObjectType(resolvedObject, &kind))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }

    const auto current = manager->Gdi().GetCurrentObject(resolvedDc, kind);
    if (current == MiniGdi::InvalidObject)
    {
        BridgeSetLastError(kind == MiniGdi::ObjectKind::Bitmap && !manager->Gdi().IsMemoryDc(resolvedDc)
            ? ERROR_INVALID_HANDLE : ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    bool selected = false;
    if (kind == MiniGdi::ObjectKind::Pen)
    {
        selected = manager->Gdi().SelectPen(resolvedDc, resolvedObject);
    }
    else if (kind == MiniGdi::ObjectKind::Brush)
    {
        selected = manager->Gdi().SelectBrush(resolvedDc, resolvedObject);
    }
    else if (kind == MiniGdi::ObjectKind::Font)
    {
        selected = manager->Gdi().SelectFont(resolvedDc, resolvedObject);
    }
    else if (kind == MiniGdi::ObjectKind::Bitmap)
    {
        selected = manager->Gdi().SelectBitmap(resolvedDc, resolvedObject);
    }
    if (!selected)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return ToGuestObject(current);
}

COLORREF WINAPI Win32Bridge::Bridge::BridgeSetTextColor(HDC dc, COLORREF color)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return GuestAbi::ColorInvalid;
    }

    MiniGdi::Color previous;
    if (!manager->Gdi().SetTextColor(resolvedDc, ColorFromColorRef(color), &previous))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return GuestAbi::ColorInvalid;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return ColorRefFromColor(previous);
}

COLORREF WINAPI Win32Bridge::Bridge::BridgeSetBkColor(HDC dc, COLORREF color)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return GuestAbi::ColorInvalid;
    }

    MiniGdi::Color previous;
    if (!manager->Gdi().SetBackgroundColor(resolvedDc, ColorFromColorRef(color), &previous))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return GuestAbi::ColorInvalid;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return ColorRefFromColor(previous);
}

int WINAPI Win32Bridge::Bridge::BridgeSetBkMode(HDC dc, int mode)
{
    MiniGdi::BackgroundMode requested;
    if (!MiniGdiBackgroundMode(mode, &requested))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return 0;
    }

    MiniGdi::BackgroundMode previous;
    if (!manager->Gdi().SetBackgroundMode(resolvedDc, requested, &previous))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return Win32BackgroundMode(previous);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeRectangle(HDC dc, int left, int top, int right, int bottom)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }

    const auto state = DcState(dc);
    if (state.pathOpen)
    {
        POINT points[] = {{left, top}, {right, top}, {right, bottom}, {left, bottom}};
        if (state.arcDirection == AD_COUNTERCLOCKWISE) std::swap(points[1], points[3]);
        return BridgePolygon(dc, points, ARRAYSIZE(points));
    }
    const POINT first = LogicalToDevicePoint(state, left, top);
    const POINT second = LogicalToDevicePoint(state, right, bottom);
    manager->Gdi().Rectangle(resolvedDc, MiniGdi::Rect{
        (std::min)(first.x, second.x), (std::min)(first.y, second.y),
        (std::max)(first.x, second.x), (std::max)(first.y, second.y) });
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEllipse(HDC dc, int left, int top, int right, int bottom)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }
    if (!manager->Gdi().GetSurface(resolvedDc))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    // A NULL_PEN/NULL_BRUSH, a reversed rectangle, or a fully clipped ellipse
    // is a valid GDI no-op.  The only bridge-level failure here is an invalid
    // or targetless guest DC.
    const auto state = DcState(dc);
    if (state.pathOpen)
    {
        const double cx = (static_cast<double>(left) + right) / 2.0;
        const double cy = (static_cast<double>(top) + bottom) / 2.0;
        const double rx = std::abs(static_cast<double>(right) - left) / 2.0;
        const double ry = std::abs(static_cast<double>(bottom) - top) / 2.0;
        const double sweep = state.arcDirection == AD_CLOCKWISE ? 2.0 * ArcPi : -2.0 * ArcPi;
        std::vector<POINT> points;
        AppendEllipseArc(points, cx, cy, rx, ry, 0.0, sweep);
        points.pop_back();
        return BridgePolygon(dc, points.data(), static_cast<int>(points.size()));
    }
    const POINT first = LogicalToDevicePoint(state, left, top);
    const POINT second = LogicalToDevicePoint(state, right, bottom);
    manager->Gdi().Ellipse(resolvedDc, MiniGdi::Rect{
        (std::min)(first.x, second.x), (std::min)(first.y, second.y),
        (std::max)(first.x, second.x), (std::max)(first.y, second.y) });
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeMoveToEx(HDC dc, int x, int y, LPPOINT previous)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }

    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const POINT target = LogicalToDevicePoint(state, x, y);
    RecordPathPoint(state, target, PT_MOVETO);
    MiniGdi::Point oldPosition;
    if (!manager->Gdi().MoveTo(resolvedDc, MiniGdi::Point{ target.x, target.y }, previous ? &oldPosition : nullptr))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (previous)
    {
        *previous = DeviceToLogicalPoint(state, oldPosition.x, oldPosition.y);
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeLineTo(HDC dc, int x, int y)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }

    // A NULL_PEN or a completely clipped line performs no raster write, but
    // it is still a successful GDI state transition (the current point moves).
    POINT target{};
    bool pathOpen;
    {
        std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
        auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
        target = LogicalToDevicePoint(state, x, y);
        pathOpen = state.pathOpen;
        if (pathOpen && (state.pathTypes.empty() || (state.pathTypes.back() & PT_CLOSEFIGURE)))
        {
            MiniGdi::Point current{};
            if (manager->Gdi().GetCurrentPosition(resolvedDc, &current))
                RecordPathPoint(state, {current.x, current.y}, PT_MOVETO);
        }
        RecordPathPoint(state, target, PT_LINETO);
    }
    if (pathOpen)
        manager->Gdi().MoveTo(resolvedDc, MiniGdi::Point{ target.x, target.y }, nullptr);
    else
        manager->Gdi().LineTo(resolvedDc, MiniGdi::Point{ target.x, target.y });
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetPixelV(HDC dc, int x, int y, COLORREF color)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }
    const POINT target = LogicalToDevicePoint(DcState(dc), x, y);
    if (!manager->Gdi().SetPixelV(resolvedDc,
        MiniGdi::Point{ target.x, target.y }, ColorFromColorRef(color)))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

COLORREF WINAPI Win32Bridge::Bridge::BridgeGetPixel(HDC dc, int x, int y)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return GuestAbi::ColorInvalid;
    }

    const POINT target = LogicalToDevicePoint(DcState(dc), x, y);
    MiniGdi::Color color;
    if (!manager->Gdi().GetPixel(resolvedDc, MiniGdi::Point{ target.x, target.y }, &color))
    {
        // GetPixel's only supported readback is a visible point in a guest
        // surface.  CLR_INVALID makes clip/bounds failure unambiguous to the
        // PE without exposing a host buffer address.
        BridgeSetLastError(manager->Gdi().GetSurface(resolvedDc)
            ? ERROR_INVALID_PARAMETER
            : ERROR_INVALID_HANDLE);
        return GuestAbi::ColorInvalid;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return ColorRefFromColor(color);
}

namespace
{
    DWORD WINAPI BridgeGetLayout(HDC dc)
    {
        // MiniGDI currently paints all DCs left to right.
        return HasValidDc(CurrentManagerOrFail(), dc, nullptr) ? 0u : 0xffffffffu;
    }

    COLORREF WINAPI BridgeSetPixel(HDC dc, int x, int y, COLORREF color)
    {
        return BridgeSetPixelV(dc, x, y, color) ? BridgeGetPixel(dc, x, y) : GuestAbi::ColorInvalid;
    }
}

int WINAPI Win32Bridge::Bridge::BridgeGetDeviceCaps(HDC dc, int index)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return 0;
    }

    const MiniGdi::Surface* surface = manager->Gdi().GetSurface(resolvedDc);
    const int width = surface ? surface->Width() : 0;
    const int height = surface ? surface->Height() : 0;

    // Report a stable 32-bpp software raster. These are deliberately device
    // caps for the virtual HDC, not the Xbox display hardware.
    int result = 0;
    switch (index)
    {
    case 2:   // TECHNOLOGY (DT_RASDISPLAY)
        result = 1;
        break;
    case 8:   // HORZRES
    case 110: // PHYSICALWIDTH
        result = width;
        break;
    case 10:  // VERTRES
    case 111: // PHYSICALHEIGHT
        result = height;
        break;
    case 12:  // BITSPIXEL
        result = 32;
        break;
    case 14:  // PLANES
        result = 1;
        break;
    case 38:  // RASTERCAPS (RC_BITBLT | RC_DI_BITMAP)
        result = 0x0001 | 0x0080;
        break;
    case 88:  // LOGPIXELSX
    case 90:  // LOGPIXELSY
        result = 96;
        break;
    case 116: // VREFRESH
        result = 60;
        break;
    default:
        // Unknown capabilities follow the usual GDI convention of returning
        // zero; the known HDC itself remains valid.
        break;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeTextOutW(HDC dc, int x, int y, LPCWSTR text, int characterCount)
{
    if (characterCount < 0 || (characterCount != 0 && text == nullptr))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    return BridgeExtTextOutW(
        dc, x, y, 0, nullptr, text, static_cast<UINT>(characterCount), nullptr);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetTextExtentPoint32W(
    HDC dc,
    LPCWSTR text,
    int characterCount,
    LPSIZE extent)
{
    if (!extent || characterCount < 0 || (characterCount != 0 && text == nullptr))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }

    MiniGdi::Size measured;
    if (!manager->Gdi().GetTextExtentW(resolvedDc, text,
        static_cast<std::size_t>(characterCount), &measured))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const auto state = DcState(dc);
    extent->cx = (std::abs)(ScaleCoordinate(
        measured.width, state.windowExtent.cx, state.viewportExtent.cx));
    extent->cy = (std::abs)(ScaleCoordinate(
        measured.height, state.windowExtent.cy, state.viewportExtent.cy));
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HDC WINAPI Win32Bridge::Bridge::BridgeCreateCompatibleDC(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    if (dc != nullptr && !manager->IsGuestDc(dc))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }

    const MiniGdi::DcHandle memoryDc = manager->Gdi().CreateMemoryDc();
    if (memoryDc == MiniGdi::InvalidDc)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return ToGuestDc(memoryDc);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDeleteDC(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return FALSE;
    }
    if (!manager->Gdi().IsMemoryDc(resolvedDc))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!manager->Gdi().DestroyDc(resolvedDc))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    EraseDcCompatibilityState(dc);
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HBITMAP WINAPI Win32Bridge::Bridge::BridgeCreateCompatibleBitmap(HDC dc, int width, int height)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle resolvedDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, dc, &resolvedDc))
    {
        return nullptr;
    }
    auto& gdi = manager->Gdi();
    if (!width || !height)
    {
        const auto stock = gdi.GetDefaultObject(MiniGdi::ObjectKind::Bitmap);
        BridgeSetLastError(stock == MiniGdi::InvalidObject ? ERROR_NOT_ENOUGH_MEMORY : ERROR_SUCCESS);
        return reinterpret_cast<HBITMAP>(ToGuestObject(stock));
    }
    MiniGdi::BitmapFormat format;
    if (gdi.IsMemoryDc(resolvedDc))
    {
        const auto selected = gdi.GetCurrentObject(resolvedDc, MiniGdi::ObjectKind::Bitmap);
        if (!gdi.GetBitmapFormat(selected, &format))
        { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
        if (format.dibHeight)
        {
            if (width < 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
            format.dibHeight = height;
        }
        format.logicalDimensions = {};
    }
    const auto pixelWidth = std::abs(static_cast<long long>(width));
    const auto pixelHeight = std::abs(static_cast<long long>(height));
    constexpr long long MaximumPixels = 256ll * 1024 * 1024 / sizeof(MiniGdi::Color);
    if (pixelWidth > MaximumPixels / pixelHeight)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }

    const auto bitmap = gdi.CreateBitmap(static_cast<int>(pixelWidth), static_cast<int>(pixelHeight),
        MiniGdi::Transparent, format);
    if (bitmap == MiniGdi::InvalidObject)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HBITMAP>(ToGuestObject(bitmap));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeBitBlt(
    HDC destination,
    int x,
    int y,
    int width,
    int height,
    HDC source,
    int sourceX,
    int sourceY,
    DWORD rasterOperation)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::DcHandle destinationDc = MiniGdi::InvalidDc;
    MiniGdi::DcHandle sourceDc = MiniGdi::InvalidDc;
    if (!manager || !HasValidDc(manager, destination, &destinationDc) ||
        !HasValidDc(manager, source, &sourceDc))
    {
        return FALSE;
    }
    if (width < 0 || height < 0)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (width == 0 || height == 0)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (!manager->Gdi().GetSurface(destinationDc) || !manager->Gdi().GetSurface(sourceDc))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    // StretchBlt owns the shared coordinate, clipping, overlap and ROP path so
    // BitBlt cannot quietly diverge from it.
    return BridgeStretchBlt(destination, x, y, width, height, source,
        sourceX, sourceY, width, height, rasterOperation);
}

bool Win32Bridge::Bridge::InvokeX86GdiAdapter(LPCWSTR name, const DWORD* a, void* const* buffers, ULONG_PTR& result)
{
#define X86_GDI(label, words, call, ...) \
    if (wcscmp(name, label) == 0) { result = static_cast<ULONG_PTR>(call); return true; }
#include "../X86/GeneratedScalarAdapters.inl"
#undef X86_GDI
    return false;
}

namespace
{
    COLORREF DcPaintColor(HDC dc, bool pen, const COLORREF* replacement)
    {
        const auto manager = CurrentManagerOrFail();
        MiniGdi::Color previous{};
        const auto value = replacement ? ColorFromColorRef(*replacement) : MiniGdi::OpaqueBlack;
        if (!manager || !manager->Gdi().DcObjectColor(FromGuestDc(dc), pen, &previous,
            replacement ? &value : nullptr))
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return GuestAbi::ColorInvalid;
        }
        return ColorRefFromColor(previous);
    }

    COLORREF WINAPI BridgeGetDCPenColor(HDC dc) { return DcPaintColor(dc, true, nullptr); }
    COLORREF WINAPI BridgeSetDCPenColor(HDC dc, COLORREF c) { return DcPaintColor(dc, true, &c); }
    COLORREF WINAPI BridgeGetDCBrushColor(HDC dc) { return DcPaintColor(dc, false, nullptr); }
    COLORREF WINAPI BridgeSetDCBrushColor(HDC dc, COLORREF c) { return DcPaintColor(dc, false, &c); }
}

ImportResolution Win32Bridge::Bridge::ResolveGdi32Import(const ImportedSymbol& symbol)
{
    ImportResolution resolution = CompatibilityCatalog::Resolve(symbol);
    if (symbol.importedByOrdinal || !IsGdiLibrary(symbol.library))
    {
        return resolution;
    }

    if (_wcsicmp(symbol.name.c_str(), L"getdcbrushcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDCBrushColor);
    else if (_wcsicmp(symbol.name.c_str(), L"setdcbrushcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDCBrushColor);
    else if (_wcsicmp(symbol.name.c_str(), L"getdcpencolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDCPenColor);
    else if (_wcsicmp(symbol.name.c_str(), L"setdcpencolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDCPenColor);
    else if (_wcsicmp(symbol.name.c_str(), L"createsolidbrush") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateSolidBrush);
    else if (_wcsicmp(symbol.name.c_str(), L"createpen") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePen);
    else if (_wcsicmp(symbol.name.c_str(), L"createfontw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFontW);
    else if (_wcsicmp(symbol.name.c_str(), L"createfontindirectw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFontIndirectW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextmetricsw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextMetricsW);
    else if (_wcsicmp(symbol.name.c_str(), L"getglyphindicesw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetGlyphIndicesW);
    else if (_wcsicmp(symbol.name.c_str(), L"getcharabcwidthsw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCharABCWidthsW);
    else if (_wcsicmp(symbol.name.c_str(), L"getcharwidth32w") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCharWidth32W);
    else if (_wcsicmp(symbol.name.c_str(), L"getglyphoutlinew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetGlyphOutlineW);
    else if (_wcsicmp(symbol.name.c_str(), L"getcharacterplacementw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCharacterPlacementW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextfacew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextFaceW);
    else if (_wcsicmp(symbol.name.c_str(), L"getobjectw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetObjectW);
    else if (_wcsicmp(symbol.name.c_str(), L"getstockobject") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStockObject);
    else if (_wcsicmp(symbol.name.c_str(), L"deleteobject") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteObject);
    else if (_wcsicmp(symbol.name.c_str(), L"selectobject") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSelectObject);
    else if (_wcsicmp(symbol.name.c_str(), L"rectangle") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRectangle);
    else if (_wcsicmp(symbol.name.c_str(), L"ellipse") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEllipse);
    else if (_wcsicmp(symbol.name.c_str(), L"movetoex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveToEx);
    else if (_wcsicmp(symbol.name.c_str(), L"lineto") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLineTo);
    else if (_wcsicmp(symbol.name.c_str(), L"setpixelv") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPixelV);
    else if (_wcsicmp(symbol.name.c_str(), L"setpixel") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPixel);
    else if (_wcsicmp(symbol.name.c_str(), L"getlayout") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLayout);
    else if (_wcsicmp(symbol.name.c_str(), L"getpixel") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPixel);
    else if (_wcsicmp(symbol.name.c_str(), L"getdevicecaps") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDeviceCaps);
    else if (_wcsicmp(symbol.name.c_str(), L"settextcolor") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetTextColor);
    else if (_wcsicmp(symbol.name.c_str(), L"setbkcolor") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetBkColor);
    else if (_wcsicmp(symbol.name.c_str(), L"setbkmode") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetBkMode);
    else if (_wcsicmp(symbol.name.c_str(), L"textoutw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTextOutW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextextentpoint32w") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextExtentPoint32W);
    else if (_wcsicmp(symbol.name.c_str(), L"createcompatibledc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateCompatibleDC);
    else if (_wcsicmp(symbol.name.c_str(), L"deletedc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteDC);
    else if (_wcsicmp(symbol.name.c_str(), L"createcompatiblebitmap") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateCompatibleBitmap);
    else if (_wcsicmp(symbol.name.c_str(), L"creatediscardablebitmap") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateCompatibleBitmap);
    else if (_wcsicmp(symbol.name.c_str(), L"bitblt") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBitBlt);
    else if (_wcsicmp(symbol.name.c_str(), L"startpage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStartPage);
    else if (_wcsicmp(symbol.name.c_str(), L"startdocw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStartDocW);
    else if (_wcsicmp(symbol.name.c_str(), L"setabortproc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetAbortProc);
    else if (_wcsicmp(symbol.name.c_str(), L"enddoc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndDoc);
    else if (_wcsicmp(symbol.name.c_str(), L"abortdoc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAbortDoc);
    else if (_wcsicmp(symbol.name.c_str(), L"endpage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndPage);

    if (_wcsicmp(symbol.name.c_str(), L"lptodp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLPtoDP);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowextex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowExtEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowextex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowExtEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setviewportextex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetViewportExtEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getviewportextex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetViewportExtEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setmapmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetMapMode);
    else if (_wcsicmp(symbol.name.c_str(), L"setgraphicsmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetGraphicsMode);
    else if (_wcsicmp(symbol.name.c_str(), L"getgraphicsmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetGraphicsMode);
    else if (_wcsicmp(symbol.name.c_str(), L"setworldtransform") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWorldTransform);
    else if (_wcsicmp(symbol.name.c_str(), L"getworldtransform") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWorldTransform);
    else if (_wcsicmp(symbol.name.c_str(), L"modifyworldtransform") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModifyWorldTransform);
    else if (_wcsicmp(symbol.name.c_str(), L"combinetransform") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCombineTransform);
    else if (_wcsicmp(symbol.name.c_str(), L"getmapmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMapMode);
    else if (_wcsicmp(symbol.name.c_str(), L"enumfontsw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumFontsW);
    else if (_wcsicmp(symbol.name.c_str(), L"createdcw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDCW);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindoworgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindoworgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"offsetwindoworgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOffsetWindowOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setviewportorgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetViewportOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getviewportorgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetViewportOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"offsetviewportorgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOffsetViewportOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"dptolp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDPtoLP);
    else if (_wcsicmp(symbol.name.c_str(), L"setbrushorgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetBrushOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getbrushorgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetBrushOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setstretchbltmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetStretchBltMode);
    else if (_wcsicmp(symbol.name.c_str(), L"setrop2") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetROP2);
    else if (_wcsicmp(symbol.name.c_str(), L"getrop2") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetROP2);
    else if (_wcsicmp(symbol.name.c_str(), L"settextalign") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetTextAlign);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextalign") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextAlign);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentpositionex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentPositionEx);

    if (_wcsicmp(symbol.name.c_str(), L"createbitmap") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateBitmap);
    else if (_wcsicmp(symbol.name.c_str(), L"createbitmapindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateBitmapIndirect);
    else if (_wcsicmp(symbol.name.c_str(), L"createbrushindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateBrushIndirect);
    else if (_wcsicmp(symbol.name.c_str(), L"createpenindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePenIndirect);
    else if (_wcsicmp(symbol.name.c_str(), L"createfontindirecta") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFontIndirectA);
    else if (_wcsicmp(symbol.name.c_str(), L"getobjecta") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetObjectA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentobject") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentObject);
    else if (_wcsicmp(symbol.name.c_str(), L"getobjecttype") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetObjectType);
    else if (_wcsicmp(symbol.name.c_str(), L"getbkcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetBkColor);
    else if (_wcsicmp(symbol.name.c_str(), L"getbkmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetBkMode);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextColor);
    else if (_wcsicmp(symbol.name.c_str(), L"getbitmapdimensionex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetBitmapDimensionEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setbitmapdimensionex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetBitmapDimensionEx);
    else if (_wcsicmp(symbol.name.c_str(), L"createpatternbrush") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePatternBrush);
    else if (_wcsicmp(symbol.name.c_str(), L"createdibpatternbrush") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDIBPatternBrush);
    else if (_wcsicmp(symbol.name.c_str(), L"createdibpatternbrushpt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDIBPatternBrushPt);
    else if (_wcsicmp(symbol.name.c_str(), L"patblt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePatBlt);
    else if (_wcsicmp(symbol.name.c_str(), L"fillrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFillRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"paintrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePaintRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"invertrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInvertRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"framergn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFrameRgn);

    if (_wcsicmp(symbol.name.c_str(), L"createrectrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateRectRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"createrectrgnindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateRectRgnIndirect);
    else if (_wcsicmp(symbol.name.c_str(), L"createellipticrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateEllipticRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"createellipticrgnindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateEllipticRgnIndirect);
    else if (_wcsicmp(symbol.name.c_str(), L"createroundrectrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateRoundRectRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"createpolygonrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePolygonRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"createpolypolygonrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePolyPolygonRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"extcreateregion") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtCreateRegion);
    else if (_wcsicmp(symbol.name.c_str(), L"getregiondata") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetRegionData);
    else if (_wcsicmp(symbol.name.c_str(), L"setrectrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetRectRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"offsetrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOffsetRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"getrgnbox") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetRgnBox);
    else if (_wcsicmp(symbol.name.c_str(), L"ptinregion") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePtInRegion);
    else if (_wcsicmp(symbol.name.c_str(), L"rectinregion") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRectInRegion);
    else if (_wcsicmp(symbol.name.c_str(), L"equalrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEqualRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"selectcliprgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSelectClipRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"extselectcliprgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtSelectClipRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"getclipbox") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipBox);
    else if (_wcsicmp(symbol.name.c_str(), L"getdcorgex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDCOrgEx);
    else if (_wcsicmp(symbol.name.c_str(), L"intersectcliprect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIntersectClipRect);
    else if (_wcsicmp(symbol.name.c_str(), L"excludecliprect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExcludeClipRect);
    else if (_wcsicmp(symbol.name.c_str(), L"getcliprgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"combinergn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCombineRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"savedc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSaveDC);
    else if (_wcsicmp(symbol.name.c_str(), L"restoredc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRestoreDC);
    else if (_wcsicmp(symbol.name.c_str(), L"rectvisible") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRectVisible);

    if (_wcsicmp(symbol.name.c_str(), L"polyline") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePolyline);
    else if (_wcsicmp(symbol.name.c_str(), L"polygon") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePolygon);
    else if (_wcsicmp(symbol.name.c_str(), L"polypolygon") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePolyPolygon);
    else if (_wcsicmp(symbol.name.c_str(), L"polypolyline") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePolyPolyline);
    else if (_wcsicmp(symbol.name.c_str(), L"polybezier") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePolyBezier);
    else if (_wcsicmp(symbol.name.c_str(), L"polybezierto") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePolyBezierTo);
    else if (_wcsicmp(symbol.name.c_str(), L"arc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeArc);
    else if (_wcsicmp(symbol.name.c_str(), L"arcto") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeArcTo);
    else if (_wcsicmp(symbol.name.c_str(), L"anglearc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAngleArc);
    else if (_wcsicmp(symbol.name.c_str(), L"getarcdirection") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetArcDirection);
    else if (_wcsicmp(symbol.name.c_str(), L"setarcdirection") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetArcDirection);
    else if (_wcsicmp(symbol.name.c_str(), L"pie") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePie);
    else if (_wcsicmp(symbol.name.c_str(), L"chord") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeChord);
    else if (_wcsicmp(symbol.name.c_str(), L"beginpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBeginPath);
    else if (_wcsicmp(symbol.name.c_str(), L"endpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndPath);
    else if (_wcsicmp(symbol.name.c_str(), L"abortpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAbortPath);
    else if (_wcsicmp(symbol.name.c_str(), L"closefigure") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseFigure);
    else if (_wcsicmp(symbol.name.c_str(), L"fillpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFillPath);
    else if (_wcsicmp(symbol.name.c_str(), L"strokepath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStrokePath);
    else if (_wcsicmp(symbol.name.c_str(), L"strokeandfillpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStrokeAndFillPath);
    else if (_wcsicmp(symbol.name.c_str(), L"flattenpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlattenPath);
    else if (_wcsicmp(symbol.name.c_str(), L"widenpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWidenPath);
    else if (_wcsicmp(symbol.name.c_str(), L"getpath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPath);
    else if (_wcsicmp(symbol.name.c_str(), L"selectclippath") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSelectClipPath);
    else if (_wcsicmp(symbol.name.c_str(), L"pathtoregion") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePathToRegion);
    else if (_wcsicmp(symbol.name.c_str(), L"getpolyfillmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPolyFillMode);
    else if (_wcsicmp(symbol.name.c_str(), L"setpolyfillmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPolyFillMode);
    // Start a new chain periodically: MSVC models a long else-if sequence as
    // nested blocks and C++/CX otherwise reaches C1061.
    if (_wcsicmp(symbol.name.c_str(), L"createpalette") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePalette);
    else if (_wcsicmp(symbol.name.c_str(), L"createhalftonepalette") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateHalftonePalette);
    else if (_wcsicmp(symbol.name.c_str(), L"animatepalette") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAnimatePalette);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystempaletteentries") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemPaletteEntries);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystempaletteuse") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemPaletteUse);
    else if (_wcsicmp(symbol.name.c_str(), L"setsystempaletteuse") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetSystemPaletteUse);
    else if (_wcsicmp(symbol.name.c_str(), L"selectpalette") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSelectPalette);
    else if (_wcsicmp(symbol.name.c_str(), L"realizepalette") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRealizePalette);
    else if (_wcsicmp(symbol.name.c_str(), L"getpaletteentries") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPaletteEntries);
    else if (_wcsicmp(symbol.name.c_str(), L"setpaletteentries") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPaletteEntries);
    else if (_wcsicmp(symbol.name.c_str(), L"resizepalette") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeResizePalette);
    else if (_wcsicmp(symbol.name.c_str(), L"getnearestpaletteindex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetNearestPaletteIndex);
    else if (_wcsicmp(symbol.name.c_str(), L"getnearestcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetNearestColor);
    else if (_wcsicmp(symbol.name.c_str(), L"updatecolors") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUpdateColors);
    else if (_wcsicmp(symbol.name.c_str(), L"seticmmode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetICMMode);
    else if (_wcsicmp(symbol.name.c_str(), L"seticmprofilew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetICMProfileW);
    else if (_wcsicmp(symbol.name.c_str(), L"geticmprofilew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetICMProfileW);
    else if (_wcsicmp(symbol.name.c_str(), L"createenhmetafilew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateEnhMetaFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"closeenhmetafile") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseEnhMetaFile);
    else if (_wcsicmp(symbol.name.c_str(), L"deleteenhmetafile") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteEnhMetaFile);
    else if (_wcsicmp(symbol.name.c_str(), L"playenhmetafile") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePlayEnhMetaFile);
    else if (_wcsicmp(symbol.name.c_str(), L"getenhmetafileheader") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetEnhMetaFileHeader);
    else if (_wcsicmp(symbol.name.c_str(), L"roundrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRoundRect);
    else if (_wcsicmp(symbol.name.c_str(), L"createhatchbrush") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateHatchBrush);
    else if (_wcsicmp(symbol.name.c_str(), L"extcreatepen") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtCreatePen);

    if (_wcsicmp(symbol.name.c_str(), L"exttextoutw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtTextOutW);
    else if (_wcsicmp(symbol.name.c_str(), L"exttextouta") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExtTextOutA);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextextentpointw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextExtentPointW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextextentpoint32a") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"gettextextentpointa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextExtentPoint32A);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextextentexpointw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextExtentExPointW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettextextentexpointa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTextExtentExPointA);
    else if (_wcsicmp(symbol.name.c_str(), L"stretchblt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStretchBlt);
    else if (_wcsicmp(symbol.name.c_str(), L"maskblt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMaskBlt);
    else if (_wcsicmp(symbol.name.c_str(), L"plgblt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePlgBlt);
    else if (_wcsicmp(symbol.name.c_str(), L"gradientfill") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"gdigradientfill") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGradientFill);
    else if (_wcsicmp(symbol.name.c_str(), L"gdialphablend") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGdiAlphaBlend);
    else if (_wcsicmp(symbol.name.c_str(), L"alphablend") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGdiAlphaBlend);
    else if (_wcsicmp(symbol.name.c_str(), L"transparentblt") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"gditransparentblt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTransparentBlt);
    else if (_wcsicmp(symbol.name.c_str(), L"enumfontfamiliesexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumFontFamiliesExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdibcolortable") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDIBColorTable);
    else if (_wcsicmp(symbol.name.c_str(), L"setdibcolortable") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDIBColorTable);
    else if (_wcsicmp(symbol.name.c_str(), L"createdibsection") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDIBSection);
    else if (_wcsicmp(symbol.name.c_str(), L"gdiflush") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGdiFlush);
    else if (_wcsicmp(symbol.name.c_str(), L"createdibitmap") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDIBitmap);
    else if (_wcsicmp(symbol.name.c_str(), L"setdibits") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDIBits);
    else if (_wcsicmp(symbol.name.c_str(), L"getdibits") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDIBits);
    else if (_wcsicmp(symbol.name.c_str(), L"getbitmapbits") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetBitmapBits);
    else if (_wcsicmp(symbol.name.c_str(), L"setbitmapbits") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetBitmapBits);
    else if (_wcsicmp(symbol.name.c_str(), L"gdigetbitmapbitssize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGdiGetBitmapBitsSize);
    else if (_wcsicmp(symbol.name.c_str(), L"stretchdibits") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeStretchDIBits);
    else if (_wcsicmp(symbol.name.c_str(), L"setdibitstodevice") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDIBitsToDevice);

    if (resolution.targetAddress != 0)
    {
        resolution.disposition = ImportDisposition::NeedsBridge;
        resolution.note = L"MiniGDI adapter: software drawing, text, memory DCs, DIBs, clipped raster operations, color-key blits, and source-over alpha composition.";
    }
    return resolution;
}
