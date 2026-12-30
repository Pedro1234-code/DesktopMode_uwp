#include "Bridge\\GDI\\MiniGdi.h"
#include "Bridge/GDI/DirectWriteText.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <new>
#include <utility>

namespace Win32Bridge
{
namespace Bridge
{
namespace MiniGdi
{
namespace
{
    // Hand-authored 5x7 source glyphs.  Each low five bits is one row, from
    // left to right (bit 4 through bit 0). RasterGlyph expands the rows into
    // the selected font cell while retaining a small inter-character margin.
    struct GlyphRows
    {
        std::uint8_t rows[7];
    };

    int SaturateToInt(std::int64_t value);

    // Printable ASCII from U+0020 (space) through U+005F (underscore).
    const GlyphRows kAsciiGlyphs[] =
    {
        { { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } }, // space
        { { 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 } }, // !
        { { 0x0a, 0x0a, 0x0a, 0x00, 0x00, 0x00, 0x00 } }, // "
        { { 0x0a, 0x1f, 0x0a, 0x0a, 0x1f, 0x0a, 0x00 } }, // #
        { { 0x04, 0x0f, 0x14, 0x0e, 0x05, 0x1e, 0x04 } }, // $
        { { 0x19, 0x1a, 0x04, 0x08, 0x16, 0x13, 0x00 } }, // %
        { { 0x0c, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0d } }, // &
        { { 0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00 } }, // '
        { { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 } }, // (
        { { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 } }, // )
        { { 0x00, 0x15, 0x0e, 0x1f, 0x0e, 0x15, 0x00 } }, // *
        { { 0x00, 0x04, 0x04, 0x1f, 0x04, 0x04, 0x00 } }, // +
        { { 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08 } }, // ,
        { { 0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00 } }, // -
        { { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04 } }, // .
        { { 0x01, 0x02, 0x04, 0x08, 0x10, 0x00, 0x00 } }, // /
        { { 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e } }, // 0
        { { 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e } }, // 1
        { { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f } }, // 2
        { { 0x1e, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x1e } }, // 3
        { { 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 } }, // 4
        { { 0x1f, 0x10, 0x10, 0x1e, 0x01, 0x01, 0x1e } }, // 5
        { { 0x0e, 0x10, 0x10, 0x1e, 0x11, 0x11, 0x0e } }, // 6
        { { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } }, // 7
        { { 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e } }, // 8
        { { 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x01, 0x0e } }, // 9
        { { 0x00, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00 } }, // :
        { { 0x00, 0x04, 0x00, 0x00, 0x04, 0x04, 0x08 } }, // ;
        { { 0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02 } }, // <
        { { 0x00, 0x00, 0x1f, 0x00, 0x1f, 0x00, 0x00 } }, // =
        { { 0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08 } }, // >
        { { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 } }, // ?
        { { 0x0e, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0f } }, // @
        { { 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } }, // A
        { { 0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e } }, // B
        { { 0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e } }, // C
        { { 0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e } }, // D
        { { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f } }, // E
        { { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10 } }, // F
        { { 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f } }, // G
        { { 0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } }, // H
        { { 0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e } }, // I
        { { 0x01, 0x01, 0x01, 0x01, 0x11, 0x11, 0x0e } }, // J
        { { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } }, // K
        { { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f } }, // L
        { { 0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11 } }, // M
        { { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 } }, // N
        { { 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e } }, // O
        { { 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 } }, // P
        { { 0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d } }, // Q
        { { 0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11 } }, // R
        { { 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e } }, // S
        { { 0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } }, // T
        { { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e } }, // U
        { { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04 } }, // V
        { { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1b, 0x11 } }, // W
        { { 0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11 } }, // X
        { { 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04 } }, // Y
        { { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f } }, // Z
        { { 0x0e, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0e } }, // [
        { { 0x10, 0x08, 0x04, 0x02, 0x01, 0x00, 0x00 } }, // reverse solidus
        { { 0x0e, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0e } }, // ]
        { { 0x04, 0x0a, 0x11, 0x00, 0x00, 0x00, 0x00 } }, // ^
        { { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f } }  // _
    };
    static_assert(
        sizeof(kAsciiGlyphs) / sizeof(kAsciiGlyphs[0]) == L'_' - L' ' + 1,
        "ASCII fallback glyph table must cover U+0020 through U+005F");

    const GlyphRows kGrave = { { 0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00 } };
    const GlyphRows kLeftBrace = { { 0x03, 0x04, 0x04, 0x08, 0x04, 0x04, 0x03 } };
    const GlyphRows kVerticalBar = { { 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } };
    const GlyphRows kRightBrace = { { 0x18, 0x04, 0x04, 0x02, 0x04, 0x04, 0x18 } };
    const GlyphRows kTilde = { { 0x00, 0x00, 0x09, 0x16, 0x00, 0x00, 0x00 } };

    const GlyphRows kLowercaseGlyphs[] =
    {
        { { 0x00, 0x00, 0x0e, 0x01, 0x0f, 0x11, 0x0f } }, // a
        { { 0x10, 0x10, 0x1e, 0x11, 0x11, 0x11, 0x1e } }, // b
        { { 0x00, 0x00, 0x0e, 0x11, 0x10, 0x11, 0x0e } }, // c
        { { 0x01, 0x01, 0x0f, 0x11, 0x11, 0x11, 0x0f } }, // d
        { { 0x00, 0x00, 0x0e, 0x11, 0x1f, 0x10, 0x0e } }, // e
        { { 0x06, 0x09, 0x08, 0x1c, 0x08, 0x08, 0x08 } }, // f
        { { 0x00, 0x00, 0x0f, 0x11, 0x0f, 0x01, 0x0e } }, // g
        { { 0x10, 0x10, 0x1e, 0x11, 0x11, 0x11, 0x11 } }, // h
        { { 0x04, 0x00, 0x0c, 0x04, 0x04, 0x04, 0x0e } }, // i
        { { 0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0c } }, // j
        { { 0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12 } }, // k
        { { 0x0c, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e } }, // l
        { { 0x00, 0x00, 0x1a, 0x15, 0x15, 0x11, 0x11 } }, // m
        { { 0x00, 0x00, 0x1e, 0x11, 0x11, 0x11, 0x11 } }, // n
        { { 0x00, 0x00, 0x0e, 0x11, 0x11, 0x11, 0x0e } }, // o
        { { 0x00, 0x00, 0x1e, 0x11, 0x11, 0x1e, 0x10 } }, // p
        { { 0x00, 0x00, 0x0f, 0x11, 0x11, 0x0f, 0x01 } }, // q
        { { 0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10 } }, // r
        { { 0x00, 0x00, 0x0f, 0x10, 0x0e, 0x01, 0x1e } }, // s
        { { 0x08, 0x08, 0x1c, 0x08, 0x08, 0x09, 0x06 } }, // t
        { { 0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0d } }, // u
        { { 0x00, 0x00, 0x11, 0x11, 0x11, 0x0a, 0x04 } }, // v
        { { 0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0a } }, // w
        { { 0x00, 0x00, 0x11, 0x0a, 0x04, 0x0a, 0x11 } }, // x
        { { 0x00, 0x00, 0x11, 0x11, 0x0f, 0x01, 0x0e } }, // y
        { { 0x00, 0x00, 0x1f, 0x02, 0x04, 0x08, 0x1f } }  // z
    };
    static_assert(
        sizeof(kLowercaseGlyphs) / sizeof(kLowercaseGlyphs[0]) == L'z' - L'a' + 1,
        "lowercase fallback glyph table must cover ASCII a-z");

    const GlyphRows& GlyphForCharacter(wchar_t character)
    {
        // The compact fallback has no combining-mark rasterizer. Preserve
        // legibility for the Latin scripts commonly found in localized Win32
        // resources by mapping precomposed letters to their base glyph.
        switch (character)
        {
        case 0x00c0: case 0x00c1: case 0x00c2: case 0x00c3: case 0x00c4: case 0x00c5: character = L'A'; break;
        case 0x00c6: character = L'A'; break;
        case 0x00c7: character = L'C'; break;
        case 0x00c8: case 0x00c9: case 0x00ca: case 0x00cb: character = L'E'; break;
        case 0x00cc: case 0x00cd: case 0x00ce: case 0x00cf: character = L'I'; break;
        case 0x00d1: character = L'N'; break;
        case 0x00d2: case 0x00d3: case 0x00d4: case 0x00d5: case 0x00d6: case 0x00d8: character = L'O'; break;
        case 0x00d9: case 0x00da: case 0x00db: case 0x00dc: character = L'U'; break;
        case 0x00dd: character = L'Y'; break;
        case 0x00e0: case 0x00e1: case 0x00e2: case 0x00e3: case 0x00e4: case 0x00e5: character = L'a'; break;
        case 0x00e6: character = L'a'; break;
        case 0x00e7: character = L'c'; break;
        case 0x00e8: case 0x00e9: case 0x00ea: case 0x00eb: character = L'e'; break;
        case 0x00ec: case 0x00ed: case 0x00ee: case 0x00ef: character = L'i'; break;
        case 0x00f1: character = L'n'; break;
        case 0x00f2: case 0x00f3: case 0x00f4: case 0x00f5: case 0x00f6: case 0x00f8: character = L'o'; break;
        case 0x00f9: case 0x00fa: case 0x00fb: case 0x00fc: character = L'u'; break;
        case 0x00fd: case 0x00ff: character = L'y'; break;
        case 0x2013: case 0x2014: character = L'-'; break;
        case 0x201c: case 0x201d: character = L'"'; break;
        case 0x2018: case 0x2019: character = L'\''; break;
        default: break;
        }

        if (character >= L'a' && character <= L'z')
        {
            return kLowercaseGlyphs[character - L'a'];
        }

        if (character >= L' ' && character <= L'_')
        {
            return kAsciiGlyphs[character - L' '];
        }

        switch (character)
        {
        case L'`': return kGrave;
        case L'{': return kLeftBrace;
        case L'|': return kVerticalBar;
        case L'}': return kRightBrace;
        case L'~': return kTilde;
        default: return kAsciiGlyphs[L'?' - L' '];
        }
    }

