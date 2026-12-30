namespace
{
using GuestAbortProc = BOOL (CALLBACK*)(HDC, int);
using GuestFontEnumProcW = int (CALLBACK*)(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM);

// Desktop GDI declares these in wingdi.h, but the UWP SDK projection omits
// them.  Keep the exact native layout at the guest ABI boundary.
struct GuestEnumLogFontExW final
{
    LOGFONTW logFont;
    wchar_t fullName[64];
    wchar_t style[32];
    wchar_t script[32];
};

struct GuestNewTextMetricW final
{
    TEXTMETRICW textMetric;
    DWORD flags;
    UINT sizeEm;
    UINT cellHeight;
    UINT averageWidth;
};

struct GuestFontSignature final
{
    DWORD unicodeSubsets[4];
    DWORD codePages[2];
};

struct GuestNewTextMetricExW final
{
    GuestNewTextMetricW newTextMetric;
    GuestFontSignature signature;
};

// The desktop SDK's RGNDATA declarations are not consistently exposed to the
// UWP projection.  These structures intentionally mirror the Win32 ABI.
struct GuestRegionDataHeader final
{
    DWORD dwSize;
    DWORD iType;
    DWORD nCount;
    DWORD nRgnSize;
    RECT rcBound;
};
static_assert(sizeof(GuestRegionDataHeader) == 32, "RGNDATAHEADER ABI mismatch");

struct PolygonIntersection final
{
    double x;
    int windingDelta;
};

// Several desktop-only wingdi declarations are hidden by the UWP SDK
// partition.  Keep private ABI-identical definitions instead of depending on
// those declarations being exposed by a particular SDK version.
struct GuestAbc final
{
    int abcA;
    UINT abcB;
    int abcC;
};

struct GuestGlyphMetrics final
{
    UINT blackBoxX;
    UINT blackBoxY;
    POINT glyphOrigin;
    short cellIncrementX;
    short cellIncrementY;
};

struct GuestCharacterPlacementResultsW final
{
    DWORD structureSize;
    LPWSTR outputString;
    UINT* order;
    int* advances;
    int* caretPositions;
    LPSTR classes;
    LPWSTR glyphs;
    UINT glyphCount;
    int maximumFit;
};

int InvokeGuestFontEnumProcWSeh(GuestFontEnumProcW callback,
    const LOGFONTW* font, const TEXTMETRICW* metrics, DWORD type,
    LPARAM parameter, bool* faulted)
{
    *faulted = false;
    __try
    {
        return callback(font, metrics, type, parameter);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *faulted = true;
        return 0;
    }
}

int InvokeGuestFontEnumProcW(GuestFontEnumProcW callback,
    const LOGFONTW* font, const TEXTMETRICW* metrics, DWORD type, LPARAM parameter)
{
    if (!callback) return 0;
    bool faulted = false;
    const int result = InvokeGuestFontEnumProcWSeh(
        callback, font, metrics, type, parameter, &faulted);
    if (faulted)
        RuntimeDiagnostics::Record(L"GDI: guest font-enumeration callback raised an exception.");
    return result;
}

struct GuestDcCompatibilityState final
{
    POINT windowOrigin{};
    POINT viewportOrigin{};
    SIZE windowExtent{ 1, 1 };
    SIZE viewportExtent{ 1, 1 };
    int mapMode = MM_TEXT;
    int stretchMode = COLORONCOLOR;
    int rop2 = R2_COPYPEN;
    int arcDirection = AD_COUNTERCLOCKWISE;
    int polygonFillMode = ALTERNATE;
    UINT textAlign = TA_LEFT | TA_TOP | TA_NOUPDATECP;
    int graphicsMode = GM_COMPATIBLE;
    XFORM worldTransform{ 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
    bool pathOpen = false;
    bool pathReady = false;
    std::vector<POINT> pathPoints;
    std::vector<BYTE> pathTypes;
    int icmMode = 1; // ICM_OFF
};
struct GuestSavedDcState final
{
    GuestDcCompatibilityState state;
};
struct GuestRegion final { MiniGdi::Region geometry; };
std::mutex g_gdiCompatibilityLock;
std::unordered_map<ULONG_PTR, GuestDcCompatibilityState> g_dcCompatibility;
std::unordered_map<ULONG_PTR, std::vector<GuestSavedDcState>> g_savedDcStates;
std::unordered_map<ULONG_PTR, GuestRegion> g_regions;
ULONG_PTR g_nextRegion = 0x6f000000;
static_assert(sizeof(MiniGdi::PaletteEntry) == sizeof(PALETTEENTRY), "PALETTEENTRY ABI");
std::unordered_map<ULONG_PTR, std::shared_ptr<MiniGdi::Palette>> g_palettes;
ULONG_PTR g_nextPalette = MiniGdi::DefaultPaletteHandle;
struct GuestMetafile final { MiniGdi::Surface surface; RECT bounds{}; };
struct GuestMetafileRecording final { HBITMAP bitmap = nullptr; RECT bounds{}; };
std::unordered_map<ULONG_PTR, GuestMetafile> g_metafiles;
std::unordered_map<ULONG_PTR, GuestMetafileRecording> g_metafileRecordings;
ULONG_PTR g_nextMetafile = 0x6d000000;

GuestDcCompatibilityState DcState(HDC dc)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    return g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
}

void RecordPathPoint(GuestDcCompatibilityState& state, POINT point, BYTE type)
{
    if (!state.pathOpen) return;
    state.pathPoints.push_back(point); state.pathTypes.push_back(type);
}

void EraseDcCompatibilityState(HDC dc)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const ULONG_PTR key = reinterpret_cast<ULONG_PTR>(dc);
    g_dcCompatibility.erase(key);
    g_savedDcStates.erase(key);
}

LONG ScaleCoordinate(LONG value, LONG numerator, LONG denominator)
{
    if (denominator == 0) return 0;
    const long long product = static_cast<long long>(value) * numerator;
    const long long absoluteDenominator = denominator < 0
        ? -static_cast<long long>(denominator)
        : static_cast<long long>(denominator);
    const long long adjustment = absoluteDenominator / 2;
    const bool negative = (product < 0) != (denominator < 0);
    const long long magnitude = product < 0 ? -product : product;
    const long long rounded = (magnitude + adjustment) / absoluteDenominator;
    const long long result = negative ? -rounded : rounded;
    return static_cast<LONG>((std::max)(
        static_cast<long long>((std::numeric_limits<LONG>::min)()),
        (std::min)(static_cast<long long>((std::numeric_limits<LONG>::max)()), result)));
}

LONG SaturateToLong(long long value)
{
    return static_cast<LONG>((std::max)(
        static_cast<long long>((std::numeric_limits<LONG>::min)()),
        (std::min)(static_cast<long long>((std::numeric_limits<LONG>::max)()), value)));
}

POINT LogicalToDevicePoint(const GuestDcCompatibilityState& state, LONG x, LONG y)
{
    double logicalX = x;
    double logicalY = y;
    if (state.graphicsMode == GM_ADVANCED)
    {
        logicalX = static_cast<double>(x) * state.worldTransform.eM11 +
            static_cast<double>(y) * state.worldTransform.eM21 + state.worldTransform.eDx;
        logicalY = static_cast<double>(x) * state.worldTransform.eM12 +
            static_cast<double>(y) * state.worldTransform.eM22 + state.worldTransform.eDy;
    }
    return POINT{
        state.viewportOrigin.x + ScaleCoordinate(
            SaturateToLong(static_cast<long long>(std::llround(logicalX))) - state.windowOrigin.x,
            state.viewportExtent.cx, state.windowExtent.cx),
        state.viewportOrigin.y + ScaleCoordinate(
            SaturateToLong(static_cast<long long>(std::llround(logicalY))) - state.windowOrigin.y,
            state.viewportExtent.cy, state.windowExtent.cy)
    };
}

POINT DeviceToLogicalPoint(const GuestDcCompatibilityState& state, LONG x, LONG y)
{
    double logicalX = state.windowOrigin.x + ScaleCoordinate(
            x - state.viewportOrigin.x, state.windowExtent.cx, state.viewportExtent.cx),
        logicalY = state.windowOrigin.y + ScaleCoordinate(
            y - state.viewportOrigin.y, state.windowExtent.cy, state.viewportExtent.cy);
    if (state.graphicsMode == GM_ADVANCED)
    {
        const double determinant = static_cast<double>(state.worldTransform.eM11) * state.worldTransform.eM22 -
            static_cast<double>(state.worldTransform.eM12) * state.worldTransform.eM21;
        if (std::abs(determinant) > 1.0e-12)
        {
            const double translatedX = logicalX - state.worldTransform.eDx;
            const double translatedY = logicalY - state.worldTransform.eDy;
            const double originalX = (translatedX * state.worldTransform.eM22 -
                translatedY * state.worldTransform.eM21) / determinant;
            const double originalY = (-translatedX * state.worldTransform.eM12 +
                translatedY * state.worldTransform.eM11) / determinant;
            logicalX = originalX;
            logicalY = originalY;
        }
    }
    return POINT{ SaturateToLong(static_cast<long long>(std::llround(logicalX))),
        SaturateToLong(static_cast<long long>(std::llround(logicalY))) };
}

void SetFixedMapModeExtents(GuestDcCompatibilityState* state, int mode)
{
    if (!state) return;
    switch (mode)
    {
    case MM_TEXT:
        state->windowExtent = { 1, 1 };
        state->viewportExtent = { 1, 1 };
        break;
    case MM_LOMETRIC:
        state->windowExtent = { 254, 254 };
        state->viewportExtent = { 96, -96 };
        break;
    case MM_HIMETRIC:
        state->windowExtent = { 2540, 2540 };
        state->viewportExtent = { 96, -96 };
        break;
    case MM_LOENGLISH:
        state->windowExtent = { 100, 100 };
        state->viewportExtent = { 96, -96 };
        break;
    case MM_HIENGLISH:
        state->windowExtent = { 1000, 1000 };
        state->viewportExtent = { 96, -96 };
        break;
    case MM_TWIPS:
        state->windowExtent = { 1440, 1440 };
        state->viewportExtent = { 96, -96 };
        break;
    default:
        break;
    }
}

HRGN StoreRegion(const RECT& rect)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const ULONG_PTR token = ++g_nextRegion;
    g_regions[token].geometry = MiniGdi::RectRegion(
        { rect.left, rect.top, rect.right, rect.bottom });
    return reinterpret_cast<HRGN>(token);
}

HRGN StoreRegion(const MiniGdi::Region& geometry)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const ULONG_PTR token = ++g_nextRegion;
    g_regions[token].geometry = geometry;
    return reinterpret_cast<HRGN>(token);
}

int RegionComplexity(const MiniGdi::Region& region)
{
    if (region.Empty()) return NULLREGION;
    return region.rectangles.size() == 1 ? SIMPLEREGION : COMPLEXREGION;
}

LONG PixelBoundaryToLong(double value)
{
    if (!std::isfinite(value))
        return value < 0.0 ? (std::numeric_limits<LONG>::min)() :
            (std::numeric_limits<LONG>::max)();
    const double rounded = std::ceil(value - 0.5);
    if (rounded <= static_cast<double>((std::numeric_limits<LONG>::min)()))
        return (std::numeric_limits<LONG>::min)();
    if (rounded >= static_cast<double>((std::numeric_limits<LONG>::max)()))
        return (std::numeric_limits<LONG>::max)();
    return static_cast<LONG>(rounded);
}

LONG RoundedCoordinateToLong(double value)
{
    if (!std::isfinite(value))
        return value < 0.0 ? (std::numeric_limits<LONG>::min)() :
            (std::numeric_limits<LONG>::max)();
    if (value <= static_cast<double>((std::numeric_limits<LONG>::min)()))
        return (std::numeric_limits<LONG>::min)();
    if (value >= static_cast<double>((std::numeric_limits<LONG>::max)()))
        return (std::numeric_limits<LONG>::max)();
    return static_cast<LONG>(std::llround(value));
}

void AppendRegionSpan(MiniGdi::Region* region, LONG left, LONG top, LONG right)
{
    if (!region || left >= right) return;
    if (!region->rectangles.empty())
    {
        MiniGdi::Rect& previous = region->rectangles.back();
        if (previous.left == left && previous.right == right && previous.bottom == top)
        {
            previous.bottom = SaturateToLong(static_cast<long long>(top) + 1);
            return;
        }
    }
    region->rectangles.push_back({ left, top, right,
        SaturateToLong(static_cast<long long>(top) + 1) });
}

bool RasterizePolygonRegion(
    const POINT* points,
    const int* polygonPointCounts,
    int polygonCount,
    int fillMode,
    MiniGdi::Region* result)
{
    constexpr int AlternateFillMode = 1;
    constexpr int WindingFillMode = 2;
    constexpr std::size_t MaximumRegionPoints = 1u << 20;
    constexpr long long MaximumScanlines = 1ll << 20;
    if (!points || !polygonPointCounts || !result || polygonCount <= 0 ||
        (fillMode != AlternateFillMode && fillMode != WindingFillMode))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }

    std::size_t totalPoints = 0;
    LONG minimumY = (std::numeric_limits<LONG>::max)();
    LONG maximumY = (std::numeric_limits<LONG>::min)();
    for (int polygon = 0; polygon < polygonCount; ++polygon)
    {
        const int pointCount = polygonPointCounts[polygon];
        if (pointCount < 2 || static_cast<std::size_t>(pointCount) > MaximumRegionPoints - totalPoints)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        for (int index = 0; index < pointCount; ++index)
        {
            const POINT& point = points[totalPoints + static_cast<std::size_t>(index)];
            minimumY = (std::min)(minimumY, point.y);
            maximumY = (std::max)(maximumY, point.y);
        }
        totalPoints += static_cast<std::size_t>(pointCount);
    }

    result->rectangles.clear();
    const long long scanlineCount = static_cast<long long>(maximumY) - minimumY;
    if (scanlineCount <= 0)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return true;
    }
    if (scanlineCount > MaximumScanlines)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }

    std::vector<PolygonIntersection> intersections;
    intersections.reserve(totalPoints);
    for (long long row = minimumY; row < maximumY; ++row)
    {
        const double scanY = static_cast<double>(row) + 0.5;
        intersections.clear();
        std::size_t polygonStart = 0;
        for (int polygon = 0; polygon < polygonCount; ++polygon)
        {
            const int pointCount = polygonPointCounts[polygon];
            for (int index = 0; index < pointCount; ++index)
            {
                const POINT& first = points[polygonStart + static_cast<std::size_t>(index)];
                const POINT& second = points[polygonStart +
                    static_cast<std::size_t>((index + 1) % pointCount)];
                if (first.y == second.y) continue;
                const bool crosses =
                    (static_cast<double>(first.y) <= scanY && scanY < static_cast<double>(second.y)) ||
                    (static_cast<double>(second.y) <= scanY && scanY < static_cast<double>(first.y));
                if (!crosses) continue;
                const double x = static_cast<double>(first.x) +
                    (scanY - static_cast<double>(first.y)) *
                    (static_cast<double>(second.x) - first.x) /
                    (static_cast<double>(second.y) - first.y);
                intersections.push_back({ x, second.y > first.y ? 1 : -1 });
            }
            polygonStart += static_cast<std::size_t>(pointCount);
        }
        std::sort(intersections.begin(), intersections.end(),
            [](const PolygonIntersection& left, const PolygonIntersection& right)
            {
                if (left.x != right.x) return left.x < right.x;
                return left.windingDelta < right.windingDelta;
            });

        if (fillMode == AlternateFillMode)
        {
            for (std::size_t index = 0; index + 1 < intersections.size(); index += 2)
                AppendRegionSpan(result, PixelBoundaryToLong(intersections[index].x),
                    static_cast<LONG>(row), PixelBoundaryToLong(intersections[index + 1].x));
            continue;
        }

        int winding = 0;
        double previousX = 0.0;
        std::size_t index = 0;
        while (index < intersections.size())
        {
            const double x = intersections[index].x;
            if (winding != 0)
                AppendRegionSpan(result, PixelBoundaryToLong(previousX),
                    static_cast<LONG>(row), PixelBoundaryToLong(x));
            int delta = 0;
            while (index < intersections.size() && intersections[index].x == x)
                delta += intersections[index++].windingDelta;
            winding += delta;
            previousX = x;
        }
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return true;
}

MiniGdi::Region DeviceToLogicalRegion(
    const GuestDcCompatibilityState& state, const MiniGdi::Region& source)
{
    MiniGdi::Region result;
    for (const MiniGdi::Rect& rect : source.rectangles)
    {
        const POINT first = DeviceToLogicalPoint(state, rect.left, rect.top);
        const POINT second = DeviceToLogicalPoint(state, rect.right, rect.bottom);
        result = MiniGdi::UnionRegion(result, MiniGdi::RectRegion({
            (std::min)(first.x, second.x), (std::min)(first.y, second.y),
            (std::max)(first.x, second.x), (std::max)(first.y, second.y) }));
    }
    return result;
}

bool CopyRegionHandle(HRGN region, MiniGdi::Region* geometry)
{
    if (!region || !geometry) return false;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_regions.find(reinterpret_cast<ULONG_PTR>(region));
    if (found == g_regions.end()) return false;
    *geometry = found->second.geometry;
    return true;
}

bool AssignRegionHandle(HRGN region, const MiniGdi::Region& geometry)
{
    if (!region) return false;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_regions.find(reinterpret_cast<ULONG_PTR>(region));
    if (found == g_regions.end()) return false;
    found->second.geometry = geometry;
    return true;
}

bool DeleteRegionHandle(HRGN region)
{
    if (!region) return false;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    return g_regions.erase(reinterpret_cast<ULONG_PTR>(region)) != 0;
}

BOOL WINAPI BridgeSetWindowOrgEx(HDC dc, int x, int y, LPPOINT previous)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (previous) *previous = state.windowOrigin;
    state.windowOrigin = { x, y };
    return TRUE;
}

BOOL WINAPI BridgeOffsetWindowOrgEx(HDC dc, int x, int y, LPPOINT previous)
{
    const auto state = DcState(dc);
    return BridgeSetWindowOrgEx(dc,
        state.windowOrigin.x + x, state.windowOrigin.y + y, previous);
}

BOOL WINAPI BridgeGetWindowOrgEx(HDC dc, LPPOINT origin)
{
    if (!origin) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    *origin = DcState(dc).windowOrigin;
    return TRUE;
}

BOOL WINAPI BridgeSetViewportOrgEx(HDC dc, int x, int y, LPPOINT previous)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (previous) *previous = state.viewportOrigin;
    state.viewportOrigin = { x, y };
    return TRUE;
}

BOOL WINAPI BridgeOffsetViewportOrgEx(HDC dc, int x, int y, LPPOINT previous)
{
    const auto state = DcState(dc);
    return BridgeSetViewportOrgEx(dc,
        state.viewportOrigin.x + x, state.viewportOrigin.y + y, previous);
}

BOOL WINAPI BridgeGetViewportOrgEx(HDC dc, LPPOINT origin)
{
    if (!origin) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    *origin = DcState(dc).viewportOrigin;
    return TRUE;
}

BOOL WINAPI BridgeDPtoLP(HDC dc, LPPOINT points, int count)
{
    if (!points || count < 0) return FALSE;
    const auto state = DcState(dc);
    for (int index = 0; index < count; ++index)
    {
        points[index] = DeviceToLogicalPoint(state, points[index].x, points[index].y);
    }
    return TRUE;
}

BOOL WINAPI BridgeSetBrushOrgEx(HDC dc, int x, int y, LPPOINT previous)
{
    const auto manager = CurrentManagerOrFail();
    MiniGdi::DcHandle handle;
    if (!manager || !HasValidDc(manager, dc, &handle)) return FALSE;
    MiniGdi::Point old;
    if (!manager->Gdi().SetBrushOrigin(handle, {x, y}, &old)) return FALSE;
    if (previous) *previous = {old.x, old.y};
    return TRUE;
}

int WINAPI BridgeSetStretchBltMode(HDC dc, int mode)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const int previous = state.stretchMode;
    state.stretchMode = mode;
    return previous;
}

int WINAPI BridgeSetROP2(HDC dc, int mode)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const int previous = state.rop2; state.rop2 = mode; return previous;
}
int WINAPI BridgeGetROP2(HDC dc) { return DcState(dc).rop2; }

UINT WINAPI BridgeSetTextAlign(HDC dc, UINT alignment)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const UINT previous = state.textAlign; state.textAlign = alignment; return previous;
}

UINT WINAPI BridgeGetTextAlign(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return GDI_ERROR;
    return DcState(dc).textAlign;
}

BOOL WINAPI BridgeGetCurrentPositionEx(HDC dc, LPPOINT point)
{
    if (!point) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Point current{};
    if (!manager || !manager->Gdi().GetCurrentPosition(FromGuestDc(dc), &current))
        return FALSE;
    *point = DeviceToLogicalPoint(DcState(dc), current.x, current.y);
    return TRUE;
}

BOOL WINAPI BridgeGetBrushOrgEx(HDC dc, LPPOINT origin)
{
    if (!origin) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    MiniGdi::BrushPaint paint;
    if (!manager->Gdi().GetBrushPaint(FromGuestDc(dc), &paint)) return FALSE;
    *origin = {paint.origin.x, paint.origin.y};
    return TRUE;
}

