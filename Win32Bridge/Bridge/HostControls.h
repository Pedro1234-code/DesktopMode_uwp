#pragma once
#include <windows.h>
#include <algorithm>

namespace Win32Bridge { namespace Bridge { namespace HostControls {
    // Host objects never leave this scope. Only packed BGR pixels and local
    // coordinates cross the boundary. No desktop HWND or guest handle is used.
    struct Api final
    {
        HMODULE user = nullptr, gdi = nullptr;
        HDC (WINAPI *createDC)(HDC) = nullptr;
        BOOL (WINAPI *deleteDC)(HDC) = nullptr;
        HBITMAP (WINAPI *createDIB)(HDC, const BITMAPINFO*, UINT, void**, HANDLE, DWORD) = nullptr;
        HGDIOBJ (WINAPI *select)(HDC, HGDIOBJ) = nullptr;
        BOOL (WINAPI *destroy)(HGDIOBJ) = nullptr;
        BOOL (WINAPI *flush)() = nullptr;
        BOOL (WINAPI *edge)(HDC, LPRECT, UINT, UINT) = nullptr;
        BOOL (WINAPI *frame)(HDC, LPRECT, UINT, UINT) = nullptr;
        bool ready = false;

        explicit Api(bool testControls = true);
        bool CanCreateCanvas() const
        {
            return createDC && deleteDC && createDIB && select && destroy && flush;
        }
        Api(const Api&) = delete;
        Api& operator=(const Api&) = delete;
        ~Api()
        {
            if (gdi) ::FreeLibrary(gdi);
            if (user) ::FreeLibrary(user);
        }
    };

    struct Canvas final
    {
        const Api& api;
        HDC dc = nullptr;
        HBITMAP bitmap = nullptr;
        HGDIOBJ previous = nullptr;
        DWORD* pixels = nullptr;

        Canvas(const Api& functions, int width, int height) : api(functions)
        {
            dc = api.createDC(nullptr);
            if (!dc) return;
            BITMAPINFO info{};
            auto& header = info.bmiHeader;
            header.biSize = sizeof(header);
            header.biWidth = width;
            header.biHeight = -height;
            header.biPlanes = 1;
            header.biBitCount = 32;
            void* buffer = nullptr;
            bitmap = api.createDIB(dc, &info, 0, &buffer, nullptr, 0);
            if (!bitmap || !buffer) return;
            previous = api.select(dc, bitmap);
            if (previous && previous != reinterpret_cast<HGDIOBJ>(-1))
                pixels = static_cast<DWORD*>(buffer);
        }
        Canvas(const Canvas&) = delete;
        Canvas& operator=(const Canvas&) = delete;
        ~Canvas()
        {
            if (pixels) api.select(dc, previous);
            if (dc) api.deleteDC(dc);
            if (bitmap) api.destroy(bitmap);
        }
    };

    inline Api::Api(bool testControls)
    {
#if defined(_M_X64)
        if (!::GetModuleHandleExW(0, L"user32.dll", &user) ||
            !::GetModuleHandleExW(0, L"gdi32.dll", &gdi)) return;
        createDC = reinterpret_cast<decltype(createDC)>(::GetProcAddress(gdi, "CreateCompatibleDC"));
        deleteDC = reinterpret_cast<decltype(deleteDC)>(::GetProcAddress(gdi, "DeleteDC"));
        createDIB = reinterpret_cast<decltype(createDIB)>(::GetProcAddress(gdi, "CreateDIBSection"));
        select = reinterpret_cast<decltype(select)>(::GetProcAddress(gdi, "SelectObject"));
        destroy = reinterpret_cast<decltype(destroy)>(::GetProcAddress(gdi, "DeleteObject"));
        flush = reinterpret_cast<decltype(flush)>(::GetProcAddress(gdi, "GdiFlush"));
        if (!testControls || !CanCreateCanvas()) return;
        edge = reinterpret_cast<decltype(edge)>(::GetProcAddress(user, "DrawEdge"));
        frame = reinterpret_cast<decltype(frame)>(::GetProcAddress(user, "DrawFrameControl"));
        if (!edge || !frame) return;
        Canvas probe(*this, 24, 24);
        if (!probe.pixels) return;
        auto changed = [&] {
            return flush() && std::any_of(probe.pixels, probe.pixels + 576,
                [](DWORD p) { return (p & 0xffffffu) != 0x123456u; });
        };
        RECT box{0,0,24,24};
        std::fill_n(probe.pixels, 576, 0x123456u);
        // EDGE_RAISED, BF_RECT | BF_ADJUST
        if (!edge(probe.dc, &box, 5, 0x200f) || !changed() ||
            box.left != 2 || box.top != 2 || box.right != 22 || box.bottom != 22) return;
        std::fill_n(probe.pixels, 576, 0x123456u);
        box = {0,0,24,24};
        // DFC_BUTTON, DFCS_BUTTONPUSH
        ready = frame(probe.dc, &box, 4, 0x10) && changed();
#endif
    }
}}}