    Size TextExtentForCount(std::size_t characterCount, const Size& cell)
    {
        const std::size_t maximumWidth = static_cast<std::size_t>(std::numeric_limits<int>::max());
        const int width = characterCount > maximumWidth / static_cast<std::size_t>(cell.width)
            ? std::numeric_limits<int>::max()
            : static_cast<int>(characterCount * static_cast<std::size_t>(cell.width));
        return Size{ width, characterCount == 0 ? 0 : cell.height };
    }

    bool RasterGlyph(
        Surface& surface,
        int cellLeft,
        int cellTop,
        const GlyphRows& glyph,
        Color color,
        const Rect& clip,
        const Size& cell)
    {
        if (Alpha(color) == 0)
        {
            return false;
        }

        bool drawn = false;
        for (int row = 0; row != 7; ++row)
        {
            const std::uint8_t bits = glyph.rows[row];
            for (int column = 0; column != 5; ++column)
            {
                if ((bits & (1u << (4 - column))) == 0)
                {
                    continue;
                }

                const int inkLeft = (std::max)(1, cell.width / 8);
                const int inkTop = (std::max)(1, cell.height / 16);
                const int inkWidth = (std::max)(1, cell.width - 2 * inkLeft);
                const int inkHeight = (std::max)(1, cell.height - 2 * inkTop);
                const int left = SaturateToInt(static_cast<std::int64_t>(cellLeft) + inkLeft +
                    static_cast<std::int64_t>(column) * inkWidth / 5);
                const int top = SaturateToInt(static_cast<std::int64_t>(cellTop) + inkTop +
                    static_cast<std::int64_t>(row) * inkHeight / 7);
                const int right = SaturateToInt(static_cast<std::int64_t>(cellLeft) + inkLeft +
                    static_cast<std::int64_t>(column + 1) * inkWidth / 5);
                const int bottom = SaturateToInt(static_cast<std::int64_t>(cellTop) + inkTop +
                    static_cast<std::int64_t>(row + 1) * inkHeight / 7);
                drawn = FillRect(surface, Rect{ left, top, right, bottom }, color, &clip) || drawn;
            }
        }
        return drawn;
    }

    int SaturateToInt(std::int64_t value)
    {
        if (value > static_cast<std::int64_t>(std::numeric_limits<int>::max()))
        {
            return std::numeric_limits<int>::max();
        }

        if (value < static_cast<std::int64_t>(std::numeric_limits<int>::min()))
        {
            return std::numeric_limits<int>::min();
        }

        return static_cast<int>(value);
    }

    Rect SurfaceClip(const Surface& surface, const Rect* requestedClip)
    {
        Rect result = surface.Bounds();
        if (requestedClip != nullptr)
        {
            result = IntersectRect(result, *requestedClip);
        }

        return result;
    }

    Rect EffectiveRect(const Surface& surface, const Rect& rect, const Rect* clip)
    {
        return IntersectRect(NormalizeRect(rect), SurfaceClip(surface, clip));
    }

    void BlendPixel(Color* destination, Color source)
    {
        if (destination != nullptr)
        {
            *destination = BlendSourceOver(source, *destination);
        }
    }

    enum LineOutCode : unsigned int
    {
        LineInside = 0,
        LineLeft = 1,
        LineRight = 2,
        LineTop = 4,
        LineBottom = 8
    };

    unsigned int OutCode(double x, double y, const Rect& bounds)
    {
        unsigned int code = LineInside;
        const double right = static_cast<double>(bounds.right - 1);
        const double bottom = static_cast<double>(bounds.bottom - 1);

        if (x < bounds.left)
        {
            code |= LineLeft;
        }
        else if (x > right)
        {
            code |= LineRight;
        }

        if (y < bounds.top)
        {
            code |= LineTop;
        }
        else if (y > bottom)
        {
            code |= LineBottom;
        }

        return code;
    }

    // Cohen-Sutherland clipping keeps Bresenham bounded to the destination
    // surface even when a guest sends a line with deliberately huge points.
    bool ClipLineToRect(Point* from, Point* to, const Rect& bounds)
    {
        if (from == nullptr || to == nullptr || bounds.Empty())
        {
            return false;
        }

        double x0 = static_cast<double>(from->x);
        double y0 = static_cast<double>(from->y);
        double x1 = static_cast<double>(to->x);
        double y1 = static_cast<double>(to->y);

        for (int attempt = 0; attempt != 12; ++attempt)
        {
            const unsigned int code0 = OutCode(x0, y0, bounds);
            const unsigned int code1 = OutCode(x1, y1, bounds);

            if ((code0 | code1) == LineInside)
            {
                const int minimumX = bounds.left;
                const int maximumX = bounds.right - 1;
                const int minimumY = bounds.top;
                const int maximumY = bounds.bottom - 1;
                from->x = std::max(minimumX, std::min(maximumX, static_cast<int>(std::lround(x0))));
                from->y = std::max(minimumY, std::min(maximumY, static_cast<int>(std::lround(y0))));
                to->x = std::max(minimumX, std::min(maximumX, static_cast<int>(std::lround(x1))));
                to->y = std::max(minimumY, std::min(maximumY, static_cast<int>(std::lround(y1))));
                return true;
            }

            if ((code0 & code1) != LineInside)
            {
                return false;
            }

            const unsigned int outside = code0 != LineInside ? code0 : code1;
            double x = 0;
            double y = 0;

            if ((outside & LineTop) != 0)
            {
                if (y1 == y0)
                {
                    return false;
                }
                y = bounds.top;
                x = x0 + (x1 - x0) * (y - y0) / (y1 - y0);
            }
            else if ((outside & LineBottom) != 0)
            {
                if (y1 == y0)
                {
                    return false;
                }
                y = bounds.bottom - 1;
                x = x0 + (x1 - x0) * (y - y0) / (y1 - y0);
            }
            else if ((outside & LineRight) != 0)
            {
                if (x1 == x0)
                {
                    return false;
                }
                x = bounds.right - 1;
                y = y0 + (y1 - y0) * (x - x0) / (x1 - x0);
            }
            else
            {
                if (x1 == x0)
                {
                    return false;
                }
                x = bounds.left;
                y = y0 + (y1 - y0) * (x - x0) / (x1 - x0);
            }

            if (outside == code0)
            {
                x0 = x;
                y0 = y;
            }
            else
            {
                x1 = x;
                y1 = y;
            }
        }

        // A finite line against a finite axis-aligned rectangle should finish
        // in at most four intersections.  Treat anything else as malformed
        // rather than risk a non-terminating guest-triggered draw operation.
        return false;
    }
}

Size FontCellSize(const Font& font)
{
    constexpr std::int64_t minimumCell = 1;
    constexpr std::int64_t maximumCell = 512;
    const std::int64_t requestedHeight = font.height < 0
        ? -static_cast<std::int64_t>(font.height)
        : static_cast<std::int64_t>(font.height);
    const int height = static_cast<int>((std::max)(minimumCell,
        (std::min)(requestedHeight == 0 ? static_cast<std::int64_t>(DefaultTextGlyphHeight) : requestedHeight,
            maximumCell)));
    const std::int64_t requestedWidth = font.width < 0
        ? -static_cast<std::int64_t>(font.width)
        : static_cast<std::int64_t>(font.width);
    const int width = requestedWidth == 0
        ? (std::max)(1, (height * DefaultTextGlyphWidth + DefaultTextGlyphHeight / 2) /
            DefaultTextGlyphHeight)
        : static_cast<int>((std::max)(minimumCell, (std::min)(requestedWidth, maximumCell)));
    return Size{ width, height };
}

bool Rect::Empty() const
{
    return right <= left || bottom <= top;
}

Rect NormalizeRect(const Rect& rect)
{
    return Rect
    {
        std::min(rect.left, rect.right),
        std::min(rect.top, rect.bottom),
        std::max(rect.left, rect.right),
        std::max(rect.top, rect.bottom)
    };
}

Rect IntersectRect(const Rect& first, const Rect& second)
{
    const Rect normalizedFirst = NormalizeRect(first);
    const Rect normalizedSecond = NormalizeRect(second);
    const int left = std::max(normalizedFirst.left, normalizedSecond.left);
    const int top = std::max(normalizedFirst.top, normalizedSecond.top);
    const int right = std::min(normalizedFirst.right, normalizedSecond.right);
    const int bottom = std::min(normalizedFirst.bottom, normalizedSecond.bottom);
    if (right <= left || bottom <= top)
    {
        // Keep an empty intersection canonical.  A later NormalizeRect() must
        // never accidentally turn a disjoint clip into a drawable region.
        return Rect{ left, top, left, top };
    }

    return Rect{ left, top, right, bottom };
}

namespace
{
    bool RegionContainsCell(const Region& region, int x, int y)
    {
        for (const Rect& rect : region.rectangles)
            if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom)
                return true;
        return false;
    }

    enum class RegionBoolean { Intersect, Union, Xor, Subtract };

