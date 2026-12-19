#pragma once
// An isolated USER32 boundary for the interpreter test. Distinct 64-bit
// handles deliberately have identical low halves.
namespace Win32Bridge { namespace Bridge {
    inline I386::Gui* probeGui = nullptr;
    I386::Gui*& I386::CurrentGui() { return probeGui; }
    inline GuestAbi::WndProc probeProc = nullptr;
    inline HWND probeWindow = reinterpret_cast<HWND>(0x1122334400000010ull);
    inline HDC probeDc = reinterpret_cast<HDC>(0x8877665500000010ull);
    inline unsigned painted = 0;
    ATOM WINAPI BridgeRegisterClassExW(const GuestAbi::WndClassExW* wc)
    {
        if (!wc || wc->cbSize != sizeof(*wc) || wcscmp(wc->lpszClassName, L"Probe")) return 0;
        probeProc = wc->lpfnWndProc;
        return 99;
    }
    HWND WINAPI BridgeCreateWindowExW(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int,
        HWND, HMENU, HINSTANCE, LPVOID)
    {
        GuestAbi::CreateStructW cs{};
        cs.cx = 640;
        if (!probeProc || !probeProc(probeWindow, GuestAbi::WmNcCreate, 0, reinterpret_cast<LPARAM>(&cs))) return nullptr;
        if (probeProc(probeWindow, GuestAbi::WmCreate, 0, reinterpret_cast<LPARAM>(&cs)) != 640) return nullptr;
        return probeWindow;
    }
    BOOL WINAPI BridgeUpdateWindow(HWND h)
    {
        if (h != probeWindow) return FALSE;
        probeProc(h, GuestAbi::WmPaint, 0, 0);
        return TRUE;
    }
    HDC WINAPI BridgeBeginPaint(HWND h, GuestAbi::PaintStruct* ps)
    {
        if (h != probeWindow) return nullptr;
        ps->hdc = probeDc;
        ps->rcPaint = {1,2,128,64};
        return probeDc;
    }
    BOOL WINAPI BridgeTextOutW(HDC h, int x, int y, LPCWSTR text, int count)
    {
        if (h != probeDc || x != 1 || y != 2 || count != 5 || wmemcmp(text, L"Probe", 5)) return FALSE;
        painted |= 1;
        return TRUE;
    }
    BOOL WINAPI BridgeEndPaint(HWND h, const GuestAbi::PaintStruct* ps)
    {
        if (h != probeWindow || ps->hdc != probeDc || ps->rcPaint.right != 128) return FALSE;
        painted |= 2;
        return TRUE;
    }
    BOOL WINAPI BridgeGetMessageW(GuestAbi::Message* msg, HWND, UINT, UINT)
    {
        *msg = {probeWindow, GuestAbi::WmPaint, 0, 0, 42, {3, 4}};
        return TRUE;
    }
    LRESULT WINAPI BridgeDispatchMessageW(const GuestAbi::Message* msg)
    {
        if (msg->hwnd != probeWindow || msg->time != 42 || msg->pt.y != 4) return 0;
        return probeProc(msg->hwnd, msg->message, msg->wParam, msg->lParam);
    }
    LRESULT WINAPI BridgeDefWindowProcW(HWND, UINT, WPARAM, LPARAM) { return 0; }
    BOOL WINAPI BridgeDestroyWindow(HWND) { return FALSE; }
    BOOL WINAPI BridgeShowWindow(HWND, int) { return FALSE; }
    BOOL WINAPI BridgePeekMessageW(GuestAbi::Message*, HWND, UINT, UINT, UINT) { return FALSE; }
    BOOL WINAPI BridgeTranslateMessage(const GuestAbi::Message*) { return FALSE; }
    void WINAPI BridgePostQuitMessage(int) {}
    BOOL WINAPI BridgePostMessageW(HWND, UINT, WPARAM, LPARAM) { return FALSE; }
    HWND WINAPI BridgeGetDlgItem(HWND h, int id) { return h == probeWindow && id == 101 ? h : nullptr; }
    LRESULT WINAPI BridgeSendMessageW(HWND h, UINT msg, WPARAM w, LPARAM l)
    {
        if (h != probeWindow) return 0;
        if (msg == GuestAbi::WmSetText) return l && !wcscmp(reinterpret_cast<LPCWSTR>(l), L"Probe");
        if (msg == 0xb0)
        {
            if (w) *reinterpret_cast<DWORD*>(w) = 1;
            if (l) *reinterpret_cast<DWORD*>(l) = 4;
            return 0x40001;
        }
        return 0;
    }
    BOOL WINAPI BridgeInvalidateRect(HWND, const RECT*, BOOL) { return FALSE; }
    BOOL WINAPI BridgeGetClientRect(HWND, LPRECT) { return FALSE; }
    BOOL WINAPI BridgeGetWindowRect(HWND, LPRECT) { return FALSE; }
    int WINAPI BridgeFillRect(HDC, const RECT*, HBRUSH) { return 0; }
    BOOL WINAPI BridgeSetWindowTextW(HWND, LPCWSTR) { return FALSE; }
    BOOL WINAPI BridgeMoveWindow(HWND, int, int, int, int, BOOL) { return FALSE; }
    int WINAPI BridgeGetWindowTextLengthW(HWND h) { return h == probeWindow ? 5 : 0; }
    int WINAPI BridgeGetWindowTextW(HWND h, LPWSTR p, int n)
    {
        if (h != probeWindow || n < 6) return 0;
        memcpy(p, L"Probe", 12);
        return 5;
    }
    HDC WINAPI BridgeGetDC(HWND) { return nullptr; }
    int WINAPI BridgeReleaseDC(HWND, HDC) { return 0; }
    BOOL WINAPI BridgeDeleteDC(HDC dc) { return dc == probeDc; }
    BOOL WINAPI BridgeIsWindow(HWND) { return FALSE; }
    int WINAPI BridgeMessageBoxW(HWND, LPCWSTR, LPCWSTR, UINT) { return 0; }
    COLORREF WINAPI BridgeGetSysColor(int) { return 0; }
    HBRUSH WINAPI BridgeGetSysColorBrush(int) { return nullptr; }
    HCURSOR WINAPI BridgeLoadCursorW(HINSTANCE, LPCWSTR) { return nullptr; }
    HICON WINAPI BridgeLoadIconW(HINSTANCE, LPCWSTR) { return nullptr; }
    int WINAPI BridgeSetBkMode(HDC,int) { return 0; }
    COLORREF WINAPI BridgeSetTextColor(HDC,COLORREF) { return 0; }
    COLORREF WINAPI BridgeSetBkColor(HDC,COLORREF) { return 0; }
    HGDIOBJ WINAPI BridgeGetStockObject(int) { return nullptr; }
    HBRUSH WINAPI BridgeCreateSolidBrush(COLORREF) { return nullptr; }
    inline HGDIOBJ probeBitmap = reinterpret_cast<HGDIOBJ>(0x3344556600000010ull);
    BOOL WINAPI BridgeDeleteObject(HGDIOBJ object) { return object == probeBitmap; }
    HGDIOBJ WINAPI BridgeSelectObject(HDC,HGDIOBJ) { return nullptr; }
    BOOL WINAPI BridgeRectangle(HDC,int,int,int,int) { return FALSE; }
    BOOL WINAPI BridgeEllipse(HDC,int,int,int,int) { return FALSE; }
}}

