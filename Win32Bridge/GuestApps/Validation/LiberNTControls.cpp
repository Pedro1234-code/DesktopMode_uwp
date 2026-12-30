#include "Log.h"
#include <commctrl.h>
#include <initializer_list>
#include <mmsystem.h>

#if defined(BRIDGE_EXPECT_GRAPHICS) && !defined(BRIDGE_NATIVE_REFERENCE)
#include <delayimp.h>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "delayimp.lib")
// Observe the MSVC helper's final address without substituting a module or function.
static HMODULE delayedModule;
static FARPROC delayedAddress;
static FARPROC WINAPI ObserveDelay(unsigned event, PDelayLoadInfo info)
{
    if (event == dliNoteEndProcessing && info)
    {
        delayedModule = info->hmodCur;
        delayedAddress = info->pfnCur;
    }
    return nullptr;
}
extern "C" const PfnDliHook __pfnDliNotifyHook2 = ObserveDelay;
#endif

namespace
{
#if defined(BRIDGE_EXPECT_GRAPHICS)
    int CheckProviderIdentity(HMODULE module, LPCWSTR expected, Validation::Log& log)
    {
        // Read the class procedure before creating any windows. DllMain of
        // comctl32 v5 registers both classes, even when the EXE uses delay load.
        for (const auto& name : {WC_LISTVIEWW, WC_HEADERW})
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            HMODULE owner{};
            if (!GetClassInfoExW(module, name, &wc) || !wc.lpfnWndProc ||
                !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(wc.lpfnWndProc), &owner) || owner != module)
            {
                log.Write(L"FAIL", name, GetLastError());
                return __LINE__;
            }
        }
        log.Write(L"PASS", L"Registered class procedure ownership before window creation");
#if !defined(BRIDGE_NATIVE_REFERENCE)
        struct Import { LPCWSTR library, provider; LPCSTR name; FARPROC address; };
        const Import routes[] = {
            {L"user32.dll", L"libernt-user32.dll", "GetDC", reinterpret_cast<FARPROC>(&GetDC)},
            {L"gdi32.dll", L"libernt-gdi32.dll", "BeginPath", reinterpret_cast<FARPROC>(&BeginPath)}
        };
        for (const auto& entry : routes)
        {
            const auto image = GetModuleHandleW(entry.provider);
            const auto facade = LoadLibraryW(entry.library);
            const auto address = image ? GetProcAddress(image, entry.name) : nullptr;
            if (!facade || !address || entry.address != address ||
                GetProcAddress(facade, entry.name) != address || !FreeLibrary(facade)) return __LINE__;
        }
        log.Write(L"PASS", L"Static IAT and dynamic USER32/GDI32 provider addresses");
        // No other import from this EXE has acquired comctl32 yet. Verify
        // callback retention before the delay helper takes its own reference.
        if (!FreeLibrary(module) || GetModuleHandleW(expected) != module ||
            GetModuleHandleW(L"comctl32.dll") != module) return __LINE__;
        log.Write(L"PASS", L"Provider retained after FreeLibrary for active classes");
#else
        (void)expected;