    Region CombineRegions(const Region& first, const Region& second, RegionBoolean operation)
    {
        std::vector<int> ys;
        const auto collect = [&](const Region& region)
        {
            for (const Rect& source : region.rectangles)
            {
                const Rect rect = NormalizeRect(source);
                if (rect.Empty()) continue;
                ys.push_back(rect.top);
                ys.push_back(rect.bottom);
            }
        };
        collect(first);
        collect(second);
        if (ys.size() < 2) return {};
        std::sort(ys.begin(), ys.end());
        ys.erase(std::unique(ys.begin(), ys.end()), ys.end());

        const auto activeIntervals = [](const Region& region, int y)
        {
            std::vector<std::pair<int, int>> intervals;
            for (const Rect& rect : region.rectangles)
                if (rect.top <= y && y < rect.bottom && !rect.Empty())
                    intervals.emplace_back(rect.left, rect.right);
            std::sort(intervals.begin(), intervals.end());
            std::vector<std::pair<int, int>> merged;
            for (const auto& interval : intervals)
            {
                if (merged.empty() || interval.first > merged.back().second)
                    merged.push_back(interval);
                else
                    merged.back().second = (std::max)(merged.back().second, interval.second);
            }
            return merged;
        };
        const auto contains = [](const std::vector<std::pair<int, int>>& intervals, int x)
        {
            for (const auto& interval : intervals)
            {
                if (x < interval.first) return false;
                if (x < interval.second) return true;
            }
            return false;
        };

        Region result;
        std::vector<std::size_t> previousRuns;
        for (std::size_t y = 0; y + 1 < ys.size(); ++y)
        {
            const auto firstIntervals = activeIntervals(first, ys[y]);
            const auto secondIntervals = activeIntervals(second, ys[y]);
            std::vector<int> xs;
            for (const auto& interval : firstIntervals)
            {
                xs.push_back(interval.first);
                xs.push_back(interval.second);
            }
            for (const auto& interval : secondIntervals)
            {
                xs.push_back(interval.first);
                xs.push_back(interval.second);
            }
            std::sort(xs.begin(), xs.end());
            xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
            std::vector<std::pair<int, int>> runs;
            bool open = false;
            int runLeft = 0;
            for (std::size_t x = 0; x + 1 < xs.size(); ++x)
            {
                const bool inFirst = contains(firstIntervals, xs[x]);
                const bool inSecond = contains(secondIntervals, xs[x]);
                bool include = false;
                switch (operation)
                {
                case RegionBoolean::Intersect: include = inFirst && inSecond; break;
                case RegionBoolean::Union: include = inFirst || inSecond; break;
                case RegionBoolean::Xor: include = inFirst != inSecond; break;
                case RegionBoolean::Subtract: include = inFirst && !inSecond; break;
                }
                if (include && !open)
                {
                    open = true;
                    runLeft = xs[x];
                }
                if (open && (!include || x + 2 == xs.size()))
                {
                    const int runRight = include && x + 2 == xs.size() ? xs[x + 1] : xs[x];
                    runs.emplace_back(runLeft, runRight);
                    open = false;
                }
            }

            std::vector<std::size_t> currentRuns;
            for (const auto& run : runs)
            {
                std::size_t match = static_cast<std::size_t>(-1);
                for (std::size_t candidate : previousRuns)
                {
                    const Rect& prior = result.rectangles[candidate];
                    if (prior.left == run.first && prior.right == run.second && prior.bottom == ys[y])
                    {
                        match = candidate;
                        break;
                    }
                }
                if (match != static_cast<std::size_t>(-1))
                {
                    result.rectangles[match].bottom = ys[y + 1];
                    currentRuns.push_back(match);
                }
                else
                {
                    result.rectangles.push_back({ run.first, ys[y], run.second, ys[y + 1] });
                    currentRuns.push_back(result.rectangles.size() - 1);
                }
            }
            previousRuns = std::move(currentRuns);
        }
        return result;
    }
}

bool Region::Contains(Point point) const
{
    return RegionContainsCell(*this, point.x, point.y);
}

Rect Region::Bounds() const
{
    if (rectangles.empty()) return {};
    Rect bounds = rectangles.front();
    for (std::size_t index = 1; index < rectangles.size(); ++index)
    {
        bounds.left = (std::min)(bounds.left, rectangles[index].left);
        bounds.top = (std::min)(bounds.top, rectangles[index].top);
        bounds.right = (std::max)(bounds.right, rectangles[index].right);
        bounds.bottom = (std::max)(bounds.bottom, rectangles[index].bottom);
    }
    return bounds;
}

Region RectRegion(const Rect& source)
{
    const Rect rect = NormalizeRect(source);
    Region result;
    if (!rect.Empty()) result.rectangles.push_back(rect);
    return result;
}

Region IntersectRegion(const Region& first, const Region& second)
{
    return CombineRegions(first, second, RegionBoolean::Intersect);
}

Region UnionRegion(const Region& first, const Region& second)
{
    return CombineRegions(first, second, RegionBoolean::Union);
}

Region XorRegion(const Region& first, const Region& second)
{
    return CombineRegions(first, second, RegionBoolean::Xor);
}

Region SubtractRegion(const Region& first, const Region& second)
{
    return CombineRegions(first, second, RegionBoolean::Subtract);
}

Color BlendSourceOver(Color source, Color destination)
{
    const std::uint32_t sourceAlpha = Alpha(source);
    if (sourceAlpha == 0)
    {
        return destination;
    }

    if (sourceAlpha == 0xff)
    {
        return source;
    }

    const std::uint32_t destinationAlpha = Alpha(destination);
    const std::uint32_t inverseSourceAlpha = 0xff - sourceAlpha;
    const std::uint32_t outputAlpha = sourceAlpha +
        (destinationAlpha * inverseSourceAlpha + 127) / 255;

    if (outputAlpha == 0)
    {
        return Transparent;
    }

    const auto blendChannel = [sourceAlpha, destinationAlpha, inverseSourceAlpha, outputAlpha](
        std::uint8_t sourceChannel,
        std::uint8_t destinationChannel) -> std::uint8_t
    {
        const std::uint32_t numerator =
            static_cast<std::uint32_t>(sourceChannel) * sourceAlpha * 255 +
            static_cast<std::uint32_t>(destinationChannel) * destinationAlpha * inverseSourceAlpha;
        const std::uint32_t denominator = outputAlpha * 255;
        return static_cast<std::uint8_t>((numerator + denominator / 2) / denominator);
    };

    return MakeColor(
        blendChannel(Red(source), Red(destination)),
        blendChannel(Green(source), Green(destination)),
        blendChannel(Blue(source), Blue(destination)),
        static_cast<std::uint8_t>(outputAlpha));
}

Surface::Surface(int width, int height, Color clearColor)
{
    Resize(width, height, clearColor);
}

bool Surface::Resize(int width, int height, Color clearColor, bool bottomUp)
{
    if (width < 0 || height < 0)
    {
        return false;
    }

    if (width == 0 || height == 0)
    {
        m_width = width;
        m_height = height;
        m_bottomUp = bottomUp;
        m_pixels.clear();
        m_indexed = {};
        return true;
    }

    const std::size_t pixelWidth = static_cast<std::size_t>(width);
    const std::size_t pixelHeight = static_cast<std::size_t>(height);
    if (pixelHeight > std::numeric_limits<std::size_t>::max() / pixelWidth)
    {
        return false;
    }

    try
    {
        std::vector<Color> pixels(pixelWidth * pixelHeight, clearColor);
        m_pixels.swap(pixels);
        m_indexed = {};
        m_width = width;
        m_height = height;
        m_bottomUp = bottomUp;
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }
}

void Surface::Clear(Color color)
{
    std::fill(m_pixels.begin(), m_pixels.end(), color);
}

Color* Surface::PixelAt(int x, int y)
{
    if (x < 0 || y < 0 || x >= m_width || y >= m_height)
    {
        return nullptr;
    }

    const int row = m_bottomUp ? m_height - 1 - y : y;
    return &m_pixels[static_cast<std::size_t>(row) * m_width + x];
}

const Color* Surface::PixelAt(int x, int y) const
{
    if (x < 0 || y < 0 || x >= m_width || y >= m_height)
    {
        return nullptr;
    }

    const int row = m_bottomUp ? m_height - 1 - y : y;
    return &m_pixels[static_cast<std::size_t>(row) * m_width + x];
}

bool FillRect(Surface& surface, const Rect& rect, Color color, const Rect* clip)
{
    const Rect output = EffectiveRect(surface, rect, clip);
    if (output.Empty() || Alpha(color) == 0 || !surface.Data())
    {
        return false;
    }

    for (int y = output.top; y < output.bottom; ++y)
    {
        Color* pixel = surface.PixelAt(output.left, y);
        for (int x = output.left; x < output.right; ++x, ++pixel)
        {
            BlendPixel(pixel, color);
        }
    }

    return true;
}

bool StrokeRect(Surface& surface, const Rect& rect, Color color, int thickness, const Rect* clip)
{
    const Rect normalized = NormalizeRect(rect);
    if (normalized.Empty() || thickness <= 0 || Alpha(color) == 0)
    {
        return false;
    }

    const std::int64_t width = static_cast<std::int64_t>(normalized.right) - normalized.left;
    const std::int64_t height = static_cast<std::int64_t>(normalized.bottom) - normalized.top;
    const int horizontalThickness = static_cast<int>(std::min<std::int64_t>(thickness, height));
    const int verticalThickness = static_cast<int>(std::min<std::int64_t>(thickness, width));
    const int topInside = SaturateToInt(static_cast<std::int64_t>(normalized.top) + horizontalThickness);
    const int bottomInside = SaturateToInt(static_cast<std::int64_t>(normalized.bottom) - horizontalThickness);
    const int leftInside = SaturateToInt(static_cast<std::int64_t>(normalized.left) + verticalThickness);
    const int rightInside = SaturateToInt(static_cast<std::int64_t>(normalized.right) - verticalThickness);

    bool drawn = false;
    drawn = FillRect(surface, Rect{ normalized.left, normalized.top, normalized.right, topInside }, color, clip) || drawn;
    drawn = FillRect(surface, Rect{ normalized.left, bottomInside, normalized.right, normalized.bottom }, color, clip) || drawn;
    if (topInside < bottomInside)
    {
        drawn = FillRect(surface, Rect{ normalized.left, topInside, leftInside, bottomInside }, color, clip) || drawn;
        drawn = FillRect(surface, Rect{ rightInside, topInside, normalized.right, bottomInside }, color, clip) || drawn;
    }
    return drawn;
}

bool DrawLine(Surface& surface, Point from, Point to, Color color, int thickness, const Rect* clip)
{
    if (surface.Empty() || Alpha(color) == 0 || thickness <= 0)
    {
        return false;
    }

    const Rect outputClip = SurfaceClip(surface, clip);
    if (outputClip.Empty() || !ClipLineToRect(&from, &to, outputClip))
    {
        return false;
    }

    const int before = (thickness - 1) / 2;
    const int after = thickness / 2;
    const std::int64_t deltaX = std::llabs(static_cast<std::int64_t>(to.x) - from.x);
    const std::int64_t deltaY = -std::llabs(static_cast<std::int64_t>(to.y) - from.y);
    const int stepX = from.x < to.x ? 1 : -1;
    const int stepY = from.y < to.y ? 1 : -1;
    std::int64_t error = deltaX + deltaY;
    bool drawn = false;

    for (;;)
    {
        const Rect pointRect
        {
            SaturateToInt(static_cast<std::int64_t>(from.x) - before),
            SaturateToInt(static_cast<std::int64_t>(from.y) - before),
            SaturateToInt(static_cast<std::int64_t>(from.x) + after + 1),
            SaturateToInt(static_cast<std::int64_t>(from.y) + after + 1)
        };
        drawn = FillRect(surface, pointRect, color, &outputClip) || drawn;

        if (from.x == to.x && from.y == to.y)
        {
            break;
        }

        const std::int64_t doubledError = error * 2;
        if (doubledError >= deltaY)
        {
            error += deltaY;
            from.x += stepX;
        }
        if (doubledError <= deltaX)
        {
            error += deltaX;
            from.y += stepY;
        }
    }

    return drawn;
}

bool DrawRectangle(
    Surface& surface,
    const Rect& rect,
    Color fillColor,
    Color strokeColor,
    int strokeThickness,
    const Rect* clip)
{
    bool drawn = false;
    if (Alpha(fillColor) != 0)
    {
        drawn = FillRect(surface, rect, fillColor, clip) || drawn;
    }
    if (Alpha(strokeColor) != 0 && strokeThickness > 0)
    {
        drawn = StrokeRect(surface, rect, strokeColor, strokeThickness, clip) || drawn;
    }
    return drawn;
}

const Palette& DefaultPalette()
{
    static const Palette palette{DefaultPaletteHandle, std::make_shared<const std::vector<PaletteEntry>>(
        std::initializer_list<PaletteEntry>{{0, 0, 0, 0}, {128, 0, 0, 0}, {0, 128, 0, 0}, {128, 128, 0, 0},
            {0, 0, 128, 0}, {128, 0, 128, 0}, {0, 128, 128, 0}, {192, 192, 192, 0}, {192, 220, 192, 0}, {166, 202, 240, 0},
            {255, 251, 240, 0}, {160, 160, 164, 0}, {128, 128, 128, 0}, {255, 0, 0, 0}, {0, 255, 0, 0},
            {255, 255, 0, 0}, {0, 0, 255, 0}, {255, 0, 255, 0}, {0, 255, 255, 0}, {255, 255, 255, 0}})};
    return palette;
}

Color BrushPaint::Sample(int x, int y) const
{
    if (brush.isNull) return Transparent;
    const auto wrap = [](int coordinate, int start, int size)
    {
        const int offset = static_cast<int>((static_cast<std::int64_t>(coordinate) - start) % size);
        return offset < 0 ? offset + size : offset;
    };
    if (brush.pattern)
    {
        const auto& pattern = *brush.pattern;
        const Color pixel = *pattern.PixelAt(wrap(x, origin.x, pattern.Width()), wrap(y, origin.y, pattern.Height()));
        if (brush.monochrome) return MonochromeBit(pixel) ? background : text;
        if (brush.paletteIndexed)
        {
            const auto& colors = palette ? *palette : *DefaultPalette().entries;
            if (colors.empty()) return OpaqueBlack;
            const auto& entry = colors[pixel % colors.size()];
            return MakeColor(entry.red, entry.green, entry.blue);
        }
        return pixel | 0xff000000u;
    }
    if (brush.hatch < 0) return brush.color;
    const int column = wrap(x, origin.x, 8), row = wrap(y, origin.y, 8);
    bool ink = false;
    switch (brush.hatch)
    {
    case 0: ink = row == 4; break;
    case 1: ink = column == 4; break;
    case 2: ink = column + row == 7; break;
    case 3: ink = column == row; break;
    case 4: ink = row == 4 || column == 4; break;
    case 5: ink = column == row || column + row == 7; break;
    }
    return ink ? brush.color : (backgroundMode == BackgroundMode::Opaque ? background : Transparent);
}

bool DrawEllipse(
    Surface& surface,
    const Rect& rect,
    Color fillColor,
    Color strokeColor,
    int strokeThickness,
    const Rect* clip,
    const BrushPaint* brush)
{
    const Rect normalized = NormalizeRect(rect);
    const Rect output = EffectiveRect(surface, normalized, clip);
    if (normalized.Empty() || output.Empty())
    {
        return false;
    }

    const std::int64_t width = static_cast<std::int64_t>(normalized.right) - normalized.left;
    const std::int64_t height = static_cast<std::int64_t>(normalized.bottom) - normalized.top;
    if (width <= 0 || height <= 0)
    {
        return false;
    }

    // Use pixel centers and a half-open bounding RECT.  Computing the center
    // and radii in double after widening to int64_t keeps INT_MIN/INT_MAX
    // guest coordinates finite and avoids signed-overflow paths.
    const double centerX =
        (static_cast<double>(normalized.left) + static_cast<double>(normalized.right)) * 0.5;
    const double centerY =
        (static_cast<double>(normalized.top) + static_cast<double>(normalized.bottom)) * 0.5;
    const double radiusX = static_cast<double>(width) * 0.5;
    const double radiusY = static_cast<double>(height) * 0.5;
    if (radiusX <= 0.0 || radiusY <= 0.0)
    {
        return false;
    }

    const bool drawFill = brush ? !brush->brush.isNull : Alpha(fillColor) != 0;
    const bool drawStroke = Alpha(strokeColor) != 0 && strokeThickness > 0;
    if ((!drawFill && !drawStroke) || !surface.Data())
    {
        return false;
    }

    const std::int64_t inset = drawStroke ? static_cast<std::int64_t>(strokeThickness) : 0;
    const std::int64_t innerWidth = width - inset * 2;
    const std::int64_t innerHeight = height - inset * 2;
    const bool hasInnerEllipse = innerWidth > 0 && innerHeight > 0;
    const double innerRadiusX = hasInnerEllipse ? static_cast<double>(innerWidth) * 0.5 : 0.0;
    const double innerRadiusY = hasInnerEllipse ? static_cast<double>(innerHeight) * 0.5 : 0.0;

    bool drawn = false;
    for (int y = output.top; y < output.bottom; ++y)
    {
        const double dy = (static_cast<double>(y) + 0.5) - centerY;
        const double outerY = (dy * dy) / (radiusY * radiusY);
        Color* pixel = surface.PixelAt(output.left, y);
        for (int x = output.left; x < output.right; ++x, ++pixel)
        {
            const double dx = (static_cast<double>(x) + 0.5) - centerX;
            const bool insideOuter = (dx * dx) / (radiusX * radiusX) + outerY <= 1.0;
            if (!insideOuter)
            {
                continue;
            }

            if (drawFill)
            {
                BlendPixel(pixel, brush ? brush->Sample(x, y) : fillColor);
                drawn = true;
            }

            bool insideInner = false;
            if (drawStroke && hasInnerEllipse)
            {
                const double innerDx = (static_cast<double>(x) + 0.5) - centerX;
                const double innerDy = (static_cast<double>(y) + 0.5) - centerY;
                insideInner =
                    (innerDx * innerDx) / (innerRadiusX * innerRadiusX) +
                    (innerDy * innerDy) / (innerRadiusY * innerRadiusY) <= 1.0;
            }

            if (drawStroke && !insideInner)
            {
                BlendPixel(pixel, strokeColor);
                drawn = true;
            }
        }
    }

    return drawn;
}

bool CopyRect(
    Surface& destination,
    Point destinationOrigin,
    const Surface& source,
    const Rect& sourceRect,
    const Rect* sourceClip,
    const Rect* destinationClip)
{
    if (destination.Empty() || source.Empty())
    {
        return false;
    }

    const Rect requestedSource = NormalizeRect(sourceRect);
    const Rect allowedSource = SurfaceClip(source, sourceClip);
    const Rect allowedDestination = SurfaceClip(destination, destinationClip);
    if (requestedSource.Empty() || allowedSource.Empty() || allowedDestination.Empty())
    {
        return false;
    }

    std::int64_t sourceLeft = requestedSource.left;
    std::int64_t sourceTop = requestedSource.top;
    std::int64_t sourceRight = requestedSource.right;
    std::int64_t sourceBottom = requestedSource.bottom;
    std::int64_t destinationLeft = destinationOrigin.x;
    std::int64_t destinationTop = destinationOrigin.y;

    // Clip source first and move the destination origin by the same delta so
    // source pixel (sourceRect.left, sourceRect.top) always maps to destOrigin.
    if (sourceLeft < allowedSource.left)
    {
        const std::int64_t delta = static_cast<std::int64_t>(allowedSource.left) - sourceLeft;
        sourceLeft += delta;
        destinationLeft += delta;
    }
    if (sourceTop < allowedSource.top)
    {
        const std::int64_t delta = static_cast<std::int64_t>(allowedSource.top) - sourceTop;
        sourceTop += delta;
        destinationTop += delta;
    }
    sourceRight = std::min<std::int64_t>(sourceRight, allowedSource.right);
    sourceBottom = std::min<std::int64_t>(sourceBottom, allowedSource.bottom);
    if (sourceRight <= sourceLeft || sourceBottom <= sourceTop)
    {
        return false;
    }

    std::int64_t destinationRight = destinationLeft + (sourceRight - sourceLeft);
    std::int64_t destinationBottom = destinationTop + (sourceBottom - sourceTop);

    // Then clip the destination and advance the paired source coordinates.
    if (destinationLeft < allowedDestination.left)
    {
        const std::int64_t delta = static_cast<std::int64_t>(allowedDestination.left) - destinationLeft;
        destinationLeft += delta;
        sourceLeft += delta;
    }
    if (destinationTop < allowedDestination.top)
    {
        const std::int64_t delta = static_cast<std::int64_t>(allowedDestination.top) - destinationTop;
        destinationTop += delta;
        sourceTop += delta;
    }
    if (destinationRight > allowedDestination.right)
    {
        const std::int64_t delta = destinationRight - allowedDestination.right;
        destinationRight -= delta;
        sourceRight -= delta;
    }
    if (destinationBottom > allowedDestination.bottom)
    {
        const std::int64_t delta = destinationBottom - allowedDestination.bottom;
        destinationBottom -= delta;
        sourceBottom -= delta;
    }
    if (destinationRight <= destinationLeft || destinationBottom <= destinationTop ||
        sourceRight <= sourceLeft || sourceBottom <= sourceTop)
    {
        return false;
    }

    const int sourceX = static_cast<int>(sourceLeft);
    const int sourceY = static_cast<int>(sourceTop);
    const int destinationX = static_cast<int>(destinationLeft);
    const int destinationY = static_cast<int>(destinationTop);
    const int width = static_cast<int>(sourceRight - sourceLeft);
    const int height = static_cast<int>(sourceBottom - sourceTop);

    if (!source.Data() || !destination.Data()) return false;
    const std::size_t rowBytes = static_cast<std::size_t>(width) * sizeof(Color);
    const bool reverse = &source == &destination && destinationY > sourceY;
    for (int index = 0; index < height; ++index)
    {
        const int row = reverse ? height - 1 - index : index;
        std::memmove(destination.PixelAt(destinationX, destinationY + row),
            source.PixelAt(sourceX, sourceY + row), rowBytes);
    }

    return true;
}

GdiContext::GdiContext()
{
    m_defaultPen.color = OpaqueBlack;
    m_defaultPen.width = 1;
    m_defaultPen.isNull = false;
    m_defaultBrush.color = OpaqueWhite;
    m_defaultBrush.isNull = false;
    m_defaultFont.height = DefaultTextGlyphHeight;
    m_defaultFont.width = DefaultTextGlyphWidth;
    m_defaultFont.weight = 400;
}

DcHandle GdiContext::CreateDc(Surface* surface)
{
    if (surface == nullptr)
    {
        return InvalidDc;
    }

    DeviceContext dc;
    dc.surface = surface;
    dc.clip = RectRegion(surface->Bounds());
    dc.isMemoryDc = false;
    return AllocateDc(dc);
}

DcHandle GdiContext::CreateMemoryDc()
{
    DeviceContext dc;
    dc.surface = nullptr;
    dc.clip = Region{};
    dc.bitmap = InvalidObject;
    dc.isMemoryDc = true;
    return AllocateDc(dc);
}

bool GdiContext::DestroyDc(DcHandle dc)
{
    m_savedDcs.erase(dc);
    return m_dcs.erase(dc) != 0;
}

int GdiContext::SaveDc(DcHandle dc)
{
    const auto context = FindDc(dc);
    if (!context) return 0;
    auto& saved = m_savedDcs[dc];
    saved.push_back(*context);
    return static_cast<int>(saved.size());
}

bool GdiContext::RestoreDc(DcHandle dc, int saved)
{
    auto context = FindDc(dc);
    auto found = m_savedDcs.find(dc);
    if (!context || !saved || found == m_savedDcs.end()) return false;
    auto& stack = found->second;
    const long long index = saved < 0 ? static_cast<long long>(stack.size()) + saved : static_cast<long long>(saved) - 1;
    if (index < 0 || static_cast<size_t>(index) >= stack.size()) return false;
    DeviceContext restored = std::move(stack[static_cast<size_t>(index)]);
    // A window DC keeps its current backing surface after a resize. A memory
    // DC instead restores the selected bitmap along with the drawing state.
    restored.surface = context->isMemoryDc ? ResolveBitmap(restored.bitmap) : context->surface;
    restored.paintClip = std::move(context->paintClip);
    restored.windowClip = std::move(context->windowClip);
    RefreshClip(restored);
    *context = std::move(restored);
    stack.resize(static_cast<size_t>(index));
    return true;
}
void GdiContext::Reset()
{
    // Device contexts can hold non-owning pointers to a window Surface, while
    // bitmap objects own their own Surface.  Drop both collections together so
    // no later bridge call can observe either kind after a guest has exited.
    // Do not reset the allocators: a stale handle from that guest must never
    // resolve to a fresh resource in a subsequent run.
    m_savedDcs.clear();
    m_dcs.clear();
    m_objects.clear();
    for (auto& object : m_defaultObjects) object = InvalidObject;
    for (auto& object : m_stockObjects) object = InvalidObject;
}

bool GdiContext::HasDc(DcHandle dc) const
{
    return FindDc(dc) != nullptr;
}

bool GdiContext::IsMemoryDc(DcHandle dc) const
{
    const DeviceContext* context = FindDc(dc);
    return context != nullptr && context->isMemoryDc;
}

Surface* GdiContext::GetSurface(DcHandle dc)
{
    DeviceContext* context = FindDc(dc);
    return context == nullptr ? nullptr : context->surface;
}

const Surface* GdiContext::GetSurface(DcHandle dc) const
{
    const DeviceContext* context = FindDc(dc);
    return context == nullptr ? nullptr : context->surface;
}

ObjectHandle GdiContext::CreatePen(Color color, int width, int logicalWidth, unsigned style)
{
    if (width <= 0)
    {
        return InvalidObject;
    }

    GdiObject object;
    object.kind = ObjectKind::Pen;
    object.pen.color = color;
    object.pen.width = width;
    object.pen.logicalWidth = logicalWidth < 0 ? width : logicalWidth;
    object.pen.style = style;
    object.pen.isNull = false;
    return AllocateObject(object);
}

ObjectHandle GdiContext::CreateNullPen()
{
    GdiObject object;
    object.kind = ObjectKind::Pen;
    object.pen.isNull = true;
    return AllocateObject(object);
}

ObjectHandle GdiContext::CreateSolidBrush(Color color)
{
    GdiObject object;
    object.kind = ObjectKind::Brush;
    object.brush.color = color;
    object.brush.isNull = false;
    return AllocateObject(object);
}

ObjectHandle GdiContext::CreatePatternBrush(BitmapHandle bitmap)
{
    const auto* surface = GetBitmapSurface(bitmap);
    BitmapFormat format;
    if (!surface || surface->Empty() || !GetBitmapFormat(bitmap, &format)) return InvalidObject;
    try
    {
        return CreatePatternBrush(*surface, bitmap, format.bitsPerPixel == 1, false);
    }
    catch (const std::bad_alloc&)
    {
        return InvalidObject;
    }
}

ObjectHandle GdiContext::CreatePatternBrush(Surface surface, std::uintptr_t source, bool monochrome, bool dibPattern,
    bool paletteIndexed)
{
    if (surface.Empty()) return InvalidObject;
    GdiObject object;
    object.kind = ObjectKind::Brush;
    object.brush.patternSource = source;
    object.brush.monochrome = monochrome;
    object.brush.dibPattern = dibPattern;
    object.brush.paletteIndexed = paletteIndexed;
    try
    {
        object.brush.pattern = std::make_shared<Surface>(std::move(surface));
        return AllocateObject(object);
    }
    catch (const std::bad_alloc&)
    {
        return InvalidObject;
    }
}

ObjectHandle GdiContext::CreateHatchBrush(int hatch, Color color)
{
    if (hatch < 0 || hatch > 5) return InvalidObject;
    GdiObject object;
    object.kind = ObjectKind::Brush;
    object.brush.hatch = hatch;
    object.brush.color = color;
    return AllocateObject(object);
}

ObjectHandle GdiContext::CreateNullBrush()
{
    GdiObject object;
    object.kind = ObjectKind::Brush;
    object.brush.isNull = true;
    return AllocateObject(object);
}

ObjectHandle GdiContext::CreateFont(const Font& font)
{
    GdiObject object;
    object.kind = ObjectKind::Font;
    object.font = font;
    return AllocateObject(object);
}

BitmapHandle GdiContext::CreateBitmap(int width, int height, Color clearColor, const BitmapFormat& format)
{
    if (width <= 0 || height <= 0)
    {
        return InvalidObject;
    }

    std::shared_ptr<Surface> bitmap;
    try
    {
        bitmap = std::make_shared<Surface>();
    }
    catch (const std::bad_alloc&)
    {
        return InvalidObject;
    }

    if (!bitmap->Resize(width, height, clearColor, format.dibHeight > 0))
    {
        return InvalidObject;
    }

    GdiObject object;
    object.kind = ObjectKind::Bitmap;
    object.bitmap = bitmap;
    object.bitmapFormat = format;
    return AllocateObject(object);
}

bool GdiContext::GetBitmapSize(BitmapHandle bitmap, Size* size) const
{
    const Surface* surface = ResolveBitmap(bitmap);
    if (surface == nullptr || size == nullptr)
    {
        return false;
    }

    *size = Size{ surface->Width(), surface->Height() };
    return true;
}

bool GdiContext::GetBitmapFormat(BitmapHandle bitmap, BitmapFormat* format) const
{
    const auto found = m_objects.find(bitmap);
    if (!format || found == m_objects.end() || found->second.kind != ObjectKind::Bitmap) return false;
    *format = found->second.bitmapFormat;
    return true;
}

bool GdiContext::SetBitmapDimensions(BitmapHandle bitmap, Size dimensions, Size* previous)
{
    const auto found = m_objects.find(bitmap);
    if (found == m_objects.end() || found->second.kind != ObjectKind::Bitmap) return false;
    auto& stored = found->second.bitmapFormat.logicalDimensions;
    if (previous) *previous = stored;
    stored = dimensions;
    return true;
}

Surface* GdiContext::GetBitmapSurface(BitmapHandle bitmap)
{
    return ResolveBitmap(bitmap);
}

const Surface* GdiContext::GetBitmapSurface(BitmapHandle bitmap) const
{
    return ResolveBitmap(bitmap);
}

ObjectHandle GdiContext::StockObject(unsigned index) const
{
    return index < sizeof(m_stockObjects) / sizeof(m_stockObjects[0])
        ? m_stockObjects[index] : InvalidObject;
}

ObjectHandle GdiContext::CacheStockObject(unsigned index, ObjectHandle handle)
{
    const auto found = m_objects.find(handle);
    if (index >= sizeof(m_stockObjects) / sizeof(m_stockObjects[0]) ||
        found == m_objects.end()) return InvalidObject;
    found->second.stock = true;
    m_stockObjects[index] = handle;
    return handle;
}

bool GdiContext::DcObjectColor(DcHandle dc, bool pen, Color* result, const Color* replacement)
{
    auto* context = FindDc(dc);
    if (!context || !result) return false;
    Color& color = pen ? context->dcPen.color : context->dcBrush.color;
    *result = color;
    if (replacement) color = *replacement;
    return true;
}

bool GdiContext::IsStockObject(ObjectHandle object) const
{
    const auto found = m_objects.find(object);
    return found != m_objects.end() && found->second.stock;
}

bool GdiContext::DeleteObject(ObjectHandle object)
{
    const auto found = m_objects.find(object);
    if (object == InvalidObject || found == m_objects.end())
    {
        return false;
    }
    if (found->second.stock) return true;

    // Win32 does not permit deletion of an object while it is selected into a
    // DC.  In particular, deleting a selected DIB section would invalidate the
    // bits pointer previously returned to the guest and can turn a later
    // Scintilla paint into a host access violation.
    for (const auto& pair : m_dcs)
    {
        if (pair.second.pen == object || pair.second.brush == object ||
            pair.second.font == object ||
            (pair.second.isMemoryDc && pair.second.bitmap == object))
            return false;
    }
    for (const auto& saved : m_savedDcs)
        for (const auto& state : saved.second)
            if (state.pen == object || state.brush == object || state.font == object || state.bitmap == object)
                return false;
    return m_objects.erase(object) != 0;
}

bool GdiContext::ObjectType(ObjectHandle object, ObjectKind* kind) const
{
    const auto found = m_objects.find(object);
    if (found == m_objects.end())
    {
        return false;
    }

    if (kind != nullptr)
    {
        *kind = found->second.kind;
    }
    return true;
}

bool GdiContext::GetFont(ObjectHandle object, Font* font) const
{
    const auto found = m_objects.find(object);
    if (font == nullptr || found == m_objects.end() || found->second.kind != ObjectKind::Font)
    {
        return false;
    }

    *font = found->second.font;
    return true;
}

bool GdiContext::GetFontMetrics(ObjectHandle object, FontMetrics* metrics) const
{
    if (!metrics || (object != InvalidObject &&
        !IsObjectKind(object, ObjectKind::Font))) return false;
    const Font font = ResolveFont(object);
    Size ignored{};
    if (DirectWriteText::Measure(font, nullptr, 0, &ignored, metrics)) return true;
    const Size cell = FontCellSize(font);
    metrics->height = cell.height;
    metrics->ascent = (std::max)(1, cell.height * DefaultTextGlyphAscent /
        DefaultTextGlyphHeight);
    metrics->descent = cell.height - metrics->ascent;
    metrics->internalLeading = 0;
    metrics->externalLeading = 0;
    metrics->averageWidth = cell.width;
    metrics->maximumWidth = cell.width;
    return true;
}

bool GdiContext::GetSelectedFont(DcHandle dc, Font* font) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || font == nullptr)
    {
        return false;
    }