bool CopyGuestGdiBytes(void* output, const void* input, size_t count)
{
    if (!output || !input) return false;
    __try { memmove(output, input, count); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct GuestBitmapObject
{
    LONG type, width, height, stride;
    WORD planes, bitsPerPixel;
    void* bits;
};
static_assert(sizeof(GuestBitmapObject) == 32, "BITMAP x64 ABI");

size_t BitmapWordStride(int width, unsigned bitsPerPixel)
{
    return ((static_cast<size_t>(width) * bitsPerPixel + 15) / 16) * 2;
}

struct GuestBitmapCoreHeader
{
    DWORD size;
    WORD width, height, planes, bitCount;
};
static_assert(sizeof(GuestBitmapCoreHeader) == 12, "BITMAPCOREHEADER ABI");

int WINAPI BridgeGdiGetBitmapBitsSize(const void* information)
{
    DWORD headerSize = 0;
    if (!CopyGuestGdiBytes(&headerSize, information, sizeof(headerSize))) return 0;
    std::uint64_t rowBits, rows;
    if (headerSize == sizeof(GuestBitmapCoreHeader))
    {
        GuestBitmapCoreHeader header{};
        if (!CopyGuestGdiBytes(&header, information, sizeof(header))) return 0;
        rowBits = static_cast<std::uint64_t>(header.width) * header.planes * header.bitCount;
        rows = header.height;
    }
    else
    {
        BITMAPINFOHEADER header{};
        if (headerSize < sizeof(header) || !CopyGuestGdiBytes(&header, information, sizeof(header))) return 0;
        if (header.biCompression != BI_RGB && header.biCompression != BI_BITFIELDS)
            return header.biSizeImage <= INT_MAX ? static_cast<int>(header.biSizeImage) : 0;
        if (header.biWidth <= 0) return 0;
        rowBits = static_cast<std::uint64_t>(header.biWidth) * header.biPlanes * header.biBitCount;
        rows = static_cast<std::uint64_t>(std::abs(static_cast<long long>(header.biHeight)));
    }
    const std::uint64_t stride = ((rowBits + 31) / 32) * 4;
    return rows && stride <= INT_MAX / rows ? static_cast<int>(stride * rows) : 0;
}

bool CanTransferBitmapBits(unsigned depth)
{
    return depth == 1 || depth == 16 || depth == 24 || depth == 32;
}

MiniGdi::Color ReadBitmapPixel(const BYTE* row, int x, UINT depth)
{
    if (depth == 1) return (row[x / 8] & (0x80u >> (x % 8))) ? MiniGdi::OpaqueWhite : MiniGdi::OpaqueBlack;
    if (depth == 16)
    {
        WORD color = 0;
        memcpy(&color, row + 2 * x, sizeof(color));
        const auto channel = [](unsigned value) { return static_cast<BYTE>((value & 31u) * 255u / 31u); };
        return MiniGdi::MakeColor(channel(color >> 10), channel(color >> 5), channel(color));
    }
    const auto* pixel = row + x * (depth / 8);
    return MiniGdi::MakeColor(pixel[2], pixel[1], pixel[0], depth == 32 ? pixel[3] : BYTE{255});
}

void EncodeBitmapRow(const MiniGdi::Surface& surface, int y, unsigned depth, std::vector<BYTE>& row)
{
    std::fill(row.begin(), row.end(), BYTE{});
    for (int x = 0; x < surface.Width(); ++x)
    {
        const auto color = *surface.PixelAt(x, y);
        const unsigned red = MiniGdi::Red(color), green = MiniGdi::Green(color), blue = MiniGdi::Blue(color);
        if (depth == 1)
        {
            if (MiniGdi::MonochromeBit(color))
                row[x / 8] |= static_cast<BYTE>(0x80u >> (x % 8));
        }
        else if (depth == 16)
        {
            const auto channel = [](unsigned value) { return (value * 31u + 127u) / 255u; };
            const auto packed = static_cast<WORD>((channel(red) << 10) | (channel(green) << 5) | channel(blue));
            memcpy(row.data() + 2 * x, &packed, sizeof(packed));
        }
        else
        {
            auto* pixel = row.data() + 3 * x;
            pixel[0] = static_cast<BYTE>(blue);
            pixel[1] = static_cast<BYTE>(green);
            pixel[2] = static_cast<BYTE>(red);
        }
    }
}

LONG WINAPI BridgeGetBitmapBits(HBITMAP bitmap, LONG requested, void* output)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    const auto object = FromGuestObject(bitmap);
    const auto& gdi = manager->Gdi();
    const auto* surface = gdi.GetBitmapSurface(object);
    MiniGdi::BitmapFormat format;
    if (!surface || !gdi.GetBitmapFormat(object, &format))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (surface->Indexed().Active())
    {
        const auto size = surface->Indexed().Pitch() * surface->Height();
        if (!output) return static_cast<LONG>(size);
        if (requested <= 0) return 0;
        const auto n = (std::min)(static_cast<size_t>(requested), size);
        if (!CopyGuestGdiBytes(output, surface->Indexed().Bits(), n))
        { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        return static_cast<LONG>(n);
    }
    const size_t stride = BitmapWordStride(surface->Width(), format.bitsPerPixel);
    const size_t total = stride * surface->Height();
    if (total > static_cast<size_t>(LONG_MAX) || (output && requested < 0))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (!output) return static_cast<LONG>(total);
    const size_t count = (std::min)(total, static_cast<size_t>(requested));
    if (!count) return 0;
    if (!CanTransferBitmapBits(format.bitsPerPixel))
    { BridgeSetLastError(ERROR_NOT_SUPPORTED); return 0; }

    if (format.bitsPerPixel == 32)
    {
        if (!CopyGuestGdiBytes(output, surface->Data(), count))
        { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        return static_cast<LONG>(count);
    }
    try
    {
        std::vector<BYTE> row(stride);
        for (size_t offset = 0; offset < count; offset += stride)
        {
            EncodeBitmapRow(*surface, static_cast<int>(offset / stride), format.bitsPerPixel, row);
            if (!CopyGuestGdiBytes(static_cast<BYTE*>(output) + offset, row.data(), (std::min)(stride, count - offset)))
            { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        }
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    return static_cast<LONG>(count);
}

LONG WINAPI BridgeSetBitmapBits(HBITMAP bitmap, DWORD requested, const void* input)
{
    if (!input || !requested) return 0;
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    const auto object = FromGuestObject(bitmap);
    auto& gdi = manager->Gdi();
    auto* surface = gdi.GetBitmapSurface(object);
    MiniGdi::BitmapFormat format;
    if (!surface || !gdi.GetBitmapFormat(object, &format) || gdi.IsStockObject(object))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return 0; }
    const unsigned depth = format.bitsPerPixel;
    if (format.dibHeight || !CanTransferBitmapBits(depth))
    { BridgeSetLastError(ERROR_NOT_SUPPORTED); return 0; }
    const size_t stride = BitmapWordStride(surface->Width(), depth);
    const size_t count = (std::min)(stride * surface->Height(), static_cast<size_t>(requested));
    if (count > static_cast<size_t>(LONG_MAX))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    try
    {
        // Capture before updating the surface, including when the caller supplies only part of a row.
        std::vector<BYTE> captured(count);
        if (!CopyGuestGdiBytes(captured.data(), input, count))
        { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        if (depth == 32)
        {
            memcpy(surface->Data(), captured.data(), count);
            return static_cast<LONG>(count);
        }
        std::vector<BYTE> lastRow;
        if (count % stride) lastRow.resize(stride);
        for (size_t offset = 0; offset < count; offset += stride)
        {
            const int y = static_cast<int>(offset / stride);
            const auto* row = captured.data() + offset;
            const size_t copied = (std::min)(stride, count - offset);
            if (copied != stride)
            {
                EncodeBitmapRow(*surface, y, depth, lastRow);
                memcpy(lastRow.data(), row, copied);
                row = lastRow.data();
            }
            const auto affected = (std::min)(static_cast<size_t>(surface->Width()), (copied * 8 + depth - 1) / depth);
            for (size_t x = 0; x < affected; ++x)
                *surface->PixelAt(static_cast<int>(x), y) = ReadBitmapPixel(row, static_cast<int>(x), depth);
        }
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    return static_cast<LONG>(count);
}

HBITMAP WINAPI BridgeCreateBitmap(int width, int height, UINT planes, UINT depth, const void* pixels)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    if (width < 0 || height < 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    if (!width || !height) { width = height = planes = depth = 1; pixels = nullptr; }
    if (planes != 1 || (depth != 1 && depth != 4 && depth != 8 && depth != 16 && depth != 24 && depth != 32) ||
        (pixels && !CanTransferBitmapBits(depth)))
    { BridgeSetLastError(ERROR_NOT_SUPPORTED); return nullptr; }
    constexpr std::uint64_t MaximumBitmapBytes = 256ull * 1024 * 1024;
    if (static_cast<std::uint64_t>(width) * height > MaximumBitmapBytes / sizeof(MiniGdi::Color))
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    MiniGdi::BitmapFormat format;
    format.bitsPerPixel = depth;
    auto& gdi = manager->Gdi();
    const auto bitmap = gdi.CreateBitmap(width, height, MiniGdi::Transparent, format);
    if (bitmap == MiniGdi::InvalidObject) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    if (pixels)
    {
        try
        {
            const auto stride = BitmapWordStride(width, depth);
            std::vector<BYTE> row(stride);
            auto* surface = gdi.GetBitmapSurface(bitmap);
            for (int y = 0; y < height; ++y)
            {
                if (!CopyGuestGdiBytes(row.data(), static_cast<const BYTE*>(pixels) + y * stride, stride))
                {
                    gdi.DeleteObject(bitmap);
                    BridgeSetLastError(ERROR_NOACCESS);
                    return nullptr;
                }
                for (int x = 0; x < width; ++x) *surface->PixelAt(x, y) = ReadBitmapPixel(row.data(), x, depth);
            }
        }
        catch (const std::bad_alloc&)
        {
            gdi.DeleteObject(bitmap);
            BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(bitmap));
}

HBITMAP WINAPI BridgeCreateBitmapIndirect(const GuestBitmapObject* input)
{
    GuestBitmapObject captured{};
    if (!CopyGuestGdiBytes(&captured, input, sizeof(captured)))
    { BridgeSetLastError(input ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER); return nullptr; }
    return BridgeCreateBitmap(captured.width, captured.height, captured.planes, captured.bitsPerPixel, captured.bits);
}

HBRUSH WINAPI BridgeCreatePatternBrush(HBITMAP bitmap)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    const auto object = FromGuestObject(bitmap);
    if (!manager->Gdi().GetBitmapSurface(object))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return nullptr; }
    const auto brush = manager->Gdi().CreatePatternBrush(object);
    if (brush == MiniGdi::InvalidObject) BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return reinterpret_cast<HBRUSH>(ToGuestObject(brush));
}

MiniGdi::Color ApplyRasterOperation(DWORD operation, MiniGdi::Color source,
    MiniGdi::Color destination, MiniGdi::Color pattern);

BOOL WINAPI BridgePatBlt(HDC dc, int x, int y, int width, int height, DWORD operation)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    const auto state = DcState(dc);
    const POINT first = LogicalToDevicePoint(state, x, y);
    const POINT second = LogicalToDevicePoint(state, x + width, y + height);
    const MiniGdi::Rect bounds{
        (std::min)(first.x, second.x), (std::min)(first.y, second.y),
        (std::max)(first.x, second.x), (std::max)(first.y, second.y) };
    MiniGdi::Surface* surface = manager->Gdi().GetSurface(FromGuestDc(dc));
    MiniGdi::BrushPaint paint;
    if (!surface || !manager->Gdi().GetBrushPaint(FromGuestDc(dc), &paint)) return FALSE;
    MiniGdi::Region clip; manager->Gdi().GetClipRegion(FromGuestDc(dc), &clip);
    const auto targetRegion = MiniGdi::IntersectRegion(clip, MiniGdi::RectRegion(bounds));
    for (const auto& rectangle : targetRegion.rectangles)
        for (int row = rectangle.top; row < rectangle.bottom; ++row)
            for (int column = rectangle.left; column < rectangle.right; ++column)
        {
            MiniGdi::Color* target = surface->PixelAt(column, row);
            if (target) *target = ApplyRasterOperation(operation, MiniGdi::Transparent,
                *target, paint.Sample(column, row));
        }
    return TRUE;
}

BOOL DrawGuestRegion(HDC dc, const MiniGdi::Region& geometry, HBRUSH brush, bool invert)
{
    const auto manager = CurrentManagerOrFail();
    MiniGdi::DcHandle handle;
    if (!manager || !HasValidDc(manager, dc, &handle)) return FALSE;
    auto& gdi = manager->Gdi();
    MiniGdi::BrushPaint paint;
    if (!gdi.GetBrushPaint(handle, &paint)) return FALSE;
    if (brush && !gdi.GetBrush(FromGuestObject(brush), &paint.brush))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    auto* surface = gdi.GetSurface(handle);
    if (!surface) return TRUE;

    const auto state = DcState(dc);
    MiniGdi::Region device;
    const bool axisAligned = state.graphicsMode != GM_ADVANCED ||
        (state.worldTransform.eM12 == 0.0f && state.worldTransform.eM21 == 0.0f);
    if (geometry.Empty()) return TRUE;
    if (axisAligned)
    {
        device.rectangles.reserve(geometry.rectangles.size());
        for (const auto& rectangle : geometry.rectangles)
        {
            const auto a = LogicalToDevicePoint(state, rectangle.left, rectangle.top);
            const auto b = LogicalToDevicePoint(state, rectangle.right, rectangle.bottom);
            const MiniGdi::Rect mapped = MiniGdi::NormalizeRect({a.x, a.y, b.x, b.y});
            if (!mapped.Empty()) device.rectangles.push_back(mapped);
        }
    }
    else
    {
        std::vector<POINT> points;
        std::vector<int> counts(geometry.rectangles.size(), 4);
        points.reserve(geometry.rectangles.size() * 4);
        for (const auto& rectangle : geometry.rectangles)
        {
            points.push_back(LogicalToDevicePoint(state, rectangle.left, rectangle.top));
            points.push_back(LogicalToDevicePoint(state, rectangle.right, rectangle.top));
            points.push_back(LogicalToDevicePoint(state, rectangle.right, rectangle.bottom));
            points.push_back(LogicalToDevicePoint(state, rectangle.left, rectangle.bottom));
        }
        if (!RasterizePolygonRegion(points.data(), counts.data(), static_cast<int>(counts.size()), WINDING, &device))
            return FALSE;
    }
    MiniGdi::Region clip;
    if (!gdi.GetClipRegion(handle, &clip)) return FALSE;
    const auto clipped = MiniGdi::IntersectRegion(device, clip);
    const unsigned mix = (static_cast<unsigned>(state.rop2) - 1u) & 0xfu;
    const DWORD operation = invert ? DSTINVERT : (((mix & 3u) * 5u + (mix >> 2) * 0x50u) << 16);
    for (const auto& rectangle : clipped.rectangles)
        for (int y = rectangle.top; y < rectangle.bottom; ++y)
            for (int x = rectangle.left; x < rectangle.right; ++x)
                if (auto* pixel = surface->PixelAt(x, y))
                    *pixel = ApplyRasterOperation(operation, MiniGdi::Transparent, *pixel, paint.Sample(x, y));
    return TRUE;
}

BOOL WINAPI BridgeFillRgn(HDC dc, HRGN region, HBRUSH brush)
{
    MiniGdi::Region geometry;
    if (!brush || !CopyRegionHandle(region, &geometry))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    return DrawGuestRegion(dc, geometry, brush, false);
}

BOOL WINAPI BridgePaintRgn(HDC dc, HRGN region)
{
    MiniGdi::Region geometry;
    if (!CopyRegionHandle(region, &geometry))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    return DrawGuestRegion(dc, geometry, nullptr, false);
}

BOOL WINAPI BridgeInvertRgn(HDC dc, HRGN region)
{
    MiniGdi::Region geometry;
    if (!CopyRegionHandle(region, &geometry))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    return DrawGuestRegion(dc, geometry, nullptr, true);
}

BOOL WINAPI BridgeFrameRgn(HDC dc, HRGN region, HBRUSH brush, int width, int height)
{
    MiniGdi::Region geometry;
    if (!brush || !CopyRegionHandle(region, &geometry) || geometry.Empty())
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const long long dx = std::abs(static_cast<long long>(width));
    const long long dy = std::abs(static_cast<long long>(height));
    constexpr long long CoordinateLimit = (1ll << 26) - 1;
    if (dx > CoordinateLimit || dy > CoordinateLimit)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    MiniGdi::Region interior = geometry;
    for (const long long x : {-dx, dx})
        for (const long long y : {-dy, dy})
        {
            MiniGdi::Region offset = geometry;
            for (auto& rectangle : offset.rectangles)
                rectangle = {SaturateToLong(rectangle.left + x), SaturateToLong(rectangle.top + y),
                    SaturateToLong(rectangle.right + x), SaturateToLong(rectangle.bottom + y)};
            interior = MiniGdi::IntersectRegion(interior, offset);
        }
    return DrawGuestRegion(dc, MiniGdi::SubtractRegion(geometry, interior), brush, false);
}

HRGN WINAPI BridgeCreateRectRgn(int left, int top, int right, int bottom)
{
    return StoreRegion({ left, top, right, bottom });
}
HRGN WINAPI BridgeCreateRectRgnIndirect(const RECT* rect) { return rect ? StoreRegion(*rect) : nullptr; }

HRGN WINAPI BridgeCreateEllipticRgn(int left, int top, int right, int bottom)
{
    if (left > right) (std::swap)(left, right);
    if (top > bottom) (std::swap)(top, bottom);
    MiniGdi::Region geometry;
    if (left >= right || top >= bottom) return StoreRegion(geometry);
    const double radiusX = (static_cast<double>(right) - static_cast<double>(left)) / 2.0;
    const double radiusY = (static_cast<double>(bottom) - static_cast<double>(top)) / 2.0;
    const double centerX = static_cast<double>(left) + radiusX;
    const double centerY = static_cast<double>(top) + radiusY;
    for (int y = top; y < bottom; ++y)
    {
        const double normalizedY = (static_cast<double>(y) + 0.5 - centerY) / radiusY;
        const double squared = 1.0 - normalizedY * normalizedY;
        if (squared <= 0.0) continue;
        const double span = radiusX * std::sqrt(squared);
        const int runLeft = static_cast<int>(std::ceil(centerX - span - 0.5));
        const int runRight = static_cast<int>(std::floor(centerX + span - 0.5)) + 1;
        if (runLeft >= runRight) continue;
        if (!geometry.rectangles.empty())
        {
            MiniGdi::Rect& previous = geometry.rectangles.back();
            if (previous.left == runLeft && previous.right == runRight && previous.bottom == y)
            {
                previous.bottom = y + 1;
                continue;
            }
        }
        geometry.rectangles.push_back({ runLeft, y, runRight, y + 1 });
    }
    return StoreRegion(geometry);
}

HRGN WINAPI BridgeCreateEllipticRgnIndirect(const RECT* rect)
{
    if (!rect)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    return BridgeCreateEllipticRgn(rect->left, rect->top, rect->right, rect->bottom);
}

HRGN WINAPI BridgeCreateRoundRectRgn(
    int left, int top, int right, int bottom, int ellipseWidth, int ellipseHeight)
{
    if (left > right) (std::swap)(left, right);
    if (top > bottom) (std::swap)(top, bottom);
    MiniGdi::Region geometry;
    if (left >= right || top >= bottom) return StoreRegion(geometry);
    const long long rectangleWidth = static_cast<long long>(right) - left;
    const long long rectangleHeight = static_cast<long long>(bottom) - top;
    ellipseWidth = static_cast<int>((std::min)(
        static_cast<long long>((std::max)(0, ellipseWidth)),
        (std::min)(rectangleWidth,
            static_cast<long long>((std::numeric_limits<int>::max)()))));
    ellipseHeight = static_cast<int>((std::min)(
        static_cast<long long>((std::max)(0, ellipseHeight)),
        (std::min)(rectangleHeight,
            static_cast<long long>((std::numeric_limits<int>::max)()))));
    if (ellipseWidth == 0 || ellipseHeight == 0)
        return StoreRegion({ left, top, right, bottom });

    const double radiusX = static_cast<double>(ellipseWidth) / 2.0;
    const double radiusY = static_cast<double>(ellipseHeight) / 2.0;
    const double topCenter = static_cast<double>(top) + radiusY;
    const double bottomCenter = static_cast<double>(bottom) - radiusY;
    for (int y = top; y < bottom; ++y)
    {
        const double centerY = static_cast<double>(y) + 0.5;
        double inset = 0.0;
        if (centerY < topCenter || centerY > bottomCenter)
        {
            const double cornerCenter = centerY < topCenter ? topCenter : bottomCenter;
            const double normalizedY = (centerY - cornerCenter) / radiusY;
            const double squared = (std::max)(0.0, 1.0 - normalizedY * normalizedY);
            inset = radiusX - radiusX * std::sqrt(squared);
        }
        AppendRegionSpan(&geometry,
            PixelBoundaryToLong(static_cast<double>(left) + inset), y,
            PixelBoundaryToLong(static_cast<double>(right) - inset));
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return StoreRegion(geometry);
}

HRGN WINAPI BridgeCreatePolygonRgn(const POINT* points, int pointCount, int fillMode)
{
    MiniGdi::Region geometry;
    if (!RasterizePolygonRegion(points, &pointCount, 1, fillMode, &geometry))
        return nullptr;
    return StoreRegion(geometry);
}

HRGN WINAPI BridgeCreatePolyPolygonRgn(
    const POINT* points, const int* polygonPointCounts, int polygonCount, int fillMode)
{
    MiniGdi::Region geometry;
    if (!RasterizePolygonRegion(
        points, polygonPointCounts, polygonCount, fillMode, &geometry))
        return nullptr;
    return StoreRegion(geometry);
}

HRGN WINAPI BridgeExtCreateRegion(
    const XFORM* transform, DWORD byteCount, const void* regionData)
{
    constexpr DWORD RectangleRegionData = 1;
    if (!regionData || byteCount < sizeof(GuestRegionDataHeader))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto* header = static_cast<const GuestRegionDataHeader*>(regionData);
    const std::size_t headerSize = header->dwSize;
    if (headerSize < sizeof(GuestRegionDataHeader) || headerSize > byteCount ||
        header->iType != RectangleRegionData ||
        header->nCount > header->nRgnSize / sizeof(RECT) ||
        static_cast<std::size_t>(header->nRgnSize) > byteCount - headerSize)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto* rectangles = reinterpret_cast<const RECT*>(
        static_cast<const BYTE*>(regionData) + headerSize);
    MiniGdi::Region geometry;
    if (!transform)
    {
        for (DWORD index = 0; index < header->nCount; ++index)
        {
            const RECT& rect = rectangles[index];
            geometry = MiniGdi::UnionRegion(geometry, MiniGdi::RectRegion(
                { rect.left, rect.top, rect.right, rect.bottom }));
        }
        BridgeSetLastError(ERROR_SUCCESS);
        return StoreRegion(geometry);
    }

    if (!std::isfinite(transform->eM11) || !std::isfinite(transform->eM12) ||
        !std::isfinite(transform->eM21) || !std::isfinite(transform->eM22) ||
        !std::isfinite(transform->eDx) || !std::isfinite(transform->eDy))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    constexpr DWORD MaximumTransformedRectangles = (1u << 20) / 4;
    if (header->nCount > MaximumTransformedRectangles)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    std::vector<POINT> points;
    std::vector<int> pointCounts;
    points.reserve(static_cast<std::size_t>(header->nCount) * 4);
    pointCounts.reserve(header->nCount);
    const auto appendPoint = [&points, transform](LONG x, LONG y)
    {
        const double transformedX = static_cast<double>(x) * transform->eM11 +
            static_cast<double>(y) * transform->eM21 + transform->eDx;
        const double transformedY = static_cast<double>(x) * transform->eM12 +
            static_cast<double>(y) * transform->eM22 + transform->eDy;
        points.push_back({ RoundedCoordinateToLong(transformedX),
            RoundedCoordinateToLong(transformedY) });
    };
    for (DWORD index = 0; index < header->nCount; ++index)
    {
        const RECT& rect = rectangles[index];
        appendPoint(rect.left, rect.top);
        appendPoint(rect.right, rect.top);
        appendPoint(rect.right, rect.bottom);
        appendPoint(rect.left, rect.bottom);
        pointCounts.push_back(4);
    }
    if (pointCounts.empty()) return StoreRegion(geometry);
    constexpr int WindingFillMode = 2;
    if (!RasterizePolygonRegion(points.data(), pointCounts.data(),
        static_cast<int>(pointCounts.size()), WindingFillMode, &geometry))
        return nullptr;
    return StoreRegion(geometry);
}

DWORD WINAPI BridgeGetRegionData(HRGN region, DWORD byteCount, void* regionData)
{
    constexpr DWORD RectangleRegionData = 1;
    MiniGdi::Region geometry;
    if (!CopyRegionHandle(region, &geometry))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    if (geometry.rectangles.size() >
        ((std::numeric_limits<DWORD>::max)() - sizeof(GuestRegionDataHeader)) / sizeof(RECT))
    {
        BridgeSetLastError(ERROR_ARITHMETIC_OVERFLOW);
        return 0;
    }
    const DWORD rectangleBytes = static_cast<DWORD>(geometry.rectangles.size() * sizeof(RECT));
    const DWORD required = static_cast<DWORD>(sizeof(GuestRegionDataHeader)) + rectangleBytes;
    if (!regionData || byteCount == 0)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return required;
    }
    if (byteCount < required)
    {
        BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    auto* header = static_cast<GuestRegionDataHeader*>(regionData);
    const MiniGdi::Rect bounds = geometry.Bounds();
    header->dwSize = sizeof(GuestRegionDataHeader);
    header->iType = RectangleRegionData;
    header->nCount = static_cast<DWORD>(geometry.rectangles.size());
    header->nRgnSize = rectangleBytes;
    header->rcBound = { bounds.left, bounds.top, bounds.right, bounds.bottom };
    auto* rectangles = reinterpret_cast<RECT*>(
        static_cast<BYTE*>(regionData) + sizeof(GuestRegionDataHeader));
    for (std::size_t index = 0; index < geometry.rectangles.size(); ++index)
    {
        const MiniGdi::Rect& rect = geometry.rectangles[index];
        rectangles[index] = { rect.left, rect.top, rect.right, rect.bottom };
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return required;
}

BOOL WINAPI BridgeSetRectRgn(HRGN region, int left, int top, int right, int bottom)
{
    return AssignRegionHandle(region, MiniGdi::RectRegion({ left, top, right, bottom }))
        ? TRUE : FALSE;
}

int WINAPI BridgeOffsetRgn(HRGN region, int x, int y)
{
    MiniGdi::Region geometry;
    if (!CopyRegionHandle(region, &geometry)) return ERROR;
    for (MiniGdi::Rect& rect : geometry.rectangles)
    {
        rect.left = SaturateToLong(static_cast<long long>(rect.left) + x);
        rect.right = SaturateToLong(static_cast<long long>(rect.right) + x);
        rect.top = SaturateToLong(static_cast<long long>(rect.top) + y);
        rect.bottom = SaturateToLong(static_cast<long long>(rect.bottom) + y);
    }
    if (!AssignRegionHandle(region, geometry)) return ERROR;
    return RegionComplexity(geometry);
}

int WINAPI BridgeGetRgnBox(HRGN region, LPRECT bounds)
{
    if (!bounds) return ERROR;
    MiniGdi::Region geometry;
    if (!CopyRegionHandle(region, &geometry)) return ERROR;
    const MiniGdi::Rect value = geometry.Bounds();
    *bounds = { value.left, value.top, value.right, value.bottom };
    return RegionComplexity(geometry);
}

BOOL WINAPI BridgePtInRegion(HRGN region, int x, int y)
{
    MiniGdi::Region geometry;
    return CopyRegionHandle(region, &geometry) && geometry.Contains({ x, y });
}

BOOL WINAPI BridgeRectInRegion(HRGN region, const RECT* rect)
{
    if (!rect) return FALSE;
    MiniGdi::Region geometry;
    if (!CopyRegionHandle(region, &geometry)) return FALSE;
    return !MiniGdi::IntersectRegion(geometry, MiniGdi::RectRegion(
        { rect->left, rect->top, rect->right, rect->bottom })).Empty();
}

BOOL WINAPI BridgeEqualRgn(HRGN first, HRGN second)
{
    MiniGdi::Region a;
    MiniGdi::Region b;
    if (!CopyRegionHandle(first, &a) || !CopyRegionHandle(second, &b) ||
        a.rectangles.size() != b.rectangles.size()) return FALSE;
    for (std::size_t index = 0; index < a.rectangles.size(); ++index)
    {
        const MiniGdi::Rect& left = a.rectangles[index];
        const MiniGdi::Rect& right = b.rectangles[index];
        if (left.left != right.left || left.top != right.top ||
            left.right != right.right || left.bottom != right.bottom) return FALSE;
    }
    return TRUE;
}

int EffectiveClipComplexity(MiniGdi::GdiContext& gdi, MiniGdi::DcHandle dc)
{
    MiniGdi::Region clip;
    return gdi.GetClipRegion(dc, &clip) ? RegionComplexity(clip) : ERROR;
}

int WINAPI BridgeExtSelectClipRgn(HDC dc, HRGN region, int mode)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return ERROR;
    auto& gdi = manager->Gdi();
    const auto handle = FromGuestDc(dc);
    if (!region)
        return mode == RGN_COPY && gdi.ResetClip(handle) ? EffectiveClipComplexity(gdi, handle) : ERROR;
    MiniGdi::Region source;
    if (!CopyRegionHandle(region, &source)) return ERROR;
    MiniGdi::GdiContext::ClipSelection application;
    if (!gdi.GetApplicationClip(handle, &application)) return ERROR;
    MiniGdi::Region visible;
    if (!application.selected && mode != RGN_COPY && mode != RGN_AND &&
        !gdi.GetClipRegion(handle, &visible)) return ERROR;
    const MiniGdi::Region& current = application.selected ? application.region : visible;
    MiniGdi::Region result;
    switch (mode)
    {
    case RGN_COPY: result = std::move(source); break;
    case RGN_AND: result = application.selected ? MiniGdi::IntersectRegion(current, source) : std::move(source); break;
    case RGN_OR: result = MiniGdi::UnionRegion(current, source); break;
    case RGN_XOR: result = MiniGdi::XorRegion(current, source); break;
    case RGN_DIFF: result = MiniGdi::SubtractRegion(current, source); break;
    default: return ERROR;
    }
    return gdi.SetClipRegion(handle, result) ? EffectiveClipComplexity(gdi, handle) : ERROR;
}

int WINAPI BridgeSelectClipRgn(HDC dc, HRGN region)
{
    return BridgeExtSelectClipRgn(dc, region, RGN_COPY);
}

int WINAPI BridgeGetClipBox(HDC dc, LPRECT bounds)
{
    if (!bounds) return ERROR;
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Region clip;
    if (!manager || !manager->Gdi().GetClipRegion(FromGuestDc(dc), &clip)) return ERROR;
    const MiniGdi::Region logical = DeviceToLogicalRegion(DcState(dc), clip);
    const MiniGdi::Rect value = logical.Bounds();
    *bounds = { value.left, value.top, value.right, value.bottom };
    return RegionComplexity(clip);
}

BOOL WINAPI BridgeGetDCOrgEx(HDC dc, LPPOINT origin)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->GetGuestDcOrigin(dc, origin, &error);
    if (!result) BridgeSetLastError(error);
    return result;
}

int WINAPI BridgeIntersectClipRect(HDC dc, int left, int top, int right, int bottom)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return ERROR;
    const auto handle = FromGuestDc(dc);
    auto& gdi = manager->Gdi();
    MiniGdi::GdiContext::ClipSelection application;
    if (!gdi.GetApplicationClip(handle, &application)) return ERROR;
    const auto state = DcState(dc);
    const POINT first = LogicalToDevicePoint(state, left, top);
    const POINT second = LogicalToDevicePoint(state, right, bottom);
    const MiniGdi::Rect mapped{
        (std::min)(first.x, second.x), (std::min)(first.y, second.y),
        (std::max)(first.x, second.x), (std::max)(first.y, second.y) };
    const auto requested = MiniGdi::RectRegion(mapped);
    const auto result = application.selected ? MiniGdi::IntersectRegion(application.region, requested) : requested;
    return gdi.SetClipRegion(handle, result) ? EffectiveClipComplexity(gdi, handle) : ERROR;
}

int WINAPI BridgeExcludeClipRect(HDC dc, int left, int top, int right, int bottom)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return ERROR;
    const auto handle = FromGuestDc(dc);
    auto& gdi = manager->Gdi();
    MiniGdi::GdiContext::ClipSelection application;
    if (!gdi.GetApplicationClip(handle, &application)) return ERROR;
    MiniGdi::Region visible;
    if (!application.selected && !gdi.GetClipRegion(handle, &visible)) return ERROR;
    const auto state = DcState(dc);
    const POINT first = LogicalToDevicePoint(state, left, top);
    const POINT second = LogicalToDevicePoint(state, right, bottom);
    left = (std::min)(first.x, second.x);
    top = (std::min)(first.y, second.y);
    right = (std::max)(first.x, second.x);
    bottom = (std::max)(first.y, second.y);
    const MiniGdi::Region result = MiniGdi::SubtractRegion(application.selected ? application.region : visible,
        MiniGdi::RectRegion({ left, top, right, bottom }));
    return gdi.SetClipRegion(handle, result) ? EffectiveClipComplexity(gdi, handle) : ERROR;
}

int WINAPI BridgeGetClipRgn(HDC dc, HRGN region)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !region) return -1;
    MiniGdi::GdiContext::ClipSelection clip;
    if (!manager->Gdi().GetApplicationClip(FromGuestDc(dc), &clip)) return -1;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto target = g_regions.find(reinterpret_cast<ULONG_PTR>(region));
    if (target == g_regions.end()) return -1;
    if (!clip.selected) return 0;
    target->second.geometry = std::move(clip.region);
    return 1;
}

