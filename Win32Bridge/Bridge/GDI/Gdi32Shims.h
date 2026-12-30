#pragma once

#include "Bridge\\CompatibilityCatalog.h"
#include "Bridge\\GuestWin32Abi.h"
#include "Bridge\\GDI\\MiniGdi.h"

#include <windows.h>

namespace Win32Bridge
{
namespace Bridge
{
    bool TryHostControl(HDC dc, RECT* box, bool frame, UINT kind, UINT flags);
    HBRUSH WINAPI BridgeCreateSolidBrush(COLORREF color);
    HPEN WINAPI BridgeCreatePen(int style, int width, COLORREF color);
    HFONT WINAPI BridgeCreateFontW(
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
        LPCWSTR faceName);
    HFONT WINAPI BridgeCreateFontIndirectW(const GuestAbi::LogFontW* logFont);
    BOOL WINAPI BridgeGetTextMetricsW(HDC dc, GuestAbi::TextMetricW* metrics);
    int WINAPI BridgeGetTextFaceW(HDC dc, int characterCapacity, LPWSTR faceName);
    int WINAPI BridgeGetObjectW(HGDIOBJ object, int bufferBytes, LPVOID buffer);
    BOOL QueryGuestIconTitleFont(void* output, bool ansi);
    HGDIOBJ WINAPI BridgeGetStockObject(int object);
    BOOL WINAPI BridgeDeleteObject(HGDIOBJ object);
    // Shared rectangular-region access used by USER32 update-region APIs.
    // MiniGDI currently models regions as bounds, but keeps them as real
    // mutable GDI handles instead of fabricating success in USER32.
    bool BridgeCopyRegion(HRGN region, MiniGdi::Region* geometry);
    bool BridgeAssignRegion(HRGN region, const MiniGdi::Region& geometry);
    bool BridgeDeleteRegion(HRGN region);
    HGDIOBJ WINAPI BridgeSelectObject(HDC dc, HGDIOBJ object);
    COLORREF WINAPI BridgeSetTextColor(HDC dc, COLORREF color);
    COLORREF WINAPI BridgeSetBkColor(HDC dc, COLORREF color);
    int WINAPI BridgeSetBkMode(HDC dc, int mode);
    BOOL WINAPI BridgeRectangle(HDC dc, int left, int top, int right, int bottom);
    BOOL WINAPI BridgeEllipse(HDC dc, int left, int top, int right, int bottom);
    BOOL WINAPI BridgeMoveToEx(HDC dc, int x, int y, LPPOINT previous);
    BOOL WINAPI BridgeLineTo(HDC dc, int x, int y);
    BOOL WINAPI BridgeSetPixelV(HDC dc, int x, int y, COLORREF color);
    COLORREF WINAPI BridgeGetPixel(HDC dc, int x, int y);
    int WINAPI BridgeGetDeviceCaps(HDC dc, int index);
    BOOL WINAPI BridgeTextOutW(HDC dc, int x, int y, LPCWSTR text, int characterCount);
    BOOL WINAPI BridgeGetTextExtentPoint32W(HDC dc, LPCWSTR text, int characterCount, LPSIZE extent);
    BOOL WINAPI BridgeBitBlt(HDC destination, int x, int y, int width, int height, HDC source, int sourceX, int sourceY, DWORD rasterOperation);
    HDC WINAPI BridgeCreateCompatibleDC(HDC dc);
    BOOL WINAPI BridgeDeleteDC(HDC dc);
    HBITMAP WINAPI BridgeCreateCompatibleBitmap(HDC dc, int width, int height);

    int SaveGuestGdiState(HDC dc);
    bool RestoreGuestGdiState(HDC dc, int saved);
    class ScopedGuestGdiState final
    {
    public:
        explicit ScopedGuestGdiState(HDC dc) : m_dc(dc), m_saved(SaveGuestGdiState(dc)) {}
        ~ScopedGuestGdiState() { if (m_saved) RestoreGuestGdiState(m_dc, m_saved); }
        ScopedGuestGdiState(const ScopedGuestGdiState&) = delete;
        ScopedGuestGdiState& operator=(const ScopedGuestGdiState&) = delete;
    private:
        HDC m_dc;
        int m_saved;
    };
    bool CopyGuestBitmapPixels(HBITMAP bitmap, MiniGdi::Surface* image);

    bool InvokeX86GdiAdapter(LPCWSTR name, const DWORD* args, void* const* buffers, ULONG_PTR& result);
    ImportResolution ResolveGdi32Import(const ImportedSymbol& symbol);
}
}