    *font = ResolveFont(context->font);
    return true;
}

bool GdiContext::GetSelectedBrush(DcHandle dc, Brush* brush) const
{
    if (!brush) return false;
    const DeviceContext* selectedDc = FindDc(dc);
    if (!selectedDc) return false;
    *brush = ResolveBrush(*selectedDc);
    return true;
}

bool GdiContext::GetSelectedPen(DcHandle dc, Pen* pen) const
{
    if (!pen) return false;
    const DeviceContext* selectedDc = FindDc(dc);
    if (!selectedDc) return false;
    *pen = ResolvePen(*selectedDc);
    return true;
}

bool GdiContext::GetPen(ObjectHandle object, Pen* pen) const
{
    const auto found = m_objects.find(object);
    if (!pen || found == m_objects.end() || found->second.kind != ObjectKind::Pen) return false;
    *pen = found->second.pen;
    return true;
}

bool GdiContext::GetBrush(ObjectHandle object, Brush* brush) const
{
    const auto found = m_objects.find(object);
    if (!brush || found == m_objects.end() || found->second.kind != ObjectKind::Brush) return false;
    *brush = found->second.brush;
    return true;
}

ObjectHandle GdiContext::GetCurrentObject(DcHandle dc, ObjectKind kind)
{
    const auto context = FindDc(dc);
    if (!context) return InvalidObject;
    ObjectHandle selected = InvalidObject;
    switch (kind)
    {
    case ObjectKind::Pen: selected = context->pen; break;
    case ObjectKind::Brush: selected = context->brush; break;
    case ObjectKind::Font: selected = context->font; break;
    case ObjectKind::Bitmap:
        if (!context->isMemoryDc) return InvalidObject;
        selected = context->bitmap;
        break;
    }
    return selected != InvalidObject ? selected : GetDefaultObject(kind);
}