int WINAPI BridgeCombineRgn(HRGN destination, HRGN first, HRGN second, int mode)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto a = g_regions.find(reinterpret_cast<ULONG_PTR>(first));
    const auto b = g_regions.find(reinterpret_cast<ULONG_PTR>(second));
    const auto target = g_regions.find(reinterpret_cast<ULONG_PTR>(destination));
    if (target == g_regions.end() || a == g_regions.end() ||
        (mode != RGN_COPY && b == g_regions.end())) return ERROR;
    MiniGdi::Region result;
    switch (mode)
    {
    case RGN_COPY: result = a->second.geometry; break;
    case RGN_AND: result = MiniGdi::IntersectRegion(a->second.geometry, b->second.geometry); break;
    case RGN_OR: result = MiniGdi::UnionRegion(a->second.geometry, b->second.geometry); break;
    case RGN_XOR: result = MiniGdi::XorRegion(a->second.geometry, b->second.geometry); break;
    case RGN_DIFF: result = MiniGdi::SubtractRegion(a->second.geometry, b->second.geometry); break;
    default: return ERROR;
    }
    target->second.geometry = result;
    return RegionComplexity(result);
}

int WINAPI BridgeSaveDC(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return 0;
    if (!manager->Gdi().HasDc(FromGuestDc(dc))) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& saves = g_savedDcStates[reinterpret_cast<ULONG_PTR>(dc)];
    const int saved = manager->Gdi().SaveDc(FromGuestDc(dc));
    if (!saved) return 0;
    try { saves.push_back({ g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)] }); }
    catch (const std::bad_alloc&) { manager->Gdi().RestoreDc(FromGuestDc(dc), saved); return 0; }
    return static_cast<int>(saves.size());
}

BOOL WINAPI BridgeRestoreDC(HDC dc, int saved)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    GuestSavedDcState state{};
    {
        std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
        auto& saves = g_savedDcStates[reinterpret_cast<ULONG_PTR>(dc)];
        if (saves.empty() || saved == 0) return FALSE;
        const long long target = saved < 0 ? static_cast<long long>(saves.size()) + saved : static_cast<long long>(saved) - 1;
        if (target < 0 || static_cast<size_t>(target) >= saves.size()) return FALSE;
        const size_t index = static_cast<size_t>(target);
        if (!manager->Gdi().RestoreDc(FromGuestDc(dc), saved)) return FALSE;
        state = std::move(saves[index]); saves.resize(index);
        g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)] = std::move(state.state);
    }
    return TRUE;
}

BOOL WINAPI BridgeRectVisible(HDC dc, const RECT* rect)
{
    if (!rect) return FALSE;
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Region clip;
    if (!manager || !manager->Gdi().GetClipRegion(FromGuestDc(dc), &clip)) return FALSE;
    const auto state = DcState(dc);
    const POINT first = LogicalToDevicePoint(state, rect->left, rect->top);
    const POINT second = LogicalToDevicePoint(state, rect->right, rect->bottom);
    return !MiniGdi::IntersectRegion(clip, MiniGdi::RectRegion(
        { (std::min)(first.x, second.x), (std::min)(first.y, second.y),
          (std::max)(first.x, second.x), (std::max)(first.y, second.y) })).Empty();
}

BOOL WINAPI BridgePolyline(HDC dc, const POINT* points, int count)
{
    if (!points || count < 2) return FALSE;
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    auto& gdi = manager->Gdi();
    const auto handle = FromGuestDc(dc);
    MiniGdi::Point previous{};
    if (!gdi.GetCurrentPosition(handle, &previous)) return FALSE;
    BOOL result = BridgeMoveToEx(dc, points[0].x, points[0].y, nullptr);
    for (int index = 1; result && index < count; ++index)
        result = BridgeLineTo(dc, points[index].x, points[index].y);
    gdi.MoveTo(handle, previous);
    return result;
}

BOOL WINAPI BridgeBeginPath(HDC dc);
BOOL WINAPI BridgeEndPath(HDC dc);
BOOL WINAPI BridgeAbortPath(HDC dc);
BOOL WINAPI BridgeCloseFigure(HDC dc);
BOOL WINAPI BridgeStrokeAndFillPath(HDC dc);

BOOL WINAPI BridgePolygon(HDC dc, const POINT* points, int count)
{
    if (!points || count < 2) return FALSE;
    const bool existingPath = DcState(dc).pathOpen;
    if (!existingPath && !BridgeBeginPath(dc)) return FALSE;
    if (!BridgePolyline(dc, points, count) || !BridgeCloseFigure(dc)) return FALSE;
    if (existingPath) return TRUE;
    return BridgeEndPath(dc) && BridgeStrokeAndFillPath(dc);
}

BOOL WINAPI BridgePolyPolygon(HDC dc, const POINT* points, const INT* counts, int polygonCount)
{
    if (!points || !counts || polygonCount <= 0) return FALSE;
    const bool existingPath = DcState(dc).pathOpen;
    if (!existingPath && !BridgeBeginPath(dc)) return FALSE;
    size_t offset = 0;
    for (int polygon = 0; polygon < polygonCount; ++polygon)
    {
        if (counts[polygon] < 2 || !BridgePolyline(dc, points + offset, counts[polygon]) || !BridgeCloseFigure(dc))
        { if (!existingPath) BridgeAbortPath(dc); return FALSE; }
        offset += static_cast<size_t>(counts[polygon]);
    }
    return existingPath || (BridgeEndPath(dc) && BridgeStrokeAndFillPath(dc));
}

BOOL WINAPI BridgePolyPolyline(HDC dc, const POINT* points, const DWORD* counts, DWORD lineCount)
{
    if (!points || !counts) return FALSE; size_t offset = 0;
    for (DWORD line = 0; line < lineCount; ++line)
    {
        if (counts[line] < 2 || !BridgePolyline(dc, points + offset, static_cast<int>(counts[line]))) return FALSE;
        offset += counts[line];
    }
    return TRUE;
}

BOOL DrawBezierSegments(HDC dc, POINT start, const POINT* points, DWORD count)
{
    if (!points || count == 0 || count % 3 != 0) return FALSE;
    POINT p0 = start;
    for (DWORD segment = 0; segment < count; segment += 3)
    {
        const POINT p1 = points[segment], p2 = points[segment + 1], p3 = points[segment + 2];
        constexpr int Steps = 32;
        for (int step = 1; step <= Steps; ++step)
        {
            const double t = static_cast<double>(step) / Steps, u = 1.0 - t;
            const int x = static_cast<int>(std::llround(u*u*u*p0.x + 3*u*u*t*p1.x + 3*u*t*t*p2.x + t*t*t*p3.x));
            const int y = static_cast<int>(std::llround(u*u*u*p0.y + 3*u*u*t*p1.y + 3*u*t*t*p2.y + t*t*t*p3.y));
            if (!BridgeLineTo(dc, x, y)) return FALSE;
        }
        p0 = p3;
    }
    return TRUE;
}

BOOL WINAPI BridgePolyBezier(HDC dc, const POINT* points, DWORD count)
{
    if (!points || count < 4 || (count - 1) % 3 != 0) return FALSE;
    return BridgeMoveToEx(dc, points[0].x, points[0].y, nullptr) &&
        DrawBezierSegments(dc, points[0], points + 1, count - 1);
}

BOOL WINAPI BridgePolyBezierTo(HDC dc, const POINT* points, DWORD count)
{
    POINT current{}; if (!BridgeGetCurrentPositionEx(dc, &current)) return FALSE;
    return DrawBezierSegments(dc, current, points, count);
}

int WINAPI BridgeGetArcDirection(HDC dc)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !HasValidDc(manager, dc, nullptr)) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    return g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)].arcDirection;
}

int WINAPI BridgeGetPolyFillMode(HDC dc)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !HasValidDc(manager, dc, nullptr)) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    return g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)].polygonFillMode;
}

int WINAPI BridgeSetPolyFillMode(HDC dc, int mode)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !HasValidDc(manager, dc, nullptr)) return 0;
    if (mode != ALTERNATE && mode != WINDING)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const int previous = state.polygonFillMode;
    state.polygonFillMode = mode;
    return previous;
}

int WINAPI BridgeSetArcDirection(HDC dc, int direction)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !HasValidDc(manager, dc, nullptr)) return 0;
    if (direction != AD_CLOCKWISE && direction != AD_COUNTERCLOCKWISE)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const int previous = state.arcDirection;
    state.arcDirection = direction;
    return previous;
}

constexpr double ArcPi = 3.14159265358979323846;

void AppendEllipseArc(std::vector<POINT>& result, double cx, double cy, double rx, double ry,
    double first, double sweep)
{
    // Keep the chord close to the ellipse, with an upper bound on work for very large bounds.
    const double density = (std::max)(4.0, std::sqrt((std::max)(rx, ry)));
    const int steps = static_cast<int>((std::max)(1.0, (std::min)(16384.0, std::ceil(std::abs(sweep) * density))));
    const auto coordinate = [](double value)
    {
        return static_cast<LONG>(std::llround((std::max)(static_cast<double>(LONG_MIN),
            (std::min)(static_cast<double>(LONG_MAX), value))));
    };
    result.reserve(result.size() + steps + 1);
    for (int index = 0; index <= steps; ++index)
    {
        const double angle = first + sweep * index / steps;
        result.push_back({coordinate(cx + std::cos(angle) * rx), coordinate(cy + std::sin(angle) * ry)});
    }
}

std::vector<POINT> ArcPoints(HDC dc, int left, int top, int right, int bottom,
    int startX, int startY, int endX, int endY)
{
    std::vector<POINT> result;
    const double cx = (static_cast<double>(left) + right) / 2.0;
    const double cy = (static_cast<double>(top) + bottom) / 2.0;
    const double rx = std::abs(static_cast<double>(right) - left) / 2.0;
    const double ry = std::abs(static_cast<double>(bottom) - top) / 2.0;
    const int direction = BridgeGetArcDirection(dc);
    if (!direction || rx <= 0 || ry <= 0) return result;
    const double first = std::atan2((startY - cy) / ry, (startX - cx) / rx);
    const double last = std::atan2((endY - cy) / ry, (endX - cx) / rx);
    double sweep = std::fmod(last - first, 2.0 * ArcPi);
    if (direction == AD_CLOCKWISE && sweep <= 0) sweep += 2.0 * ArcPi;
    if (direction == AD_COUNTERCLOCKWISE && sweep >= 0) sweep -= 2.0 * ArcPi;
    AppendEllipseArc(result, cx, cy, rx, ry, first, sweep);
    return result;
}

BOOL WINAPI BridgeArc(HDC dc, int left, int top, int right, int bottom,
    int startX, int startY, int endX, int endY)
{
    const auto points = ArcPoints(dc, left, top, right, bottom, startX, startY, endX, endY);
    return points.size() >= 2 ? BridgePolyline(dc, points.data(), static_cast<int>(points.size())) : FALSE;
}

BOOL WINAPI BridgeArcTo(HDC dc, int left, int top, int right, int bottom,
    int startX, int startY, int endX, int endY)
{
    const auto points = ArcPoints(dc, left, top, right, bottom, startX, startY, endX, endY);
    if (points.empty()) return FALSE;
    for (const auto& point : points)
        if (!BridgeLineTo(dc, point.x, point.y)) return FALSE;
    return TRUE;
}

BOOL WINAPI BridgeAngleArc(HDC dc, int x, int y, DWORD radius, FLOAT start, FLOAT sweep)
{
    if (!radius || radius > static_cast<DWORD>(INT_MAX) || !std::isfinite(start) || !std::isfinite(sweep))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<POINT> points;
    const double revolution = std::fmod(static_cast<double>(sweep), 360.0);
    const double drawnSweep = std::abs(sweep) >= 360.0 ? std::copysign(360.0, sweep) + revolution : revolution;
    AppendEllipseArc(points, x, y, radius, radius, -std::fmod(start, 360.0) * ArcPi / 180.0,
        -drawnSweep * ArcPi / 180.0);
    for (const auto& point : points)
        if (!BridgeLineTo(dc, point.x, point.y)) return FALSE;
    return TRUE;
}

BOOL WINAPI BridgePie(HDC dc, int left, int top, int right, int bottom,
    int startX, int startY, int endX, int endY)
{
    auto points = ArcPoints(dc, left, top, right, bottom, startX, startY, endX, endY);
    points.push_back({static_cast<LONG>((static_cast<long long>(left) + right) / 2),
        static_cast<LONG>((static_cast<long long>(top) + bottom) / 2)});
    return points.size() >= 4 ? BridgePolygon(dc, points.data(), static_cast<int>(points.size())) : FALSE;
}

BOOL WINAPI BridgeChord(HDC dc, int left, int top, int right, int bottom,
    int startX, int startY, int endX, int endY)
{
    const auto points = ArcPoints(dc, left, top, right, bottom, startX, startY, endX, endY);
    return points.size() >= 3 ? BridgePolygon(dc, points.data(), static_cast<int>(points.size())) : FALSE;
}