#endif
        return 0;
    }

    int CheckImages(HMODULE module, Validation::Log& log)
    {
        const auto create = GetProcAddress(module, "ImageList_Create");
        const auto size = reinterpret_cast<decltype(&ImageList_GetIconSize)>(
            GetProcAddress(module, "ImageList_GetIconSize"));
        const auto destroy = reinterpret_cast<decltype(&ImageList_Destroy)>(
            GetProcAddress(module, "ImageList_Destroy"));
        if (!create || !size || !destroy) return __LINE__;
#if defined(BRIDGE_NATIVE_REFERENCE)
        auto list = reinterpret_cast<decltype(&ImageList_Create)>(create)(13, 9, ILC_COLOR32, 1, 1);
#else
        log.Write(L"STEP", L"First delayed COMCTL32 import");
        auto list = ImageList_Create(13, 9, ILC_COLOR32, 1, 1);
        // Never give another provider an opaque image list if resolution diverged.
        if (delayedModule != module || delayedAddress != create) return __LINE__;
        log.Write(L"PASS", L"Delay-load and explicit COMCTL32 addresses");
#endif
        int x = 0, y = 0;
        if (!list) return __LINE__;
        const bool correct = size(list, &x, &y) && x == 13 && y == 9;
        if (!destroy(list) || !correct) return __LINE__;
        log.Write(L"PASS", L"ImageList create, read dimensions and destroy");
        return 0;
    }

    int CheckMultimedia(Validation::Log& log)
    {
        const auto provider = GetModuleHandleW(L"libernt-mmio.dll");
        if (!provider) return __LINE__;
#if defined(BRIDGE_NATIVE_REFERENCE)
        const auto facade = provider;
#else
        const auto facade = GetModuleHandleW(L"winmm.dll");
        if (!facade || !GetProcAddress(facade, "timeGetTime")) return __LINE__;
#endif
#define CHECK_MMIO(name) \
        const auto call_##name = reinterpret_cast<decltype(&name)>(GetProcAddress(facade, #name)); \
        if (!call_##name || reinterpret_cast<FARPROC>(call_##name) != GetProcAddress(provider, #name)) return __LINE__
        CHECK_MMIO(mmioOpenW);
        CHECK_MMIO(mmioClose);
        CHECK_MMIO(mmioRead);
        CHECK_MMIO(mmioSeek);
        CHECK_MMIO(mmioDescend);
        CHECK_MMIO(mmioAscend);
#undef CHECK_MMIO
        // The three-byte JUNK chunk requires even-byte alignment before data.
        constexpr DWORD type = mmioFOURCC('T','E','S','T');
        constexpr DWORD dataId = mmioFOURCC('d','a','t','a');
        DWORD riff[]{FOURCC_RIFF, 28, type, mmioFOURCC('J','U','N','K'), 3,
            0x00030201, dataId, 4, 0x12345678};
        auto check = [&](HMMIO stream) {
            if (!stream) return false;
            MMCKINFO root{}, data{};
            data.ckid = dataId;
            DWORD value = 0;
            const bool ok = call_mmioDescend(stream, &root, nullptr, 0) == 0 &&
                root.ckid == FOURCC_RIFF && root.fccType == type &&
                call_mmioDescend(stream, &data, &root, MMIO_FINDCHUNK) == 0 &&
                data.cksize == sizeof(value) && data.dwDataOffset == 32 &&
                call_mmioRead(stream, reinterpret_cast<char*>(&value), sizeof(value)) == sizeof(value) &&
                value == riff[8] && call_mmioAscend(stream, &data, 0) == 0 &&
                call_mmioSeek(stream, 0, SEEK_CUR) == sizeof(riff) &&
                call_mmioSeek(stream, 0, SEEK_SET) == 0;
            return call_mmioClose(stream, 0) == 0 && ok;
        };
        MMIOINFO info{};
        info.fccIOProc = FOURCC_MEM;
        info.pchBuffer = reinterpret_cast<char*>(riff);
        info.cchBuffer = sizeof(riff);
        if (!check(call_mmioOpenW(nullptr, &info, MMIO_READ))) return __LINE__;
        log.Write(L"PASS", L"MMIO memory, RIFF and odd chunk alignment");
        wchar_t temp[MAX_PATH]{}, path[MAX_PATH]{};
        const auto size = GetTempPathW(MAX_PATH, temp);
        if (!size || size >= MAX_PATH || !GetTempFileNameW(temp, L"mmv", 0, path)) return __LINE__;
        HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD written = 0;
        bool ok = file != INVALID_HANDLE_VALUE && WriteFile(file, riff, sizeof(riff), &written, nullptr)
            && written == sizeof(riff);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (ok) ok = check(call_mmioOpenW(path, nullptr, MMIO_READ | MMIO_ALLOCBUF));
        if (!DeleteFileW(path) || !ok) return __LINE__;
        log.Write(L"PASS", L"MMIO file, seek and close");
        return 0;
    }
#endif
    int notifiedCount = -1;
    bool painted = false, paintedItem = false;
    LRESULT CALLBACK ParentProc(HWND window, UINT message, WPARAM w, LPARAM l)
    {
        if (message == WM_NOTIFYFORMAT && l == NF_QUERY) return NFR_UNICODE;
        if (message == WM_NOTIFY && l)
        {
            auto header = reinterpret_cast<NMHDR*>(l);
            if (header->code == LVN_INSERTITEM)
                notifiedCount = static_cast<int>(SendMessageW(header->hwndFrom, LVM_GETITEMCOUNT, 0, 0));
            if (header->code == NM_CUSTOMDRAW && header->idFrom == 101)
            {
                auto draw = reinterpret_cast<NMCUSTOMDRAW*>(l);
                if (draw->dwDrawStage == CDDS_PREPAINT)
                {
                    painted = draw->hdc != nullptr;
                    return CDRF_NOTIFYITEMDRAW;
                }
                if (draw->dwDrawStage == CDDS_ITEMPREPAINT && !draw->dwItemSpec)
                    paintedItem = draw->hdc != nullptr;
                return CDRF_DODEFAULT;
            }
        }
        return DefWindowProcW(window, message, w, l);
    }

    bool OwnedBy(HWND control, HMODULE module, const wchar_t* expected, Validation::Log& log)
    {
        if (!control) return false;
        HMODULE owner = nullptr;
        auto procedure = reinterpret_cast<LPCWSTR>(GetClassLongPtrW(control, GCLP_WNDPROC));
        if (!procedure || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, procedure, &owner)) return false;
        wchar_t path[MAX_PATH]{};
        DWORD length = GetModuleFileNameW(owner, path, MAX_PATH);
        if (!length || length >= MAX_PATH) return false;
        log.Write(L"PROVIDER", path);
        return owner == module && _wcsicmp(path, expected) == 0;
    }

    bool PrintList(HWND list, Validation::Log& log)
    {
        constexpr int width = 360, height = 220;
        RECT label{LVIR_LABEL};
        if (!SendMessageW(list, LVM_GETITEMRECT, 0, reinterpret_cast<LPARAM>(&label)) ||
            label.left < 0 || label.top < 0 || label.right > width || label.bottom > height ||
            label.left >= label.right || label.top >= label.bottom) return false;
        SendMessageW(list, LVM_SETBKCOLOR, 0, RGB(255,255,255));
        SendMessageW(list, LVM_SETTEXTBKCOLOR, 0, RGB(255,255,255));
        SendMessageW(list, LVM_SETTEXTCOLOR, 0, RGB(0,0,0));
        HDC window = GetDC(list);
        if (!window) return false;
        HDC dc = CreateCompatibleDC(window);
        BITMAPINFO format{};
        format.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        format.bmiHeader.biWidth = width;
        format.bmiHeader.biHeight = -height;
        format.bmiHeader.biPlanes = 1;
        format.bmiHeader.biBitCount = 32;
        void* storage = nullptr;
        HBITMAP bitmap = CreateDIBSection(window, &format, DIB_RGB_COLORS, &storage, nullptr, 0);
        ReleaseDC(list, window);
        HGDIOBJ previous = dc && bitmap ? SelectObject(dc, bitmap) : nullptr;
        bool ok = false;
        if (storage && previous && previous != HGDI_ERROR)
        {
            auto pixels = static_cast<DWORD*>(storage);
            auto ink = [&]() -> int {
                painted = paintedItem = false;
                for (int i = 0; i < width * height; ++i) pixels[i] = 0xffffffffu;
                SendMessageW(list, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
                if (!GdiFlush() || !painted || !paintedItem) return -1;
                int count = 0;
                for (int y = label.top; y < label.bottom; ++y)
                    for (int x = label.left; x < label.right; ++x)
                        if ((pixels[y * width + x] & 0xffffffu) != 0xffffffu) ++count;
                return count;
            };
            const int withText = ink();
            log.Write(L"PIXELS", L"Label with text", withText);
            wchar_t blank[] = L"";
            LVITEMW change{};
            change.pszText = blank;
            if (SendMessageW(list, LVM_SETITEMTEXTW, 0, reinterpret_cast<LPARAM>(&change)))
            {
                const int withoutText = ink();
                log.Write(L"PIXELS", L"Label without text", withoutText);
                ok = withoutText >= 0 && withText > withoutText;
            }
            SelectObject(dc, previous);
        }
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        return ok;
    }

    int CheckIndexed()
    {
        constexpr WORD depths[] = {1, 4, 8};
        for (WORD depth : depths)
        {
            struct { BITMAPINFOHEADER h; RGBQUAD colors[256]; } info{};
            info.h.biSize = sizeof(info.h);
            info.h.biWidth = 5;
            info.h.biHeight = depth == 4 ? -2 : 2;
            info.h.biPlanes = 1;
            info.h.biBitCount = depth;
            info.colors[1].rgbRed = 255;
            HDC dc = CreateCompatibleDC(nullptr);
            void* raw = nullptr;
            HBITMAP bitmap = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&info),
                DIB_RGB_COLORS, &raw, nullptr, 0);
            if (!dc || !bitmap || !raw) return __LINE__;
            auto old = SelectObject(dc, bitmap);
            DIBSECTION section{};
            const int pitch = depth == 8 ? 8 : 4;
            if (!old || GetObjectW(bitmap, sizeof(section), &section) != sizeof(section) ||
                section.dsBm.bmWidthBytes != pitch || section.dsBm.bmBits != raw) return __LINE__;
            auto* packed = static_cast<BYTE*>(raw);
            const BYTE first = static_cast<BYTE>(1u << (8 - depth));
            packed[0] = first;
            const int y = info.h.biHeight > 0 ? 1 : 0;
            if (GetPixel(dc, 0, y) != RGB(255, 0, 0)) return __LINE__;
            RGBQUAD next{255, 0, 0, 0}, read{};
            if (SetDIBColorTable(dc, 1, 1, &next) != 1 ||
                GetDIBColorTable(dc, 1, 1, &read) != 1 || read.rgbBlue != 255 ||
                GetPixel(dc, 0, y) != RGB(0, 0, 255)) return __LINE__;
            if (SetPixel(dc, 0, 1 - y, RGB(0, 0, 255)) == CLR_INVALID ||
                !GdiFlush() || packed[0] != first || packed[pitch] != first) return __LINE__;
            SelectObject(dc, old);
            if (!DeleteObject(bitmap) || !DeleteDC(dc)) return __LINE__;
        }
        return 0;
    }

    int CheckWindowServices(HWND parent, Validation::Log& log)
    {
        const HWND desktop = GetDesktopWindow();
        RECT client{};
        if (!desktop || !IsWindow(desktop) || !GetClientRect(desktop, &client) ||
            client.right <= 0 || client.bottom <= 0) return __LINE__;
        const HDC screen = GetDC(desktop);
        if (!screen || !ReleaseDC(desktop, screen)) return __LINE__;
        wchar_t key[64]{};
        const auto scan = MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC);
        if (!scan || GetKeyNameTextW(scan << 16, key, 64) <= 0 || !key[0]) return __LINE__;
        HWND bar = CreateWindowExW(0, L"SCROLLBAR", nullptr, WS_CHILD, 0, 0, 100, 16, parent,
            nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!bar || !EnableScrollBar(bar, SB_CTL, ESB_DISABLE_BOTH) || IsWindowEnabled(bar) ||
            !EnableScrollBar(bar, SB_CTL, ESB_ENABLE_BOTH) || !IsWindowEnabled(bar) ||
            !DestroyWindow(bar)) return __LINE__;
        log.Write(L"PASS", L"Desktop, screen DC, keyboard and scrollbar");
        HRGN outer = CreateRectRgn(0, 0, 80, 60);
        HRGN hole = CreateRectRgn(20, 20, 30, 30);
        if (!outer || !hole || CombineRgn(outer, outer, hole, RGN_DIFF) != COMPLEXREGION ||
            !SetWindowRgn(parent, outer, FALSE)) return __LINE__;
        if (GetWindowRgn(parent, hole) != COMPLEXREGION || !PtInRegion(hole, 2, 2) ||
            PtInRegion(hole, 25, 25) || !DeleteObject(hole) ||
            !SetWindowRgn(parent, nullptr, FALSE)) return __LINE__;
        log.Write(L"PASS", L"Window region, hole, ownership and reset");
        return 0;
    }

    int CheckList(Validation::Log& log)
    {
        wchar_t expected[MAX_PATH]{};
#ifdef BRIDGE_EXPECT_SYSTEM
        const DWORD size = GetSystemDirectoryW(expected, MAX_PATH);
        if (!size || size + 2 > MAX_PATH) return __LINE__;
        expected[size] = L'\\';
#else
        DWORD size = GetModuleFileNameW(nullptr, expected, MAX_PATH);
#endif
        if (!size || size >= MAX_PATH) return __LINE__;
        auto leaf = wcsrchr(expected, L'\\');
        if (!leaf || MAX_PATH - (leaf + 1 - expected) < ARRAYSIZE(L"comctl32.dll")) return __LINE__;
        wcscpy_s(leaf + 1, MAX_PATH - (leaf + 1 - expected), L"comctl32.dll");
        HMODULE module = LoadLibraryW(expected);
        if (!module)
        {
            log.Write(L"FAIL", L"LoadLibraryW", GetLastError());
            return __LINE__;
        }
#if defined(BRIDGE_EXPECT_GRAPHICS)
        // A successful LoadLibrary alone could mean only the control DLL ran.
        // Observe the existing dependency handles without loading any ourselves.
        const struct { LPCWSTR dll; LPCSTR entry; } providers[] = {
            {L"libernt-user32.dll", "DrawTextW"}, {L"libernt-gdi32.dll", "BeginPath"},
            {L"bridgewin32u.dll", "NtUserBeginPaint"}, {L"libernt-mmio.dll", "mmioOpenW"} };
        for (const auto& provider : providers)
        {
            HMODULE dependency = GetModuleHandleW(provider.dll);
            wchar_t path[MAX_PATH]{}, adjacent[MAX_PATH]{};
            const auto remaining = MAX_PATH - (leaf + 1 - expected);
            if (wcslen(provider.dll) >= static_cast<size_t>(remaining)) return __LINE__;
            wcscpy_s(adjacent, expected);
            wcscpy_s(adjacent + (leaf + 1 - expected), remaining, provider.dll);
            const DWORD length = dependency ? GetModuleFileNameW(dependency, path, MAX_PATH) : 0;
            if (!length || length >= MAX_PATH || !GetProcAddress(dependency, provider.entry) ||
                _wcsicmp(path, adjacent))
            {
                log.Write(L"FAIL", provider.dll, GetLastError());
                return __LINE__;
            }
            log.Write(L"DEPENDENCY", path);
        }
        const int multimedia = CheckMultimedia(log);
        if (multimedia) return multimedia;
#endif
        auto init = reinterpret_cast<decltype(&InitCommonControlsEx)>(
            GetProcAddress(module, "InitCommonControlsEx"));
        INITCOMMONCONTROLSEX classes{sizeof(classes), ICC_LISTVIEW_CLASSES};
        if (!init || !init(&classes)) return __LINE__;
        log.Write(L"PASS", L"InitCommonControlsEx");
        int images = 0;
#if defined(BRIDGE_EXPECT_GRAPHICS)
        const int identity = CheckProviderIdentity(module, expected, log);
        if (identity) return identity;
        images = CheckImages(module, log);
        if (images) log.Write(L"FAIL", L"Image list provider (source line)", images);
#endif
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ControlsValidationParent";
        wc.lpfnWndProc = ParentProc;
        if (!RegisterClassW(&wc)) return __LINE__;
        struct Parent
        {
            HWND handle;
            ~Parent() { if (handle) DestroyWindow(handle); }
        } parent{CreateWindowExW(0, wc.lpszClassName, L"LiberNT", WS_POPUP, 0, 0, 360, 220,
            nullptr, nullptr, wc.hInstance, nullptr)};
        if (!parent.handle) return __LINE__;
        const int services = CheckWindowServices(parent.handle, log);
        if (services) log.Write(L"FAIL", L"Window services (source line)", services);
        log.Write(L"STEP", L"Creating ListView and Header");
        auto create = [&]() {
            return CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_EDITLABELS,
                0, 0, 300, 200, parent.handle, reinterpret_cast<HMENU>(101), wc.hInstance, nullptr);
        };
        HWND list = create();
        if (!OwnedBy(list, module, expected, log)) return __LINE__;
        auto header = reinterpret_cast<HWND>(SendMessageW(list, LVM_GETHEADER, 0, 0));
        if (!OwnedBy(header, module, expected, log)) return __LINE__;
        log.Write(L"PASS", L"ListView and Header class procedures");
        wchar_t title[] = L"Name";
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH;
        column.cx = 160;
        column.pszText = title;
        if (SendMessageW(list, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&column)) != 0 ||
            SendMessageW(header, HDM_GETITEMCOUNT, 0, 0) != 1) return __LINE__;
        wchar_t text[] = L"Bridge";
        LVITEMW row{};
        row.mask = LVIF_TEXT;
        row.pszText = text;
        if (SendMessageW(list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&row)) != 0)
            return __LINE__;
        wchar_t buffer[40]{};
        row.pszText = buffer;
        row.cchTextMax = ARRAYSIZE(buffer);
        SendMessageW(list, LVM_GETITEMTEXTW, 0, reinterpret_cast<LPARAM>(&row));
        if (wcscmp(buffer, text) || notifiedCount != 1) return __LINE__;
        log.Write(L"PASS", L"Column, text and reentrant LVN_INSERTITEM");
        RECT bounds{};
        if (!MoveWindow(list, 0, 0, 360, 220, TRUE) || !GetClientRect(list, &bounds) ||
            bounds.right != 360 || bounds.bottom != 220) return __LINE__;
        if (!PrintList(list, log)) return __LINE__;
        log.Write(L"PASS", L"Resize, WM_PRINTCLIENT, custom draw and visible text pixels");
        auto edit = reinterpret_cast<HWND>(SendMessageW(list, LVM_EDITLABELW, 0, 0));
        if (!edit || !IsWindow(edit) || edit != reinterpret_cast<HWND>(
            SendMessageW(list, LVM_GETEDITCONTROL, 0, 0))) return __LINE__;
        SendMessageW(list, LVM_CANCELEDITLABEL, 0, 0);
        if (SendMessageW(list, LVM_GETEDITCONTROL, 0, 0)) return __LINE__;
        log.Write(L"PASS", L"Label edit and cancel");
        if (!DestroyWindow(list) || IsWindow(header)) return __LINE__;
        list = create();
        if (!OwnedBy(list, module, expected, log) || SendMessageW(list, LVM_GETITEMCOUNT, 0, 0))
            return __LINE__;
        if (!DestroyWindow(parent.handle)) return __LINE__;
        parent.handle = nullptr;
        if (IsWindow(list)) return __LINE__;
        return services ? services : images;
    }
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    Validation::Log log(L"LiberNTControls");
    const int indexed = CheckIndexed();
    log.Write(indexed ? L"FAIL" : L"PASS", L"1/4/8 bpp DIB, palette, raw bits and flush (source line)", indexed);
    int result = CheckList(log);
    log.Write(result ? L"FAIL" : L"PASS", L"Controls lifecycle (source line)", result);
    return result ? result : indexed;
}