static bool CheckGui()
{
    using namespace Win32Bridge::Bridge::I386;
    PeImageInfo info;
    Modules modules;
    std::atomic<bool> stop{false};
    Session session(info, modules, stop);
    auto c = session.cpu.get();
    c->mem.base = static_cast<BYTE*>(VirtualAllocFromApp(nullptr, size_t(Teb) + 4096, MEM_RESERVE, PAGE_NOACCESS));
    if (!c->mem.base || !session.Commit(0x1000, 0x6000) || !session.Commit(Teb, 4096)) return false;
    c->bridge = &session;
    c->image_va = 0x1000;
    c->image_size = 0x1000;
    const WORD block[] = {0,3,L'A',0xe9,L'C'};
    memcpy(c->mem.base + 0x1200, block, sizeof(block));
    DWORD resource[] = {0,0,17,0x4400,0};
    auto call = [&](const wchar_t* api) { return session.resources.Call(c, modules, api, resource, 0x4000); };
    if (call(L"LoadStringW") != 3 || x86_mem_read32(c, 0x4400) != 0x1204) return false;
    resource[4] = 3;
    if (call(L"LoadStringA") != 1 || x86_mem_read16(c, 0x4400) != 'A') return false;
    resource[2] = 2; resource[3] = 6;
    resource[2] = call(L"FindResourceW");
    if (!resource[2] || call(L"SizeofResource") != 10 || call(L"LoadResource") != 0x1200) return false;
    c->regs.esp = 0x6ff0;
    c->regs.eip = 0x3333;
    c->seh_sentinel = 0x6000;
    c->running = c->jit_enabled = 1;
    c->insn_limit = 10000;
    // Exercise the generated frame with unaligned storage and a crossing into an unmapped page.
    const RECT rect{1, 2, 3, 4};
    memcpy(c->mem.base + 0x3401, &rect, sizeof(rect));
    auto copyRect = [&](DWORD destination) {
        const DWORD args[] = {0x3333, destination, 0x3401};
        c->regs.eip = Gate(UserToken, L"CopyRect");
        c->regs.esp = 0x6ff0 - sizeof(args);
        memcpy(c->mem.base + c->regs.esp, args, sizeof(args));
        return x86_trap_dispatch(c) == 1 && c->regs.eax && c->regs.esp == 0x6ff0;
    };
    if (!copyRect(0x3503) || memcmp(c->mem.base + 0x3503, &rect, sizeof(rect)) ||
        !copyRect(0x3401) || copyRect(0x6ffc) || x86_mem_read32(c, Teb + 0x34) != ERROR_NOACCESS) return false;
    Gui gui(c, stop, 0x4000);
    auto invoke = [&](DWORD module, LPCWSTR api, std::initializer_list<DWORD> params) -> DWORD {
        c->regs.eip = Gate(module, api);
        c->regs.esp = 0x6ff0 - 4 * (1 + DWORD(params.size()));
        DWORD cursor = c->regs.esp;
        x86_mem_write32(c, cursor, 0x3333);
        for (DWORD arg : params) x86_mem_write32(c, cursor += 4, arg);
        if (x86_trap_dispatch(c) != 1 || c->regs.esp != 0x6ff0 || c->regs.eip != 0x3333) return MAXDWORD;
        return c->regs.eax;
    };
    c->regs.fs_base = Teb;
    x86_mem_write32(c, Teb, MAXDWORD);
    session.heap.InitializeRange(0x10000, 0x20000);
    const DWORD blocks[] = {1, 100, 101, 16};
    const WORD items[] = {8, 0, 'A', 0, 12, 1, 'B', '%', '1', 0};
    memcpy(c->mem.base + 0x1300, blocks, sizeof(blocks));
    memcpy(c->mem.base + 0x1310, items, sizeof(items));
    memcpy(c->mem.base + 0x3200, L"ok", 6);
    x86_mem_write32(c, 0x3210, 0x3200);
    const DWORD fromDll = FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_ARGUMENT_ARRAY;
    if (invoke(Kernel32Token, L"FormatMessageW", {fromDll | FORMAT_MESSAGE_ALLOCATE_BUFFER,
            0, 101, 0, 0x3220, 30, 0x3210}) != 3) return false;
    const DWORD allocated = x86_mem_read32(c, 0x3220);
    if (!allocated || invoke(Kernel32Token, L"LocalSize", {allocated}) != 60 ||
        memcmp(c->mem.base + allocated, L"Bok", 8) ||
        invoke(Kernel32Token, L"LocalFree", {allocated})) return false;
    x86_mem_write16(c, 0x1318, 0xffff);
    if (invoke(Kernel32Token, L"FormatMessageW", {fromDll, 0, 101, 0, 0x3300, 32, 0x3210}) ||
        x86_mem_read32(c, Teb + 0x34) != ERROR_INVALID_DATA) return false;
    const char pattern[] = "%2!04X! %1%n%0ignored";
    memcpy(c->mem.base + 0x3280, pattern, sizeof(pattern));
    memcpy(c->mem.base + 0x3200, "ok", 3);
    x86_mem_write32(c, 0x3214, 42);
    x86_mem_write32(c, 0x3218, 0x3210);
    if (invoke(Kernel32Token, L"FormatMessageA", {FORMAT_MESSAGE_FROM_STRING, 0x3280, 0, 0, 0x3300, 9, 0x3218}) ||
        x86_mem_read32(c, Teb + 0x34) != ERROR_INSUFFICIENT_BUFFER ||
        invoke(Kernel32Token, L"FormatMessageA", {FORMAT_MESSAGE_FROM_STRING, 0x3280, 0, 0, 0x3300, 10, 0x3218}) != 9 ||
        memcmp(c->mem.base + 0x3300, "002A ok\r\n", 10)) return false;
    const auto systemLength = invoke(Kernel32Token, L"FormatMessageW", {
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, 0, ERROR_FILE_NOT_FOUND, 0, 0x5500, 512, 0});
    if (!systemLength || systemLength >= 512 || x86_mem_read16(c, 0x5500 + 2 * systemLength)) return false;
    const DWORD local = invoke(Kernel32Token, L"LocalAlloc", {0x40, 60});
    if (!local || local == MAXDWORD || x86_mem_read32(c, local) ||
        invoke(Kernel32Token, L"LocalSize", {local}) != 60 ||
        invoke(Kernel32Token, L"LocalFree", {local}) ||
        invoke(Kernel32Token, L"LocalFree", {local}) != local ||
        invoke(Kernel32Token, L"TerminateProcess", {123, 1}) || !c->running) return false;
    // Filter copies ExceptionInformation[0] into CONTEXT.Eax and continues.
    const BYTE filter[] = {
        0x8b,0x44,0x24,4, 0x8b,0x08, 0x8b,0x51,0x14, 0x8b,0x48,4,
        0x89,0x91,0xb4,0,0,0, 0xb8,0xff,0xff,0xff,0xff, 0xc2,4,0};
    memcpy(c->mem.base + 0x1800, filter, sizeof(filter));
    x86_mem_write32(c, 0x3700, 0x11223344);
    if (invoke(Kernel32Token, L"SetUnhandledExceptionFilter", {0x1800}) ||
        invoke(Kernel32Token, L"RaiseException", {0xe1234567, 0, 1, 0x3700}) != 0x11223344 ||
        invoke(Kernel32Token, L"SetUnhandledExceptionFilter", {0}) != 0x1800) return false;
    const DWORD focus = invoke(UserToken, L"GetFocus", {});
    const DWORD dc = invoke(GdiToken, L"CreateCompatibleDC", {0});
    const DWORD bitmap = invoke(GdiToken, L"CreateCompatibleBitmap", {dc, 64, 32});
    if (!bitmap || bitmap == dc || bitmap == focus ||
        invoke(GdiToken, L"DeleteObject", {bitmap}) != TRUE ||
        invoke(GdiToken, L"DeleteObject", {bitmap}) ||
        invoke(GdiToken, L"MoveToEx", {dc, 3, 4, 0}) != TRUE ||
        invoke(GdiToken, L"MoveToEx", {dc, 3, 4, 0x3601}) != TRUE ||
        x86_mem_read32(c, 0x3601) != 17 || x86_mem_read32(c, 0x3605) != 21 ||
        invoke(GdiToken, L"StretchBlt", {dc, 0, 0, 64, 32, dc, 0, 0, 64, 32, 0xcc0020}) != TRUE) return false;
    if (!focus || !dc || focus == dc || invoke(UserToken, L"GetFocus", {}) != focus ||
        invoke(UserToken, L"IsWindowVisible", {focus}) != TRUE ||
        invoke(GdiToken, L"GetDeviceCaps", {dc, 88}) != 96 ||
        invoke(UserToken, L"IsWindowVisible", {dc}) || x86_mem_read32(c, Teb + 0x34) != ERROR_INVALID_WINDOW_HANDLE ||
        invoke(GdiToken, L"DeleteDC", {dc}) != TRUE ||
        invoke(GdiToken, L"GetDeviceCaps", {dc, 88}) || x86_mem_read32(c, Teb + 0x34) != ERROR_INVALID_HANDLE) return false;
    const DWORD wc[] = {0,0x1000,0,0,0x400000,0,0,0,0,0x3000};
    memcpy(c->mem.base + 0x2000, wc, sizeof(wc));
    memcpy(c->mem.base + 0x3000, L"Probe", 12);
    // Return CREATESTRUCT.cx on creation. On WM_PAINT call all three gates
    // through the CPU, taking x and y from the translated PAINTSTRUCT.
    const BYTE code[] = {
        0x83,0x7c,0x24,8,15,0x74,10,
        0x8b,0x44,0x24,16,0x8b,0x40,20,0xc2,16,0,
        0x8b,0x5c,0x24,4,0x68,0,0x50,0,0,0x53,0xff,0x15,0,0x11,0,0,
        0x6a,5,0x68,0,0x30,0,0,0xff,0x35,12,0x50,0,0,0xff,0x35,8,0x50,0,0,
        0x50,0xff,0x15,4,0x11,0,0,0x68,0,0x50,0,0,0x53,0xff,0x15,8,0x11,0,0,0xc2,16,0};
    memcpy(c->mem.base + 0x1000, code, sizeof(code));
    x86_mem_write32(c, 0x1100, Gate(UserToken, L"BeginPaint"));
    x86_mem_write32(c, 0x1104, Gate(GdiToken, L"TextOutW"));
    x86_mem_write32(c, 0x1108, Gate(UserToken, L"EndPaint"));
    DWORD a[13] = {0,0x2000};
    if (gui.Call(L"RegisterClassW", a) != 99) return false;
    DWORD create[13] = {0,0,99,0,0,0,0,640,480,0,0,0x400000,0};
    const auto id = gui.Call(L"CreateWindowExW", create);
    if (!id || id == 16) return false;
    memcpy(c->mem.base + 0x3900, "Probe", 6);
    x86_mem_write32(c, 0x3820, 0x76543210);
    if (invoke(UserToken, L"SendMessageW", {id, 0xc, 0, 0x3000}) != TRUE ||
        invoke(UserToken, L"SendMessageA", {id, 0xc, 0, 0x3900}) != TRUE ||
        invoke(UserToken, L"SendDlgItemMessageW", {id, 101, 0xb0, 0x3801, 0x3805}) != 0x40001 ||
        x86_mem_read32(c, 0x3801) != 1 || x86_mem_read32(c, 0x3805) != 4 ||
        invoke(UserToken, L"SendMessageA", {id, 0xb0, 0, 0x3810}) != 0x40001 ||
        x86_mem_read32(c, 0x3810) != 4 ||
        invoke(UserToken, L"SendMessageW", {id, 0xb0, 0x3820, 0x6ffe}) ||
        x86_mem_read32(c, 0x3820) != 0x76543210 ||
        invoke(UserToken, L"SendDlgItemMessageA", {id, 101, 0xd, 4, 0x3830}) != 3 ||
        memcmp(c->mem.base + 0x3830, "Pro", 4) ||
        invoke(UserToken, L"GetDlgItemTextW", {id, 101, 0x3840, 6}) != 5 ||
        memcmp(c->mem.base + 0x3840, L"Probe", 12) ||
        invoke(UserToken, L"SendMessageW", {id, 0x8001, 0, 0x3820 - 20}) != 0x76543210) return false;
    DWORD text[13] = {0,id,0x6ff8,6};
    if (gui.Call(L"GetWindowTextW", text)) return false;
    text[2] = 0x4200;
    if (gui.Call(L"GetWindowTextW", text) != 5 || memcmp(c->mem.base + 0x4200, L"Probe", 12)) return false;
    a[1] = 0x4100;
    painted = 0;
    if (!gui.Call(L"GetMessageW", a) || x86_mem_read32(c, a[1]) != id ||
        !gui.Call(L"DispatchMessageW", a) || painted != 3) return false;
    text[3] = 4;
    if (gui.Call(L"GetWindowTextLengthA", text) != 5 || gui.Call(L"GetWindowTextA", text) != 3 ||
        memcmp(c->mem.base + text[2], "Pro", 4)) return false;
    memcpy(c->mem.base + 0x3000, "Probe", 6);
    a[1] = 0x2000;
    if (gui.Call(L"RegisterClassA", a) != 99) return false;
    x86_mem_write32(c, 0x1104, Gate(GdiToken, L"TextOutA"));
    painted = 0;
    a[1] = id;
    if (!gui.Call(L"UpdateWindow", a) || painted != 3) return false;
    return c->execution == X86_EXEC_OK && c->regs.esp == 0x6ff0 && c->regs.eip == 0x3333;
}