BOOL WINAPI BridgeBeginPath(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    state.pathPoints.clear(); state.pathTypes.clear(); state.pathOpen = true; state.pathReady = false;
    return TRUE;
}

BOOL WINAPI BridgeEndPath(HDC dc)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (!state.pathOpen) return FALSE;
    state.pathOpen = false; state.pathReady = true; return TRUE;
}

BOOL WINAPI BridgeAbortPath(HDC dc)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    state.pathPoints.clear(); state.pathTypes.clear(); state.pathOpen = false; state.pathReady = false;
    return TRUE;
}

BOOL WINAPI BridgeCloseFigure(HDC dc)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (!state.pathOpen || state.pathTypes.empty()) return FALSE;
    state.pathTypes.back() |= PT_CLOSEFIGURE; return TRUE;
}

bool RasterizePathRegion(const GuestDcCompatibilityState& state, MiniGdi::Region* region)
{
    std::vector<POINT> points;
    std::vector<int> counts;
    size_t begin = 0;
    while (begin < state.pathPoints.size())
    {
        size_t end = begin + 1;
        while (end < state.pathPoints.size() && (state.pathTypes[end] & ~PT_CLOSEFIGURE) != PT_MOVETO) ++end;
        if (end - begin >= 3)
        {
            points.insert(points.end(), state.pathPoints.begin() + begin, state.pathPoints.begin() + end);
            counts.push_back(static_cast<int>(end - begin));
        }
        begin = end;
    }
    if (counts.empty()) return true;
    return RasterizePolygonRegion(points.data(), counts.data(), static_cast<int>(counts.size()),
        state.polygonFillMode, region);
}

HRGN WINAPI BridgePathToRegion(HDC dc)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !HasValidDc(manager, dc, nullptr)) return nullptr;
    const auto state = DcState(dc);
    if (!state.pathReady || state.pathPoints.empty())
    {
        BridgeSetLastError(ERROR_CAN_NOT_COMPLETE);
        return nullptr;
    }
    MiniGdi::Region geometry;
    if (!RasterizePathRegion(state, &geometry)) return nullptr;
    const auto region = StoreRegion(geometry);
    if (region) BridgeAbortPath(dc);
    return region;
}

BOOL PaintCurrentPath(HDC dc, bool fill, bool stroke)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    GuestDcCompatibilityState state = DcState(dc);
    if (!state.pathReady) return FALSE;
    MiniGdi::Surface* surface = manager->Gdi().GetSurface(FromGuestDc(dc));
    MiniGdi::Region clip; MiniGdi::Brush brush{}; MiniGdi::Pen pen{};
    if (!surface || !manager->Gdi().GetClipRegion(FromGuestDc(dc), &clip)) return FALSE;
    manager->Gdi().GetSelectedBrush(FromGuestDc(dc), &brush);
    manager->Gdi().GetSelectedPen(FromGuestDc(dc), &pen);
    if (fill && !brush.isNull)
    {
        MiniGdi::Region geometry;
        if (!RasterizePathRegion(state, &geometry)) return FALSE;
        MiniGdi::Region painted = MiniGdi::IntersectRegion(geometry, clip);
        for (const auto& rectangle : painted.rectangles) manager->Gdi().FillRect(FromGuestDc(dc), rectangle);
    }
    if (stroke && !pen.isNull)
    {
        size_t start = 0;
        for (size_t index = 1; index < state.pathPoints.size(); ++index)
        {
            if ((state.pathTypes[index] & ~PT_CLOSEFIGURE) == PT_MOVETO) { start = index; continue; }
            for (const auto& rectangle : clip.rectangles)
                MiniGdi::DrawLine(*surface, { state.pathPoints[index - 1].x, state.pathPoints[index - 1].y },
                    { state.pathPoints[index].x, state.pathPoints[index].y }, pen.color, pen.width, &rectangle);
            if ((state.pathTypes[index] & PT_CLOSEFIGURE) != 0)
                for (const auto& rectangle : clip.rectangles)
                    MiniGdi::DrawLine(*surface, { state.pathPoints[index].x, state.pathPoints[index].y },
                        { state.pathPoints[start].x, state.pathPoints[start].y }, pen.color, pen.width, &rectangle);
        }
    }
    BridgeAbortPath(dc); return TRUE;
}

BOOL WINAPI BridgeFillPath(HDC dc) { return PaintCurrentPath(dc, true, false); }
BOOL WINAPI BridgeStrokePath(HDC dc) { return PaintCurrentPath(dc, false, true); }
BOOL WINAPI BridgeStrokeAndFillPath(HDC dc) { return PaintCurrentPath(dc, true, true); }
BOOL WINAPI BridgeFlattenPath(HDC dc) { return DcState(dc).pathReady ? TRUE : FALSE; }
BOOL WINAPI BridgeWidenPath(HDC dc) { return DcState(dc).pathReady ? TRUE : FALSE; }

int WINAPI BridgeGetPath(HDC dc, LPPOINT points, LPBYTE types, int count)
{
    const auto state = DcState(dc); if (!state.pathReady) return -1;
    const int required = static_cast<int>((std::min)(state.pathPoints.size(), static_cast<size_t>(INT_MAX)));
    if (!points || !types) return required;
    if (count < required) return -1;
    for (int index = 0; index < required; ++index)
    { points[index] = DeviceToLogicalPoint(state, state.pathPoints[index].x, state.pathPoints[index].y); types[index] = state.pathTypes[index]; }
    return required;
}

BOOL WINAPI BridgeSelectClipPath(HDC dc, int mode)
{
    GuestWindowManager* manager = CurrentManagerOrFail(); const auto state = DcState(dc);
    if (!manager || !state.pathReady) return FALSE;
    MiniGdi::Region existing; manager->Gdi().GetClipRegion(FromGuestDc(dc), &existing);
    MiniGdi::Region path, result;
    if (!RasterizePathRegion(state, &path)) return FALSE;
    if (mode == RGN_COPY) result = path;
    else if (mode == RGN_AND) result = MiniGdi::IntersectRegion(existing, path);
    else if (mode == RGN_OR) result = MiniGdi::UnionRegion(existing, path);
    else if (mode == RGN_XOR) result = MiniGdi::XorRegion(existing, path);
    else if (mode == RGN_DIFF) result = MiniGdi::SubtractRegion(existing, path);
    else return FALSE;
    BridgeAbortPath(dc); return manager->Gdi().SetClipRegion(FromGuestDc(dc), result);
}

BOOL WINAPI BridgeRoundRect(HDC dc, int left, int top, int right, int bottom, int width, int height)
{
    if (left > right) std::swap(left, right);
    if (top > bottom) std::swap(top, bottom);
    const double rx = (std::min)(std::abs(static_cast<double>(width)), static_cast<double>(right) - left) / 2.0;
    const double ry = (std::min)(std::abs(static_cast<double>(height)), static_cast<double>(bottom) - top) / 2.0;
    if (rx == 0.0 || ry == 0.0) return BridgeRectangle(dc, left, top, right, bottom);
    std::vector<POINT> points;
    AppendEllipseArc(points, right - rx, top + ry, rx, ry, -ArcPi / 2.0, ArcPi / 2.0);
    AppendEllipseArc(points, right - rx, bottom - ry, rx, ry, 0.0, ArcPi / 2.0);
    AppendEllipseArc(points, left + rx, bottom - ry, rx, ry, ArcPi / 2.0, ArcPi / 2.0);
    AppendEllipseArc(points, left + rx, top + ry, rx, ry, ArcPi, ArcPi / 2.0);
    if (BridgeGetArcDirection(dc) == AD_COUNTERCLOCKWISE) std::reverse(points.begin() + 1, points.end());
    return BridgePolygon(dc, points.data(), static_cast<int>(points.size()));
}

HBRUSH WINAPI BridgeCreateHatchBrush(int hatch, COLORREF color)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    if (hatch < 0 || hatch > 5)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    const auto brush = manager->Gdi().CreateHatchBrush(hatch, ColorFromColorRef(color));
    if (brush == MiniGdi::InvalidObject) BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return reinterpret_cast<HBRUSH>(ToGuestObject(brush));
}

struct GuestLogBrush { UINT style; COLORREF color; ULONG_PTR hatch; };
HPEN WINAPI BridgeExtCreatePen(DWORD style, DWORD width, const GuestLogBrush* brush,
    DWORD, const DWORD*)
{
    return BridgeCreatePen(static_cast<int>(style & 0xf), static_cast<int>((std::max)(1ul, width)),
        brush ? brush->color : RGB(0, 0, 0));
}

