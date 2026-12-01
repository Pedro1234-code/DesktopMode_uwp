// Bridge USER32/comctl32 integration fixture. In addition to ordinary Win32
// contracts, it asserts the bridge's resize and notification-reentry guards.
// These extra guards are not a claim about undocumented desktop behavior.
#include <windows.h>
#include <commctrl.h>
#include <prsht.h>
#include <initializer_list>

namespace
{
    struct alignas(DWORD) EmptyTemplate
    {
        DLGTEMPLATE dialog;
        WORD menu, windowClass, title;
    };
    struct PageState
    {
        HWND window, first, preferred;
        bool vetoLeave, vetoApply, skip, tryRecursiveApply;
        bool recursiveRejected;
        unsigned applies, releases;
    };
    int failure = 0;
    void Check(bool result, int line) { if (!result && !failure) failure = line; }
#define CHECK(expression) Check(!!(expression), __LINE__)

    void CheckGdiObjectContracts()
    {
        const auto dc = CreateCompatibleDC(nullptr);
        CHECK(dc != nullptr);
        if (!dc) return;

        const auto stock = GetCurrentObject(dc, OBJ_BITMAP);
        const auto bitmap = CreateBitmap(3, 2, 1, 1, nullptr);
        CHECK(stock && bitmap);
        if (stock && bitmap)
        {
            BITMAP info{};
            CHECK(GetObjectW(bitmap, sizeof(info), &info) == sizeof(info));
            CHECK(info.bmWidth == 3 && info.bmHeight == 2 && info.bmBitsPixel == 1);
            CHECK(info.bmWidthBytes == 2 && info.bmBits == nullptr);
            alignas(WORD) const BYTE initial[] = {0xa0, 0, 0x40, 0};
            alignas(WORD) const BYTE newFirstRow[] = {0x60, 0};
            BYTE readback[6] = {0, 0, 0, 0, 0xff, 0xff};
            CHECK(GetBitmapBits(bitmap, 0, nullptr) == 4);
            CHECK(SetBitmapBits(bitmap, sizeof(initial), initial) == 4);
            CHECK(SetBitmapBits(bitmap, sizeof(newFirstRow), newFirstRow) == 2);
            CHECK(GetBitmapBits(bitmap, sizeof(readback), readback) == 4);
            CHECK(readback[0] == 0x60 && readback[2] == 0x40);
            CHECK(readback[4] == 0xff && readback[5] == 0xff);
            CHECK(SelectObject(dc, bitmap) == stock);
            CHECK(GetCurrentObject(dc, OBJ_BITMAP) == bitmap);
            SIZE logicalSize{};
            CHECK(SetBitmapDimensionEx(bitmap, 25, 30, nullptr));
            CHECK(GetBitmapDimensionEx(bitmap, &logicalSize));
            CHECK(logicalSize.cx == 25 && logicalSize.cy == 30);
            CHECK(SelectObject(dc, stock) == bitmap);
        }
        DeleteDC(dc);
        if (bitmap) DeleteObject(bitmap);
    }

    void CheckPathContracts()
    {
        const auto dc = CreateCompatibleDC(nullptr);
        CHECK(dc != nullptr);
        if (!dc) return;

        CHECK(GetArcDirection(dc) == AD_COUNTERCLOCKWISE);
        CHECK(GetPolyFillMode(dc) == ALTERNATE);
        const int saved = SaveDC(dc);
        CHECK(saved != 0);
        CHECK(SetArcDirection(dc, AD_CLOCKWISE) == AD_COUNTERCLOCKWISE);
        CHECK(SetPolyFillMode(dc, WINDING) == ALTERNATE);
        CHECK(GetArcDirection(dc) == AD_CLOCKWISE && GetPolyFillMode(dc) == WINDING);
        if (saved) CHECK(RestoreDC(dc, saved));
        CHECK(GetArcDirection(dc) == AD_COUNTERCLOCKWISE && GetPolyFillMode(dc) == ALTERNATE);

        CHECK(BeginPath(dc));
        CHECK(MoveToEx(dc, 20, 20, nullptr));
        CHECK(AngleArc(dc, 20, 20, 10, 0, 90));
        POINT endpoint{};
        CHECK(GetCurrentPositionEx(dc, &endpoint));
        CHECK(endpoint.x == 20 && endpoint.y == 10);
        CHECK(AbortPath(dc));

        for (const int mode : {ALTERNATE, WINDING})
        {
            CHECK(SetPolyFillMode(dc, mode) != 0);
            CHECK(BeginPath(dc));
            CHECK(Rectangle(dc, 0, 0, 40, 40));
            CHECK(Rectangle(dc, 10, 10, 30, 30));
            CHECK(EndPath(dc));
            const auto region = PathToRegion(dc);
            CHECK(region != nullptr);
            if (region)
            {
                CHECK(PtInRegion(region, 5, 5));
                CHECK(!!PtInRegion(region, 20, 20) == (mode == WINDING));
                CHECK(!PtInRegion(region, 45, 45));
                DeleteObject(region);
            }
            CHECK(GetPath(dc, nullptr, nullptr, 0) == -1);
        }

        CHECK(BeginPath(dc));
        CHECK(RoundRect(dc, 0, 0, 40, 40, 20, 20));
        CHECK(EndPath(dc));
        const auto rounded = PathToRegion(dc);
        CHECK(rounded != nullptr);
        if (rounded)
        {
            CHECK(PtInRegion(rounded, 20, 20));
            CHECK(!PtInRegion(rounded, 1, 1));
            DeleteObject(rounded);
        }
        DeleteDC(dc);
    }