ObjectHandle GdiContext::GetDefaultObject(ObjectKind kind)
{
    auto& stock = m_defaultObjects[static_cast<size_t>(kind)];
    if (stock != InvalidObject) return stock;
    switch (kind)
    {
    case ObjectKind::Pen: stock = CreatePen(m_defaultPen.color, m_defaultPen.width, 0); break;
    case ObjectKind::Brush: stock = CreateSolidBrush(m_defaultBrush.color); break;
    case ObjectKind::Font: stock = CreateFont(m_defaultFont); break;
    case ObjectKind::Bitmap:
    {
        BitmapFormat mono;
        mono.bitsPerPixel = 1;
        stock = CreateBitmap(1, 1, OpaqueBlack, mono);
        break;
    }
    }
    if (stock != InvalidObject) m_objects.find(stock)->second.stock = true;
    return stock;
}

bool GdiContext::GetSelectedFontMetrics(DcHandle dc, FontMetrics* metrics) const
{
    const DeviceContext* context = FindDc(dc);
    if (!context || !metrics) return false;
    return GetFontMetrics(context->font, metrics);
}

bool GdiContext::SelectPen(DcHandle dc, ObjectHandle pen, ObjectHandle* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || (pen != InvalidObject && !IsObjectKind(pen, ObjectKind::Pen)))
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->pen;
    }
    context->pen = pen;
    return true;
}