BOOL WINAPI BridgeExtTextOutW(HDC dc, int x, int y, UINT options, const RECT* rect,
    LPCWSTR text, UINT count, const INT* spacing)
{
    if ((count != 0 && !text) ||
        ((options & (ETO_CLIPPED | ETO_OPAQUE)) != 0 && !rect))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if ((options & ETO_GLYPH_INDEX) != 0)
    {
        // Glyph-index output requires a DirectWrite glyph run.  Treating the
        // WORD values as UTF-16 would silently draw unrelated characters.
        BridgeSetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    const MiniGdi::DcHandle resolvedDc = FromGuestDc(dc);
    if (!manager || !manager->Gdi().HasDc(resolvedDc)) return FALSE;

    const auto state = DcState(dc);
    POINT origin = LogicalToDevicePoint(state, x, y);
    MiniGdi::Point current{};
    const bool updateCurrentPosition = (state.textAlign & TA_UPDATECP) != 0;
    if (updateCurrentPosition)
    {
        if (manager->Gdi().GetCurrentPosition(resolvedDc, &current))
            origin = { current.x, current.y };
        else
            current = { origin.x, origin.y };
    }

    MiniGdi::Size extent{};
    if (!manager->Gdi().GetTextExtentW(resolvedDc, text, count, &extent))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MiniGdi::FontMetrics metrics{};
    manager->Gdi().GetSelectedFontMetrics(resolvedDc, &metrics);

    switch (state.textAlign & (TA_LEFT | TA_RIGHT | TA_CENTER))
    {
    case TA_RIGHT: origin.x -= extent.width; break;
    case TA_CENTER: origin.x -= extent.width / 2; break;
    default: break;
    }
    if ((state.textAlign & TA_BASELINE) == TA_BASELINE)
        origin.y -= metrics.ascent;
    else if ((state.textAlign & TA_BOTTOM) == TA_BOTTOM)
        origin.y -= extent.height;

    MiniGdi::Region oldClip;
    bool clipChanged = false;
    MiniGdi::Rect outputRect{};
    if (rect)
    {
        const POINT first = LogicalToDevicePoint(state, rect->left, rect->top);
        const POINT second = LogicalToDevicePoint(state, rect->right, rect->bottom);
        outputRect = {
            (std::min)(first.x, second.x), (std::min)(first.y, second.y),
            (std::max)(first.x, second.x), (std::max)(first.y, second.y) };
    }
    if ((options & ETO_CLIPPED) != 0 &&
        manager->Gdi().GetClipRegion(resolvedDc, &oldClip))
    {
        manager->Gdi().SetClipRegion(resolvedDc, MiniGdi::IntersectRegion(
            oldClip, MiniGdi::RectRegion(outputRect)));
        clipChanged = true;
    }

    if ((options & ETO_OPAQUE) != 0)
    {
        MiniGdi::Color background = MiniGdi::OpaqueWhite;
        manager->Gdi().GetBackgroundColor(resolvedDc, &background);
        const MiniGdi::ObjectHandle brush = manager->Gdi().CreateSolidBrush(background);
        if (brush != MiniGdi::InvalidObject)
        {
            MiniGdi::ObjectHandle previous = MiniGdi::InvalidObject;
            if (manager->Gdi().SelectBrush(resolvedDc, brush, &previous))
            {
                manager->Gdi().FillRect(resolvedDc, outputRect);
                if (previous != MiniGdi::InvalidObject)
                    manager->Gdi().SelectBrush(resolvedDc, previous, nullptr);
            }
            manager->Gdi().DeleteObject(brush);
        }
    }

    bool drawn = true;
    LONG advanceX = extent.width;
    LONG advanceY = 0;
    if (!spacing || count == 0)
    {
        drawn = manager->Gdi().TextOutW(
            resolvedDc, { origin.x, origin.y }, text, count, nullptr);
    }
    else
    {
        POINT cursor = origin;
        advanceX = 0;
        for (UINT index = 0; index < count && drawn; ++index)
        {
            drawn = manager->Gdi().TextOutW(
                resolvedDc, { cursor.x, cursor.y }, text + index, 1, nullptr);
            const LONG logicalX = spacing[(options & ETO_PDY) ? index * 2 : index];
            const LONG logicalY = (options & ETO_PDY) ? spacing[index * 2 + 1] : 0;
            const LONG deviceX = ScaleCoordinate(
                logicalX, state.viewportExtent.cx, state.windowExtent.cx);
            const LONG deviceY = ScaleCoordinate(
                logicalY, state.viewportExtent.cy, state.windowExtent.cy);
            cursor.x += deviceX;
            cursor.y += deviceY;
            advanceX += deviceX;
            advanceY += deviceY;
        }
    }

    if (clipChanged)
        manager->Gdi().SetClipRegion(resolvedDc, oldClip);
    if (drawn && updateCurrentPosition)
        manager->Gdi().MoveTo(resolvedDc,
            { current.x + advanceX, current.y + advanceY }, nullptr);

    BridgeSetLastError(drawn ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER);
    return drawn ? TRUE : FALSE;
}

BOOL WINAPI BridgeExtTextOutA(HDC dc, int x, int y, UINT options, const RECT* rect,
    LPCSTR text, UINT count, const INT* spacing)
{
    if (!text) return FALSE;
    const int wideCount = BridgeMultiByteToWideChar(CP_ACP, 0, text, static_cast<int>(count), nullptr, 0);
    if (wideCount <= 0) return FALSE;
    std::vector<wchar_t> wide(static_cast<size_t>(wideCount));
    BridgeMultiByteToWideChar(CP_ACP, 0, text, static_cast<int>(count), wide.data(), wideCount);
    return BridgeExtTextOutW(dc, x, y, options, rect, wide.data(), static_cast<UINT>(wideCount), spacing);
}

BOOL WINAPI BridgeGetTextExtentPointW(HDC dc, LPCWSTR text, int count, LPSIZE size)
{
    return BridgeGetTextExtentPoint32W(dc, text, count, size);
}

BOOL WINAPI BridgeGetTextExtentPoint32A(HDC dc, LPCSTR text, int count, LPSIZE size)
{
    if (!text || count < 0) return FALSE;
    const int wideCount = BridgeMultiByteToWideChar(CP_ACP, 0, text, count, nullptr, 0);
    std::vector<wchar_t> wide(static_cast<size_t>((std::max)(0, wideCount)));
    if (wideCount && BridgeMultiByteToWideChar(CP_ACP, 0, text, count, wide.data(), wideCount) != wideCount) return FALSE;
    return BridgeGetTextExtentPoint32W(dc, wide.data(), wideCount, size);
}

BOOL WINAPI BridgeGetTextExtentExPointW(HDC dc, LPCWSTR text, int count, int maximum,
    LPINT fit, LPINT advances, LPSIZE size)
{
    if (!BridgeGetTextExtentPoint32W(dc, text, count, size)) return FALSE;
    // DrawText measures whole runs. When it needs neither per-character
    // positions nor a partial fit, the first measurement is sufficient.
    if (!advances && (!fit || maximum < 0 || size->cx <= maximum))
    {
        if (fit) *fit = count;
        return TRUE;
    }
    int fitted = 0;
    for (int index = 0; index < count; ++index)
    {
        SIZE prefix{};
        if (!BridgeGetTextExtentPoint32W(dc, text, index + 1, &prefix)) return FALSE;
        if (advances) advances[index] = prefix.cx;
        if (maximum < 0 || prefix.cx <= maximum) fitted = index + 1;
    }
    if (fit) *fit = fitted;
    return TRUE;
}

BOOL WINAPI BridgeGetTextExtentExPointA(HDC dc, LPCSTR text, int count, int maximum,
    LPINT fit, LPINT advances, LPSIZE size)
{
    if (!text || count < 0) return FALSE;
    const int wideCount = BridgeMultiByteToWideChar(CP_ACP, 0, text, count, nullptr, 0);
    std::vector<wchar_t> wide(static_cast<size_t>((std::max)(0, wideCount)));
    if (wideCount) BridgeMultiByteToWideChar(CP_ACP, 0, text, count, wide.data(), wideCount);
    return BridgeGetTextExtentExPointW(dc, wide.data(), wideCount, maximum, fit, advances, size);
}

MiniGdi::Color ApplyRasterOperation(
    DWORD operation, MiniGdi::Color source, MiniGdi::Color destination,
    MiniGdi::Color pattern)
{
    const BYTE rop = static_cast<BYTE>((operation >> 16) & 0xffu);
    if (!MiniGdi::Alpha(pattern) && ((rop ^ (rop >> 4)) & 0x0fu)) return destination;
    const DWORD s = source & 0x00ffffffu;
    const DWORD d = destination & 0x00ffffffu;
    const DWORD p = pattern & 0x00ffffffu;
    DWORD result = 0;
    for (unsigned combination = 0; combination < 8; ++combination)
    {
        if ((rop & (1u << combination)) == 0) continue;
        const DWORD pm = (combination & 4u) ? p : ~p;
        const DWORD sm = (combination & 2u) ? s : ~s;
        const DWORD dm = (combination & 1u) ? d : ~d;
        result |= pm & sm & dm;
    }
    return (result & 0x00ffffffu) | 0xff000000u;
}

bool IsMonochromeBitmapDc(MiniGdi::GdiContext& gdi, MiniGdi::DcHandle dc)
{
    MiniGdi::BitmapFormat format;
    return gdi.IsMemoryDc(dc) &&
        gdi.GetBitmapFormat(gdi.GetCurrentObject(dc, MiniGdi::ObjectKind::Bitmap), &format) &&
        format.bitsPerPixel == 1;
}

BOOL WINAPI BridgeStretchBlt(HDC destination, int x, int y, int width, int height,
    HDC source, int sourceX, int sourceY, int sourceWidth, int sourceHeight, DWORD operation)
{
    if (width == 0 || height == 0 || sourceWidth == 0 || sourceHeight == 0) return TRUE;
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    auto& gdi = manager->Gdi();
    const auto destinationDc = FromGuestDc(destination);
    const auto sourceDc = FromGuestDc(source);
    MiniGdi::Surface* output = gdi.GetSurface(destinationDc);
    const MiniGdi::Surface* input = gdi.GetSurface(sourceDc);
    if (!output || !input) return FALSE;
    const auto destinationState = DcState(destination);
    const auto sourceState = DcState(source);
    const POINT destinationFirst = LogicalToDevicePoint(destinationState, x, y);
    const POINT destinationSecond = LogicalToDevicePoint(
        destinationState, x + width, y + height);
    const POINT sourceFirst = LogicalToDevicePoint(sourceState, sourceX, sourceY);
    const POINT sourceSecond = LogicalToDevicePoint(
        sourceState, sourceX + sourceWidth, sourceY + sourceHeight);
    const bool mirrorX = (destinationSecond.x < destinationFirst.x) !=
        (sourceSecond.x < sourceFirst.x);
    const bool mirrorY = (destinationSecond.y < destinationFirst.y) !=
        (sourceSecond.y < sourceFirst.y);
    x = (std::min)(destinationFirst.x, destinationSecond.x);
    y = (std::min)(destinationFirst.y, destinationSecond.y);
    width = (std::abs)(destinationSecond.x - destinationFirst.x);
    height = (std::abs)(destinationSecond.y - destinationFirst.y);
    sourceX = (std::min)(sourceFirst.x, sourceSecond.x);
    sourceY = (std::min)(sourceFirst.y, sourceSecond.y);
    sourceWidth = (std::abs)(sourceSecond.x - sourceFirst.x);
    sourceHeight = (std::abs)(sourceSecond.y - sourceFirst.y);
    if (width == 0 || height == 0 || sourceWidth == 0 || sourceHeight == 0) return TRUE;
    MiniGdi::Region clip;
    gdi.GetClipRegion(destinationDc, &clip);
    const bool sourceMono = IsMonochromeBitmapDc(gdi, sourceDc);
    const bool destinationMono = IsMonochromeBitmapDc(gdi, destinationDc);
    const auto monochrome = [](bool white) { return white ? MiniGdi::OpaqueWhite : MiniGdi::OpaqueBlack; };
    MiniGdi::BrushPaint paint;
    gdi.GetBrushPaint(destinationDc, &paint);
    MiniGdi::Color background = MiniGdi::OpaqueWhite;
    MiniGdi::Color foreground = MiniGdi::OpaqueBlack;
    if (sourceMono != destinationMono)
    {
        gdi.GetBackgroundColor(sourceMono ? destinationDc : sourceDc, &background);
        if (sourceMono) gdi.GetTextColor(destinationDc, &foreground);
    }
    // Sampling first is required when source and destination refer to the same
    // surface and their rectangles overlap.  GDI blits behave as if the source
    // rectangle were immutable for the duration of the operation.
    std::vector<MiniGdi::Color> samples(static_cast<size_t>(width) * height);
    for (int dy = 0; dy < height; ++dy) for (int dx = 0; dx < width; ++dx)
    {
        const int sampleX = mirrorX ? width - 1 - dx : dx;
        const int sampleY = mirrorY ? height - 1 - dy : dy;
        const MiniGdi::Color* pixel = input->PixelAt(sourceX + sampleX * sourceWidth / width,
            sourceY + sampleY * sourceHeight / height);
        samples[static_cast<size_t>(dy) * width + dx] = pixel ? *pixel : MiniGdi::Transparent;
    }
    for (int dy = 0; dy < height; ++dy) for (int dx = 0; dx < width; ++dx)
    {
        const int tx = x + dx, ty = y + dy;
        if (!clip.Contains({ tx, ty })) continue;
        MiniGdi::Color* target = output->PixelAt(tx, ty);
        if (!target) continue;
        auto sourcePixel = samples[static_cast<size_t>(dy) * width + dx];
        if (sourceMono)
        {
            const bool white = MiniGdi::MonochromeBit(sourcePixel);
            sourcePixel = destinationMono ? monochrome(white) : (white ? background : foreground);
        }
        else if (destinationMono)
        {
            sourcePixel = monochrome((sourcePixel & 0xffffffu) == (background & 0xffffffu));
        }
        const auto destinationPixel = destinationMono ? monochrome(MiniGdi::MonochromeBit(*target)) : *target;
        auto pattern = paint.Sample(tx, ty);
        if (destinationMono && MiniGdi::Alpha(pattern)) pattern = monochrome(MiniGdi::MonochromeBit(pattern));
        *target = ApplyRasterOperation(operation, sourcePixel, destinationPixel, pattern);
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeMaskBlt(HDC destination, int x, int y, int width, int height,
    HDC source, int sourceX, int sourceY, HBITMAP maskBitmap,
    int maskX, int maskY, DWORD rasterOperation)
{
    if (width <= 0 || height <= 0) return width == 0 || height == 0;
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    MiniGdi::Surface* output = manager->Gdi().GetSurface(FromGuestDc(destination));
    const MiniGdi::Surface* input = manager->Gdi().GetSurface(FromGuestDc(source));
    const MiniGdi::Surface* mask = maskBitmap
        ? manager->Gdi().GetBitmapSurface(FromGuestObject(maskBitmap)) : nullptr;
    if (!output || !input || !mask)
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const auto destinationState = DcState(destination);
    const auto sourceState = DcState(source);
    const POINT destinationFirst = LogicalToDevicePoint(destinationState, x, y);
    const POINT destinationSecond = LogicalToDevicePoint(destinationState, x + width, y + height);
    const POINT sourceFirst = LogicalToDevicePoint(sourceState, sourceX, sourceY);
    const POINT sourceSecond = LogicalToDevicePoint(sourceState, sourceX + width, sourceY + height);
    const int destinationX = (std::min)(destinationFirst.x, destinationSecond.x);
    const int destinationY = (std::min)(destinationFirst.y, destinationSecond.y);
    const int destinationWidth = (std::abs)(destinationSecond.x - destinationFirst.x);
    const int destinationHeight = (std::abs)(destinationSecond.y - destinationFirst.y);
    const int sourceBaseX = (std::min)(sourceFirst.x, sourceSecond.x);
    const int sourceBaseY = (std::min)(sourceFirst.y, sourceSecond.y);
    const int sourceDeviceWidth = (std::abs)(sourceSecond.x - sourceFirst.x);
    const int sourceDeviceHeight = (std::abs)(sourceSecond.y - sourceFirst.y);
    if (!destinationWidth || !destinationHeight || !sourceDeviceWidth || !sourceDeviceHeight) return TRUE;
    MiniGdi::Region clip;
    manager->Gdi().GetClipRegion(FromGuestDc(destination), &clip);
    std::vector<MiniGdi::Color> samples(static_cast<size_t>(destinationWidth) * destinationHeight);
    for (int row = 0; row < destinationHeight; ++row)
        for (int column = 0; column < destinationWidth; ++column)
        {
            const MiniGdi::Color* pixel = input->PixelAt(
                sourceBaseX + column * sourceDeviceWidth / destinationWidth,
                sourceBaseY + row * sourceDeviceHeight / destinationHeight);
            samples[static_cast<size_t>(row) * destinationWidth + column] =
                pixel ? *pixel : MiniGdi::Transparent;
        }
    const DWORD foreground = rasterOperation & 0x00ffffffu;
    const DWORD background = (rasterOperation & 0xff000000u) >> 8;
    MiniGdi::BrushPaint paint;
    manager->Gdi().GetBrushPaint(FromGuestDc(destination), &paint);
    for (int row = 0; row < destinationHeight; ++row)
        for (int column = 0; column < destinationWidth; ++column)
        {
            const int targetX = destinationX + column;
            const int targetY = destinationY + row;
            if (!clip.Contains({ targetX, targetY })) continue;
            MiniGdi::Color* target = output->PixelAt(targetX, targetY);
            const MiniGdi::Color* maskPixel = mask->PixelAt(
                maskX + column * width / destinationWidth,
                maskY + row * height / destinationHeight);
            if (!target || !maskPixel) continue;
            const bool set = (MiniGdi::Red(*maskPixel) + MiniGdi::Green(*maskPixel) +
                MiniGdi::Blue(*maskPixel)) >= 384;
            *target = ApplyRasterOperation(set ? foreground : background,
                samples[static_cast<size_t>(row) * destinationWidth + column], *target, paint.Sample(targetX, targetY));
        }
    return TRUE;
}

BOOL WINAPI BridgePlgBlt(HDC destination, const POINT* points, HDC source,
    int sourceX, int sourceY, int sourceWidth, int sourceHeight,
    HBITMAP maskBitmap, int maskX, int maskY)
{
    if (!points || sourceWidth == 0 || sourceHeight == 0)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    MiniGdi::Surface* output = manager->Gdi().GetSurface(FromGuestDc(destination));
    const MiniGdi::Surface* input = manager->Gdi().GetSurface(FromGuestDc(source));
    const MiniGdi::Surface* mask = maskBitmap
        ? manager->Gdi().GetBitmapSurface(FromGuestObject(maskBitmap)) : nullptr;
    if (!output || !input || (maskBitmap && !mask))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const auto destinationState = DcState(destination);
    const auto sourceState = DcState(source);
    const POINT p0 = LogicalToDevicePoint(destinationState, points[0].x, points[0].y);
    const POINT p1 = LogicalToDevicePoint(destinationState, points[1].x, points[1].y);
    const POINT p2 = LogicalToDevicePoint(destinationState, points[2].x, points[2].y);
    const POINT s0 = LogicalToDevicePoint(sourceState, sourceX, sourceY);
    const POINT s1 = LogicalToDevicePoint(sourceState,
        sourceX + sourceWidth, sourceY + sourceHeight);
    const double ux = static_cast<double>(p1.x - p0.x);
    const double uy = static_cast<double>(p1.y - p0.y);
    const double vx = static_cast<double>(p2.x - p0.x);
    const double vy = static_cast<double>(p2.y - p0.y);
    const double determinant = ux * vy - uy * vx;
    if (std::abs(determinant) <= 1.0e-12)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const int fourthX = p1.x + p2.x - p0.x;
    const int fourthY = p1.y + p2.y - p0.y;
    int left = p0.x;
    if (p1.x < left) left = p1.x;
    if (p2.x < left) left = p2.x;
    if (fourthX < left) left = fourthX;
    int right = p0.x;
    if (p1.x > right) right = p1.x;
    if (p2.x > right) right = p2.x;
    if (fourthX > right) right = fourthX;
    int top = p0.y;
    if (p1.y < top) top = p1.y;
    if (p2.y < top) top = p2.y;
    if (fourthY < top) top = fourthY;
    int bottom = p0.y;
    if (p1.y > bottom) bottom = p1.y;
    if (p2.y > bottom) bottom = p2.y;
    if (fourthY > bottom) bottom = fourthY;
    MiniGdi::Region clip;
    manager->Gdi().GetClipRegion(FromGuestDc(destination), &clip);
    const int sw = (std::abs)(s1.x - s0.x), sh = (std::abs)(s1.y - s0.y);
    if (!sw || !sh) return TRUE;
    std::vector<MiniGdi::Color> samples(static_cast<size_t>(sw) * sh);
    for (int row = 0; row < sh; ++row) for (int column = 0; column < sw; ++column)
    {
        const int sampleX = s0.x + (s1.x >= s0.x ? column : -column - 1);
        const int sampleY = s0.y + (s1.y >= s0.y ? row : -row - 1);
        const MiniGdi::Color* pixel = input->PixelAt(sampleX, sampleY);
        samples[static_cast<size_t>(row) * sw + column] = pixel ? *pixel : MiniGdi::Transparent;
    }
    for (int targetY = top; targetY < bottom; ++targetY)
        for (int targetX = left; targetX < right; ++targetX)
        {
            if (!clip.Contains({ targetX, targetY })) continue;
            const double dx = targetX + 0.5 - p0.x;
            const double dy = targetY + 0.5 - p0.y;
            const double a = (dx * vy - dy * vx) / determinant;
            const double b = (dy * ux - dx * uy) / determinant;
            if (a < 0.0 || b < 0.0 || a >= 1.0 || b >= 1.0) continue;
            const int sampleX = (std::min)(sw - 1, static_cast<int>(a * sw));
            const int sampleY = (std::min)(sh - 1, static_cast<int>(b * sh));
            if (mask)
            {
                const MiniGdi::Color* maskPixel = mask->PixelAt(maskX + sampleX, maskY + sampleY);
                if (!maskPixel || MiniGdi::Red(*maskPixel) + MiniGdi::Green(*maskPixel) +
                    MiniGdi::Blue(*maskPixel) < 384) continue;
            }
            MiniGdi::Color* target = output->PixelAt(targetX, targetY);
            if (target) *target = samples[static_cast<size_t>(sampleY) * sw + sampleX];
        }
    return TRUE;
}

struct GuestGradientVertex
{
    LONG x, y;
    USHORT red, green, blue, alpha;
};
struct GuestGradientRectangle { ULONG first, second; };
struct GuestGradientTriangle { ULONG first, second, third; };
static_assert(sizeof(GuestGradientVertex) == 16, "TRIVERTEX ABI must match the PE guest.");

BOOL WINAPI BridgeGradientFill(HDC dc, const GuestGradientVertex* vertices,
    ULONG vertexCount, const void* meshes, ULONG meshCount, ULONG mode)
{
    if (!vertices || !meshes || !vertexCount || !meshCount || mode > 2)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const auto rectangles = static_cast<const GuestGradientRectangle*>(meshes);
    const auto triangles = static_cast<const GuestGradientTriangle*>(meshes);
    // Validate the entire mesh before changing the destination.
    for (ULONG index = 0; index < meshCount; ++index)
    {
        const bool invalid = mode == 2
            ? triangles[index].first >= vertexCount || triangles[index].second >= vertexCount || triangles[index].third >= vertexCount
            : rectangles[index].first >= vertexCount || rectangles[index].second >= vertexCount;
        if (invalid) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    }
    auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    auto surface = manager->Gdi().GetSurface(FromGuestDc(dc));
    MiniGdi::Region clip;
    if (!surface || !manager->Gdi().GetClipRegion(FromGuestDc(dc), &clip))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const auto state = DcState(dc);
    const auto transform = [&](const GuestGradientVertex& vertex)
    {
        const POINT position = LogicalToDevicePoint(state, vertex.x, vertex.y);
        return RasterGraphics::Vertex{ static_cast<double>(position.x), static_cast<double>(position.y),
            static_cast<double>(vertex.red), static_cast<double>(vertex.green), static_cast<double>(vertex.blue) };
    };
    const auto visible = [&](int x, int y) { return clip.Contains({ x, y }); };
    const auto bounds = clip.Bounds();
    for (ULONG index = 0; index < meshCount; ++index)
    {
        if (mode == 2)
            RasterGraphics::GradientTriangle(*surface,
                transform(vertices[triangles[index].first]), transform(vertices[triangles[index].second]),
                transform(vertices[triangles[index].third]), bounds, visible);
        else
        {
            const auto& first = vertices[rectangles[index].first];
            const auto& second = vertices[rectangles[index].second];
            auto horizontal = first;
            auto vertical = first;
            horizontal.x = second.x;
            vertical.y = second.y;
            RasterGraphics::GradientRectangle(*surface,
                transform(first), transform(horizontal), transform(vertical), transform(second), mode == 0, bounds, visible);
        }
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeGdiAlphaBlend(HDC destination, int x, int y, int width, int height,
    HDC source, int sourceX, int sourceY, int sourceWidth, int sourceHeight, DWORD blend)
{
    const BYTE operation = static_cast<BYTE>(blend);
    const BYTE flags = static_cast<BYTE>(blend >> 8);
    const BYTE constantAlpha = static_cast<BYTE>(blend >> 16);
    const BYTE alphaFormat = static_cast<BYTE>(blend >> 24);
    const auto endpointFits = [](int origin, int extent)
    {
        const long long end = static_cast<long long>(origin) + extent;
        return end >= (std::numeric_limits<LONG>::min)() && end <= (std::numeric_limits<LONG>::max)();
    };
    if (operation != 0 || flags != 0 || alphaFormat > 1 || width <= 0 || height <= 0 ||
        sourceWidth <= 0 || sourceHeight <= 0 || !endpointFits(x, width) || !endpointFits(y, height) ||
        !endpointFits(sourceX, sourceWidth) || !endpointFits(sourceY, sourceHeight))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    auto output = manager->Gdi().GetSurface(FromGuestDc(destination));
    const auto input = manager->Gdi().GetSurface(FromGuestDc(source));
    MiniGdi::Region clip;
    if (!output || !input || !manager->Gdi().GetClipRegion(FromGuestDc(destination), &clip))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const auto sourceState = DcState(source);
    const POINT s0 = LogicalToDevicePoint(sourceState, sourceX, sourceY);
    const POINT sx = LogicalToDevicePoint(sourceState, sourceX + sourceWidth, sourceY);
    const POINT sy = LogicalToDevicePoint(sourceState, sourceX, sourceY + sourceHeight);
    // AlphaBlend cannot rotate, shear or mirror its source bitmap.
    if (sx.y != s0.y || sy.x != s0.x || sx.x <= s0.x || sy.y <= s0.y ||
        s0.x < 0 || s0.y < 0 || sx.x > input->Width() || sy.y > input->Height())
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const int sampleWidth = sx.x - s0.x, sampleHeight = sy.y - s0.y;
    const auto destinationState = DcState(destination);
    const auto vertex = [&](int logicalX, int logicalY)
    {
        const POINT point = LogicalToDevicePoint(destinationState, logicalX, logicalY);
        return RasterGraphics::Vertex{static_cast<double>(point.x), static_cast<double>(point.y), 0, 0, 0};
    };
    const auto origin = vertex(x, y);
    const auto horizontal = vertex(x + width, y);
    const auto vertical = vertex(x, y + height);
    if (input == output && RasterGraphics::OverlapsRectangle(origin, horizontal, vertical, s0.x, s0.y, sx.x, sy.y))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (clip.Empty() || !constantAlpha) { BridgeSetLastError(ERROR_SUCCESS); return TRUE; }
    RasterGraphics::Affine(*output,
        origin, horizontal, vertical, clip.Bounds(),
        [&](int targetX, int targetY) { return clip.Contains({ targetX, targetY }); },
        [&](double a, double b, MiniGdi::Color& pixel)
        {
            const int column = (std::min)(sampleWidth - 1, static_cast<int>(a * sampleWidth));
            const int row = (std::min)(sampleHeight - 1, static_cast<int>(b * sampleHeight));
            const auto sampled = *input->PixelAt(s0.x + column, s0.y + row);
            pixel = RasterGraphics::AlphaOver(sampled, pixel, constantAlpha, alphaFormat == 1);
        }, 0.5);
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeTransparentBlt(HDC destination, int x, int y, int width, int height,
    HDC source, int sourceX, int sourceY, int sourceWidth, int sourceHeight, UINT transparent)
{
    if (width <= 0 || height <= 0 || sourceWidth <= 0 || sourceHeight <= 0)
        return FALSE;
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    MiniGdi::Surface* output = manager->Gdi().GetSurface(FromGuestDc(destination));
    const MiniGdi::Surface* input = manager->Gdi().GetSurface(FromGuestDc(source));
    if (!output || !input) { BridgeSetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const auto destinationState = DcState(destination);
    const auto sourceState = DcState(source);
    const POINT d0 = LogicalToDevicePoint(destinationState, x, y);
    const POINT d1 = LogicalToDevicePoint(destinationState, x + width, y + height);
    const POINT s0 = LogicalToDevicePoint(sourceState, sourceX, sourceY);
    const POINT s1 = LogicalToDevicePoint(sourceState, sourceX + sourceWidth, sourceY + sourceHeight);
    x = (std::min)(d0.x, d1.x); y = (std::min)(d0.y, d1.y);
    width = (std::abs)(d1.x - d0.x); height = (std::abs)(d1.y - d0.y);
    sourceX = (std::min)(s0.x, s1.x); sourceY = (std::min)(s0.y, s1.y);
    sourceWidth = (std::abs)(s1.x - s0.x); sourceHeight = (std::abs)(s1.y - s0.y);
    MiniGdi::Region clip;
    manager->Gdi().GetClipRegion(FromGuestDc(destination), &clip);
    std::vector<MiniGdi::Color> samples(static_cast<size_t>(width) * height);
    for (int dy = 0; dy < height; ++dy) for (int dx = 0; dx < width; ++dx)
    {
        const MiniGdi::Color* pixel = input->PixelAt(
            sourceX + dx * sourceWidth / width, sourceY + dy * sourceHeight / height);
        samples[static_cast<size_t>(dy) * width + dx] = pixel ? *pixel : MiniGdi::Transparent;
    }
    const BYTE keyRed = GetRValue(transparent), keyGreen = GetGValue(transparent),
        keyBlue = GetBValue(transparent);
    for (int dy = 0; dy < height; ++dy) for (int dx = 0; dx < width; ++dx)
    {
        const int tx = x + dx, ty = y + dy;
        if (!clip.Contains({ tx, ty })) continue;
        const MiniGdi::Color pixel = samples[static_cast<size_t>(dy) * width + dx];
        if (MiniGdi::Red(pixel) == keyRed && MiniGdi::Green(pixel) == keyGreen &&
            MiniGdi::Blue(pixel) == keyBlue) continue;
        MiniGdi::Color* target = output->PixelAt(tx, ty);
        if (target) *target = pixel;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

int WINAPI BridgeEnumFontsW(
    HDC dc, LPCWSTR faceName, GuestFontEnumProcW callback, LPARAM parameter);

int WINAPI BridgeEnumFontFamiliesExW(HDC dc, LOGFONTW* font, GuestFontEnumProcW callback,
    LPARAM parameter, DWORD)
{
    UNREFERENCED_PARAMETER(dc);
    if (!callback) return 0;
    GuestEnumLogFontExW enumerated{};
    enumerated.logFont = font ? *font : LOGFONTW{};
    if (!enumerated.logFont.lfFaceName[0])
        wcscpy_s(enumerated.logFont.lfFaceName,
            _countof(enumerated.logFont.lfFaceName), L"Segoe UI");
    wcscpy_s(enumerated.fullName, _countof(enumerated.fullName),
        enumerated.logFont.lfFaceName);
    wcscpy_s(enumerated.style, _countof(enumerated.style),
        enumerated.logFont.lfItalic ? L"Italic" : L"Regular");
    wcscpy_s(enumerated.script, _countof(enumerated.script), L"Western");
    GuestNewTextMetricExW metrics{};
    metrics.newTextMetric.textMetric.tmHeight = 16;
    metrics.newTextMetric.textMetric.tmAscent = 13;
    metrics.newTextMetric.textMetric.tmDescent = 3;
    metrics.newTextMetric.textMetric.tmAveCharWidth = 8;
    metrics.newTextMetric.textMetric.tmMaxCharWidth = 16;
    metrics.newTextMetric.textMetric.tmWeight = enumerated.logFont.lfWeight
        ? enumerated.logFont.lfWeight : FW_NORMAL;
    metrics.newTextMetric.textMetric.tmCharSet = enumerated.logFont.lfCharSet == DEFAULT_CHARSET
        ? ANSI_CHARSET : enumerated.logFont.lfCharSet;
    metrics.newTextMetric.flags = 0x00000040u; // NTM_REGULAR
    return InvokeGuestFontEnumProcW(callback,
        reinterpret_cast<const LOGFONTW*>(&enumerated),
        reinterpret_cast<const TEXTMETRICW*>(&metrics), TRUETYPE_FONTTYPE, parameter);
}

BYTE ExpandDibChannel(DWORD value, DWORD mask)
{
    if (!mask) return 0;
    unsigned shift = 0;
    while (((mask >> shift) & 1u) == 0u && shift < 31) ++shift;
    const DWORD maximum = mask >> shift;
    return maximum ? static_cast<BYTE>(((value & mask) >> shift) * 255ull / maximum) : 0;
}

bool DibMasks(const BITMAPINFO* information, DWORD* red, DWORD* green, DWORD* blue, DWORD* alpha)
{
    const auto& header = information->bmiHeader;
    if (header.biCompression == BI_RGB)
    {
        if (header.biBitCount == 16) { *red = 0x7c00; *green = 0x03e0; *blue = 0x001f; }
        else { *red = 0x00ff0000; *green = 0x0000ff00; *blue = 0x000000ff; }
        *alpha = header.biBitCount == 32 ? 0xff000000 : 0;
        return true;
    }
    if (header.biCompression != BI_BITFIELDS || (header.biBitCount != 16 && header.biBitCount != 32)) return false;
    const BYTE* base = reinterpret_cast<const BYTE*>(information);
    const DWORD* masks = reinterpret_cast<const DWORD*>(base + sizeof(BITMAPINFOHEADER));
    *red = masks[0]; *green = masks[1]; *blue = masks[2];
    *alpha = header.biSize >= 56 ? *reinterpret_cast<const DWORD*>(base + 52) : 0;
    return *red && *green && *blue;
}

const RGBQUAD* DibPalette(const BITMAPINFO* information)
{
    const auto& header = information->bmiHeader;
    size_t offset = header.biSize;
    if (header.biSize == sizeof(BITMAPINFOHEADER) && header.biCompression == BI_BITFIELDS)
        offset += 3 * sizeof(DWORD);
    return reinterpret_cast<const RGBQUAD*>(reinterpret_cast<const BYTE*>(information) + offset);
}

unsigned DibPixelIndex(const BYTE* row, int x, unsigned depth)
{
    if (depth == 8) return row[x];
    if (depth == 4) return (row[x / 2] >> ((x & 1) ? 0 : 4)) & 0xfu;
    return (row[x / 8] >> (7 - (x & 7))) & 1u;
}

bool ReadDibPixel(const BITMAPINFO* information, const BYTE* row, int x, MiniGdi::Color* color)
{
    const auto& header = information->bmiHeader;
    if (!color || x < 0) return false;
    if (header.biBitCount <= 8)
    {
        const unsigned index = DibPixelIndex(row, x, header.biBitCount);
        const unsigned count = header.biClrUsed ? header.biClrUsed : (1u << header.biBitCount);
        if (index >= count) return false;
        const RGBQUAD& entry = DibPalette(information)[index];
        *color = MiniGdi::MakeColor(entry.rgbRed, entry.rgbGreen, entry.rgbBlue, 255);
        return true;
    }
    if (header.biBitCount == 24)
    {
        const BYTE* pixel = row + static_cast<size_t>(x) * 3;
        *color = MiniGdi::MakeColor(pixel[2], pixel[1], pixel[0], 255); return true;
    }
    if (header.biBitCount == 16 || header.biBitCount == 32)
    {
        DWORD value = header.biBitCount == 16
            ? reinterpret_cast<const WORD*>(row)[x] : reinterpret_cast<const DWORD*>(row)[x];
        DWORD red = 0, green = 0, blue = 0, alpha = 0;
        if (!DibMasks(information, &red, &green, &blue, &alpha)) return false;
        const BYTE a = alpha ? ExpandDibChannel(value, alpha) : 255;
        *color = MiniGdi::MakeColor(ExpandDibChannel(value, red), ExpandDibChannel(value, green),
            ExpandDibChannel(value, blue), a);
        return true;
    }
    return false;
}

DWORD PackDibChannel(BYTE channel, DWORD mask)
{
    if (!mask) return 0;
    unsigned shift = 0;
    while (((mask >> shift) & 1u) == 0u && shift < 31) ++shift;
    const DWORD maximum = mask >> shift;
    return static_cast<DWORD>((static_cast<unsigned long long>(channel) * maximum + 127) / 255) << shift;
}

unsigned ClosestPaletteIndex(const RGBQUAD* palette, unsigned count, MiniGdi::Color color)
{
    unsigned best = 0; unsigned long bestDistance = (std::numeric_limits<unsigned long>::max)();
    for (unsigned index = 0; index < count; ++index)
    {
        const long dr = static_cast<long>(MiniGdi::Red(color)) - palette[index].rgbRed;
        const long dg = static_cast<long>(MiniGdi::Green(color)) - palette[index].rgbGreen;
        const long db = static_cast<long>(MiniGdi::Blue(color)) - palette[index].rgbBlue;
        const unsigned long distance = static_cast<unsigned long>(dr * dr + dg * dg + db * db);
        if (distance < bestDistance) { bestDistance = distance; best = index; }
    }
    return best;
}

void WriteDibPixel(unsigned depth, const DWORD (&masks)[4], const RGBQUAD* palette,
    unsigned colors, BYTE* row, int x, MiniGdi::Color color)
{
    if (colors)
    {
        const unsigned index = ClosestPaletteIndex(palette, colors, color);
        if (depth == 8) row[x] = static_cast<BYTE>(index);
        else if (depth == 4)
        {
            BYTE& value = row[x / 2];
            value = static_cast<BYTE>((x & 1) ? ((value & 0xf0) | index) : ((value & 0x0f) | (index << 4)));
        }
        else
        {
            BYTE& value = row[x / 8]; const BYTE bit = static_cast<BYTE>(1u << (7 - (x & 7)));
            value = index ? static_cast<BYTE>(value | bit) : static_cast<BYTE>(value & ~bit);
        }
    }
    else if (depth == 24)
    {
        BYTE* pixel = row + static_cast<size_t>(x) * 3;
        pixel[0] = MiniGdi::Blue(color); pixel[1] = MiniGdi::Green(color); pixel[2] = MiniGdi::Red(color);
    }
    else
    {
        const DWORD value = PackDibChannel(MiniGdi::Red(color), masks[0]) |
            PackDibChannel(MiniGdi::Green(color), masks[1]) | PackDibChannel(MiniGdi::Blue(color), masks[2]) |
            PackDibChannel(MiniGdi::Alpha(color), masks[3]);
        if (depth == 16)
        {
            const WORD pixel = static_cast<WORD>(value);
            memcpy(row + static_cast<size_t>(x) * sizeof(pixel), &pixel, sizeof(pixel));
        }
        else memcpy(row + static_cast<size_t>(x) * sizeof(value), &value, sizeof(value));
    }
}

bool IsRleDib(const BITMAPINFOHEADER& header)
{
    return header.biCompression == BI_RLE4 || header.biCompression == BI_RLE8;
}

bool ReadDibDimensions(const BITMAPINFOHEADER* source, BITMAPINFOHEADER& header, int& height)
{
    if (!CopyGuestGdiBytes(&header, source, sizeof(header)) || header.biSize < sizeof(header) ||
        header.biWidth <= 0 || !header.biHeight || header.biHeight == (std::numeric_limits<LONG>::min)() ||
        header.biPlanes != 1)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return false; }
    height = std::abs(header.biHeight);
    constexpr size_t MaximumPixels = 256 * 1024 * 1024 / sizeof(MiniGdi::Color);
    if (static_cast<size_t>(header.biWidth) > MaximumPixels / height)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return false; }
    return true;
}

bool DecodeRleDib(const BITMAPINFOHEADER& header, const void* bits,
    const MiniGdi::Color* colors, size_t colorCount, MiniGdi::Surface& surface)
{
    const bool fourBit = header.biCompression == BI_RLE4;
    constexpr size_t MaximumEncodedBytes = 256 * 1024 * 1024;
    if (header.biHeight <= 0 || header.biBitCount != (fourBit ? 4 : 8) || !colorCount ||
        header.biSizeImage < 2 || header.biSizeImage > MaximumEncodedBytes)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return false; }
    try
    {
        std::vector<BYTE> input(header.biSizeImage);
        if (!CopyGuestGdiBytes(input.data(), bits, input.size()))
        { BridgeSetLastError(ERROR_NOACCESS); return false; }
        surface.Clear(colors[0]);
        size_t cursor = 0;
        int x = 0, row = 0;
        while (input.size() - cursor >= 2)
        {
            const unsigned length = input[cursor++];
            const unsigned value = input[cursor++];
            if (!length)
            {
                if (value == 1) return true;
                if (row >= surface.Height()) break;
                if (value == 0) { x = 0; ++row; continue; }
                if (value == 2)
                {
                    if (input.size() - cursor < 2) break;
                    const int moveX = input[cursor++];
                    const int moveY = input[cursor++];
                    if (moveX > surface.Width() - x || moveY >= surface.Height() - row) break;
                    x += moveX;
                    row += moveY;
                    continue;
                }
            }
            const unsigned count = length ? length : value;
            if (row >= surface.Height() || count > static_cast<unsigned>(surface.Width() - x)) break;
            const unsigned dataBytes = length ? 0 : fourBit ? (count + 1) / 2 : count;
            const unsigned paddedBytes = dataBytes + (dataBytes & 1);
            if (input.size() - cursor < paddedBytes) break;
            auto* output = surface.PixelAt(x, surface.Height() - 1 - row);
            for (unsigned i = 0; i < count; ++i)
            {
                const unsigned packed = length ? value : input[cursor + (fourBit ? i / 2 : i)];
                const unsigned index = fourBit ? ((packed >> ((i & 1) ? 0 : 4)) & 0xfu) : packed;
                if (index >= colorCount) { BridgeSetLastError(ERROR_INVALID_DATA); return false; }
                output[i] = colors[index];
            }
            x += static_cast<int>(count);
            cursor += paddedBytes;
        }
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return false; }
    BridgeSetLastError(ERROR_INVALID_DATA);
    return false;
}

UINT CopyDibToSurface(const BITMAPINFO* information, const void* bits,
    MiniGdi::Surface* surface, UINT start, UINT lines, UINT usage, const MiniGdi::Palette* palette)
{
    BITMAPINFOHEADER header{};
    int height = 0;
    if (!bits || !surface || !ReadDibDimensions(reinterpret_cast<const BITMAPINFOHEADER*>(information), header, height) ||
        start >= static_cast<UINT>(height) || !lines || (usage != DIB_RGB_COLORS && usage != DIB_PAL_COLORS)) return 0;
    const int width = header.biWidth;
    const unsigned depth = header.biBitCount;
    const bool rle = IsRleDib(header);
    if ((depth != 1 && depth != 4 && depth != 8 && depth != 16 && depth != 24 && depth != 32) ||
        (header.biCompression != BI_RGB && header.biCompression != BI_BITFIELDS && !rle) ||
        (header.biCompression == BI_BITFIELDS && depth != 16 && depth != 32) ||
        (rle && depth != (header.biCompression == BI_RLE4 ? 4u : 8u))) return 0;
    const size_t colorCount = depth <= 8 ? (header.biClrUsed ? header.biClrUsed : (1u << depth)) : 0;
    if (depth <= 8 && colorCount > (1u << depth)) return 0;
    MiniGdi::Color colors[256]{};
    const auto* metadata = reinterpret_cast<const BYTE*>(information);
    if (colorCount && usage == DIB_PAL_COLORS)
    {
        WORD indices[256]{};
        if (!CopyGuestGdiBytes(indices, metadata + header.biSize, colorCount * sizeof(WORD))) return 0;
        const auto entries = std::atomic_load(&(palette ? palette : &MiniGdi::DefaultPalette())->entries);
        for (size_t i = 0; i < colorCount; ++i)
        {
            const auto& entry = (*entries)[indices[i] % entries->size()];
            colors[i] = MiniGdi::MakeColor(entry.red, entry.green, entry.blue);
        }
    }
    else if (colorCount)
    {
        RGBQUAD paletteColors[256]{};
        if (!CopyGuestGdiBytes(paletteColors, metadata + header.biSize, colorCount * sizeof(RGBQUAD))) return 0;
        for (size_t i = 0; i < colorCount; ++i)
            colors[i] = MiniGdi::MakeColor(paletteColors[i].rgbRed, paletteColors[i].rgbGreen, paletteColors[i].rgbBlue);
    }
    const UINT copiedLines = (std::min)(lines, static_cast<UINT>(height) - start);
    const int copiedWidth = (std::min)(width, surface->Width());
    if (rle)
    {
        MiniGdi::Surface decoded;
        if (!decoded.Resize(width, height) || !DecodeRleDib(header, bits, colors, colorCount, decoded)) return 0;
        for (UINT row = 0; row < copiedLines; ++row)
        {
            const int y = height - 1 - static_cast<int>(start + row);
            if (auto* target = surface->PixelAt(0, y))
                std::copy_n(decoded.PixelAt(0, y), copiedWidth, target);
        }
        return copiedLines;
    }

    // Capture the masks and each scan line before decoding them.
    alignas(DWORD) BYTE captured[56]{};
    memcpy(captured, &header, sizeof(header));
    if (header.biCompression == BI_BITFIELDS)
    {
        const size_t maskBytes = header.biSize >= 56 ? 16 : 12;
        if (!CopyGuestGdiBytes(captured + sizeof(header), metadata + sizeof(header), maskBytes)) return 0;
    }
    const auto* info = reinterpret_cast<const BITMAPINFO*>(captured);
    const size_t stride = ((static_cast<size_t>(width) * depth + 31) / 32) * 4;
    try
    {
        std::vector<BYTE> rowBytes(stride);
        for (UINT row = 0; row < copiedLines; ++row)
        {
            const int scan = static_cast<int>(start + row);
            const int y = header.biHeight < 0 ? scan : height - 1 - scan;
            auto* target = surface->PixelAt(0, y);
            if (!target) continue;
            if (!CopyGuestGdiBytes(rowBytes.data(), static_cast<const BYTE*>(bits) + row * stride, stride)) return 0;
            for (int x = 0; x < copiedWidth; ++x)
            {
                if (colorCount)
                {
                    const unsigned index = DibPixelIndex(rowBytes.data(), x, depth);
                    if (index >= colorCount) return 0;
                    target[x] = colors[index];
                }
                else if (!ReadDibPixel(info, rowBytes.data(), x, target + x)) return 0;
            }
        }
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    return copiedLines;
}

HBRUSH CreatePackedDibBrush(const void* input, size_t available, UINT usage, ULONG_PTR source)
{
    if (usage != DIB_RGB_COLORS && usage != DIB_PAL_COLORS)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    const auto manager = CurrentManagerOrFail();
    if (!manager) return nullptr;

    constexpr size_t MaximumHeaderSize = 124;
    alignas(DWORD) BYTE metadata[MaximumHeaderSize + 256 * sizeof(RGBQUAD)]{};
    DWORD headerSize = 0;
    const auto* bytes = static_cast<const BYTE*>(input);
    if (!bytes || available < sizeof(headerSize))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    if (!CopyGuestGdiBytes(&headerSize, bytes, sizeof(headerSize)))
    { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
    const bool core = headerSize == sizeof(GuestBitmapCoreHeader);
    if (headerSize > available || (!core && headerSize != sizeof(BITMAPINFOHEADER) &&
        headerSize != 52 && headerSize != 56 && headerSize != 108 && headerSize != MaximumHeaderSize))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }

    auto* info = reinterpret_cast<BITMAPINFO*>(metadata);
    if (core)
    {
        GuestBitmapCoreHeader original{};
        if (!CopyGuestGdiBytes(&original, bytes, sizeof(original)))
        { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
        info->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info->bmiHeader.biWidth = original.width;
        info->bmiHeader.biHeight = original.height;
        info->bmiHeader.biPlanes = original.planes;
        info->bmiHeader.biBitCount = original.bitCount;
    }
    else if (!CopyGuestGdiBytes(metadata, bytes, headerSize))
    { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }

    const auto& header = info->bmiHeader;
    const unsigned depth = header.biBitCount;
    if (header.biWidth <= 0 || !header.biHeight || header.biHeight == (std::numeric_limits<LONG>::min)() ||
        header.biPlanes != 1 || (depth != 1 && depth != 4 && depth != 8 && depth != 16 && depth != 24 && depth != 32))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    const bool rle = IsRleDib(header);
    if (header.biCompression != BI_RGB && !rle &&
        (header.biCompression != BI_BITFIELDS || (depth != 16 && depth != 32)))
    { BridgeSetLastError(ERROR_NOT_SUPPORTED); return nullptr; }

    const unsigned defaultColors = depth <= 8 ? 1u << depth : 0;
    const bool paletteIndexed = usage == DIB_PAL_COLORS && defaultColors != 0;
    const size_t colors = header.biClrUsed ? header.biClrUsed : defaultColors;
    if (defaultColors && colors > defaultColors)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    const size_t externalMasks = headerSize == sizeof(BITMAPINFOHEADER) && header.biCompression == BI_BITFIELDS
        ? 3 * sizeof(DWORD) : 0;
    const size_t colorOffset = headerSize + externalMasks;
    const size_t colorBytes = colors * (paletteIndexed ? sizeof(WORD) : core ? 3 : sizeof(RGBQUAD));
    const size_t pixelOffset = colorOffset + colorBytes;
    const int width = header.biWidth, height = std::abs(header.biHeight);
    constexpr size_t MaximumPixels = 256 * 1024 * 1024 / sizeof(MiniGdi::Color);
    if (static_cast<size_t>(width) > MaximumPixels / height)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    const size_t stride = ((static_cast<size_t>(width) * depth + 31) / 32) * 4;
    const size_t pixelBytes = rle ? header.biSizeImage : stride * height;
    if (pixelOffset > available || pixelBytes > available - pixelOffset ||
        pixelOffset + pixelBytes > (std::numeric_limits<ULONG_PTR>::max)() - reinterpret_cast<ULONG_PTR>(bytes))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }

    if (externalMasks && !CopyGuestGdiBytes(metadata + headerSize, bytes + headerSize, externalMasks))
    { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
    if (header.biCompression == BI_BITFIELDS)
    {
        DWORD red = 0, green = 0, blue = 0, alpha = 0;
        if (!DibMasks(info, &red, &green, &blue, &alpha) || (red & green) || (red & blue) || (green & blue) ||
            (depth == 16 && ((red | green | blue) & 0xffff0000u)))
        { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    }
    WORD paletteIndices[256]{};
    if (paletteIndexed)
    {
        if (!CopyGuestGdiBytes(paletteIndices, bytes + colorOffset, colorBytes))
        { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
    }
    else if (defaultColors)
    {
        auto* palette = const_cast<RGBQUAD*>(DibPalette(info));
        if (core)
        {
            BYTE triples[256 * 3]{};
            if (!CopyGuestGdiBytes(triples, bytes + colorOffset, colorBytes))
            { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
            for (size_t i = 0; i < colors; ++i)
                palette[i] = {triples[i * 3], triples[i * 3 + 1], triples[i * 3 + 2], 0};
        }
        else if (!CopyGuestGdiBytes(palette, bytes + colorOffset, colorBytes))
        { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
    }

    try
    {
        MiniGdi::Surface surface;
        if (!surface.Resize(width, height))
        { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
        if (rle)
        {
            MiniGdi::Color decodedColors[256]{};
            const auto* palette = DibPalette(info);
            for (size_t i = 0; i < colors; ++i)
                decodedColors[i] = paletteIndexed ? paletteIndices[i] :
                    MiniGdi::MakeColor(palette[i].rgbRed, palette[i].rgbGreen, palette[i].rgbBlue);
            if (!DecodeRleDib(header, bytes + pixelOffset, decodedColors, colors, surface)) return nullptr;
        }
        else
        {
            std::vector<BYTE> row(stride);
            for (int y = 0; y < height; ++y)
            {
                if (!CopyGuestGdiBytes(row.data(), bytes + pixelOffset + static_cast<size_t>(y) * stride, stride))
                { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
                auto* target = surface.PixelAt(0, header.biHeight < 0 ? y : height - 1 - y);
                for (int x = 0; x < width; ++x)
                {
                    if (paletteIndexed)
                    {
                        const auto index = DibPixelIndex(row.data(), x, depth);
                        if (index >= colors)
                        { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
                        target[x] = paletteIndices[index];
                    }
                    else if (!ReadDibPixel(info, row.data(), x, target + x))
                    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
                }
            }
        }
        const auto brush = manager->Gdi().CreatePatternBrush(std::move(surface), source, false, true, paletteIndexed);
        BridgeSetLastError(brush == MiniGdi::InvalidObject ? ERROR_NOT_ENOUGH_MEMORY : ERROR_SUCCESS);
        return reinterpret_cast<HBRUSH>(ToGuestObject(brush));
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

HBRUSH WINAPI BridgeCreateDIBPatternBrushPt(const void* input, UINT usage)
{
    return CreatePackedDibBrush(input, (std::numeric_limits<size_t>::max)(), usage, reinterpret_cast<ULONG_PTR>(input));
}

HBRUSH WINAPI BridgeCreateDIBPatternBrush(HGLOBAL memory, UINT usage)
{
    const auto size = BridgeGlobalSize(memory);
    if (!size) return nullptr;
    const auto input = BridgeGlobalLock(memory);
    if (!input) return nullptr;
    const auto brush = CreatePackedDibBrush(input, size, usage, reinterpret_cast<ULONG_PTR>(memory));
    const DWORD error = BridgeGetLastError();
    BridgeGlobalUnlock(memory);
    BridgeSetLastError(error);
    return brush;
}

UINT WINAPI BridgeGetDIBColorTable(HDC dc, UINT start, UINT count, RGBQUAD* output)
{
    const auto manager = CurrentManagerOrFail();
    auto* surface = manager ? manager->Gdi().GetSurface(FromGuestDc(dc)) : nullptr;
    if (!surface || !surface->Indexed().Active() || !output) return 0;
    MiniGdi::Color values[256]{};
    count = surface->Indexed().GetColors(start, values, count);
    if (count && !CopyGuestGdiBytes(output, values, count * sizeof(RGBQUAD)))
    { BridgeSetLastError(ERROR_NOACCESS); return 0; }
    return count;
}

UINT WINAPI BridgeSetDIBColorTable(HDC dc, UINT start, UINT count, const RGBQUAD* input)
{
    const auto manager = CurrentManagerOrFail();
    auto* surface = manager ? manager->Gdi().GetSurface(FromGuestDc(dc)) : nullptr;
    if (!surface || !surface->Indexed().Active() || !input) return 0;
    MiniGdi::Color values[256]{};
    count = surface->Indexed().Available(start, count);
    if (count && !CopyGuestGdiBytes(values, input, count * sizeof(RGBQUAD)))
    { BridgeSetLastError(ERROR_NOACCESS); return 0; }
    return surface->Indexed().SetColors(start, values, count, surface->Data());
}

HBITMAP WINAPI BridgeCreateDIBSection(HDC, const BITMAPINFO* information, UINT usage,
    void** bits, HANDLE section, DWORD offset)
{
    if (bits) *bits = nullptr;
    if (!information || !bits)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    BITMAPINFOHEADER header{};
    if (!CopyGuestGdiBytes(&header, information, sizeof(header)))
    { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
    if (header.biSize < sizeof(BITMAPINFOHEADER) || header.biWidth <= 0 ||
        header.biHeight == 0 || header.biHeight == (std::numeric_limits<LONG>::min)() ||
        header.biPlanes != 1 || usage != DIB_RGB_COLORS)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    // Keep the zero-copy 32-bit path. Indexed sections have stable, packed
    // storage synchronized with MiniGdi at the next use of the DC or bitmap.
    const bool indexed = header.biCompression == BI_RGB &&
        (header.biBitCount == 1 || header.biBitCount == 4 || header.biBitCount == 8);
    if (!indexed && (header.biBitCount != 32 ||
        (header.biCompression != BI_RGB && header.biCompression != BI_BITFIELDS)))
    {
        BridgeSetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }

    // Section-backed DIBs need mapped-section lifetime/offset semantics.  A
    // private DIB section is fully supported; rejecting the other form avoids
    // returning a pointer unrelated to the caller's mapping.
    if (section != nullptr || offset != 0)
    {
        BridgeSetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }

    const int width = header.biWidth;
    const int height = header.biHeight < 0 ? -header.biHeight : header.biHeight;
    const std::uint64_t pixelCount = static_cast<std::uint64_t>(width) *
        static_cast<std::uint64_t>(height);
    constexpr std::uint64_t MaximumDibBytes = 256ull * 1024ull * 1024ull;
    if (pixelCount > MaximumDibBytes / sizeof(MiniGdi::Color))
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    MiniGdi::BitmapFormat format;
    format.bitsPerPixel = header.biBitCount;
    format.dibHeight = header.biHeight;
    format.dibCompression = header.biCompression;
    MiniGdi::Color colors[256]{};
    unsigned count = 0;
    if (indexed)
    {
        const unsigned limit = 1u << header.biBitCount;
        count = header.biClrUsed ? header.biClrUsed : limit;
        if (count > limit || (header.biSize != sizeof(header) && header.biSize != 52 &&
            header.biSize != 56 && header.biSize != 108 && header.biSize != 124))
        { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
        if (!CopyGuestGdiBytes(colors, reinterpret_cast<const BYTE*>(information) + header.biSize,
            count * sizeof(RGBQUAD)))
        { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
    }
    if (header.biCompression == BI_BITFIELDS)
    {
        const auto* masks = reinterpret_cast<const DWORD*>(reinterpret_cast<const BYTE*>(information) + sizeof(BITMAPINFOHEADER));
        DWORD values[3]{};
        if (!CopyGuestGdiBytes(values, masks, sizeof(values)))
        { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
        format.redMask = values[0]; format.greenMask = values[1]; format.blueMask = values[2];
    }
    const auto object = manager->Gdi().CreateBitmap(width, height, MiniGdi::Transparent, format);
    const auto bitmap = reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(object));
    MiniGdi::Surface* surface = manager->Gdi().GetBitmapSurface(object);
    if (!surface)
    {
        if (bitmap) BridgeDeleteObject(bitmap);
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    if (indexed && !surface->Indexed().Create(width, height, header.biBitCount, colors, count, surface->Data()))
    {
        BridgeDeleteObject(bitmap);
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    *bits = indexed ? static_cast<void*>(surface->Indexed().Bits()) : static_cast<void*>(surface->Data());
    BridgeSetLastError(ERROR_SUCCESS);
    return bitmap;
}

BOOL WINAPI BridgeGdiFlush()
{
    const auto manager = CurrentManagerOrFail();
    if (manager) manager->Gdi().FlushIndexedDibs();
    return TRUE;
}

int WINAPI BridgeSetDIBits(HDC dc, HBITMAP bitmap, UINT start, UINT lines,
    const void* bits, const BITMAPINFO* information, UINT usage)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Surface* surface = manager
        ? manager->Gdi().GetBitmapSurface(FromGuestObject(bitmap)) : nullptr;
    if (!surface) return 0;
    return static_cast<int>(CopyDibToSurface(information, bits, surface, start, lines, usage,
        manager->Gdi().GetPalette(FromGuestDc(dc))));
}

HBITMAP WINAPI BridgeCreateDIBitmap(HDC dc, const BITMAPINFOHEADER* description, DWORD flags,
    const void* bits, const BITMAPINFO* information, UINT usage)
{
    constexpr DWORD InitializeBitmap = 4; // CBM_INIT
    const auto manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    MiniGdi::DcHandle handle = MiniGdi::InvalidDc;
    if ((dc && !HasValidDc(manager, dc, &handle)) || (flags & ~InitializeBitmap) || usage > DIB_PAL_COLORS)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    BITMAPINFOHEADER header{};
    int height = 0;
    if (!ReadDibDimensions(description, header, height)) return nullptr;
    auto& gdi = manager->Gdi();
    MiniGdi::BitmapFormat format;
    if (gdi.IsMemoryDc(handle))
    {
        MiniGdi::BitmapFormat selected;
        if (!gdi.GetBitmapFormat(gdi.GetCurrentObject(handle, MiniGdi::ObjectKind::Bitmap), &selected)) return nullptr;
        format.bitsPerPixel = selected.bitsPerPixel;
    }
    const auto bitmap = gdi.CreateBitmap(header.biWidth, height, MiniGdi::Transparent, format);
    if (bitmap == MiniGdi::InvalidObject)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    if ((flags & InitializeBitmap) && bits)
    {
        auto* surface = gdi.GetBitmapSurface(bitmap);
        if (!CopyDibToSurface(information, bits, surface, 0, static_cast<UINT>(height), usage, gdi.GetPalette(handle)))
        { gdi.DeleteObject(bitmap); return nullptr; }
        if (format.bitsPerPixel == 1)
            for (size_t i = 0; i < static_cast<size_t>(header.biWidth) * height; ++i)
                surface->Data()[i] = MiniGdi::MonochromeBit(surface->Data()[i]) ? MiniGdi::OpaqueWhite : MiniGdi::OpaqueBlack;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HBITMAP>(ToGuestObject(bitmap));
}

const std::array<MiniGdi::PaletteEntry, 256>& DibHalftonePalette()
{
    static const auto entries = []
    {
        std::array<MiniGdi::PaletteEntry, 256> result{};
        const auto& stock = *MiniGdi::DefaultPalette().entries;
        std::copy_n(stock.begin(), 10, result.begin());
        std::copy_n(stock.begin() + 10, 10, result.begin() + 246);
        for (unsigned index = 10; index < 246; ++index)
        {
            result[index] = {static_cast<BYTE>((index & 7) << 5),
                static_cast<BYTE>((index & 0x38) << 2), static_cast<BYTE>(index & 0xc0), 0};
        }
        return result;
    }();
    return entries;
}

int WINAPI BridgeGetDIBits(HDC dc, HBITMAP bitmap, UINT start, UINT lines,
    void* bits, BITMAPINFO* information, UINT usage)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !information || usage > DIB_PAL_COLORS) return 0;
    const auto& gdi = manager->Gdi();
    const auto object = FromGuestObject(bitmap);
    const auto* surface = gdi.GetBitmapSurface(object);
    MiniGdi::BitmapFormat format;
    if (!surface || !gdi.GetBitmapFormat(object, &format)) return 0;

    DWORD headerSize = 0;
    if (!CopyGuestGdiBytes(&headerSize, information, sizeof(headerSize))) return 0;
    const bool core = headerSize == sizeof(GuestBitmapCoreHeader);
    BITMAPINFOHEADER header{};
    if (core)
    {
        GuestBitmapCoreHeader input{};
        if (!CopyGuestGdiBytes(&input, information, sizeof(input))) return 0;
        header.biWidth = input.width;
        header.biHeight = input.height;
        header.biBitCount = input.bitCount;
    }
    else if ((headerSize != sizeof(header) && headerSize != 52 && headerSize != 56 && headerSize != 108 && headerSize != 124) ||
        !CopyGuestGdiBytes(&header, information, sizeof(header))) return 0;

    const bool nativeFormat = !header.biBitCount;
    if (nativeFormat)
    {
        if ((bits && lines) || header.biWidth < 0) return 0;
        header.biWidth = surface->Width();
        header.biHeight = !core && format.dibHeight < 0 ? -surface->Height() : surface->Height();
        header.biBitCount = static_cast<WORD>(format.bitsPerPixel);
        header.biCompression = format.dibHeight ? format.dibCompression :
            (header.biBitCount == 16 || header.biBitCount == 32 ? BI_BITFIELDS : BI_RGB);
        header.biXPelsPerMeter = header.biYPelsPerMeter = 0;
    }
    const unsigned depth = header.biBitCount;
    if (header.biWidth <= 0 || !header.biHeight || header.biHeight == (std::numeric_limits<LONG>::min)() ||
        (depth != 1 && depth != 4 && depth != 8 && depth != 16 && depth != 24 && depth != 32) ||
        (header.biCompression != BI_RGB && (header.biCompression != BI_BITFIELDS || (depth != 16 && depth != 32))))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    const int outputHeight = std::abs(header.biHeight);
    const size_t stride = ((static_cast<size_t>(header.biWidth) * depth + 31) / 32) * 4;
    if (stride > (std::numeric_limits<DWORD>::max)() / static_cast<size_t>(outputHeight))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }

    const unsigned colors = depth <= 8 ? 1u << depth : 0;
    header.biPlanes = 1;
    header.biSizeImage = static_cast<DWORD>(stride * outputHeight);
    header.biClrUsed = nativeFormat ? colors : 0;
    header.biClrImportant = colors;
    if (core)
    {
        if (header.biWidth > 0xffff || outputHeight > 0xffff) return 0;
        const GuestBitmapCoreHeader result{headerSize, static_cast<WORD>(header.biWidth),
            static_cast<WORD>(outputHeight), 1, header.biBitCount};
        if (!CopyGuestGdiBytes(information, &result, sizeof(result))) return 0;
    }
    else if (!CopyGuestGdiBytes(information, &header, sizeof(header))) return 0;
    if (nativeFormat) return 1;

    auto* table = reinterpret_cast<BYTE*>(information) + headerSize;
    DWORD masks[4]{0xff0000, 0x00ff00, 0x0000ff, 0};
    if (depth == 16)
    {
        masks[0] = header.biCompression == BI_BITFIELDS ? 0xf800 : 0x7c00;
        masks[1] = header.biCompression == BI_BITFIELDS ? 0x07e0 : 0x03e0;
        masks[2] = 0x001f;
    }
    if (header.biCompression == BI_BITFIELDS)
    {
        if (format.dibCompression == BI_BITFIELDS && format.bitsPerPixel == depth &&
            format.redMask && format.greenMask && format.blueMask)
        {
            masks[0] = format.redMask;
            masks[1] = format.greenMask;
            masks[2] = format.blueMask;
        }
        auto* outputMasks = reinterpret_cast<BYTE*>(information) + sizeof(header);
        if (!CopyGuestGdiBytes(outputMasks, masks, (headerSize >= 56 ? 4 : 3) * sizeof(DWORD))) return 0;
    }
    else if (depth == 32) masks[3] = 0xff000000u;

    RGBQUAD palette[256]{};
    if (colors)
    {
        const auto toQuad = [](const MiniGdi::PaletteEntry& entry) { return RGBQUAD{entry.blue, entry.green, entry.red, 0}; };
        if (usage == DIB_PAL_COLORS)
        {
            const auto* selected = gdi.GetPalette(FromGuestDc(dc));
            const auto entries = std::atomic_load(&(selected ? selected : &MiniGdi::DefaultPalette())->entries);
            WORD lookup[256]{};
            for (unsigned i = 0; i < colors; ++i)
            {
                lookup[i] = static_cast<WORD>(i % entries->size());
                palette[i] = toQuad((*entries)[lookup[i]]);
            }
            if (!CopyGuestGdiBytes(table, lookup, colors * sizeof(WORD))) return 0;
        }
        else
        {
            const auto& defaults = *MiniGdi::DefaultPalette().entries;
            if (surface->Indexed().Active() && format.bitsPerPixel == depth)
            {
                MiniGdi::Color values[256]{};
                surface->Indexed().GetColors(0, values, colors);
                memcpy(palette, values, colors * sizeof(RGBQUAD));
            }
            else if (depth == 1) palette[1] = {255, 255, 255, 0};
            else if (depth == 4)
            {
                constexpr unsigned ega[] = {0, 1, 2, 3, 4, 5, 6, 12, 7, 13, 14, 15, 16, 17, 18, 19};
                for (unsigned i = 0; i < colors; ++i) palette[i] = toQuad(defaults[ega[i]]);
            }
            else std::transform(DibHalftonePalette().begin(), DibHalftonePalette().end(), palette, toQuad);
            if (core)
            {
                BYTE triples[256 * 3]{};
                for (unsigned i = 0; i < colors; ++i) memcpy(triples + i * 3, &palette[i], 3);
                if (!CopyGuestGdiBytes(table, triples, colors * 3)) return 0;
            }
            else if (!CopyGuestGdiBytes(table, palette, colors * sizeof(RGBQUAD))) return 0;
        }
    }
    if (!bits || !lines) return 1;
    const auto height = static_cast<UINT>((std::min)(outputHeight, surface->Height()));
    if (start >= height) return 0;
    const UINT copied = (std::min)(lines, height - start);
    const UINT firstY = height - start - copied;
    const int width = (std::min)(static_cast<int>(header.biWidth), surface->Width());
    constexpr size_t MaximumRowBytes = 256 * 1024 * 1024;
    if (stride > MaximumRowBytes) return 0;
    try
    {
        std::vector<BYTE> row(stride);
        for (UINT y = 0; y < copied; ++y)
        {
            std::fill(row.begin(), row.end(), BYTE{});
            const auto sourceY = header.biHeight < 0 ? firstY + y : height - 1 - start - y;
            if (surface->Indexed().Active() && format.bitsPerPixel == depth &&
                usage == DIB_RGB_COLORS && header.biWidth == surface->Width())
            {
                const auto physicalY = format.dibHeight < 0 ? sourceY : surface->Height() - 1 - sourceY;
                memcpy(row.data(), surface->Indexed().Bits() + physicalY * stride, stride);
            }
            else
            {
                const auto* pixels = surface->PixelAt(0, static_cast<int>(sourceY));
                for (int x = 0; x < width; ++x) WriteDibPixel(depth, masks, palette, colors, row.data(), x, pixels[x]);
            }
            if (!CopyGuestGdiBytes(static_cast<BYTE*>(bits) + y * stride, row.data(), stride))
            { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        }
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    return static_cast<int>(copied);
}

int WINAPI BridgeStretchDIBits(HDC destination, int x, int y, int width, int height,
    int sourceX, int sourceY, int sourceWidth, int sourceHeight, const void* bits,
    const BITMAPINFO* information, UINT usage, DWORD operation)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Surface* output = manager ? manager->Gdi().GetSurface(FromGuestDc(destination)) : nullptr;
    if (!output) return GDI_ERROR;
    BITMAPINFOHEADER header{};
    int bitmapHeight = 0;
    if (!ReadDibDimensions(reinterpret_cast<const BITMAPINFOHEADER*>(information), header, bitmapHeight)) return GDI_ERROR;
    MiniGdi::Surface source;
    if (!source.Resize(header.biWidth, bitmapHeight) || !CopyDibToSurface(information, bits, &source, 0,
        static_cast<UINT>(bitmapHeight), usage, manager->Gdi().GetPalette(FromGuestDc(destination)))) return GDI_ERROR;
    const auto destinationState = DcState(destination);
    const POINT destinationFirst = LogicalToDevicePoint(destinationState, x, y);
    const POINT destinationSecond = LogicalToDevicePoint(
        destinationState, x + width, y + height);
    const bool mirrorX = (destinationSecond.x < destinationFirst.x) != (sourceWidth < 0);
    const bool mirrorY = (destinationSecond.y < destinationFirst.y) != (sourceHeight < 0);
    x = (std::min)(destinationFirst.x, destinationSecond.x);
    y = (std::min)(destinationFirst.y, destinationSecond.y);
    width = (std::abs)(destinationSecond.x - destinationFirst.x);
    height = (std::abs)(destinationSecond.y - destinationFirst.y);
    if (width == 0 || height == 0) return 0;
    MiniGdi::Region clip;
    manager->Gdi().GetClipRegion(FromGuestDc(destination), &clip);
    MiniGdi::BrushPaint paint;
    manager->Gdi().GetBrushPaint(FromGuestDc(destination), &paint);
    const int sourceBaseX = sourceWidth < 0 ? sourceX + sourceWidth : sourceX;
    const int sourceBaseY = sourceHeight < 0 ? sourceY + sourceHeight : sourceY;
    for (int dy = 0; dy < height; ++dy) for (int dx = 0; dx < width; ++dx)
    {
        const int tx = x + dx, ty = y + dy;
        if (!clip.Contains({ tx, ty })) continue;
        const int sampleColumn = mirrorX ? width - 1 - dx : dx;
        const int sampleRow = mirrorY ? height - 1 - dy : dy;
        const MiniGdi::Color* pixel = source.PixelAt(sourceBaseX + sampleColumn * (std::abs)(sourceWidth) / width,
            sourceBaseY + sampleRow * (std::abs)(sourceHeight) / height);
        MiniGdi::Color* target = output->PixelAt(tx, ty);
        if (!target) continue;
        const MiniGdi::Color sourcePixel = pixel ? *pixel : MiniGdi::Transparent;
        *target = ApplyRasterOperation(operation, sourcePixel, *target, paint.Sample(tx, ty));
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return height;
}

int WINAPI BridgeSetDIBitsToDevice(HDC destination, int x, int y, DWORD width,
    DWORD height, int sourceX, int sourceY, UINT startScan, UINT scanLines,
    const void* bits, const BITMAPINFO* information, UINT colorUse)
{
    if (!information || !bits || colorUse > DIB_PAL_COLORS ||
        width > static_cast<DWORD>((std::numeric_limits<int>::max)()) ||
        height > static_cast<DWORD>((std::numeric_limits<int>::max)()))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Surface* output = manager
        ? manager->Gdi().GetSurface(FromGuestDc(destination)) : nullptr;
    if (!output) { BridgeSetLastError(ERROR_INVALID_HANDLE); return 0; }
    BITMAPINFOHEADER header{};
    int bitmapHeight = 0;
    if (!ReadDibDimensions(reinterpret_cast<const BITMAPINFOHEADER*>(information), header, bitmapHeight)) return 0;
    MiniGdi::Surface source;
    if (!source.Resize(header.biWidth, bitmapHeight)) return 0;
    const UINT copiedLines = CopyDibToSurface(information, bits, &source, startScan, scanLines, colorUse,
        manager->Gdi().GetPalette(FromGuestDc(destination)));
    if (!copiedLines) return 0;
    const auto state = DcState(destination);
    const POINT first = LogicalToDevicePoint(state, x, y);
    const POINT second = LogicalToDevicePoint(state,
        SaturateToLong(static_cast<long long>(x) + width),
        SaturateToLong(static_cast<long long>(y) + height));
    const int destinationX = (std::min)(first.x, second.x);
    const int destinationY = (std::min)(first.y, second.y);
    const int destinationWidth = (std::abs)(second.x - first.x);
    const int destinationHeight = (std::abs)(second.y - first.y);
    MiniGdi::Region clip;
    manager->Gdi().GetClipRegion(FromGuestDc(destination), &clip);
    const int availableLines = (std::min)(destinationHeight,
        static_cast<int>(copiedLines));
    for (int row = 0; row < availableLines; ++row)
    {
        for (int column = 0; column < destinationWidth; ++column)
        {
            const int targetX = destinationX + column;
            const int targetY = destinationY + row;
            if (!clip.Contains({ targetX, targetY })) continue;
            const MiniGdi::Color* sourcePixel = source.PixelAt(
                sourceX + column, sourceY + static_cast<int>(startScan) + row);
            MiniGdi::Color* target = output->PixelAt(targetX, targetY);
            if (sourcePixel && target) *target = *sourcePixel;
        }
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return availableLines;
}

int WINAPI BridgeStartPage(HDC) { BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return SP_ERROR; }
int WINAPI BridgeStartDocW(HDC, const void*) { BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return SP_ERROR; }
int WINAPI BridgeSetAbortProc(HDC, GuestAbortProc) { BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return SP_ERROR; }
int WINAPI BridgeEndDoc(HDC) { BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return SP_ERROR; }
int WINAPI BridgeAbortDoc(HDC) { BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return SP_ERROR; }
int WINAPI BridgeEndPage(HDC) { BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return SP_ERROR; }

BOOL WINAPI BridgeLPtoDP(HDC dc, LPPOINT points, int count)
{
    if (!points || count < 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    const auto state = DcState(dc);
    for (int index = 0; index < count; ++index)
        points[index] = LogicalToDevicePoint(state, points[index].x, points[index].y);
    return TRUE;
}

BOOL WINAPI BridgeSetWindowExtEx(HDC dc, int x, int y, LPSIZE previous)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (previous) *previous = state.windowExtent;
    if (x == 0 || y == 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (state.mapMode == MM_ISOTROPIC || state.mapMode == MM_ANISOTROPIC)
        state.windowExtent = { x, y };
    return TRUE;
}

BOOL WINAPI BridgeGetWindowExtEx(HDC dc, LPSIZE extent)
{
    if (!extent) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    *extent = DcState(dc).windowExtent;
    return TRUE;
}

BOOL WINAPI BridgeSetViewportExtEx(HDC dc, int x, int y, LPSIZE previous)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (previous) *previous = state.viewportExtent;
    if (x == 0 || y == 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (state.mapMode == MM_ISOTROPIC || state.mapMode == MM_ANISOTROPIC)
        state.viewportExtent = { x, y };
    return TRUE;
}

BOOL WINAPI BridgeGetViewportExtEx(HDC dc, LPSIZE extent)
{
    if (!extent) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    *extent = DcState(dc).viewportExtent;
    return TRUE;
}

int WINAPI BridgeSetMapMode(HDC dc, int mode)
{
    if (mode < MM_TEXT || mode > MM_ANISOTROPIC)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    const int previous = state.mapMode;
    state.mapMode = mode;
    if (mode <= MM_TWIPS)
        SetFixedMapModeExtents(&state, mode);
    return previous;
}

int WINAPI BridgeGetMapMode(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return 0;
    return DcState(dc).mapMode;
}

int WINAPI BridgeSetGraphicsMode(HDC dc, int mode)
{
    if (mode != GM_COMPATIBLE && mode != GM_ADVANCED)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (mode == GM_COMPATIBLE && (state.worldTransform.eM11 != 1.0f ||
        state.worldTransform.eM12 != 0.0f || state.worldTransform.eM21 != 0.0f ||
        state.worldTransform.eM22 != 1.0f || state.worldTransform.eDx != 0.0f ||
        state.worldTransform.eDy != 0.0f))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    const int previous = state.graphicsMode;
    state.graphicsMode = mode;
    return previous;
}

int WINAPI BridgeGetGraphicsMode(HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return 0;
    return DcState(dc).graphicsMode;
}

BOOL WINAPI BridgeGetWorldTransform(HDC dc, XFORM* transform)
{
    if (!transform) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    *transform = DcState(dc).worldTransform;
    return TRUE;
}

BOOL WINAPI BridgeSetWorldTransform(HDC dc, const XFORM* transform)
{
    if (!transform) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    const double determinant = static_cast<double>(transform->eM11) * transform->eM22 -
        static_cast<double>(transform->eM12) * transform->eM21;
    if (!std::isfinite(determinant) || !std::isfinite(transform->eDx) ||
        !std::isfinite(transform->eDy) || std::abs(determinant) <= 1.0e-12)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (state.graphicsMode != GM_ADVANCED)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    state.worldTransform = *transform;
    return TRUE;
}

XFORM MultiplyTransforms(const XFORM& left, const XFORM& right)
{
    XFORM result{};
    result.eM11 = left.eM11 * right.eM11 + left.eM12 * right.eM21;
    result.eM12 = left.eM11 * right.eM12 + left.eM12 * right.eM22;
    result.eM21 = left.eM21 * right.eM11 + left.eM22 * right.eM21;
    result.eM22 = left.eM21 * right.eM12 + left.eM22 * right.eM22;
    result.eDx = left.eDx * right.eM11 + left.eDy * right.eM21 + right.eDx;
    result.eDy = left.eDx * right.eM12 + left.eDy * right.eM22 + right.eDy;
    return result;
}

BOOL WINAPI BridgeCombineTransform(XFORM* result, const XFORM* first, const XFORM* second)
{
    if (!result || !first || !second)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const XFORM combined = MultiplyTransforms(*first, *second);
    const double determinant = static_cast<double>(combined.eM11) * combined.eM22 -
        static_cast<double>(combined.eM12) * combined.eM21;
    if (!std::isfinite(determinant) || !std::isfinite(combined.eDx) ||
        !std::isfinite(combined.eDy) || std::abs(determinant) <= 1.0e-12)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *result = combined;
    return TRUE;
}

BOOL WINAPI BridgeModifyWorldTransform(HDC dc, const XFORM* transform, DWORD mode)
{
    constexpr DWORD Identity = 1, LeftMultiply = 2, RightMultiply = 3;
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->Gdi().HasDc(FromGuestDc(dc))) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)];
    if (state.graphicsMode != GM_ADVANCED)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const XFORM identity{ 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
    XFORM candidate = state.worldTransform;
    if (mode == Identity) candidate = identity;
    else if (!transform) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    else if (mode == LeftMultiply)
        candidate = MultiplyTransforms(*transform, state.worldTransform);
    else if (mode == RightMultiply)
        candidate = MultiplyTransforms(state.worldTransform, *transform);
    else { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const double determinant = static_cast<double>(candidate.eM11) * candidate.eM22 -
        static_cast<double>(candidate.eM12) * candidate.eM21;
    if (!std::isfinite(determinant) || !std::isfinite(candidate.eDx) ||
        !std::isfinite(candidate.eDy) || std::abs(determinant) <= 1.0e-12)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    state.worldTransform = candidate;
    return TRUE;
}

int WINAPI BridgeEnumFontsW(
    HDC dc, LPCWSTR faceName, GuestFontEnumProcW callback, LPARAM parameter)
{
    LOGFONTW font = {};
    wcscpy_s(font.lfFaceName, faceName && *faceName ? faceName : L"Segoe UI");
    font.lfCharSet = DEFAULT_CHARSET;
    return BridgeEnumFontFamiliesExW(dc, &font, callback, parameter, 0);
}

DWORD WINAPI BridgeGetGlyphIndicesW(HDC dc, LPCWSTR text, int count, LPWORD glyphs, DWORD)
{
    if (count < 0 || (!text && count) || (!glyphs && count)) return GDI_ERROR;
    GuestWindowManager* manager = CurrentManagerOrFail(); MiniGdi::Font font{};
    if (!manager || !manager->Gdi().GetSelectedFont(FromGuestDc(dc), &font) ||
        !DirectWriteText::MapGlyphs(font, text, static_cast<size_t>(count), glyphs)) return GDI_ERROR;
    return static_cast<DWORD>(count);
}

BOOL WINAPI BridgeGetCharABCWidthsW(HDC dc, UINT first, UINT last, GuestAbc* widths)
{
    if (!widths || last < first || static_cast<unsigned long long>(last) - first + 1 > 65536) return FALSE;
    GuestWindowManager* manager = CurrentManagerOrFail(); MiniGdi::Font font{};
    if (!manager || !manager->Gdi().GetSelectedFont(FromGuestDc(dc), &font)) return FALSE;
    const size_t count = static_cast<size_t>(last - first) + 1;
    std::vector<wchar_t> characters(count); std::vector<WORD> glyphs(count);
    std::vector<DirectWriteText::GlyphMetrics> metrics(count);
    for (size_t index = 0; index < count; ++index) characters[index] = static_cast<wchar_t>(first + index);
    if (!DirectWriteText::MapGlyphs(font, characters.data(), count, glyphs.data()) ||
        !DirectWriteText::GetGlyphMetrics(font, glyphs.data(), count, metrics.data())) return FALSE;
    for (size_t index = 0; index < count; ++index)
    {
        widths[index].abcA = metrics[index].leftSideBearing;
        widths[index].abcB = static_cast<UINT>((std::max)(0, metrics[index].advanceWidth -
            metrics[index].leftSideBearing - metrics[index].rightSideBearing));
        widths[index].abcC = metrics[index].rightSideBearing;
    }
    return TRUE;
}

BOOL WINAPI BridgeGetCharWidth32W(HDC dc, UINT first, UINT last, LPINT widths)
{
    if (!widths || last < first) return FALSE;
    const size_t count = static_cast<size_t>(last - first) + 1;
    std::vector<GuestAbc> abc(count);
    if (!BridgeGetCharABCWidthsW(dc, first, last, abc.data())) return FALSE;
    for (size_t index = 0; index < count; ++index)
        widths[index] = abc[index].abcA + static_cast<int>(abc[index].abcB) + abc[index].abcC;
    return TRUE;
}

DWORD WINAPI BridgeGetGlyphOutlineW(HDC dc, UINT character, UINT format,
    GuestGlyphMetrics* output, DWORD bufferSize, LPVOID buffer, const void*)
{
    constexpr UINT GlyphIndexFlag = 0x0080u;
    if (!output) return GDI_ERROR;
    GuestWindowManager* manager = CurrentManagerOrFail(); MiniGdi::Font font{};
    if (!manager || !manager->Gdi().GetSelectedFont(FromGuestDc(dc), &font)) return GDI_ERROR;
    WORD glyph = static_cast<WORD>(character);
    if ((format & GlyphIndexFlag) == 0)
    {
        const wchar_t value = static_cast<wchar_t>(character);
        if (!DirectWriteText::MapGlyphs(font, &value, 1, &glyph)) return GDI_ERROR;
    }
    DirectWriteText::GlyphMetrics metric{};
    if (!DirectWriteText::GetGlyphMetrics(font, &glyph, 1, &metric)) return GDI_ERROR;
    output->blackBoxX = static_cast<UINT>((std::max)(0, metric.advanceWidth - metric.leftSideBearing - metric.rightSideBearing));
    output->blackBoxY = static_cast<UINT>((std::max)(0, metric.advanceHeight - metric.topSideBearing - metric.bottomSideBearing));
    output->glyphOrigin = { metric.leftSideBearing, metric.verticalOriginY - metric.topSideBearing };
    output->cellIncrementX = static_cast<short>(metric.advanceWidth);
    output->cellIncrementY = 0;
    if ((format & 0x7fu) == GGO_METRICS) return 0;
    UNREFERENCED_PARAMETER(bufferSize); UNREFERENCED_PARAMETER(buffer);
    BridgeSetLastError(ERROR_NOT_SUPPORTED); return GDI_ERROR;
}

DWORD WINAPI BridgeGetCharacterPlacementW(HDC dc, LPCWSTR text, int count,
    int maximumExtent, GuestCharacterPlacementResultsW* results, DWORD)
{
    if (!results || results->structureSize < sizeof(GuestCharacterPlacementResultsW) ||
        count < 0 || (!text && count))
        return 0;
    GuestWindowManager* manager = CurrentManagerOrFail(); MiniGdi::Font font{};
    if (!manager || !manager->Gdi().GetSelectedFont(FromGuestDc(dc), &font)) return 0;
    const size_t capacity = (std::min)(static_cast<size_t>(count), static_cast<size_t>(results->glyphCount));
    std::vector<WORD> glyphs(static_cast<size_t>(count));
    std::vector<DirectWriteText::GlyphMetrics> metrics(static_cast<size_t>(count));
    if (!DirectWriteText::MapGlyphs(font, text, static_cast<size_t>(count), glyphs.data()) ||
        !DirectWriteText::GetGlyphMetrics(font, glyphs.data(), static_cast<size_t>(count), metrics.data())) return 0;
    int x = 0; size_t fit = 0;
    for (size_t index = 0; index < capacity; ++index)
    {
        if (results->outputString) results->outputString[index] = text[index];
        if (results->order) results->order[index] = static_cast<UINT>(index);
        if (results->advances) results->advances[index] = metrics[index].advanceWidth;
        if (results->caretPositions) results->caretPositions[index] = x;
        if (results->classes) results->classes[index] = 0;
        if (results->glyphs) results->glyphs[index] = static_cast<wchar_t>(glyphs[index]);
        x += metrics[index].advanceWidth;
        if (maximumExtent <= 0 || x <= maximumExtent) fit = index + 1;
    }
    results->glyphCount = static_cast<UINT>(capacity);
    results->maximumFit = static_cast<int>(fit);
    MiniGdi::FontMetrics fontMetrics{}; manager->Gdi().GetSelectedFontMetrics(FromGuestDc(dc), &fontMetrics);
    return MAKELONG((std::min)(x, 0xffff), (std::min)(fontMetrics.height, 0xffff));
}

HPALETTE StoreGuestPalette(std::shared_ptr<const std::vector<MiniGdi::PaletteEntry>> entries)
{
    auto value = std::make_shared<MiniGdi::Palette>();
    value->entries = std::move(entries);
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    value->handle = ++g_nextPalette;
    const auto token = value->handle;
    g_palettes.emplace(token, std::move(value));
    return reinterpret_cast<HPALETTE>(token);
}

HPALETTE WINAPI BridgeCreatePalette(const LOGPALETTE* palette)
{
    WORD header[2]{};
    if (!CopyGuestGdiBytes(header, palette, sizeof(header)) || !header[1])
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    try
    {
        auto entries = std::make_shared<std::vector<MiniGdi::PaletteEntry>>(header[1]);
        if (!CopyGuestGdiBytes(entries->data(), reinterpret_cast<const BYTE*>(palette) + sizeof(header),
            entries->size() * sizeof(PALETTEENTRY)))
        { BridgeSetLastError(ERROR_NOACCESS); return nullptr; }
        return StoreGuestPalette(std::move(entries));
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

HPALETTE WINAPI BridgeCreateHalftonePalette(HDC dc)
{
    if (dc && !HasValidDc(CurrentManagerOrFail(), dc, nullptr))
    { BridgeSetLastError(ERROR_INVALID_HANDLE); return nullptr; }
    try
    {
        const auto& entries = DibHalftonePalette();
        return StoreGuestPalette(std::make_shared<std::vector<MiniGdi::PaletteEntry>>(
            entries.begin(), entries.end()));
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

BOOL WINAPI BridgeAnimatePalette(HPALETTE palette, UINT start, UINT count, const PALETTEENTRY* entries)
{
    const auto token = reinterpret_cast<ULONG_PTR>(palette);
    if (token == MiniGdi::DefaultPaletteHandle) return TRUE;
    if (count && !entries) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_palettes.find(token);
    if (found == g_palettes.end()) return FALSE;
    auto& published = found->second->entries;
    const auto current = std::atomic_load(&published);
    if (start >= current->size()) return FALSE;
    const UINT copied = (std::min)(count, static_cast<UINT>(current->size() - start));
    if (!copied) return TRUE;
    try
    {
        std::vector<MiniGdi::PaletteEntry> captured(copied);
        if (!CopyGuestGdiBytes(captured.data(), entries, copied * sizeof(PALETTEENTRY)))
        { BridgeSetLastError(ERROR_NOACCESS); return FALSE; }
        auto updated = std::make_shared<std::vector<MiniGdi::PaletteEntry>>(*current);
        for (UINT index = 0; index < copied; ++index)
        {
            auto& entry = (*updated)[start + index];
            if (entry.flags & PC_RESERVED) entry = captured[index];
        }
        std::atomic_store(&published, std::shared_ptr<const std::vector<MiniGdi::PaletteEntry>>(std::move(updated)));
        return TRUE;
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
}

UINT WINAPI BridgeGetSystemPaletteEntries(HDC, UINT start, UINT count, LPPALETTEENTRY entries)
{
    // A true-color DC has no hardware palette. GDI still fills the static
    // entries for compatibility and returns zero hardware entries.
    if (!entries || start >= 256 || !count) return 0;
    const auto& defaults = *MiniGdi::DefaultPalette().entries;
    std::array<MiniGdi::PaletteEntry, 256> result{};
    const UINT copied = (std::min)(count, 256u - start);
    for (UINT i = 0; i < copied; ++i)
    {
        const UINT index = start + i;
        if (index < 10) result[i] = defaults[index];
        else if (index >= 246) result[i] = defaults[index - 236];
    }
    if (!CopyGuestGdiBytes(entries, result.data(), copied * sizeof(PALETTEENTRY)))
        BridgeSetLastError(ERROR_NOACCESS);
    return 0;
}

UINT WINAPI BridgeGetSystemPaletteUse(HDC dc)
{
    const auto manager = CurrentManagerOrFail();
    return manager && HasValidDc(manager, dc, nullptr) ? SYSPAL_STATIC : SYSPAL_ERROR;
}

UINT WINAPI BridgeSetSystemPaletteUse(HDC, UINT)
{
    return SYSPAL_ERROR; // RC_PALETTE is unavailable on bridge DCs.
}

std::shared_ptr<const std::vector<MiniGdi::PaletteEntry>> GetGuestPaletteEntries(ULONG_PTR token)
{
    if (token == MiniGdi::DefaultPaletteHandle) return MiniGdi::DefaultPalette().entries;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_palettes.find(token);
    return found == g_palettes.end() ? nullptr : std::atomic_load(&found->second->entries);
}

bool BridgeDeletePalette(HGDIOBJ palette)
{
    const auto token = reinterpret_cast<ULONG_PTR>(palette);
    if (token == MiniGdi::DefaultPaletteHandle) return true;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_palettes.find(token);
    if (found == g_palettes.end() || found->second.use_count() != 1) return false;
    g_palettes.erase(found);
    return true;
}

HPALETTE WINAPI BridgeSelectPalette(HDC dc, HPALETTE palette, BOOL)
{
    const auto manager = CurrentManagerOrFail();
    const auto handle = FromGuestDc(dc);
    if (!manager) return nullptr;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& gdi = manager->Gdi();
    const auto* previous = gdi.GetPalette(handle);
    if (!previous) { BridgeSetLastError(ERROR_INVALID_HANDLE); return nullptr; }
    const auto previousHandle = previous->handle;
    const auto token = reinterpret_cast<ULONG_PTR>(palette);
    std::shared_ptr<MiniGdi::Palette> selected;
    if (token != MiniGdi::DefaultPaletteHandle)
    {
        const auto found = g_palettes.find(token);
        if (found == g_palettes.end()) { BridgeSetLastError(ERROR_INVALID_HANDLE); return nullptr; }
        selected = found->second;
    }
    return gdi.SelectPalette(handle, selected) ? reinterpret_cast<HPALETTE>(previousHandle) : nullptr;
}

UINT WINAPI BridgeRealizePalette(HDC dc)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager || !HasValidDc(manager, dc, nullptr)) return GDI_ERROR;
    // The bridge's output is true color. No physical color table is changed.
    return 0;
}

UINT WINAPI BridgeGetPaletteEntries(HPALETTE palette, UINT start, UINT count, LPPALETTEENTRY entries)
{
    const auto snapshot = GetGuestPaletteEntries(reinterpret_cast<ULONG_PTR>(palette));
    if (!snapshot) return 0;
    if (!entries) return static_cast<UINT>(snapshot->size());
    if (start >= snapshot->size()) return 0;
    const UINT copied = (std::min)(count, static_cast<UINT>(snapshot->size() - start));
    if (copied && !CopyGuestGdiBytes(entries, snapshot->data() + start, copied * sizeof(PALETTEENTRY)))
    { BridgeSetLastError(ERROR_NOACCESS); return 0; }
    return copied;
}

UINT WINAPI BridgeSetPaletteEntries(HPALETTE palette, UINT start, UINT count, const PALETTEENTRY* entries)
{
    if (!entries || !count) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_palettes.find(reinterpret_cast<ULONG_PTR>(palette));
    if (found == g_palettes.end()) return 0;
    auto& published = found->second->entries;
    const auto current = std::atomic_load(&published);
    if (start >= current->size()) return 0;
    const UINT copied = (std::min)(count, static_cast<UINT>(current->size() - start));
    try
    {
        auto updated = std::make_shared<std::vector<MiniGdi::PaletteEntry>>(*current);
        if (!CopyGuestGdiBytes(updated->data() + start, entries, copied * sizeof(PALETTEENTRY)))
        { BridgeSetLastError(ERROR_NOACCESS); return 0; }
        std::atomic_store(&published, std::shared_ptr<const std::vector<MiniGdi::PaletteEntry>>(std::move(updated)));
        return copied;
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
}

BOOL WINAPI BridgeResizePalette(HPALETTE palette, UINT count)
{
    if (!count || count > 0xffffu) return FALSE;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    const auto found = g_palettes.find(reinterpret_cast<ULONG_PTR>(palette));
    if (found == g_palettes.end()) return FALSE;
    auto& published = found->second->entries;
    try
    {
        auto updated = std::make_shared<std::vector<MiniGdi::PaletteEntry>>(*std::atomic_load(&published));
        updated->resize(count);
        std::atomic_store(&published, std::shared_ptr<const std::vector<MiniGdi::PaletteEntry>>(std::move(updated)));
        return TRUE;
    }
    catch (const std::bad_alloc&)
    { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
}

UINT WINAPI BridgeGetNearestPaletteIndex(HPALETTE palette, COLORREF color)
{
    const auto snapshot = GetGuestPaletteEntries(reinterpret_cast<ULONG_PTR>(palette));
    if (!snapshot || snapshot->empty()) return CLR_INVALID;
    UINT best = 0; unsigned long bestDistance = (std::numeric_limits<unsigned long>::max)();
    for (UINT index = 0; index < snapshot->size(); ++index)
    {
        const auto& entry = (*snapshot)[index];
        const long dr = GetRValue(color) - entry.red, dg = GetGValue(color) - entry.green, db = GetBValue(color) - entry.blue;
        const unsigned long distance = static_cast<unsigned long>(dr*dr + dg*dg + db*db);
        if (distance < bestDistance) { bestDistance = distance; best = index; }
    }
    return best;
}

COLORREF WINAPI BridgeGetNearestColor(HDC dc, COLORREF color)
{
    const auto manager = CurrentManagerOrFail();
    MiniGdi::DcHandle handle;
    if (!manager || !HasValidDc(manager, dc, &handle)) return CLR_INVALID;
    auto& gdi = manager->Gdi();
    MiniGdi::BitmapFormat format;
    if (gdi.IsMemoryDc(handle) && !gdi.GetBitmapFormat(
        gdi.GetCurrentObject(handle, MiniGdi::ObjectKind::Bitmap), &format)) return CLR_INVALID;

    if ((color & 0xff000000u) == 0x01000000u)
    {
        const auto* palette = gdi.GetPalette(handle);
        const auto entries = std::atomic_load(&palette->entries);
        const size_t index = LOWORD(color);
        const auto& entry = (*entries)[index < entries->size() ? index : 0];
        color = RGB(entry.red, entry.green, entry.blue);
    }
    const auto red = GetRValue(color), green = GetGValue(color), blue = GetBValue(color);
    if (format.bitsPerPixel == 1)
        return red + green + blue >= 383 ? RGB(255, 255, 255) : RGB(0, 0, 0);
    if (format.bitsPerPixel == 16)
    {
        const auto quantize = [](BYTE channel) { return ExpandDibChannel(PackDibChannel(channel, 31u), 31u); };
        return RGB(quantize(red), quantize(green), quantize(blue));
    }
    if (format.bitsPerPixel == 24 || format.bitsPerPixel == 32) return RGB(red, green, blue);
    BridgeSetLastError(ERROR_NOT_SUPPORTED);
    return CLR_INVALID;
}

BOOL WINAPI BridgeUpdateColors(HDC dc) { return BridgeRealizePalette(dc) != GDI_ERROR; }
int WINAPI BridgeSetICMMode(HDC dc, int mode)
{
    if (mode != 1 && mode != 2 && mode != 3) return 0;
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    auto& state = g_dcCompatibility[reinterpret_cast<ULONG_PTR>(dc)]; const int previous = state.icmMode;
    if (mode != 3) state.icmMode = mode; return mode == 3 ? previous : previous;
}
BOOL WINAPI BridgeSetICMProfileW(HDC, LPWSTR) { BridgeSetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
BOOL WINAPI BridgeGetICMProfileW(HDC, LPDWORD size, LPWSTR name)
{
    constexpr wchar_t Profile[] = L"sRGB Color Space Profile.icm";
    const DWORD required = static_cast<DWORD>(_countof(Profile));
    if (!size) return FALSE; if (!name || *size < required) { *size = required; BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(name, Profile, sizeof(Profile)); *size = required; return TRUE;
}

HDC WINAPI BridgeCreateEnhMetaFileW(HDC reference, LPCWSTR, const RECT* bounds, LPCWSTR)
{
    RECT frame = bounds ? *bounds : RECT{ 0, 0, 1024, 768 };
    const int width = (std::max)(1L, std::abs(frame.right - frame.left));
    const int height = (std::max)(1L, std::abs(frame.bottom - frame.top));
    HDC dc = BridgeCreateCompatibleDC(reference); if (!dc) return nullptr;
    HBITMAP bitmap = BridgeCreateBitmap(width, height, 1, 32, nullptr);
    if (!bitmap) { BridgeDeleteDC(dc); return nullptr; }
    BridgeSelectObject(dc, bitmap);
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    g_metafileRecordings[reinterpret_cast<ULONG_PTR>(dc)] = { bitmap, frame }; return dc;
}

HENHMETAFILE WINAPI BridgeCloseEnhMetaFile(HDC dc)
{
    GuestMetafileRecording recording{};
    {
        std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
        const auto found = g_metafileRecordings.find(reinterpret_cast<ULONG_PTR>(dc));
        if (found == g_metafileRecordings.end()) return nullptr;
        recording = found->second; g_metafileRecordings.erase(found);
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    const MiniGdi::Surface* surface = manager ? manager->Gdi().GetBitmapSurface(FromGuestObject(recording.bitmap)) : nullptr;
    if (!surface) return nullptr;
    GuestMetafile metafile{ *surface, recording.bounds };
    BridgeDeleteDC(dc); BridgeDeleteObject(recording.bitmap);
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    ULONG_PTR token = ++g_nextMetafile; if (!token) token = ++g_nextMetafile;
    g_metafiles.emplace(token, std::move(metafile)); return reinterpret_cast<HENHMETAFILE>(token);
}

BOOL WINAPI BridgeDeleteEnhMetaFile(HENHMETAFILE metafile)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock);
    return g_metafiles.erase(reinterpret_cast<ULONG_PTR>(metafile)) ? TRUE : FALSE;
}

BOOL WINAPI BridgePlayEnhMetaFile(HDC dc, HENHMETAFILE metafile, const RECT* bounds)
{
    if (!bounds) return FALSE; GuestWindowManager* manager = CurrentManagerOrFail(); if (!manager) return FALSE;
    GuestMetafile copy;
    { std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock); const auto found = g_metafiles.find(reinterpret_cast<ULONG_PTR>(metafile)); if (found == g_metafiles.end()) return FALSE; copy = found->second; }
    MiniGdi::Surface* target = manager->Gdi().GetSurface(FromGuestDc(dc)); if (!target) return FALSE;
    MiniGdi::Region clip; manager->Gdi().GetClipRegion(FromGuestDc(dc), &clip);
    const int width = (std::max)(0L, bounds->right - bounds->left), height = (std::max)(0L, bounds->bottom - bounds->top);
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x)
    {
        const int tx = bounds->left + x, ty = bounds->top + y; if (!clip.Contains({ tx, ty })) continue;
        const auto* source = copy.surface.PixelAt(x * copy.surface.Width() / (std::max)(1, width), y * copy.surface.Height() / (std::max)(1, height));
        auto* destination = target->PixelAt(tx, ty); if (source && destination) *destination = *source;
    }
    return TRUE;
}

UINT WINAPI BridgeGetEnhMetaFileHeader(HENHMETAFILE metafile, UINT size, LPENHMETAHEADER header)
{
    std::lock_guard<std::mutex> guard(g_gdiCompatibilityLock); const auto found = g_metafiles.find(reinterpret_cast<ULONG_PTR>(metafile));
    if (found == g_metafiles.end()) return 0; if (!header || size < sizeof(ENHMETAHEADER)) return sizeof(ENHMETAHEADER);
    ZeroMemory(header, sizeof(*header));
    header->iType = 1; // EMR_HEADER
    header->nSize = sizeof(*header);
    header->rclBounds.left = found->second.bounds.left;
    header->rclBounds.top = found->second.bounds.top;
    header->rclBounds.right = found->second.bounds.right;
    header->rclBounds.bottom = found->second.bounds.bottom;
    header->dSignature = 0x464D4520u; // ENHMETA_SIGNATURE
    header->nVersion = 0x10000;
    return sizeof(ENHMETAHEADER);
}

HDC WINAPI BridgeCreateDCW(LPCWSTR, LPCWSTR, LPCWSTR, const void*)
{
    BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return nullptr;
}
}