    void CheckCompatibleBitmapContracts()
    {
        const auto monoDc = CreateCompatibleDC(nullptr);
        const auto colorDc = CreateCompatibleDC(nullptr);
        CHECK(monoDc && colorDc);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = 2;
        info.bmiHeader.biHeight = -1;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* dibBits = nullptr;
        const auto dib = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &dibBits, nullptr, 0);
        const auto mono = monoDc ? CreateCompatibleBitmap(monoDc, 2, 1) : nullptr;
        CHECK(dib && mono);
        if (monoDc && colorDc && mono && dib)
        {
            const auto stock = GetCurrentObject(monoDc, OBJ_BITMAP);
            CHECK(GetObjectType(monoDc) == OBJ_MEMDC && GetObjectType(mono) == OBJ_BITMAP);
            BITMAP bitmap{};
            CHECK(GetObjectW(mono, sizeof(bitmap), &bitmap) == sizeof(bitmap));
            CHECK(bitmap.bmBitsPixel == 1 && bitmap.bmWidth == 2);
            const auto empty = CreateCompatibleBitmap(monoDc, 0, 10);
            CHECK(empty && GetObjectW(empty, sizeof(bitmap), &bitmap) == sizeof(bitmap));
            CHECK(bitmap.bmWidth == 1 && bitmap.bmHeight == 1 && bitmap.bmBitsPixel == 1);
            if (empty && empty != stock) DeleteObject(empty);

            CHECK(SelectObject(monoDc, mono) == stock);
            CHECK(!SelectObject(colorDc, mono));
            const int saved = SaveDC(monoDc);
            CHECK(saved != 0);
            CHECK(SelectObject(monoDc, stock) == mono);
            CHECK(!SelectObject(colorDc, mono));
            if (saved) CHECK(RestoreDC(monoDc, saved));
            CHECK(GetCurrentObject(monoDc, OBJ_BITMAP) == mono);
            CHECK(SelectObject(colorDc, dib) != nullptr);

            const auto compatible = CreateCompatibleBitmap(colorDc, 3, -2);
            CHECK(compatible != nullptr);
            if (compatible)
            {
                DIBSECTION section{};
                CHECK(GetObjectW(compatible, sizeof(section), &section) == sizeof(section));
                CHECK(section.dsBm.bmWidth == 3 && section.dsBm.bmHeight == 2);
                CHECK(section.dsBm.bmBitsPixel == 32 && section.dsBm.bmBits != nullptr);
                DeleteObject(compatible);
            }

            alignas(WORD) const BYTE pattern[] = {0x80, 0};
            CHECK(SetBitmapBits(mono, sizeof(pattern), pattern) == 2);
            const COLORREF background = RGB(12, 84, 210);
            const COLORREF foreground = RGB(230, 32, 16);
            SetBkColor(colorDc, background);
            SetTextColor(colorDc, foreground);
            CHECK(BitBlt(colorDc, 0, 0, 2, 1, monoDc, 0, 0, SRCCOPY));
            CHECK(GetPixel(colorDc, 0, 0) == background && GetPixel(colorDc, 1, 0) == foreground);
            CHECK(BitBlt(monoDc, 0, 0, 2, 1, colorDc, 0, 0, SRCCOPY));
            BYTE readback[2]{};
            CHECK(GetBitmapBits(mono, sizeof(readback), readback) == 2);
            CHECK((readback[0] & 0xc0) == 0x80);
        }
        if (monoDc) DeleteDC(monoDc);
        if (colorDc) DeleteDC(colorDc);
        if (mono) DeleteObject(mono);
        if (dib) DeleteObject(dib);
    }

    void CheckBrushContracts()
    {
        const auto dc = CreateCompatibleDC(nullptr);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = 12;
        info.bmiHeader.biHeight = -12;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* pixels = nullptr;
        const auto target = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        alignas(WORD) const BYTE bits[] = {0x80, 0};
        const auto source = CreateBitmap(2, 1, 1, 1, bits);
        const auto pattern = source ? CreatePatternBrush(source) : nullptr;
        if (source) DeleteObject(source);
        const auto hatch = CreateHatchBrush(HS_HORIZONTAL, RGB(255, 0, 0));
        const auto region = CreateRectRgn(1, 1, 11, 11);
        const auto clip = CreateRectRgn(2, 2, 10, 10);
        CHECK(dc && target && pattern && hatch && region && clip);
        if (dc && target && pattern && hatch && region && clip)
        {
            CHECK(SelectObject(dc, target) != nullptr);
            CHECK(SelectObject(dc, pattern) != nullptr);
            SetTextColor(dc, RGB(255, 0, 0));
            SetBkColor(dc, RGB(0, 0, 255));
            CHECK(SetBrushOrgEx(dc, 1, 0, nullptr));
            CHECK(PatBlt(dc, 0, 0, 12, 12, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(255, 0, 0));
            CHECK(GetPixel(dc, 1, 0) == RGB(0, 0, 255));
            CHECK(GetPixel(dc, 2, 0) == RGB(255, 0, 0));

            CHECK(PatBlt(dc, 0, 0, 12, 12, BLACKNESS));
            SetBkMode(dc, TRANSPARENT);
            CHECK(SelectClipRgn(dc, clip) == SIMPLEREGION);
            CHECK(FillRgn(dc, region, hatch));
            CHECK(GetPixel(dc, 3, 4) == RGB(255, 0, 0));
            CHECK(GetPixel(dc, 3, 5) == RGB(0, 0, 0));
            CHECK(SelectClipRgn(dc, nullptr) == SIMPLEREGION);
            CHECK(GetPixel(dc, 1, 4) == RGB(0, 0, 0));
            CHECK(InvertRgn(dc, region));
            CHECK(GetPixel(dc, 3, 5) == RGB(255, 255, 255));
            CHECK(PatBlt(dc, 0, 0, 12, 12, BLACKNESS));
            CHECK(FrameRgn(dc, region, pattern, 1, 1));
            CHECK(GetPixel(dc, 1, 5) == RGB(0, 0, 255));
            CHECK(GetPixel(dc, 3, 5) == RGB(0, 0, 0));
            CHECK(PaintRgn(dc, region));
            CHECK(GetPixel(dc, 3, 5) == RGB(0, 0, 255));
        }
        if (dc) DeleteDC(dc);
        if (target) DeleteObject(target);
        if (pattern) DeleteObject(pattern);
        if (hatch) DeleteObject(hatch);
        if (region) DeleteObject(region);
        if (clip) DeleteObject(clip);
    }

    void CheckPackedDibBrushContracts()
    {
        struct PackedRgb
        {
            BITMAPINFOHEADER header;
            BYTE rows[16];
        } rgb{{sizeof(BITMAPINFOHEADER), 2, 2, 1, 24, BI_RGB},
            {255, 0, 0, 255, 255, 255, 0, 0, 0, 0, 255, 0, 255, 0, 0, 0}};
        const auto direct = CreateDIBPatternBrushPt(&rgb, DIB_RGB_COLORS);
        ZeroMemory(rgb.rows, sizeof(rgb.rows));
        LOGBRUSH indirect{BS_DIBPATTERNPT, DIB_RGB_COLORS, reinterpret_cast<ULONG_PTR>(&rgb)};
        const auto fromLogBrush = CreateBrushIndirect(&indirect);

        struct PackedIndexed
        {
            BITMAPINFOHEADER header;
            RGBQUAD colors[2];
            BYTE row[4];
        } indexed{{sizeof(BITMAPINFOHEADER), 2, -1, 1, 8, BI_RGB, 0, 0, 0, 2},
            {{0, 0, 255, 0}, {0, 255, 0, 0}}, {1, 0, 0, 0}};
        const auto memory = GlobalAlloc(GMEM_MOVEABLE, sizeof(indexed));
        HBRUSH fromGlobal = nullptr;
        if (memory)
        {
            if (const auto data = GlobalLock(memory))
            {
                CopyMemory(data, &indexed, sizeof(indexed));
                GlobalUnlock(memory);
                fromGlobal = CreateDIBPatternBrush(memory, DIB_RGB_COLORS);
            }
            GlobalFree(memory);
        }

        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), 4, -4, 1, 32, BI_RGB};
        void* pixels = nullptr;
        const auto target = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        const auto dc = CreateCompatibleDC(nullptr);
        CHECK(dc && target && direct && fromLogBrush && fromGlobal);
        if (dc && target && direct && fromLogBrush && fromGlobal)
        {
            CHECK(SelectObject(dc, target) != nullptr);
            CHECK(SelectObject(dc, direct) != nullptr);
            CHECK(PatBlt(dc, 0, 0, 4, 4, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(255, 0, 0));
            CHECK(GetPixel(dc, 1, 0) == RGB(0, 255, 0));
            CHECK(GetPixel(dc, 0, 1) == RGB(0, 0, 255));
            CHECK(GetPixel(dc, 2, 2) == RGB(255, 0, 0));
            CHECK(SelectObject(dc, fromGlobal) == direct);
            CHECK(PatBlt(dc, 0, 0, 4, 4, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(0, 255, 0));
            CHECK(GetPixel(dc, 1, 1) == RGB(255, 0, 0));
            CHECK(SelectObject(dc, fromLogBrush) == fromGlobal);
            CHECK(PatBlt(dc, 0, 0, 4, 4, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(0, 0, 0));
        }
        if (dc) DeleteDC(dc);
        if (target) DeleteObject(target);
        if (direct) DeleteObject(direct);
        if (fromLogBrush) DeleteObject(fromLogBrush);
        if (fromGlobal) DeleteObject(fromGlobal);
    }

    void CheckLogicalPaletteBrushContracts()
    {
        struct PackedDib
        {
            BITMAPINFOHEADER header;
            WORD indices[2];
            BYTE row[4];
        } dib{{sizeof(BITMAPINFOHEADER), 2, 1, 1, 8, BI_RGB, 0, 0, 0, 2},
            {1, 0}, {0, 1, 0, 0}};
        struct TwoColors
        {
            WORD version, count;
            PALETTEENTRY entries[2];
        } first{0x300, 2, {{250, 0, 0, 0}, {0, 250, 0, 0}}},
            second{0x300, 2, {{0, 0, 250, 0}, {250, 250, 0, 0}}};
        const auto brush = CreateDIBPatternBrushPt(&dib, DIB_PAL_COLORS);
        const auto firstPalette = CreatePalette(reinterpret_cast<const LOGPALETTE*>(&first));
        const auto secondPalette = CreatePalette(reinterpret_cast<const LOGPALETTE*>(&second));
        const auto dc = CreateCompatibleDC(nullptr);
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), 2, -1, 1, 32, BI_RGB};
        void* pixels = nullptr;
        const auto target = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        CHECK(brush && firstPalette && secondPalette && dc && target);
        if (brush && firstPalette && secondPalette && dc && target)
        {
            CHECK(SelectObject(dc, target) != nullptr);
            CHECK(SelectObject(dc, brush) != nullptr);
            const auto stock = GetStockObject(DEFAULT_PALETTE);
            CHECK(GetObjectType(stock) == OBJ_PAL);
            CHECK(GetCurrentObject(dc, OBJ_PAL) == stock);
            CHECK(SelectPalette(dc, firstPalette, FALSE) == stock);
            CHECK(GetNearestColor(dc, RGB(11, 22, 33)) == RGB(11, 22, 33));
            RealizePalette(dc);
            const int saved = SaveDC(dc);
            CHECK(saved != 0);
            CHECK(PatBlt(dc, 0, 0, 2, 1, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(0, 250, 0));
            CHECK(GetPixel(dc, 1, 0) == RGB(250, 0, 0));
            CHECK(SelectPalette(dc, secondPalette, FALSE) == firstPalette);
            RealizePalette(dc);
            CHECK(PatBlt(dc, 0, 0, 2, 1, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(250, 250, 0));
            CHECK(GetPixel(dc, 1, 0) == RGB(0, 0, 250));
            if (saved) CHECK(RestoreDC(dc, saved));
            CHECK(GetCurrentObject(dc, OBJ_PAL) == firstPalette);
            const PALETTEENTRY updated{120, 80, 150, 0};
            CHECK(SetPaletteEntries(firstPalette, 1, 1, &updated) == 1);
            RealizePalette(dc);
            CHECK(PatBlt(dc, 0, 0, 2, 1, PATCOPY));
            CHECK(GetPixel(dc, 0, 0) == RGB(120, 80, 150));
            CHECK(GetPixel(dc, 1, 0) == RGB(250, 0, 0));
        }
        if (dc) DeleteDC(dc);
        if (target) DeleteObject(target);
        if (brush) DeleteObject(brush);
        if (firstPalette) DeleteObject(firstPalette);
        if (secondPalette) DeleteObject(secondPalette);
    }

    void CheckCompressedDibContracts()
    {
        struct PackedDib
        {
            BITMAPINFOHEADER header;
            RGBQUAD colors[3];
            BYTE bits[16];
        } rle8{{sizeof(BITMAPINFOHEADER), 6, 2, 1, 8, BI_RLE8, 16, 0, 0, 3},
            {{0, 0, 0, 0}, {0, 0, 255, 0}, {0, 255, 0, 0}},
            {6, 2, 0, 0, 0, 5, 1, 2, 1, 2, 1, 0, 1, 2, 0, 1}},
            rle4{{sizeof(BITMAPINFOHEADER), 6, 2, 1, 4, BI_RLE4, 16, 0, 0, 3},
                {{0, 0, 0, 0}, {0, 0, 255, 0}, {0, 255, 0, 0}},
                {6, 0x12, 0, 0, 0, 5, 0x21, 0x21, 0x20, 0, 1, 0x10, 0, 1, 0, 0}};
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), 6, -2, 1, 32, BI_RGB};
        void* pixels = nullptr;
        const auto target = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        const auto dc = CreateCompatibleDC(nullptr);
        const auto source = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = nullptr;
        HBRUSH brush = nullptr;
        CHECK(dc && source && target);
        if (dc && source && target)
        {
            CHECK(SelectObject(dc, target) != nullptr);
            const auto description = reinterpret_cast<const BITMAPINFO*>(&rle8);
            CHECK(StretchDIBits(dc, 0, 0, 6, 2, 0, 0, 6, 2, rle8.bits, description, DIB_RGB_COLORS, SRCCOPY) == 2);
            CHECK(GetPixel(dc, 0, 0) == RGB(255, 0, 0));
            CHECK(GetPixel(dc, 5, 0) == RGB(0, 255, 0));
            CHECK(GetPixel(dc, 0, 1) == RGB(0, 255, 0));

            BITMAPINFOHEADER bitmapHeader = info.bmiHeader;
            bitmap = CreateDIBitmap(dc, &bitmapHeader, CBM_INIT, rle8.bits, description, DIB_RGB_COLORS);
            CHECK(bitmap != nullptr);
            if (bitmap)
            {
                CHECK(SelectObject(source, bitmap) != nullptr);
                CHECK(GetPixel(source, 0, 0) == RGB(255, 0, 0));
                CHECK(GetPixel(source, 0, 1) == RGB(0, 255, 0));
            }

            brush = CreateDIBPatternBrushPt(&rle4, DIB_RGB_COLORS);
            CHECK(brush != nullptr);
            if (brush)
            {
                CHECK(SelectObject(dc, brush) != nullptr);
                CHECK(PatBlt(dc, 0, 0, 6, 2, PATCOPY));
                CHECK(GetPixel(dc, 0, 0) == RGB(0, 255, 0));
                CHECK(GetPixel(dc, 5, 0) == RGB(255, 0, 0));
                CHECK(GetPixel(dc, 0, 1) == RGB(255, 0, 0));
            }
        }
        if (source) DeleteDC(source);
        if (dc) DeleteDC(dc);
        if (target) DeleteObject(target);
        if (bitmap) DeleteObject(bitmap);
        if (brush) DeleteObject(brush);
    }

    void CheckDibReadbackContracts()
    {
        const auto dc = CreateCompatibleDC(nullptr);
        BITMAPINFO source{};
        source.bmiHeader = {sizeof(BITMAPINFOHEADER), 3, -3, 1, 32, BI_RGB};
        void* pixels = nullptr;
        const auto bitmap = CreateDIBSection(nullptr, &source, DIB_RGB_COLORS, &pixels, nullptr, 0);
        CHECK(dc && bitmap && pixels);
        if (dc && bitmap && pixels)
        {
            const DWORD input[] = {0x00ff0000, 0, 0, 0x0000ff00, 0x000000ff, 0, 0x00ffffff, 0, 0};
            CopyMemory(pixels, input, sizeof(input));
            BITMAPINFO query{};
            query.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            CHECK(GetDIBits(dc, bitmap, 0, 0, nullptr, &query, DIB_RGB_COLORS) != 0);
            CHECK(query.bmiHeader.biWidth == 3 && query.bmiHeader.biBitCount == 32);
            CHECK(query.bmiHeader.biSizeImage == sizeof(input));

            BITMAPINFO requested{};
            requested.bmiHeader = {sizeof(BITMAPINFOHEADER), 2, 3, 1, 24, BI_RGB};
            BYTE band[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0xfe, 0xfe};
            CHECK(GetDIBits(dc, bitmap, 1, 1, band, &requested, DIB_RGB_COLORS) == 1);
            CHECK(requested.bmiHeader.biSizeImage == 24);
            CHECK(band[0] == 0 && band[1] == 255 && band[2] == 0);
            CHECK(band[3] == 255 && band[4] == 0 && band[5] == 0);
            CHECK(band[8] == 0xfe && band[11] == 0xfe);

            requested.bmiHeader.biHeight = -3;
            BYTE topDown[24]{};
            CHECK(GetDIBits(dc, bitmap, 0, 3, topDown, &requested, DIB_RGB_COLORS) == 3);
            CHECK(topDown[0] == 0 && topDown[1] == 0 && topDown[2] == 255);
            CHECK(topDown[16] == 255 && topDown[17] == 255 && topDown[18] == 255);
        }
        if (bitmap) DeleteObject(bitmap);

        source.bmiHeader.biWidth = 2;
        source.bmiHeader.biHeight = 2; // Positive heights start with the bottom scanline in memory.
        void* bottomUpBits = nullptr;
        const HBITMAP bottomUp = CreateDIBSection(nullptr, &source, DIB_RGB_COLORS, &bottomUpBits, nullptr, 0);
        CHECK(dc && bottomUp && bottomUpBits);
        if (dc && bottomUp && bottomUpBits)
        {
            auto* rows = static_cast<DWORD*>(bottomUpBits);
            rows[0] = 0xff0000ffu;
            rows[2] = 0xffff0000u;
            const auto previous = SelectObject(dc, bottomUp);
            CHECK(previous && previous != HGDI_ERROR);
            if (previous && previous != HGDI_ERROR)
            {
                CHECK(GetPixel(dc, 0, 0) == RGB(255, 0, 0));
                CHECK(GetPixel(dc, 0, 1) == RGB(0, 0, 255));
                CHECK(SetPixel(dc, 1, 0, RGB(0, 255, 0)) == RGB(0, 255, 0));
                GdiFlush();
                CHECK((rows[3] & 0x00ffffffu) == 0x0000ff00u);
                SelectObject(dc, previous);
            }
        }
        if (bottomUp) DeleteObject(bottomUp);

        const HPALETTE halftone = CreateHalftonePalette(dc);
        CHECK(halftone != nullptr);
        if (halftone)
        {
            PALETTEENTRY first{}, last{};
            CHECK(GetPaletteEntries(halftone, 0, 0, nullptr) == 256);
            CHECK(GetPaletteEntries(halftone, 0, 1, &first) == 1);
            CHECK(GetPaletteEntries(halftone, 255, 1, &last) == 1);
            CHECK(first.peRed == 0 && first.peGreen == 0 && first.peBlue == 0);
            CHECK(last.peRed == 255 && last.peGreen == 255 && last.peBlue == 255);
            DeleteObject(halftone);
        }
        if (dc) DeleteDC(dc);
    }

    const RECT PaintArea{ 6, 8, 26, 30 };
    unsigned paints = 0, erases = 0;
    unsigned paintCallbacks = 0;
    bool invalidateDuringPaint = false;
    bool measuringPaint = false;
    HRGN appRegion = nullptr, copiedRegion = nullptr;

    LRESULT CALLBACK PaintProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_ERASEBKGND && measuringPaint)
        {
            ++erases;
            return TRUE;
        }
        if (message == WM_PAINT)
        {
            ++paintCallbacks;
            PAINTSTRUCT paint{};
            const HDC dc = BeginPaint(window, &paint);
            if (dc && measuringPaint)
            {
                ++paints;
                CHECK(!paint.fErase && EqualRect(&paint.rcPaint, &PaintArea));
                CHECK(GetClipRgn(dc, copiedRegion) == 0);
                CHECK(SelectClipRgn(dc, appRegion) == SIMPLEREGION);
                RECT bounds{};
                CHECK(GetClipBox(dc, &bounds) == SIMPLEREGION && EqualRect(&bounds, &PaintArea));
                CHECK(SelectClipRgn(dc, nullptr) == SIMPLEREGION);
                CHECK(GetClipBox(dc, &bounds) == SIMPLEREGION && EqualRect(&bounds, &PaintArea));
            }
            if (dc) EndPaint(window, &paint);
            if (invalidateDuringPaint)
            {
                invalidateDuringPaint = false;
                InvalidateRect(window, &PaintArea, FALSE);
            }
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    void CheckPaintContracts(HINSTANCE instance)
    {
        WNDCLASSW windowClass{};
        windowClass.hInstance = instance;
        windowClass.lpfnWndProc = PaintProcedure;
        windowClass.lpszClassName = L"Win32BridgePaintContracts";
        CHECK(RegisterClassW(&windowClass) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
        const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"", WS_POPUP | WS_VISIBLE,
            0, 0, 120, 100, nullptr, nullptr, instance, nullptr);
        CHECK(window != nullptr);
        if (!window) return;
        appRegion = CreateRectRgn(0, 0, 120, 100);
        copiedRegion = CreateRectRgn(1, 1, 2, 2);
        CHECK(appRegion && copiedRegion);
        const HDC dc = GetDC(window);
        CHECK(dc != nullptr);
        if (dc)
        {
            RECT bounds{};
            const RECT deviceRegion{ 0, 0, 120, 100 };
            POINT origin{}, screen{};
            CHECK(GetDCOrgEx(dc, &origin) && ClientToScreen(window, &screen));
            CHECK(origin.x == screen.x && origin.y == screen.y);
            CHECK(GetClipRgn(dc, copiedRegion) == 0);
            CHECK(SetViewportOrgEx(dc, 10, 12, nullptr));
            CHECK(SelectClipRgn(dc, appRegion) == SIMPLEREGION && GetClipRgn(dc, copiedRegion) == 1);
            CHECK(GetRgnBox(copiedRegion, &bounds) == SIMPLEREGION && EqualRect(&bounds, &deviceRegion));
            CHECK(SelectClipRgn(dc, nullptr) == SIMPLEREGION && GetClipRgn(dc, copiedRegion) == 0);
            CHECK(SetViewportOrgEx(dc, 0, 0, nullptr));
            CHECK(ReleaseDC(window, dc));
        }
        CHECK(ValidateRect(window, nullptr));
        measuringPaint = true;
        CHECK(RedrawWindow(window, &PaintArea, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ERASENOW));
        CHECK(erases == 1 && paints == 0);
        RECT dirty{};
        CHECK(GetUpdateRect(window, &dirty, FALSE) && EqualRect(&dirty, &PaintArea));
        CHECK(RedrawWindow(window, nullptr, nullptr, RDW_UPDATENOW));
        CHECK(erases == 1 && paints == 1 && !GetUpdateRect(window, nullptr, FALSE));
        CHECK(RedrawWindow(window, &PaintArea, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW));
        CHECK(erases == 2 && paints == 2 && !GetUpdateRect(window, nullptr, FALSE));
        measuringPaint = false;

        MSG message{};
        const unsigned initialCallbacks = paintCallbacks;
        CHECK(InvalidateRect(window, &PaintArea, FALSE));
        CHECK(PeekMessageW(&message, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        CHECK(PeekMessageW(&message, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        CHECK(ValidateRect(window, nullptr));
        MSG unused{};
        CHECK(!PeekMessageW(&unused, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        DispatchMessageW(&message);
        CHECK(paintCallbacks == initialCallbacks + 1);

        CHECK(RedrawWindow(window, nullptr, nullptr, RDW_INTERNALPAINT));
        CHECK(PeekMessageW(&message, window, WM_PAINT, WM_PAINT, PM_NOREMOVE));
        CHECK(!PeekMessageW(&unused, window, WM_PAINT, WM_PAINT, PM_NOREMOVE));
        DispatchMessageW(&message);
        CHECK(paintCallbacks == initialCallbacks + 2);

        CHECK(PostMessageW(window, WM_PAINT, 0, 0));
        CHECK(PeekMessageW(&message, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        CHECK(!PeekMessageW(&unused, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        DispatchMessageW(&message);
        CHECK(paintCallbacks == initialCallbacks + 3);

        invalidateDuringPaint = true;
        CHECK(InvalidateRect(window, &PaintArea, FALSE));
        CHECK(UpdateWindow(window));
        CHECK(GetUpdateRect(window, nullptr, FALSE));
        CHECK(PeekMessageW(&message, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        DispatchMessageW(&message);
        CHECK(paintCallbacks == initialCallbacks + 5 && !GetUpdateRect(window, nullptr, FALSE));
        invalidateDuringPaint = false;

        DestroyWindow(window);
        if (appRegion) DeleteObject(appRegion);
        if (copiedRegion) DeleteObject(copiedRegion);
    }

    INT_PTR CALLBACK PageProcedure(HWND page, UINT message, WPARAM, LPARAM parameter)
    {
        if (message == WM_INITDIALOG)
        {
            auto state = reinterpret_cast<PageState*>(reinterpret_cast<PROPSHEETPAGEW*>(parameter)->lParam);
            SetWindowLongPtrW(page, DWLP_USER, reinterpret_cast<LONG_PTR>(state));
            state->window = page;
            state->first = CreateWindowExW(0, L"EDIT", L"First", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                8, 8, 100, 22, page, reinterpret_cast<HMENU>(101), nullptr, nullptr);
            state->preferred = CreateWindowExW(0, L"EDIT", L"Preferred", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                8, 38, 100, 22, page, reinterpret_cast<HMENU>(102), nullptr, nullptr);
            return TRUE;
        }
        auto state = reinterpret_cast<PageState*>(GetWindowLongPtrW(page, DWLP_USER));
        if (message != WM_NOTIFY || !state || !parameter) return FALSE;
        const auto notification = reinterpret_cast<NMHDR*>(parameter);
        LRESULT result = 0;
        switch (notification->code)
        {
        case PSN_QUERYINITIALFOCUS: result = reinterpret_cast<LRESULT>(state->preferred); break;
        case PSN_KILLACTIVE: result = state->vetoLeave; break;
        case PSN_SETACTIVE: result = state->skip ? -1 : 0; break;
        case PSN_APPLY:
            ++state->applies;
            if (state->tryRecursiveApply)
            {
                state->tryRecursiveApply = false;
                state->recursiveRejected = SendMessageW(GetParent(page), PSM_APPLY, 0, 0) == FALSE;
            }
            result = state->vetoApply ? PSNRET_INVALID : PSNRET_NOERROR;
            break;
        default: return FALSE;
        }
        SetWindowLongPtrW(page, DWLP_MSGRESULT, result);
        return TRUE;
    }
    UINT CALLBACK PageCallback(HWND, UINT message, LPPROPSHEETPAGEW page)
    {
        if (message == PSPCB_RELEASE) ++reinterpret_cast<PageState*>(page->lParam)->releases;
        return TRUE;
    }
}

static int CheckPropertySheet(HINSTANCE instance, HWND owner, bool strictBridgeChecks)
{
    INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_TAB_CLASSES };
    CHECK(InitCommonControlsEx(&controls));
    EmptyTemplate content{};
    content.dialog.style = WS_CHILD | DS_CONTROL;
    content.dialog.cx = 160; content.dialog.cy = 85;
    PageState states[3]{};
    HPROPSHEETPAGE pages[3]{};
    for (unsigned index = 0; index != 3; ++index)
    {
        PROPSHEETPAGEW page{};
        page.dwSize = sizeof(page); page.dwFlags = PSP_DLGINDIRECT | PSP_USETITLE | PSP_USECALLBACK;
        page.hInstance = instance; page.pResource = &content.dialog;
        page.pszTitle = index == 0 ? L"First" : index == 1 ? L"Second" : L"Third";
        page.pfnDlgProc = PageProcedure; page.lParam = reinterpret_cast<LPARAM>(&states[index]);
        page.pfnCallback = PageCallback;
        pages[index] = CreatePropertySheetPageW(&page);
        CHECK(pages[index] != nullptr);
    }
    if (failure)
    {
        for (auto page : pages) if (page) DestroyPropertySheetPage(page);
        return failure;
    }
    PROPSHEETHEADERW header{};
    header.dwSize = sizeof(header); header.dwFlags = PSH_MODELESS;
    header.hwndParent = owner;
    header.hInstance = instance; header.pszCaption = L"Win32Bridge dialog contracts";
    header.nPages = 3; header.phpage = pages;
    const HWND sheet = reinterpret_cast<HWND>(PropertySheetW(&header));
    CHECK(sheet && sheet != reinterpret_cast<HWND>(-1));
    if (failure) return failure;
    const HWND tab = reinterpret_cast<HWND>(SendMessageW(sheet, PSM_GETTABCONTROL, 0, 0));
    CHECK(tab && IsWindow(tab));
    CHECK(SendMessageW(sheet, PSM_GETCURRENTPAGEHWND, 0, 0) == reinterpret_cast<LRESULT>(states[0].window));

    if (!strictBridgeChecks)
    {
        // Check active pages and notifications, which are stable across comctl32 versions.
        CHECK(states[0].window && states[0].first && states[0].preferred);
        CHECK(SendMessageW(sheet, PSM_HWNDTOINDEX, reinterpret_cast<WPARAM>(states[0].window), 0) == 0);
        CHECK(SendMessageW(sheet, PSM_SETCURSEL, 1, 0) != FALSE);
        CHECK(states[1].window && SendMessageW(sheet, PSM_GETCURRENTPAGEHWND, 0, 0) == reinterpret_cast<LRESULT>(states[1].window));
        CHECK(SendMessageW(sheet, PSM_SETCURSEL, 0, 0) != FALSE);
        CHECK(SendMessageW(sheet, PSM_GETCURRENTPAGEHWND, 0, 0) == reinterpret_cast<LRESULT>(states[0].window));
        states[0].vetoApply = true;
        SendMessageW(sheet, PSM_CHANGED, reinterpret_cast<WPARAM>(states[0].window), 0);
        CHECK(SendMessageW(sheet, PSM_APPLY, 0, 0) == FALSE);
        CHECK(states[0].applies == 1 && IsWindow(sheet));
        states[0].vetoApply = false;
        CHECK(SendMessageW(sheet, PSM_APPLY, 0, 0) != FALSE);
        CHECK(states[0].applies == 2);
        DestroyWindow(sheet);
        for (const auto& state : states) CHECK(state.releases == 1);
        return failure;
    }
    CHECK(GetFocus() == states[0].preferred);
    CHECK(SendMessageW(sheet, PSM_HWNDTOINDEX, 0, 0) == -1);
    CHECK(SendMessageW(sheet, PSM_HWNDTOINDEX, reinterpret_cast<WPARAM>(states[0].window), 0) == 0);
    CHECK(SendMessageW(sheet, PSM_INDEXTOHWND, 1, 0) == 0); // lazy page
    CHECK(SendMessageW(sheet, PSM_INDEXTOPAGE, 1, 0) == reinterpret_cast<LRESULT>(pages[1]));
    CHECK(SendMessageW(sheet, PSM_PAGETOINDEX, 0, reinterpret_cast<LPARAM>(pages[2])) == 2);
    CHECK(SendMessageW(sheet, PSM_PAGETOINDEX, 0, 0) == -1);
    CHECK(SendMessageW(sheet, PSM_SETCURSEL, 1, 0) != FALSE);
    CHECK(GetFocus() == states[1].preferred && !IsWindowVisible(states[0].window));
    CHECK(SendMessageW(sheet, PSM_SETCURSEL, 0, 0) != FALSE);
    states[0].vetoLeave = true;
    CHECK(SendMessageW(sheet, PSM_SETCURSEL, 1, 0) == FALSE);
    CHECK(SendMessageW(sheet, PSM_GETCURRENTPAGEHWND, 0, 0) == reinterpret_cast<LRESULT>(states[0].window));
    states[0].vetoLeave = false;
    states[1].skip = true;
    CHECK(SendMessageW(sheet, PSM_SETCURSEL, 1, 0) != FALSE);
    CHECK(SendMessageW(sheet, PSM_GETCURRENTPAGEHWND, 0, 0) == reinterpret_cast<LRESULT>(states[2].window));
    CHECK(GetFocus() == states[2].preferred);
    states[1].skip = false;
    CHECK(SendMessageW(sheet, PSM_SETCURSEL, 0, 0) != FALSE);
    CHECK(GetNextDlgTabItem(states[0].window, nullptr, FALSE) == states[0].first);
    EnableWindow(states[0].first, FALSE);
    CHECK(GetNextDlgTabItem(states[0].window, nullptr, FALSE) == states[0].preferred);
    EnableWindow(states[0].first, TRUE);
    const HWND spare = CreateWindowExW(0, L"BUTTON", L"Extra", WS_CHILD | WS_TABSTOP,
        120, 8, 40, 22, states[0].window, reinterpret_cast<HMENU>(103), instance, nullptr);
    CHECK(spare != nullptr);
    const HWND focused = GetFocus();
    ShowWindow(spare, SW_SHOW);
    CHECK(GetFocus() == focused);
    ShowWindow(spare, SW_HIDE);
    SetWindowPos(spare, nullptr, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    CHECK(GetFocus() == focused);
    if (SetForegroundWindow(sheet)) CHECK(GetFocus() == focused);
    RECT before{}, after{}, frame{}, tabBefore{}, tabAfter{};
    GetClientRect(states[0].window, &before); GetWindowRect(sheet, &frame); GetWindowRect(tab, &tabBefore);
    SetWindowPos(sheet, nullptr, 0, 0, frame.right - frame.left + 80, frame.bottom - frame.top + 60,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    GetClientRect(states[0].window, &after); GetWindowRect(tab, &tabAfter);
    CHECK(after.right - before.right == 80 && after.bottom - before.bottom == 60);
    CHECK(tabAfter.right - tabBefore.right == 80 && tabAfter.bottom - tabBefore.bottom == 60);
    states[0].vetoApply = true;
    CHECK(SendMessageW(sheet, PSM_APPLY, 0, 0) == FALSE);
    states[0].vetoApply = false; states[0].tryRecursiveApply = true;
    CHECK(SendMessageW(sheet, PSM_APPLY, 0, 0) != FALSE);
    CHECK(states[0].recursiveRejected);
    CHECK(states[0].applies == 2 && states[1].applies == 1 && states[2].applies == 1);
    SendMessageW(sheet, PSM_PRESSBUTTON, PSBTN_CANCEL, 0);
    CHECK(IsWindow(sheet)); // application owns modeless destruction
    CHECK(SendMessageW(sheet, PSM_GETCURRENTPAGEHWND, 0, 0) == 0);
    CHECK(SendMessageW(sheet, PSM_GETRESULT, 0, 0) == 0);
    DestroyWindow(sheet);
    for (auto& state : states) CHECK(state.releases == 1);
    return failure; // zero = success, otherwise first failing source line
}

#ifdef BRIDGE_VALIDATION_SUITE
int RunGalleryPropertySheet(HINSTANCE instance, HWND owner)
{
    failure = 0;
    return CheckPropertySheet(instance, owner, false);
}

int RunGalleryPaintAssertions(HINSTANCE instance)
{
    failure = 0;
    paints = erases = 0;
    CheckPaintContracts(instance);
    CheckGdiObjectContracts();
    CheckCompatibleBitmapContracts();
    CheckBrushContracts();
    CheckPackedDibBrushContracts();
    CheckLogicalPaletteBrushContracts();
    CheckCompressedDibContracts();
    CheckDibReadbackContracts();
    CheckPathContracts();
    return failure;
}
#else
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    failure = 0;
    CheckPaintContracts(instance);
    CheckGdiObjectContracts();
    CheckCompatibleBitmapContracts();
    CheckBrushContracts();
    CheckPackedDibBrushContracts();
    CheckLogicalPaletteBrushContracts();
    CheckCompressedDibContracts();
    CheckDibReadbackContracts();
    CheckPathContracts();
    return failure ? failure : CheckPropertySheet(instance, nullptr, true);
}
#endif