bool GdiContext::SelectBrush(DcHandle dc, ObjectHandle brush, ObjectHandle* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || (brush != InvalidObject && !IsObjectKind(brush, ObjectKind::Brush)))
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->brush;
    }
    context->brush = brush;
    return true;
}

bool GdiContext::SelectFont(DcHandle dc, ObjectHandle font, ObjectHandle* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || (font != InvalidObject && !IsObjectKind(font, ObjectKind::Font)))
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->font;
    }
    context->font = font;
    return true;
}

bool GdiContext::SelectBitmap(DcHandle dc, BitmapHandle bitmap, BitmapHandle* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || !context->isMemoryDc ||
        (bitmap != InvalidObject && !IsObjectKind(bitmap, ObjectKind::Bitmap)))
    {
        return false;
    }

    if (bitmap != InvalidObject && IsStockObject(bitmap)) bitmap = InvalidObject;
    if (bitmap != InvalidObject && bitmap != context->bitmap)
    {
        for (const auto& entry : m_dcs)
            if (entry.second.bitmap == bitmap) return false;
        // A saved DC still owns its bitmap so RestoreDC can reinstate it.
        for (const auto& entry : m_savedDcs)
            for (const auto& saved : entry.second)
                if (saved.bitmap == bitmap) return false;
    }

    if (previous != nullptr)
    {
        *previous = context->bitmap;
    }

    context->bitmap = bitmap;
    context->surface = ResolveBitmap(bitmap);
    RefreshClip(*context);

    return true;
}

bool GdiContext::SetClipRect(DcHandle dc, const Rect& clip)
{
    return SetClipRegion(dc, RectRegion(clip));
}

bool GdiContext::SetClipRegion(DcHandle dc, const Region& clip)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    context->applicationClip = {clip, true};
    RefreshClip(*context);
    return true;
}

bool GdiContext::ResetClip(DcHandle dc)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    context->applicationClip = {};
    RefreshClip(*context);
    return true;
}

bool GdiContext::GetClipRect(DcHandle dc, Rect* clip) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || clip == nullptr)
    {
        return false;
    }

    *clip = context->clip.Bounds();
    return true;
}

bool GdiContext::GetClipRegion(DcHandle dc, Region* clip) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || clip == nullptr) return false;
    *clip = context->clip;
    return true;
}

void GdiContext::RefreshClip(DeviceContext& context)
{
    context.clip = context.surface ? RectRegion(context.surface->Bounds()) : Region{};
    if (context.windowClip.selected) context.clip = IntersectRegion(context.clip, context.windowClip.region);
    if (context.paintClip.selected) context.clip = IntersectRegion(context.clip, context.paintClip.region);
    if (context.applicationClip.selected) context.clip = IntersectRegion(context.clip, context.applicationClip.region);
}

