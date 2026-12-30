#include "Log.h"

namespace
{
    bool CheckProvider(Validation::Log& log, LPCWSTR library, LPCWSTR provider,
                       LPCSTR name, FARPROC imported)
    {
        HMODULE actual = GetModuleHandleW(provider);
        HMODULE system = GetModuleHandleW(library);
        FARPROC entry = actual ? GetProcAddress(actual, name) : nullptr;
        const bool ok = entry && entry == imported && system && GetProcAddress(system, name) == entry;
        wchar_t path[MAX_PATH]{};
        if (actual) GetModuleFileNameW(actual, path, MAX_PATH);
        log.Write(ok ? L"PROVIDER" : L"FAIL", path[0] ? path : provider);
        return ok;
    }

    struct Raster
    {
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = nullptr;
        HGDIOBJ previous = nullptr;
        ~Raster()
        {
            if (previous) SelectObject(dc, previous);
            if (dc) DeleteDC(dc);
            if (bitmap) DeleteObject(bitmap);
        }
    };

    void CALLBACK CountPoint(int, int, LPARAM data)
    {
        ++*reinterpret_cast<int*>(data);
    }

    int CheckRaster()
    {
        Raster target, second;
        if (!target.dc || !second.dc) return __LINE__;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = 80;
        info.bmiHeader.biHeight = -64;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* pixels = nullptr;
        HDC dc = target.dc;
        target.bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!target.bitmap || !pixels || !(target.previous = SelectObject(dc, target.bitmap))) return __LINE__;
        RECT area{0,0,80,64};
        HBRUSH system = GetSysColorBrush(COLOR_BTNFACE);
        if (!system || GetObjectType(system) != OBJ_BRUSH || !FillRect(dc, &area, system) ||
            GetPixel(dc, 4, 4) != GetSysColor(COLOR_BTNFACE)) return __LINE__;
        HGDIOBJ brush = GetStockObject(DC_BRUSH);
        HGDIOBJ pen = GetStockObject(DC_PEN);
        if (!brush || !pen || !SelectObject(dc, brush) || !SelectObject(dc, pen) ||
            !SelectObject(second.dc, brush) || !SelectObject(second.dc, pen)) return __LINE__;
        const COLORREF ink = RGB(24, 120, 180);
        int state = SaveDC(dc);
        if (!state || SetDCBrushColor(dc, ink) == CLR_INVALID || SetDCPenColor(dc, ink) == CLR_INVALID ||
            !PatBlt(dc, 0, 0, 8, 8, PATCOPY) || GetPixel(dc, 3, 3) != ink ||
            GetDCBrushColor(second.dc) != RGB(255,255,255) || GetDCPenColor(second.dc) != 0 ||
            !RestoreDC(dc, state) || GetDCPenColor(dc) != 0 ||
            GetDCBrushColor(dc) != RGB(255,255,255)) return __LINE__;
        RECT button{10,10,70,44};
        if (!DrawFrameControl(dc, &button, DFC_BUTTON, DFCS_BUTTONPUSH) ||
            !DrawEdge(dc, &area, EDGE_SUNKEN, BF_RECT | BF_ADJUST) || area.left <= 0) return __LINE__;
        RECT text{0,0,80,64};
        if (DrawTextW(dc, L"&Test", -1, &text, DT_SINGLELINE | DT_CALCRECT) <= 0 ||
            text.right <= 0 || text.bottom <= 0 ||
            DrawTextW(dc, L"&Test", -1, &text, DT_SINGLELINE) <= 0) return __LINE__;
        XFORM a{1,0,0,1,3,4}, b{2,0,0,2,0,0};
        if (!CombineTransform(&a, &a, &b) || a.eDx != 6 || a.eDy != 8) return __LINE__;
        int points = 0;
        if (!LineDDA(1,1,6,3,CountPoint,reinterpret_cast<LPARAM>(&points)) || points != 5) return __LINE__;
        if (!BeginPath(dc) || !MoveToEx(dc, 5,5,nullptr) || !LineTo(dc, 40,5) ||
            !LineTo(dc, 40,40) || !CloseFigure(dc) || !EndPath(dc) ||
            GetPath(dc, nullptr, nullptr, 0) < 3 || !StrokePath(dc)) return __LINE__;
        if (!Arc(dc, 10,10,30,30,30,20,20,10) || !AngleArc(dc, 30,30,6,0,90)) return __LINE__;
        return 0;
    }

    unsigned painted;
    bool closed, rasterPassed, sampleNextPaint;
    int paintError;

    int DrawResult(HWND window, HDC dc, const RECT& dirty)
    {
        RECT client{};
        if (IsRectEmpty(&dirty) || !GetClientRect(window, &client) ||
            client.right < 2 || client.bottom < 1) return __LINE__;
        const LONG stripe = 1 + client.right / 30;
        RECT marker{0, 0, stripe, client.bottom};
        const COLORREF accent = rasterPassed ? RGB(0, 118, 83) : RGB(177, 38, 44);
        HBRUSH brush = CreateSolidBrush(accent);
        if (!brush) return __LINE__;
        const bool filled = FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH))) &&
            FillRect(dc, &marker, brush);
        DeleteObject(brush);
        if (!filled) return __LINE__;
        // Sample only the explicit full invalidation. A later partial paint
        // can legitimately exclude either point from the update region.
        if (sampleNextPaint && (GetPixel(dc, 0, 0) != accent ||
            GetPixel(dc, stripe, 0) != RGB(255, 255, 255))) return __LINE__;
        client.left = stripe;
        const wchar_t* result = rasterPassed ? L"LiberNT  |  Drawing OK" : L"LiberNT  |  Drawing failed";
        if (!SetBkMode(dc, TRANSPARENT) || SetTextColor(dc, RGB(24, 34, 44)) == CLR_INVALID ||
            DrawTextW(dc, result, -1, &client, DT_SINGLELINE | DT_CENTER | DT_VCENTER) <= 0) return __LINE__;
        return 0;
    }

    LRESULT CALLBACK OnMessage(HWND window, UINT message, WPARAM wp, LPARAM lp)
    {
        if (message == WM_DESTROY) closed = true;
        if (message != WM_PAINT) return DefWindowProcW(window, message, wp, lp);
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        if (dc)
        {
            const int result = DrawResult(window, dc, paint.rcPaint);
            const BOOL ended = EndPaint(window, &paint);
            if (sampleNextPaint)
            {
                sampleNextPaint = false;
                paintError = ended ? result : __LINE__;
                ++painted;
            }
        }
        return 0;
    }

    int CheckWindow(HINSTANCE instance, Validation::Log& log)
    {
        WNDCLASSW wc{};
        wc.hInstance = instance;
        wc.lpfnWndProc = OnMessage;
        wc.lpszClassName = L"LiberNTGraphicsProbe";
        if (!RegisterClassW(&wc)) return __LINE__;
        HWND window = CreateWindowExW(0, wc.lpszClassName, L"LiberNT Graphics", WS_POPUP | WS_VISIBLE,
            0,0,320,100,nullptr,nullptr,instance,nullptr);
        const unsigned before = painted;
        sampleNextPaint = true;
        bool ok = window && InvalidateRect(window, nullptr, FALSE) &&
            UpdateWindow(window) && painted > before;
        sampleNextPaint = false;
        if (ok && !paintError)
        {
            log.Write(L"PREVIEW", L"Window pixels verified. Automatic close in 1500 ms");
            const ULONGLONG start = GetTickCount64();
            MSG message{};
            while (!closed && GetTickCount64() - start < 1500)
            {
                if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) Sleep(10);
                else if (message.message == WM_QUIT) break;
                else DispatchMessageW(&message);
            }
        }
        if (window && !closed && !DestroyWindow(window)) ok = false;
        if (!UnregisterClassW(wc.lpszClassName, instance)) ok = false;
        if (paintError) return paintError;
        return ok ? 0 : __LINE__;
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    Validation::Log log(L"LiberNTGraphics");
    bool ok = CheckProvider(log, L"user32.dll", L"libernt-user32.dll", "DrawEdge",
        reinterpret_cast<FARPROC>(&DrawEdge));
    ok &= CheckProvider(log, L"user32.dll", L"libernt-user32.dll", "DrawTextW",
        reinterpret_cast<FARPROC>(&DrawTextW));
    ok &= CheckProvider(log, L"gdi32.dll", L"libernt-gdi32.dll", "BeginPath",
        reinterpret_cast<FARPROC>(&BeginPath));
    const auto services = GetModuleHandleW(L"bridgewin32u.dll");
    if (!services || !GetProcAddress(services, "NtUserBeginPaint") ||
        !GetProcAddress(services, "NtGdiArcInternal")) ok = false;
    log.Write(ok ? L"PASS" : L"FAIL", L"Guest providers and service exports");
    if (!ok) return 1;
    const int raster = CheckRaster();
    log.Write(Validation::Outcome(raster), L"DC colors, drawing, geometry and paths (source line)", raster);
    rasterPassed = raster == 0;
    const int window = CheckWindow(instance, log);
    log.Write(Validation::Outcome(window), L"Window paint and teardown (source line)", window);
    return raster ? raster : window;
}
