// Private x64 guest ABI. Keep these declarations in sync with LiberNT's
// win32u.spec and ntgdityp.h. Never link win32ksys or the system win32u.dll.
#pragma once
#include <windows.h>

enum { GdiTypeArc, GdiTypeArcTo, GdiTypeChord, GdiTypePie };

#ifdef BRIDGE_SERVICES
#define SERVICE __declspec(dllexport)
#define ROUTE(ret, nt, api, proto, args) SERVICE ret WINAPI nt proto { return api args; }
#else
#define SERVICE __declspec(dllimport)
#define ROUTE(ret, nt, api, proto, args) SERVICE ret WINAPI nt proto;
#endif

// The module is a guest PE. Its public imports use the normal guest resolver.
// On a desktop reference run the same imports resolve to desktop Win32.
ROUTE(HDC, NtUserGetDC, GetDC, (HWND w), (w))
ROUTE(HDC, NtUserGetDCEx, GetDCEx, (HWND w, HRGN r, DWORD f), (w,r,f))
ROUTE(HDC, NtUserGetWindowDC, GetWindowDC, (HWND w), (w))
ROUTE(BOOL, NtUserFlashWindowEx, FlashWindowEx, (PFLASHWINFO f), (f))
ROUTE(BOOL, NtUserSystemParametersInfo, SystemParametersInfoW,
    (UINT action, UINT param, void* value, UINT flags), (action,param,value,flags))

// Direct NtUser aliases in user32.spec. Expose a local entry point so the
// provider's identity can also be checked with GetModuleHandleExW.
#ifdef BRIDGE_USER_ALIASES
#define ALIAS(ret, nt, api, proto, args) ROUTE(ret, nt, api, proto, args) ret WINAPI api proto { return nt args; }
#else
#define ALIAS ROUTE
#endif
ALIAS(HDC, NtUserBeginPaint, BeginPaint, (HWND w, PAINTSTRUCT* ps), (w,ps))
ALIAS(BOOL, NtUserEndPaint, EndPaint, (HWND w, const PAINTSTRUCT* ps), (w,ps))
ALIAS(BOOL, NtUserInvalidateRect, InvalidateRect, (HWND w, const RECT* r, BOOL e), (w,r,e))
ALIAS(BOOL, NtUserInvalidateRgn, InvalidateRgn, (HWND w, HRGN r, BOOL e), (w,r,e))
ALIAS(BOOL, NtUserValidateRect, ValidateRect, (HWND w, const RECT* r), (w,r))
ALIAS(BOOL, NtUserRedrawWindow, RedrawWindow, (HWND w, const RECT* r, HRGN region, UINT f), (w,r,region,f))
#undef ALIAS

ROUTE(BOOL, NtGdiAbortPath, AbortPath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiBeginPath, BeginPath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiCloseFigure, CloseFigure, (HDC dc), (dc))
ROUTE(BOOL, NtGdiEndPath, EndPath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiFillPath, FillPath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiFlattenPath, FlattenPath, (HDC dc), (dc))
ROUTE(int, NtGdiGetPath, GetPath, (HDC dc, POINT* points, BYTE* types, int count), (dc,points,types,count))
ROUTE(HRGN, NtGdiPathToRegion, PathToRegion, (HDC dc), (dc))
ROUTE(BOOL, NtGdiStrokeAndFillPath, StrokeAndFillPath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiStrokePath, StrokePath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiWidenPath, WidenPath, (HDC dc), (dc))
ROUTE(BOOL, NtGdiSelectClipPath, SelectClipPath, (HDC dc, int mode), (dc,mode))
#undef ROUTE
SERVICE BOOL WINAPI NtGdiAngleArc(HDC, int, int, DWORD, DWORD, DWORD);
SERVICE BOOL WINAPI NtGdiArcInternal(UINT, HDC, int, int, int, int, int, int, int, int);
#undef SERVICE