bool GdiContext::GetApplicationClip(DcHandle dc, ClipSelection* clip) const
{
    const auto context = FindDc(dc);
    if (!context || !clip) return false;
    *clip = context->applicationClip;
    return true;
}

bool GdiContext::SetWindowClip(DcHandle dc, ClipSelection clip)
{
    auto* context = FindDc(dc);
    if (!context || context->isMemoryDc || !context->surface) return false;
    context->windowClip = std::move(clip);
    RefreshClip(*context);
    return true;
}

bool GdiContext::SetPaintClip(DcHandle dc, ClipSelection clip, ClipSelection* previous)
{
    auto context = FindDc(dc);
    if (!context || !context->surface) return false;
    if (previous) *previous = std::move(context->paintClip);
    context->paintClip = std::move(clip);
    RefreshClip(*context);
    return true;
}

bool GdiContext::MoveTo(DcHandle dc, Point point, Point* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr)
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->current;
    }
    context->current = point;
    return true;
}

bool GdiContext::GetCurrentPosition(DcHandle dc, Point* point) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || point == nullptr)
    {
        return false;
    }

    *point = context->current;
    return true;
}

bool GdiContext::LineTo(DcHandle dc, Point point)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    const Point start = context->current;
    context->current = point;
    const Pen& pen = ResolvePen(*context);
    if (pen.isNull)
    {
        return false;
    }

    bool drawn = false;
    for (const Rect& clip : context->clip.rectangles)
        drawn = DrawLine(*context->surface, start, point, pen.color, pen.width, &clip) || drawn;
    return drawn;
}

bool GdiContext::FillRect(DcHandle dc, const Rect& rect)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    BrushPaint paint;
    GetBrushPaint(dc, &paint);
    if (paint.brush.isNull)
    {
        return false;
    }

    bool drawn = false;
    for (const Rect& clip : context->clip.rectangles)
    {
        if (!paint.brush.pattern && paint.brush.hatch < 0)
        {
            drawn = MiniGdi::FillRect(*context->surface, rect, paint.brush.color, &clip) || drawn;
            continue;
        }
        const auto target = EffectiveRect(*context->surface, NormalizeRect(rect), &clip);
        for (int y = target.top; y < target.bottom; ++y)
            for (int x = target.left; x < target.right; ++x)
                BlendPixel(context->surface->PixelAt(x, y), paint.Sample(x, y));
        drawn = !target.Empty() || drawn;
    }
    return drawn;
}

bool GdiContext::GetBrushPaint(DcHandle dc, BrushPaint* paint) const
{
    const auto* context = FindDc(dc);
    if (!context || !paint) return false;
    *paint = {ResolveBrush(*context), context->brushOrigin, context->textColor,
        context->backgroundColor, context->backgroundMode,
        context->palette ? std::atomic_load(&context->palette->entries) : nullptr};
    return true;
}

const Palette* GdiContext::GetPalette(DcHandle dc) const
{
    const auto* context = FindDc(dc);
    if (!context) return nullptr;
    return context->palette ? context->palette.get() : &DefaultPalette();
}

bool GdiContext::SelectPalette(DcHandle dc, const std::shared_ptr<Palette>& palette)
{
    const auto context = FindDc(dc);
    if (!context) return false;
    context->palette = palette;
    return true;
}

bool GdiContext::SetBrushOrigin(DcHandle dc, Point origin, Point* previous)
{
    auto* context = FindDc(dc);
    if (!context) return false;
    if (previous) *previous = context->brushOrigin;
    context->brushOrigin = origin;
    return true;
}

bool GdiContext::Rectangle(DcHandle dc, const Rect& rect)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    const Brush& brush = ResolveBrush(*context);
    const Pen& pen = ResolvePen(*context);
    const bool patterned = brush.pattern || brush.hatch >= 0;
    const Color fill = brush.isNull || patterned ? Transparent : brush.color;
    const Color stroke = pen.isNull ? Transparent : pen.color;
    bool drawn = patterned && FillRect(dc, rect);
    for (const Rect& clip : context->clip.rectangles)
        drawn = DrawRectangle(*context->surface, rect, fill, stroke, pen.width, &clip) || drawn;
    return drawn;
}

bool GdiContext::Ellipse(DcHandle dc, const Rect& rect)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    BrushPaint paint;
    GetBrushPaint(dc, &paint);
    const auto& brush = paint.brush;
    const Pen& pen = ResolvePen(*context);
    const Color fill = brush.isNull ? Transparent : brush.color;
    const Color stroke = pen.isNull ? Transparent : pen.color;
    bool drawn = false;
    for (const Rect& clip : context->clip.rectangles)
        drawn = DrawEllipse(*context->surface, rect, fill, stroke, pen.width, &clip,
            brush.pattern || brush.hatch >= 0 ? &paint : nullptr) || drawn;
    return drawn;
}

bool GdiContext::SetPixelV(DcHandle dc, Point point, Color color)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    if (!context->clip.Contains(point))
    {
        // GDI drawing outside the current clip is valid and simply produces
        // no raster output.  Preserve that distinction from an invalid HDC.
        return true;
    }

    Color* pixel = context->surface->PixelAt(point.x, point.y);
    if (pixel == nullptr)
    {
        return false;
    }
    if (Alpha(color) != 0)
    {
        BlendPixel(pixel, color);
    }
    return true;
}

bool GdiContext::GetPixel(DcHandle dc, Point point, Color* color) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr || color == nullptr)
    {
        return false;
    }

    if (!context->clip.Contains(point))
    {
        return false;
    }

    const Color* pixel = context->surface->PixelAt(point.x, point.y);
    if (pixel == nullptr)
    {
        return false;
    }

    *color = *pixel;
    return true;
}

bool GdiContext::Clear(DcHandle dc, Color color)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr)
    {
        return false;
    }

    for (const Rect& clip : context->clip.rectangles)
        MiniGdi::FillRect(*context->surface, clip, color, &clip);
    return true;
}

bool GdiContext::BitBlt(
    DcHandle destinationDc,
    Point destinationOrigin,
    DcHandle sourceDc,
    Point sourceOrigin,
    Size extent)
{
    DeviceContext* destination = FindDc(destinationDc);
    DeviceContext* source = FindDc(sourceDc);
    if (destination == nullptr || source == nullptr ||
        destination->surface == nullptr || source->surface == nullptr ||
        extent.width <= 0 || extent.height <= 0)
    {
        return false;
    }

    const Rect sourceRect
    {
        sourceOrigin.x,
        sourceOrigin.y,
        SaturateToInt(static_cast<std::int64_t>(sourceOrigin.x) + extent.width),
        SaturateToInt(static_cast<std::int64_t>(sourceOrigin.y) + extent.height)
    };
    bool copied = false;
    for (const Rect& sourceClip : source->clip.rectangles)
    {
        for (const Rect& destinationClip : destination->clip.rectangles)
        {
            copied = CopyRect(
                *destination->surface,
                destinationOrigin,
                *source->surface,
                sourceRect,
                &sourceClip,
                &destinationClip) || copied;
        }
    }
    return copied || destination->clip.Empty() || source->clip.Empty();
}

bool GdiContext::SetTextColor(DcHandle dc, Color color, Color* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr)
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->textColor;
    }
    context->textColor = color;
    return true;
}

bool GdiContext::GetTextColor(DcHandle dc, Color* color) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || color == nullptr)
    {
        return false;
    }

    *color = context->textColor;
    return true;
}

bool GdiContext::SetBackgroundColor(DcHandle dc, Color color, Color* previous)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr)
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->backgroundColor;
    }
    context->backgroundColor = color;
    return true;
}

bool GdiContext::GetBackgroundColor(DcHandle dc, Color* color) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || color == nullptr)
    {
        return false;
    }

    *color = context->backgroundColor;
    return true;
}

bool GdiContext::SetBackgroundMode(
    DcHandle dc,
    BackgroundMode mode,
    BackgroundMode* previous)
{
    if (mode != BackgroundMode::Opaque && mode != BackgroundMode::Transparent)
    {
        return false;
    }

    DeviceContext* context = FindDc(dc);
    if (context == nullptr)
    {
        return false;
    }

    if (previous != nullptr)
    {
        *previous = context->backgroundMode;
    }
    context->backgroundMode = mode;
    return true;
}

bool GdiContext::GetBackgroundMode(DcHandle dc, BackgroundMode* mode) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || mode == nullptr)
    {
        return false;
    }

    *mode = context->backgroundMode;
    return true;
}

bool GdiContext::TextOutW(
    DcHandle dc,
    Point origin,
    const wchar_t* text,
    std::size_t characterCount,
    Size* extent)
{
    DeviceContext* context = FindDc(dc);
    if (context == nullptr || context->surface == nullptr ||
        (characterCount != 0 && text == nullptr))
    {
        return false;
    }

    const Font selectedFont = ResolveFont(context->font);
    const Size cell = FontCellSize(selectedFont);
    Size measured{};
    const bool haveDirectWriteMetrics = DirectWriteText::Measure(
        selectedFont, text, characterCount, &measured, nullptr);
    if (!haveDirectWriteMetrics) measured = TextExtentForCount(characterCount, cell);
    if (extent) *extent = measured;
    if (characterCount == 0 || context->clip.Empty()) return true;

    if (haveDirectWriteMetrics)
    {
        bool allDrawn = true;
        for (const Rect& regionClip : context->clip.rectangles)
        {
            const Rect outputClip = SurfaceClip(*context->surface, &regionClip);
            if (outputClip.Empty()) continue;
            if (context->backgroundMode == BackgroundMode::Opaque)
                MiniGdi::FillRect(*context->surface,
                    Rect{ origin.x, origin.y,
                        SaturateToInt(static_cast<std::int64_t>(origin.x) + measured.width),
                        SaturateToInt(static_cast<std::int64_t>(origin.y) + measured.height) },
                    context->backgroundColor, &outputClip);
            allDrawn = DirectWriteText::Draw(*context->surface, outputClip, origin,
                selectedFont, text, characterCount, context->textColor,
                context->backgroundMode == BackgroundMode::Opaque) && allDrawn;
        }
        if (allDrawn) return true;
    }

    const std::int64_t glyphTop = origin.y;
    const std::int64_t glyphBottom = glyphTop + cell.height;
    const std::int64_t originX = origin.x;
    for (const Rect& regionClip : context->clip.rectangles)
    {
        const Rect outputClip = SurfaceClip(*context->surface, &regionClip);
        if (outputClip.Empty() || glyphBottom <= outputClip.top || glyphTop >= outputClip.bottom)
            continue;

        std::size_t firstCharacter = 0;
        if (originX < outputClip.left)
        {
            const std::int64_t hidden =
                (static_cast<std::int64_t>(outputClip.left) - originX + cell.width - 1) / cell.width;
            if (hidden >= static_cast<std::int64_t>(characterCount)) continue;
            firstCharacter = static_cast<std::size_t>(hidden);
        }
        std::size_t endCharacter = 0;
        if (originX < outputClip.right)
        {
            const std::int64_t visible =
                (static_cast<std::int64_t>(outputClip.right) - originX + cell.width - 1) / cell.width;
            if (visible > 0)
                endCharacter = (std::min)(characterCount, static_cast<std::size_t>(visible));
        }
        if (firstCharacter >= endCharacter) continue;

        const int top = SaturateToInt(glyphTop);
        const int bottom = SaturateToInt(glyphBottom);
        const int firstLeft = SaturateToInt(originX +
            static_cast<std::int64_t>(firstCharacter) * cell.width);
        const int lastRight = SaturateToInt(originX +
            static_cast<std::int64_t>(endCharacter) * cell.width);
        if (context->backgroundMode == BackgroundMode::Opaque)
            MiniGdi::FillRect(*context->surface,
                Rect{ firstLeft, top, lastRight, bottom },
                context->backgroundColor, &outputClip);
        for (std::size_t index = firstCharacter; index < endCharacter; ++index)
            RasterGlyph(*context->surface,
                SaturateToInt(originX + static_cast<std::int64_t>(index) * cell.width), top,
                GlyphForCharacter(text[index]), context->textColor, outputClip, cell);
        if (selectedFont.underline)
            MiniGdi::FillRect(*context->surface,
                Rect{ firstLeft, (std::max)(top, bottom - 2), lastRight, bottom - 1 },
                context->textColor, &outputClip);
        if (selectedFont.strikeOut)
        {
            const int strikeY = top + cell.height / 2;
            MiniGdi::FillRect(*context->surface,
                Rect{ firstLeft, strikeY, lastRight, strikeY + 1 },
                context->textColor, &outputClip);
        }
    }
    return true;
}

bool GdiContext::GetTextExtentW(DcHandle dc, const wchar_t* text,
    std::size_t characterCount, Size* extent) const
{
    const DeviceContext* context = FindDc(dc);
    if (context == nullptr || extent == nullptr ||
        (characterCount != 0 && text == nullptr))
    {
        return false;
    }

    if (DirectWriteText::Measure(ResolveFont(context->font), text,
        characterCount, extent, nullptr)) return true;
    *extent = TextExtentForCount(characterCount, FontCellSize(ResolveFont(context->font)));
    return true;
}

bool GdiContext::DrawTextW(DcHandle dc, const Rect& layoutRect,
    const wchar_t* text, std::size_t characterCount,
    const TextLayoutOptions& options, bool draw, Size* extent)
{
    DeviceContext* context = FindDc(dc);
    if (!context || !extent || (characterCount != 0 && !text)) return false;
    Surface* surface = draw ? context->surface : nullptr;
    if (draw && !surface) return false;

    Size directWriteExtent{};
    const bool directWriteMeasured = DirectWriteText::Layout(nullptr, nullptr, layoutRect,
        ResolveFont(context->font), text, characterCount, options,
        context->textColor, context->backgroundColor,
        context->backgroundMode == BackgroundMode::Opaque, &directWriteExtent);
    if (directWriteMeasured) *extent = directWriteExtent;

    if (!surface)
    {
        if (directWriteMeasured) return true;
    }
    else
    {
        if (context->clip.Empty()) return directWriteMeasured || characterCount == 0;
        bool allDrawn = directWriteMeasured;
        for (const Rect& regionClip : context->clip.rectangles)
        {
            Rect effectiveClip = SurfaceClip(*surface, &regionClip);
            if (options.clipToLayout)
                effectiveClip = IntersectRect(effectiveClip, NormalizeRect(layoutRect));
            if (effectiveClip.Empty()) continue;
            Size currentExtent{};
            const bool drawn = DirectWriteText::Layout(surface, &effectiveClip, layoutRect,
                ResolveFont(context->font), text, characterCount, options,
                context->textColor, context->backgroundColor,
                context->backgroundMode == BackgroundMode::Opaque, &currentExtent);
            allDrawn = allDrawn && drawn;
        }
        if (allDrawn) return true;
    }

    // Keep the deterministic compact rasterizer available on systems where
    // DirectWrite initialization fails. It cannot reproduce wrapping, but it
    // preserves the basic DrawText contract and alignment.
    *extent = TextExtentForCount(characterCount,
        FontCellSize(ResolveFont(context->font)));
    if (!draw || characterCount == 0) return true;
    const Rect normalized = NormalizeRect(layoutRect);
    Point origin{ normalized.left, normalized.top };
    if (options.horizontal == TextHorizontalAlignment::Center)
        origin.x += ((normalized.right - normalized.left) - extent->width) / 2;
    else if (options.horizontal == TextHorizontalAlignment::Right)
        origin.x = normalized.right - extent->width;
    if (options.vertical == TextVerticalAlignment::Center)
        origin.y += ((normalized.bottom - normalized.top) - extent->height) / 2;
    else if (options.vertical == TextVerticalAlignment::Bottom)
        origin.y = normalized.bottom - extent->height;
    return TextOutW(dc, origin, text, characterCount, nullptr);
}

GdiContext::DeviceContext* GdiContext::FindDc(DcHandle dc)
{
    const auto found = m_dcs.find(dc);
    if (found != m_dcs.end() && found->second.isMemoryDc && found->second.surface)
        found->second.surface->SynchronizeDib();
    return found == m_dcs.end() ? nullptr : &found->second;
}

const GdiContext::DeviceContext* GdiContext::FindDc(DcHandle dc) const
{
    const auto found = m_dcs.find(dc);
    if (found != m_dcs.end() && found->second.isMemoryDc && found->second.surface)
        found->second.surface->SynchronizeDib();
    return found == m_dcs.end() ? nullptr : &found->second;
}

const Pen& GdiContext::ResolvePen(const DeviceContext& dc) const
{
    if (dc.pen != InvalidObject && dc.pen == m_stockObjects[DcPenIndex]) return dc.dcPen;
    const auto found = m_objects.find(dc.pen);
    if (found == m_objects.end() || found->second.kind != ObjectKind::Pen)
    {
        return m_defaultPen;
    }

    return found->second.pen;
}

const Brush& GdiContext::ResolveBrush(const DeviceContext& dc) const
{
    if (dc.brush != InvalidObject && dc.brush == m_stockObjects[DcBrushIndex]) return dc.dcBrush;
    const auto found = m_objects.find(dc.brush);
    if (found == m_objects.end() || found->second.kind != ObjectKind::Brush)
    {
        return m_defaultBrush;
    }

    return found->second.brush;
}

const Font& GdiContext::ResolveFont(ObjectHandle object) const
{
    const auto found = m_objects.find(object);
    if (found == m_objects.end() || found->second.kind != ObjectKind::Font)
    {
        return m_defaultFont;
    }

    return found->second.font;
}

void GdiContext::FlushIndexedDibs()
{
    for (auto& item : m_objects)
        if (item.second.bitmap) item.second.bitmap->SynchronizeDib();
}

Surface* GdiContext::ResolveBitmap(BitmapHandle bitmap)
{
    const auto found = m_objects.find(bitmap);
    if (found == m_objects.end() || found->second.kind != ObjectKind::Bitmap ||
        found->second.bitmap == nullptr)
    {
        return nullptr;
    }

    found->second.bitmap->SynchronizeDib();
    return found->second.bitmap.get();
}

const Surface* GdiContext::ResolveBitmap(BitmapHandle bitmap) const
{
    const auto found = m_objects.find(bitmap);
    if (found == m_objects.end() || found->second.kind != ObjectKind::Bitmap ||
        found->second.bitmap == nullptr)
    {
        return nullptr;
    }

    found->second.bitmap->SynchronizeDib();
    return found->second.bitmap.get();
}

bool GdiContext::IsObjectKind(ObjectHandle object, ObjectKind kind) const
{
    const auto found = m_objects.find(object);
    return found != m_objects.end() && found->second.kind == kind;
}

ObjectHandle GdiContext::AllocateObject(const GdiObject& object)
{
    const auto handle = AllocateHandle();
    if (handle != InvalidObject) m_objects.emplace(handle, object);
    return handle;
}

DcHandle GdiContext::AllocateDc(const DeviceContext& dc)
{
    const auto handle = AllocateHandle();
    if (handle != InvalidDc) m_dcs.emplace(handle, dc);
    return handle;
}

ObjectHandle GdiContext::AllocateHandle()
{
    constexpr ObjectHandle FirstHandle = 0x1000;
    // Keep DC and object handles distinct, below the compatibility handle ranges.
    constexpr ObjectHandle HandleLimit = 0x60000000;
    for (ObjectHandle attempts = 0; attempts < HandleLimit - FirstHandle; ++attempts)
    {
        const auto candidate = m_nextHandle++;
        if (m_nextHandle == HandleLimit) m_nextHandle = FirstHandle;
        if (m_dcs.find(candidate) == m_dcs.end() && m_objects.find(candidate) == m_objects.end())
            return candidate;
    }
    return InvalidObject;
}
}
}
}
