#include "Panel.h"
#include <commctrl.h>
#include <commdlg.h>
#include <cstring>
#include <cwchar>
#include <initializer_list>

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

int RunGalleryPropertySheet(HINSTANCE, HWND);
int RunGalleryPaintAssertions(HINSTANCE);

namespace
{
    enum class Page { Lists, Drawing, Inputs, Ranges, Commands, VirtualList, HotKeys };
    constexpr int WindowHotKey = 301;
    constexpr int ThreadHotKey = 302;
    constexpr UINT TestHotKeyModifiers = MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT;
    Page page = Page::Lists;
    HWND progress = nullptr;
    HINSTANCE instance = nullptr;
    Validation::Log* events = nullptr;
    unsigned paintCount = 0;
    bool alternateColor = false;
    bool virtualCallbackSeen = false;
    bool hoverDelivered = false;

    HWND Add(HWND parent, LPCWSTR cls, LPCWSTR label, DWORD style, int x, int y, int w, int h, UINT id = 0)
    {
        HWND child = CreateWindowExW(0, cls, label, WS_CHILD | WS_VISIBLE | style, x, y, w, h, parent,
            reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), instance, nullptr);
        if (!child)
        {
            events->Write(L"FAIL", cls, GetLastError());
            wchar_t message[110]{};
            swprintf_s(message, L"Unavailable: %ls", cls);
            CreateWindowExW(0, L"STATIC", message, WS_CHILD | WS_VISIBLE, x, y, w, 22, parent, nullptr, instance, nullptr);
        }
        return child;
    }

#include "GalleryControls.inl"

    void Populate(HWND window)
    {
        Add(window, L"STATIC", L"Edit text, switch tabs, expand the tree and select list rows.", 0, 12, 10, 548, 22);
        Add(window, L"EDIT", L"Portugu\u00eas / \u20ac / \u65e5\u672c\u8a9e", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 12, 35, 252, 26, 201);
        Add(window, L"BUTTON", L"Checkbox", BS_AUTOCHECKBOX | WS_TABSTOP, 278, 35, 100, 26, 202);
        Add(window, L"BUTTON", L"Progress +", BS_PUSHBUTTON | WS_TABSTOP, 389, 35, 150, 26, 203);
        HWND combo = Add(window, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 12, 71, 252, 140, 204);
        for (const auto* item : {L"Alpha", L"Beta", L"Gamma"})
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item));
        SendMessageW(combo, CB_SETCURSEL, 0, 0);
        progress = Add(window, PROGRESS_CLASSW, L"", PBS_SMOOTH, 278, 71, 260, 22);
        SendMessageW(progress, PBM_SETRANGE32, 0, 100);
        SendMessageW(progress, PBM_SETPOS, 20, 0);
        HWND tabs = Add(window, WC_TABCONTROLW, L"", WS_TABSTOP, 12, 107, 527, 32, 205);
        TCITEMW tab{}; tab.mask = TCIF_TEXT;
        wchar_t one[] = L"First", two[] = L"Second";
        tab.pszText = one; SendMessageW(tabs, TCM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&tab));
        tab.pszText = two; SendMessageW(tabs, TCM_INSERTITEMW, 1, reinterpret_cast<LPARAM>(&tab));
        HWND tree = Add(window, WC_TREEVIEWW, L"", WS_BORDER | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT,
            12, 150, 230, 170, 206);
        TVINSERTSTRUCTW branch{};
        branch.hParent = TVI_ROOT; branch.hInsertAfter = TVI_LAST; branch.item.mask = TVIF_TEXT;
        wchar_t root[] = L"Root", child[] = L"Child";
        branch.item.pszText = root;
        branch.hParent = reinterpret_cast<HTREEITEM>(SendMessageW(tree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&branch)));
        branch.item.pszText = child;
        SendMessageW(tree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&branch));
        HWND list = Add(window, WC_LISTVIEWW, L"", WS_BORDER | WS_TABSTOP | LVS_REPORT | LVS_EDITLABELS | LVS_SHOWSELALWAYS,
            254, 150, 285, 170, 207);
        SendMessageW(list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_CHECKBOXES | LVS_EX_GRIDLINES);
        LVCOLUMNW column{}; column.mask = LVCF_WIDTH | LVCF_TEXT; column.cx = 138;
        wchar_t name[] = L"Name", value[] = L"Value";
        column.pszText = name; SendMessageW(list, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&column));
        column.pszText = value; SendMessageW(list, LVM_INSERTCOLUMNW, 1, reinterpret_cast<LPARAM>(&column));
        for (int index = 0; index != 8; ++index)
        {
            wchar_t label[32]{};
            swprintf_s(label, L"Row %d", index + 1);
            LVITEMW item{}; item.mask = LVIF_TEXT; item.iItem = index; item.pszText = label;
            SendMessageW(list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));
            item.iSubItem = 1; item.pszText = value;
            SendMessageW(list, LVM_SETITEMTEXTW, index, reinterpret_cast<LPARAM>(&item));
        }
        Add(window, L"BUTTON", L"Close", WS_TABSTOP, 430, 330, 108, 25, IDCANCEL);
    }

    void Paint(HWND window)
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        if (!dc) { events->Write(L"FAIL", L"BeginPaint (GDI scene)", GetLastError()); return; }
        RECT area{}; GetClientRect(window, &area);
        ++paintCount;
        FillRect(dc, &area, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
        HBRUSH brush = CreateSolidBrush(alternateColor ? RGB(225, 155, 65) : RGB(75, 140, 210));
        HPEN pen = CreatePen(PS_SOLID, 3, RGB(190, 40, 72));
        HGDIOBJ previousBrush = SelectObject(dc, brush);
        HGDIOBJ previousPen = SelectObject(dc, pen);
        Rectangle(dc, 26, 80, 155, 174);
        Ellipse(dc, 180, 80, 314, 174);
        POINT triangle[] = {{362, 170}, {402, 80}, {492, 166}};
        Polygon(dc, triangle, ARRAYSIZE(triangle));
        SelectObject(dc, previousBrush); SelectObject(dc, previousPen);
        DeleteObject(brush); DeleteObject(pen);
        SetBkMode(dc, TRANSPARENT);
        RECT text{20, 44, area.right - 12, 78};
        wchar_t description[160]{};
        swprintf_s(description, L"Client: %ld x %ld  |  Paint #%u\r\nPortugu\u00eas \u20ac  \u65e5\u672c\u8a9e",
            area.right, area.bottom, paintCount);
        DrawTextW(dc, description, -1, &text, DT_LEFT);
        DWORD pixels[] = {0x00FF0000, 0x0000FF00, 0x000000FF, 0x00FFFFFF};
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = 2; bitmap.bmiHeader.biHeight = -2;
        bitmap.bmiHeader.biPlanes = 1; bitmap.bmiHeader.biBitCount = 32;
        StretchDIBits(dc, 28, 203, 180, 100, 0, 0, 2, 2, pixels, &bitmap, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(window, &ps);
        if (paintCount == 1) events->Write(L"EVENT", L"First GDI paint");
    }

    void Repaint(HWND window)
    {
        alternateColor = !alternateColor;
        RECT region{};
        GetClientRect(window, &region);
        region.top = 43;
        InvalidateRect(window, &region, FALSE);
        UpdateWindow(window);
        events->Write(L"EVENT", L"Manual GDI repaint", paintCount);
    }

    LRESULT CALLBACK Scene(HWND window, UINT msg, WPARAM wp, LPARAM lp)
    {
        const bool drawing = page == Page::Drawing;
        switch (msg)
        {
        case WM_CREATE:
            switch (page)
            {
            case Page::Lists: Populate(window); break;
            case Page::Inputs: PopulateInputs(window); break;
            case Page::Ranges: PopulateRanges(window); break;
            case Page::Commands: PopulateCommands(window); break;
            case Page::VirtualList: PopulateVirtualList(window); break;
            case Page::HotKeys:
                Add(window, L"STATIC", L"Focus the edit. Press Ctrl+Shift+F9 or Ctrl+Shift+F10.",
                    0, 16, 16, 520, 24);
                Add(window, L"EDIT", L"", WS_TABSTOP | WS_BORDER, 16, 52, 300, 25);
                break;
            case Page::Drawing:
                Add(window, L"BUTTON", L"Repaint / change color", WS_TABSTOP, 16, 8, 180, 27, 220);
                Add(window, L"BUTTON", L"Close", WS_TABSTOP, 204, 8, 90, 27, IDCANCEL);
                return 0;
            }
            if (page != Page::Lists) Add(window, L"BUTTON", L"Close", WS_TABSTOP, 430, 337, 108, 26, IDCANCEL);
            return 0;
        case WM_PAINT: if (drawing) { Paint(window); return 0; } break;
        case WM_SIZE:
            if (drawing && wp != SIZE_MINIMIZED)
            {
                InvalidateRect(window, nullptr, FALSE);
                events->Write(L"EVENT", L"GDI resize (height:width)", static_cast<unsigned>(lp));
            }
            break;
        case WM_LBUTTONDOWN: if (drawing) { Repaint(window); return 0; } break;
        case WM_HSCROLL:
            if (lp) UpdatePreview(window, reinterpret_cast<HWND>(lp), wp);
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == IDCANCEL) { DestroyWindow(window); return 0; }
            if (LOWORD(wp) == 220) { Repaint(window); return 0; }
            if (LOWORD(wp) == ToolbarFirst || LOWORD(wp) == ToolbarSecond)
                SendDlgItemMessageW(window, Status, SB_SETTEXTW, 0,
                    reinterpret_cast<LPARAM>(LOWORD(wp) == ToolbarFirst ? L"Run clicked" : L"Toggle clicked"));
            if (LOWORD(wp) == 279) SendDlgItemMessageW(window, 278, LVM_ENSUREVISIBLE, 9999, FALSE);
            if (LOWORD(wp) == 203)
            {
                auto value = SendMessageW(progress, PBM_GETPOS, 0, 0);
                SendMessageW(progress, PBM_SETPOS, (value + 10) % 110, 0);
            }
            if (HIWORD(wp) != EN_UPDATE && HIWORD(wp) != EN_CHANGE)
                events->Write(L"EVENT", L"WM_COMMAND", static_cast<unsigned>(wp));
            return 0;
        case WM_NOTIFY:
            if (lp)
            {
                const auto notice = reinterpret_cast<NMHDR*>(lp);
                if (notice->code == LVN_GETDISPINFOW && notice->idFrom == 278)
                {
                    auto& item = reinterpret_cast<NMLVDISPINFOW*>(lp)->item;
                    if ((item.mask & LVIF_TEXT) && item.pszText && item.cchTextMax > 0)
                    {
                        swprintf_s(item.pszText, item.cchTextMax, item.iSubItem ? L"Value %d" : L"Row %d", item.iItem + 1);
                        if (!virtualCallbackSeen)
                        {
                            virtualCallbackSeen = true;
                            events->Write(L"EVENT", L"Virtual ListView requested cell text", static_cast<unsigned>(item.iItem));
                        }
                    }
                    return 0;
                }
                if (notice->idFrom == 276 && (notice->code == NM_CLICK || notice->code == NM_RETURN))
                    SendDlgItemMessageW(window, Status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(L"Link activated"));
                if (notice->code != NM_CUSTOMDRAW)
                    events->Write(L"EVENT", L"WM_NOTIFY", notice->code);
                if (notice->code == LVN_ENDLABELEDITW)
                    return reinterpret_cast<NMLVDISPINFOW*>(lp)->item.pszText != nullptr;
            }
            return 0;
        case WM_CONTEXTMENU:
            {
                HMENU popup = CreatePopupMenu();
                AppendMenuW(popup, MF_STRING, 1, L"First item");
                AppendMenuW(popup, MF_STRING | MF_CHECKED, 2, L"Checked item");
                AppendMenuW(popup, MF_STRING | MF_GRAYED, 3, L"Disabled item");
                POINT point{}; GetCursorPos(&point);
                const UINT chosen = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, window, nullptr);
                DestroyMenu(popup);
                events->Write(L"EVENT", L"Context menu command (0 = cancel)", chosen);
                return 0;
            }
        case WM_LBUTTONDBLCLK:
            events->Write(L"EVENT", L"WM_LBUTTONDBLCLK on gallery window");
            return 0;
        case WM_HOTKEY:
            if (page == Page::HotKeys && wp == WindowHotKey)
            {
                events->Write(L"EVENT", L"Window hotkey", static_cast<DWORD>(lp));
                SetWindowTextW(window, L"Window hotkey received");
                return 0;
            }
            break;
        case WM_MOUSEMOVE:
            if (page == Page::Inputs && !hoverDelivered)
            {
                TRACKMOUSEEVENT tracking{ sizeof(tracking), TME_QUERY };
                if (TrackMouseEvent(&tracking) && tracking.hwndTrack != window)
                {
                    tracking = { sizeof(tracking), TME_HOVER | TME_LEAVE, window, HOVER_DEFAULT };
                    TrackMouseEvent(&tracking);
                }
            }
            break;
        case WM_MOUSEHOVER:
            hoverDelivered = true;
            events->Write(L"EVENT", L"Mouse hover on gallery window");
            return 0;
        case WM_MOUSELEAVE:
            hoverDelivered = false;
            events->Write(L"EVENT", L"Mouse left gallery window");
            return 0;
        }
        return DefWindowProcW(window, msg, wp, lp);
    }

    int OpenScene(HWND owner, Page selected, LPCWSTR title)
    {
        page = selected;
        const bool gdi = page == Page::Drawing;
        paintCount = 0;
        alternateColor = false;
        virtualCallbackSeen = false;
        hoverDelivered = false;
        WNDCLASSW cls{};
        cls.style = CS_DBLCLKS;
        cls.hInstance = instance; cls.lpfnWndProc = Scene; cls.lpszClassName = L"ValidationGalleryScene";
        cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return GetLastError();
        RECT anchor{};
        const bool position = GetWindowRect(owner, &anchor) != FALSE;
        HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, cls.lpszClassName, title,
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, position ? anchor.left + 24 : CW_USEDEFAULT,
            position ? anchor.top + 24 : CW_USEDEFAULT, 581, 422, owner, nullptr, instance, nullptr);
        if (!window) return GetLastError();
        const bool hotKeys = selected == Page::HotKeys;
        if (hotKeys)
        {
            if (!RegisterHotKey(window, WindowHotKey, TestHotKeyModifiers, VK_F9))
            {
                const DWORD error = GetLastError();
                DestroyWindow(window);
                return error;
            }
            if (!RegisterHotKey(nullptr, ThreadHotKey, TestHotKeyModifiers, VK_F10))
            {
                const DWORD error = GetLastError();
                UnregisterHotKey(window, WindowHotKey);
                DestroyWindow(window);
                return error;
            }
            const BOOL duplicate = RegisterHotKey(window, ThreadHotKey, MOD_CONTROL | MOD_SHIFT, VK_F9);
            if (duplicate || GetLastError() != ERROR_HOTKEY_ALREADY_REGISTERED)
            {
                if (duplicate) UnregisterHotKey(window, ThreadHotKey);
                UnregisterHotKey(window, WindowHotKey);
                UnregisterHotKey(nullptr, ThreadHotKey);
                DestroyWindow(window);
                return __LINE__;
            }
        }
        const bool disableOwner = IsWindowEnabled(owner) != FALSE;
        if (disableOwner) EnableWindow(owner, FALSE);
        ShowWindow(window, SW_SHOWNORMAL);
        SetWindowPos(window, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        UpdateWindow(window);
        events->Write(L"EVENT", gdi ? L"GDI scene opened" : L"Control scene opened");
        MSG msg{};
        int result = Validation::Manual;
        while (IsWindow(window))
        {
            const int received = GetMessageW(&msg, nullptr, 0, 0);
            if (received <= 0)
            {
                if (received < 0) result = static_cast<int>(GetLastError());
                DestroyWindow(window);
                if (!received) PostQuitMessage(static_cast<int>(msg.wParam));
                break;
            }
            if (hotKeys && !msg.hwnd && msg.message == WM_HOTKEY && msg.wParam == ThreadHotKey)
            {
                events->Write(L"EVENT", L"Thread hotkey", static_cast<DWORD>(msg.lParam));
                SetWindowTextW(window, L"Thread hotkey received");
            }
            else if (!IsDialogMessageW(window, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        }
        if (hotKeys) UnregisterHotKey(nullptr, ThreadHotKey);
        if (disableOwner && IsWindow(owner))
        {
            EnableWindow(owner, TRUE);
            SetActiveWindow(owner);
        }
        return gdi && !paintCount && result == Validation::Manual ? __LINE__ : result;
    }

    INT_PTR CALLBACK Dialog(HWND window, UINT msg, WPARAM wp, LPARAM)
    {
        if (msg == WM_INITDIALOG) return TRUE;
        if (msg == WM_CLOSE || (msg == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)))
        {
            EndDialog(window, msg == WM_CLOSE ? IDCANCEL : LOWORD(wp));
            return TRUE;
        }
        return FALSE;
    }

    int Controls(HWND owner) { return OpenScene(owner, Page::Lists, L"Lists, tree and tabs"); }
    int Gdi(HWND owner) { return OpenScene(owner, Page::Drawing, L"GDI drawing and resize"); }
    int HotKeys(HWND owner) { return OpenScene(owner, Page::HotKeys, L"Registered keyboard shortcuts"); }
    int Inputs(HWND owner)
    {
        POINT cursor{};
        if (!GetCursorPos(&cursor)) return GetLastError();
        const HCURSOR cross = LoadCursorW(nullptr, IDC_CROSS);
        if (!cross) return GetLastError();
        const HCURSOR previous = SetCursor(cross);
        const bool changed = GetCursor() == cross;
        SetCursor(previous);
        if (!changed) return __LINE__;

        const HWND hidden = CreateWindowExW(0, L"Static", L"", WS_CHILD,
            0, 0, 20, 20, owner, nullptr, instance, nullptr);
        if (!hidden) return GetLastError();
        TRACKMOUSEEVENT tracking{ sizeof(tracking), TME_CANCEL | TME_LEAVE, hidden, HOVER_DEFAULT };
        MSG message{};
        const bool cancelled = TrackMouseEvent(&tracking) &&
            !PeekMessageW(&message, hidden, WM_MOUSELEAVE, WM_MOUSELEAVE, PM_REMOVE);
        tracking.dwFlags = TME_HOVER | TME_LEAVE;
        const bool left = TrackMouseEvent(&tracking) &&
            PeekMessageW(&message, hidden, WM_MOUSELEAVE, WM_MOUSELEAVE, PM_REMOVE) &&
            message.hwnd == hidden && !message.wParam && !message.lParam &&
            !PeekMessageW(&message, hidden, WM_MOUSEHOVER, WM_MOUSEHOVER, PM_REMOVE);
        DestroyWindow(hidden);
        if (!cancelled || !left) return __LINE__;

        return OpenScene(owner, Page::Inputs, L"Inputs and buttons");
    }
    int Ranges(HWND owner) { return OpenScene(owner, Page::Ranges, L"Sliders, dates and specialized input"); }
    int Commands(HWND owner) { return OpenScene(owner, Page::Commands, L"Toolbar, header and status bar"); }
    int VirtualList(HWND owner) { return OpenScene(owner, Page::VirtualList, L"Virtual ListView"); }
    int DialogResource(HWND owner)
    {
        const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(101), owner, Dialog, 0);
        events->Write(L"EVENT", L"Resource dialog result", static_cast<unsigned>(result));
        return result == IDOK || result == IDCANCEL ? Validation::Manual : __LINE__;
    }
    int Sheets(HWND owner) { return RunGalleryPropertySheet(instance, owner); }
    int PaintAssertions(HWND) { return RunGalleryPaintAssertions(instance); }
    int ListViewHeaderContracts(HWND owner)
    {
        const auto list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | LVS_REPORT,
            0, 0, 300, 120, owner, nullptr, instance, nullptr);
        if (!list) return __LINE__;
        const auto header = reinterpret_cast<HWND>(SendMessageW(list, LVM_GETHEADER, 0, 0));
        int failure = !header || GetParent(header) != list ? __LINE__ : 0;
        if (!failure)
        {
            wchar_t first[] = L"First", second[] = L"Second";
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.cx = 70;
            column.pszText = first;
            const auto inserted = SendMessageW(list, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&column));
            column.pszText = second;
            if (inserted != 0 || SendMessageW(list, LVM_INSERTCOLUMNW, 1, reinterpret_cast<LPARAM>(&column)) != 1 ||
                SendMessageW(header, HDM_GETITEMCOUNT, 0, 0) != 2) failure = __LINE__;

            wchar_t readback[32]{};
            HDITEMW heading{};
            heading.mask = HDI_TEXT | HDI_WIDTH;
            heading.pszText = readback;
            heading.cchTextMax = ARRAYSIZE(readback);
            if (!failure && (!SendMessageW(header, HDM_GETITEMW, 0, reinterpret_cast<LPARAM>(&heading)) ||
                heading.cxy != 70 || std::wcscmp(readback, first) != 0)) failure = __LINE__;

            heading.mask = HDI_WIDTH;
            heading.cxy = 105;
            if (!failure && (!SendMessageW(header, HDM_SETITEMW, 0, reinterpret_cast<LPARAM>(&heading)) ||
                SendMessageW(list, LVM_GETCOLUMNWIDTH, 0, 0) != 105)) failure = __LINE__;
            int order[2] = {1, 0}, actual[2] = {};
            if (!failure && (!SendMessageW(header, HDM_SETORDERARRAY, 2, reinterpret_cast<LPARAM>(order)) ||
                !SendMessageW(list, LVM_GETCOLUMNORDERARRAY, 2, reinterpret_cast<LPARAM>(actual)) ||
                actual[0] != 1 || actual[1] != 0)) failure = __LINE__;

            int originalOrder[2] = {0, 1};
            SendMessageW(list, LVM_SETCOLUMNORDERARRAY, 2, reinterpret_cast<LPARAM>(originalOrder));
            wchar_t content[] = L"Proportional text";
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.pszText = content;
            SendMessageW(list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));
            const auto contentWidth = SendMessageW(list, LVM_GETSTRINGWIDTHW, 0, reinterpret_cast<LPARAM>(content));
            if (!failure && (!SendMessageW(list, LVM_SETCOLUMNWIDTH, 0, LVSCW_AUTOSIZE) ||
                SendMessageW(list, LVM_GETCOLUMNWIDTH, 0, 0) < contentWidth)) failure = __LINE__;

            wchar_t longHeading[] = L"Heading wider than the row caption";
            column.mask = LVCF_TEXT;
            column.pszText = longHeading;
            SendMessageW(list, LVM_SETCOLUMNW, 0, reinterpret_cast<LPARAM>(&column));
            const auto titleWidth = SendMessageW(list, LVM_GETSTRINGWIDTHW, 0, reinterpret_cast<LPARAM>(longHeading));
            if (!failure && (!SendMessageW(list, LVM_SETCOLUMNWIDTH, 0, LVSCW_AUTOSIZE_USEHEADER) ||
                SendMessageW(list, LVM_GETCOLUMNWIDTH, 0, 0) < titleWidth)) failure = __LINE__;

            SendMessageW(list, LVM_SETCOLUMNWIDTH, 0, 90);
            RECT client{};
            GetClientRect(list, &client);
            if (!failure && (!SendMessageW(list, LVM_SETCOLUMNWIDTH, 1, LVSCW_AUTOSIZE_USEHEADER) ||
                SendMessageW(list, LVM_GETCOLUMNWIDTH, 1, 0) != client.right - 90)) failure = __LINE__;

            if (!failure && (!SendMessageW(list, LVM_DELETECOLUMN, 0, 0) ||
                SendMessageW(header, HDM_GETITEMCOUNT, 0, 0) != 1 ||
                reinterpret_cast<HWND>(SendMessageW(list, LVM_GETHEADER, 0, 0)) != header)) failure = __LINE__;
        }
        DestroyWindow(list);
        if (!failure && IsWindow(header)) failure = __LINE__;
        return failure;
    }
    int AnsiControlContracts(HWND owner)
    {
        const auto child = [&](LPCWSTR name, DWORD style)
        {
            return CreateWindowExW(0, name, L"", WS_CHILD | style, 0, 0, 100, 56,
                owner, nullptr, instance, nullptr);
        };
        const auto list = child(WC_LISTVIEWW, LVS_REPORT);
        const auto header = child(WC_HEADERW, HDS_HORZ);
        const auto combo = child(WC_COMBOBOXEXW, CBS_DROPDOWNLIST);
        int failure = list && header && combo ? 0 : __LINE__;
        if (!failure)
        {
            const wchar_t caption[] = L"caf\u00e9 au lait";
            char input[32]{};
            if (!WideCharToMultiByte(CP_ACP, 0, caption, -1, input, ARRAYSIZE(input), nullptr, nullptr)) failure = __LINE__;
            LVCOLUMNA column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.pszText = input;
            column.cx = 90;
            LVITEMA item{};
            item.mask = LVIF_TEXT | LVIF_PARAM;
            item.pszText = input;
            item.lParam = 123;
            if (!failure && (SendMessageA(list, LVM_INSERTCOLUMNA, 0, reinterpret_cast<LPARAM>(&column)) != 0 ||
                SendMessageA(list, LVM_INSERTITEMA, 0, reinterpret_cast<LPARAM>(&item)) != 0)) failure = __LINE__;

            char shortened[3]{};
            item.pszText = shortened;
            item.cchTextMax = ARRAYSIZE(shortened);
            if (!failure && (SendMessageA(list, LVM_GETITEMTEXTA, 0, reinterpret_cast<LPARAM>(&item)) != 2 ||
                std::strcmp(shortened, "ca") != 0)) failure = __LINE__;

            wchar_t readback[32]{};
            LVITEMW unicode{};
            unicode.mask = LVIF_TEXT | LVIF_PARAM;
            unicode.pszText = readback;
            unicode.cchTextMax = ARRAYSIZE(readback);
            if (!failure && (!SendMessageW(list, LVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&unicode)) ||
                unicode.lParam != 123 || std::wcscmp(readback, caption) != 0)) failure = __LINE__;
            char updated[] = "updated";
            item.mask = 0; // LVM_SETITEMTEXTA uses pszText without LVIF_TEXT.
            item.pszText = updated;
            if (!failure && (!SendMessageA(list, LVM_SETITEMTEXTA, 0, reinterpret_cast<LPARAM>(&item)) ||
                !SendMessageW(list, LVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&unicode)) ||
                std::wcscmp(readback, L"updated") != 0)) failure = __LINE__;
            item.mask = LVIF_PARAM;
            item.lParam = 456;
            if (!failure && (!SendMessageA(list, LVM_SETITEMA, 0, reinterpret_cast<LPARAM>(&item)) ||
                !SendMessageW(list, LVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&unicode)) ||
                unicode.lParam != 456 || std::wcscmp(readback, L"updated") != 0)) failure = __LINE__;

            HDITEMA heading{};
            heading.mask = HDI_TEXT | HDI_WIDTH;
            heading.pszText = input;
            heading.cxy = 74;
            COMBOBOXEXITEMA choice{};
            choice.mask = CBEIF_TEXT;
            choice.pszText = input;
            if (!failure && (SendMessageA(header, HDM_INSERTITEMA, 0, reinterpret_cast<LPARAM>(&heading)) != 0 ||
                SendMessageA(combo, CBEM_INSERTITEMA, 0, reinterpret_cast<LPARAM>(&choice)) != 0)) failure = __LINE__;
            char output[32]{};
            heading.pszText = output;
            heading.cchTextMax = ARRAYSIZE(output);
            heading.cxy = 0;
            if (!failure && (!SendMessageA(header, HDM_GETITEMA, 0, reinterpret_cast<LPARAM>(&heading)) ||
                heading.cxy != 74 || std::strcmp(output, input) != 0)) failure = __LINE__;
            output[0] = '\0';
            choice.pszText = output;
            choice.cchTextMax = ARRAYSIZE(output);
            if (!failure && (!SendMessageA(combo, CBEM_GETITEMA, 0, reinterpret_cast<LPARAM>(&choice)) ||
                std::strcmp(output, input) != 0)) failure = __LINE__;
        }
        if (combo) DestroyWindow(combo);
        if (header) DestroyWindow(header);
        if (list) DestroyWindow(list);
        return failure;
    }
    struct ListViewNotificationState
    {
        LRESULT format = NFR_ANSI;
        unsigned queries = 0;
        unsigned textRequests = 0;
        bool cacheText = false;
        bool ansiDisplay = false, ansiBegin = false, ansiCancel = false;
        bool unicodeDisplay = false, unicodeBegin = false, unicodeCancel = false;
    };

    LRESULT CALLBACK ListViewNotificationParent(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* state = reinterpret_cast<ListViewNotificationState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (state && message == WM_NOTIFYFORMAT && lParam == NF_QUERY)
        {
            ++state->queries;
            return state->format;
        }
        if (state && message == WM_NOTIFY && lParam)
        {
            const auto* header = reinterpret_cast<const NMHDR*>(lParam);
            switch (header->code)
            {
            case LVN_GETDISPINFOA:
            {
                static char label[] = "Callback label";
                auto* info = reinterpret_cast<NMLVDISPINFOA*>(lParam);
                if (info->item.mask & LVIF_TEXT)
                {
                    if (info->item.pszText && info->item.cchTextMax >= static_cast<int>(sizeof(label)))
                        std::memcpy(info->item.pszText, label, sizeof(label));
                    else info->item.pszText = label;
                    if (state->cacheText) info->item.mask |= LVIF_DI_SETITEM;
                    ++state->textRequests;
                    state->ansiDisplay = true;
                }
                return 0;
            }
            case LVN_GETDISPINFOW:
            {
                static wchar_t label[] = L"Callback label";
                auto* info = reinterpret_cast<NMLVDISPINFOW*>(lParam);
                if (info->item.mask & LVIF_TEXT) { info->item.pszText = label; state->unicodeDisplay = true; }
                return 0;
            }
            case LVN_BEGINLABELEDITA: state->ansiBegin = true; return FALSE;
            case LVN_BEGINLABELEDITW: state->unicodeBegin = true; return FALSE;
            case LVN_ENDLABELEDITA:
                state->ansiCancel = !reinterpret_cast<const NMLVDISPINFOA*>(lParam)->item.pszText;
                return TRUE;
            case LVN_ENDLABELEDITW:
                state->unicodeCancel = !reinterpret_cast<const NMLVDISPINFOW*>(lParam)->item.pszText;
                return TRUE;
            }
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    int ListViewNotificationContracts(HWND owner)
    {
        WNDCLASSW host{};
        host.hInstance = instance;
        host.lpszClassName = L"ValidationListViewNotificationHost";
        host.lpfnWndProc = ListViewNotificationParent;
        if (!RegisterClassW(&host) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return __LINE__;
        ListViewNotificationState state;
        const auto parent = CreateWindowExW(0, host.lpszClassName, L"", WS_CHILD | WS_VISIBLE,
            0, 0, 180, 100, owner, nullptr, instance, &state);
        if (!parent) return __LINE__;
        const auto list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_EDITLABELS,
            0, 0, 178, 98, parent, nullptr, instance, nullptr);
        int failure = list && state.queries && !SendMessageW(list, LVM_GETUNICODEFORMAT, 0, 0) ? 0 : __LINE__;
        if (!failure)
        {
            LVCOLUMNW column{};
            column.mask = LVCF_WIDTH;
            column.cx = 145;
            LVITEMA item{};
            item.mask = LVIF_TEXT;
            item.pszText = LPSTR_TEXTCALLBACKA;
            SendMessageW(list, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&column));
            SendMessageA(list, LVM_INSERTITEMA, 0, reinterpret_cast<LPARAM>(&item));
            const auto initialRequests = state.textRequests;
            item.mask = LVIF_TEXT | LVIF_NORECOMPUTE;
            item.pszText = nullptr;
            if (!SendMessageA(list, LVM_GETITEMA, 0, reinterpret_cast<LPARAM>(&item)) ||
                item.pszText != LPSTR_TEXTCALLBACKA || state.textRequests != initialRequests) failure = __LINE__;

            char literalEmpty[] = "";
            item.mask = LVIF_TEXT;
            item.iItem = 1;
            item.pszText = literalEmpty;
            SendMessageA(list, LVM_INSERTITEMA, 0, reinterpret_cast<LPARAM>(&item));
            char output[32]{};
            item.iItem = 0;
            item.pszText = output;
            item.cchTextMax = ARRAYSIZE(output);
            const auto beforeEmpty = state.textRequests;
            if (!failure && (SendMessageA(list, LVM_GETITEMTEXTA, 1, reinterpret_cast<LPARAM>(&item)) != 0 ||
                output[0] != '\0' || state.textRequests != beforeEmpty)) failure = __LINE__;
            if (!failure && (SendMessageA(list, LVM_GETITEMTEXTA, 0, reinterpret_cast<LPARAM>(&item)) <= 0 ||
                std::strcmp(output, "Callback label") != 0 || state.textRequests != beforeEmpty + 1)) failure = __LINE__;
            const auto beforeMeasure = state.textRequests;
            if (!failure && (!SendMessageW(list, LVM_SETCOLUMNWIDTH, 0, LVSCW_AUTOSIZE) ||
                state.textRequests <= beforeMeasure)) failure = __LINE__;

            SetFocus(list);
            SendMessageA(list, LVM_EDITLABELA, 0, 0);
            SendMessageW(list, LVM_CANCELEDITLABEL, 0, 0);
            if (!failure && (!state.ansiDisplay || !state.ansiBegin || !state.ansiCancel)) failure = __LINE__;

            state.cacheText = true;
            const auto beforeCache = state.textRequests;
            if (!failure && (SendMessageA(list, LVM_GETITEMTEXTA, 0, reinterpret_cast<LPARAM>(&item)) <= 0 ||
                SendMessageA(list, LVM_GETITEMTEXTA, 0, reinterpret_cast<LPARAM>(&item)) <= 0 ||
                state.textRequests != beforeCache + 1)) failure = __LINE__;
            state.cacheText = false;
            item.pszText = LPSTR_TEXTCALLBACKA;
            SendMessageA(list, LVM_SETITEMTEXTA, 0, reinterpret_cast<LPARAM>(&item));

            state.format = NFR_UNICODE;
            if (!failure && (SendMessageW(list, WM_NOTIFYFORMAT, reinterpret_cast<WPARAM>(parent), NF_REQUERY) != NFR_UNICODE ||
                !SendMessageW(list, LVM_GETUNICODEFORMAT, 0, 0))) failure = __LINE__;
            SendMessageW(list, LVM_EDITLABELW, 0, 0);
            SendMessageW(list, LVM_CANCELEDITLABEL, 0, 0);
            if (!failure && (!state.unicodeDisplay || !state.unicodeBegin || !state.unicodeCancel)) failure = __LINE__;
        }
        DestroyWindow(parent);
        return failure;
    }

    int AnsiWindowContracts(HWND)
    {
        const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED,
            0, 0, 100, 50, nullptr, nullptr, instance, nullptr);
        if (!window) return GetLastError();
        const char title[] = "Bridge ANSI contract";
        char text[64]{};
        const bool windowText = SetWindowTextA(window, title) &&
            GetWindowTextLengthA(window) == sizeof(title) - 1 &&
            SendMessageA(window, WM_GETTEXT, ARRAYSIZE(text), reinterpret_cast<LPARAM>(text)) ==
                sizeof(title) - 1 && std::strcmp(text, title) == 0;
        const bool search = FindWindowA("static", "BRIDGE ANSI CONTRACT") == window &&
            FindWindowW(L"STATIC", L"Bridge ANSI contract") == window;
        const HANDLE value = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(45));
        const bool property = SetPropA(window, "BridgeAnsi", value) &&
            GetPropW(window, L"BridgeAnsi") == value && GetPropA(window, "BridgeAnsi") == value &&
            RemovePropA(window, "BridgeAnsi") == value && !GetPropW(window, L"BridgeAnsi");
        const UINT message = RegisterWindowMessageA("Bridge.ANSI.Contract");
        const bool registration = message && message == RegisterWindowMessageW(L"Bridge.ANSI.Contract");
        DestroyWindow(window);

        const HMENU menu = CreatePopupMenu();
        if (!menu) return GetLastError();
        MENUITEMINFOW info{};
        info.cbSize = sizeof(info);
        info.fMask = MIIM_DATA;
        const ULONG_PTR ownerData = 0x12345678u;
        const bool menuText = InsertMenuA(menu, 0, MF_BYPOSITION | MF_STRING, 1, "Before") &&
            ModifyMenuA(menu, 0, MF_BYPOSITION | MF_STRING, 2, "After") &&
            GetMenuStringA(menu, 0, text, ARRAYSIZE(text), MF_BYPOSITION) == 5 &&
            std::strcmp(text, "After") == 0;
        const bool opaque = AppendMenuW(menu, MF_OWNERDRAW, 3, reinterpret_cast<LPCWSTR>(ownerData)) &&
            GetMenuItemInfoW(menu, 3, FALSE, &info) && info.dwItemData == ownerData;
        DestroyMenu(menu);
        return windowText && search && property && registration && menuText && opaque ? 0 : __LINE__;
    }

    struct AnsiClassMessages
    {
        bool nonClientCreated = false;
        bool created = false;
        bool receivedText = false;
        WPARAM character = 0;
    };

    LRESULT CALLBACK AnsiContractProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* recorded = reinterpret_cast<AnsiClassMessages*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE || message == WM_CREATE)
        {
            const auto* create = reinterpret_cast<const CREATESTRUCTA*>(lParam);
            auto* state = static_cast<AnsiClassMessages*>(create->lpCreateParams);
            const bool valid = create->lpszName && std::strcmp(create->lpszName, "ANSI creation") == 0;
            if (message == WM_NCCREATE)
            {
                state->nonClientCreated = valid;
                SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
            }
            else
                state->created = valid;
        }
        else if (recorded && message == WM_SETTEXT)
        {
            recorded->receivedText = lParam && std::strcmp(reinterpret_cast<LPCSTR>(lParam), "updated") == 0;
        }
        else if (recorded && message == WM_CHAR)
        {
            recorded->character = wParam;
        }
        return DefWindowProcA(window, message, wParam, lParam);
    }

    struct DeferredLayoutProbe
    {
        WNDPROC previous = nullptr;
        unsigned positionChanges = 0;
    };

    LRESULT CALLBACK DeferredLayoutProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* probe = reinterpret_cast<DeferredLayoutProbe*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!probe || !probe->previous) return DefWindowProcW(window, message, wParam, lParam);
        if (message == WM_WINDOWPOSCHANGING) ++probe->positionChanges;
        return CallWindowProcW(probe->previous, window, message, wParam, lParam);
    }

    int DeferredLayoutContracts(HWND owner)
    {
        const HWND child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 2, 3, 25, 30,
            owner, nullptr, instance, nullptr);
        if (!child) return __LINE__;
        DeferredLayoutProbe probe{};
        SetWindowLongPtrW(child, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&probe));
        probe.previous = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(child, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&DeferredLayoutProcedure)));

        RECT initial{}, queued{}, result{};
        bool passed = probe.previous && GetWindowRect(child, &initial);
        constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
        HDWP batch = passed ? BeginDeferWindowPos(1) : nullptr;
        if (batch) batch = DeferWindowPos(batch, child, nullptr, 12, 18, 0, 0, flags | SWP_NOSIZE);
        if (batch) batch = DeferWindowPos(batch, child, nullptr, 90, 90, 40, 50, flags | SWP_NOMOVE);
        if (batch)
        {
            passed = GetWindowRect(child, &queued) && EqualRect(&queued, &initial) && !probe.positionChanges;
            const bool committed = EndDeferWindowPos(batch) != FALSE;
            passed = passed && committed && probe.positionChanges == 1 &&
                GetWindowRect(child, &result) && !EndDeferWindowPos(batch);
            MapWindowPoints(nullptr, owner, reinterpret_cast<POINT*>(&result), 2);
            passed = passed && result.left == 12 && result.top == 18 &&
                result.right == 52 && result.bottom == 68;
        }
        else passed = false;

        if (probe.previous)
            SetWindowLongPtrW(child, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(probe.previous));
        DestroyWindow(child);
        RECT total{}, cut{}, normalized{};
        const bool rectsPassed = SetRect(&total, 0, 0, 20, 20) && SetRect(&cut, 0, 0, 3, 20) &&
            SubtractRect(&total, &total, &cut) && total.left == 3 &&
            UnionRect(&total, &total, &cut) && total.left == 0 && total.right == 20 &&
            CopyRect(&normalized, &total) && EqualRect(&normalized, &total) &&
            !SubtractRect(&total, &total, &normalized) && IsRectEmpty(&total);
        return passed && rectsPassed ? 0 : __LINE__;
    }

    int GuiThreadInfoContracts(HWND owner)
    {
        const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
            0, 0, 48, 24, owner, nullptr, instance, nullptr);
        if (!window) return __LINE__;
        const HWND previousFocus = SetFocus(window);
        SetCapture(window);
        constexpr DWORD contextHelpId = 1409;
        POINT position{};
        GUITHREADINFO info{};
        info.cbSize = sizeof(info);
        const DWORD thread = GetCurrentThreadId();
        bool passed = SetWindowContextHelpId(window, contextHelpId) &&
            GetWindowContextHelpId(window) == contextHelpId &&
            CreateCaret(window, nullptr, 2, 9) && SetCaretPos(4, 5) && ShowCaret(window) &&
            GetCaretPos(&position) && position.x == 4 && position.y == 5 &&
            GetGUIThreadInfo(thread, &info) && info.hwndFocus == window &&
            info.hwndCapture == window && info.hwndCaret == window &&
            info.rcCaret.left == 4 && info.rcCaret.top == 5 &&
            info.rcCaret.right == 6 && info.rcCaret.bottom == 14;
        const bool hidden = HideCaret(window) && GetGUIThreadInfo(thread, &info) &&
            (info.flags & GUI_CARETBLINKING) == 0;
        const bool destroyed = DestroyCaret() && GetGUIThreadInfo(thread, &info) && !info.hwndCaret;
        passed = passed && hidden && destroyed;
        ReleaseCapture();
        SetFocus(previousFocus);
        DestroyWindow(window);
        return passed ? 0 : __LINE__;
    }

    struct SubclassEncodingState
    {
        WNDPROC previous = nullptr;
        bool receivedText = false;
    };

    constexpr wchar_t SubclassEncodingProperty[] = L"BridgeValidationSubclassEncoding";

    LRESULT CALLBACK AnsiSubclass(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* state = static_cast<SubclassEncodingState*>(GetPropW(window, SubclassEncodingProperty));
        if (!state || !state->previous) return DefWindowProcA(window, message, wParam, lParam);
        if (message == WM_SETTEXT && lParam)
            state->receivedText = std::strcmp(reinterpret_cast<LPCSTR>(lParam), "updated") == 0;
        return CallWindowProcA(state->previous, window, message, wParam, lParam);
    }

    LRESULT CALLBACK UnicodeSubclass(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* state = static_cast<SubclassEncodingState*>(GetPropW(window, SubclassEncodingProperty));
        if (!state || !state->previous) return DefWindowProcW(window, message, wParam, lParam);
        if (message == WM_SETTEXT && lParam)
            state->receivedText = std::wmemcmp(reinterpret_cast<LPCWSTR>(lParam), L"updated", 2) == 0;
        return CallWindowProcW(state->previous, window, message, wParam, lParam);
    }

    int SubclassEncodingContracts(HWND owner)
    {
        const HWND edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD, 0, 0, 100, 25,
            owner, nullptr, instance, nullptr);
        if (!edit) return __LINE__;
        SubclassEncodingState ansi{};
        const auto originalW = GetWindowLongPtrW(edit, GWLP_WNDPROC);
        bool passed = SetPropW(edit, SubclassEncodingProperty, &ansi) != FALSE;
        if (passed)
        {
            const auto originalA = GetWindowLongPtrA(edit, GWLP_WNDPROC);
            ansi.previous = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrA(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&AnsiSubclass)));
            wchar_t text[16]{};
            passed = originalW && originalA && ansi.previous && !IsWindowUnicode(edit) &&
                SendMessageW(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"updated")) &&
                ansi.receivedText && SendMessageW(edit, WM_GETTEXT, ARRAYSIZE(text),
                    reinterpret_cast<LPARAM>(text)) == 7 && std::wcscmp(text, L"updated") == 0;
            if (ansi.previous)
            {
                const bool restored = SetWindowLongPtrA(edit, GWLP_WNDPROC,
                    reinterpret_cast<LONG_PTR>(ansi.previous)) != 0;
                passed = passed && restored && IsWindowUnicode(edit) &&
                    GetWindowLongPtrW(edit, GWLP_WNDPROC) == originalW;
            }
        }
        DestroyWindow(edit);
        if (!passed) return __LINE__;

        const char className[] = "BridgeValidationSubclassAnsi";
        WNDCLASSA registered{};
        registered.hInstance = instance;
        registered.lpszClassName = className;
        registered.lpfnWndProc = AnsiContractProcedure;
        if (!RegisterClassA(&registered)) return __LINE__;
        AnsiClassMessages original{};
        const HWND window = CreateWindowExA(0, className, "ANSI creation", WS_OVERLAPPED,
            0, 0, 100, 25, nullptr, nullptr, instance, &original);
        SubclassEncodingState unicode{};
        passed = window && SetPropW(window, SubclassEncodingProperty, &unicode);
        if (passed)
        {
            unicode.previous = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&UnicodeSubclass)));
            char text[16]{};
            passed = unicode.previous && IsWindowUnicode(window) &&
                SendMessageA(window, WM_SETTEXT, 0, reinterpret_cast<LPARAM>("updated")) &&
                unicode.receivedText && original.receivedText &&
                SendMessageA(window, WM_GETTEXT, ARRAYSIZE(text), reinterpret_cast<LPARAM>(text)) == 7 &&
                std::strcmp(text, "updated") == 0;
            if (unicode.previous)
            {
                const bool restored = SetWindowLongPtrW(window, GWLP_WNDPROC,
                    reinterpret_cast<LONG_PTR>(unicode.previous)) != 0;
                passed = passed && restored && !IsWindowUnicode(window);
            }
        }
        if (window) DestroyWindow(window);
        UnregisterClassA(className, instance);
        return passed ? 0 : __LINE__;
    }

    constexpr UINT PostedQueueMarker = WM_APP + 40;

    DWORD WINAPI SendQueueProbe(void* parameter)
    {
        const auto window = static_cast<HWND>(parameter);
        return PostMessageW(window, PostedQueueMarker, 0, 0) &&
            SendNotifyMessageW(window, WM_CHAR, 's', 0) ? 0 : 1;
    }

    bool QueueSentMessageProbe(HWND window)
    {
        const HANDLE worker = CreateThread(nullptr, 0, SendQueueProbe, window, 0, nullptr);
        if (!worker) return false;
        DWORD exitCode = 1;
        const bool sent = WaitForSingleObject(worker, 2000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &exitCode) && exitCode == 0;
        CloseHandle(worker);
        return sent;
    }

    bool CheckSentMessagePriority(HWND window, AnsiClassMessages& state)
    {
        state.character = 0;
        MSG received{};
        if (!QueueSentMessageProbe(window) ||
            GetMessageW(&received, window, PostedQueueMarker, PostedQueueMarker) <= 0 ||
            received.message != PostedQueueMarker || state.character != 's')
            return false;

        state.character = 0;
        if (!QueueSentMessageProbe(window) ||
            MsgWaitForMultipleObjectsEx(0, nullptr, 0, QS_POSTMESSAGE, 0) != WAIT_OBJECT_0 ||
            state.character != 0 ||
            PeekMessageW(&received, nullptr, PostedQueueMarker, PostedQueueMarker,
                PM_REMOVE | PM_QS_PAINT) || state.character != 0 ||
            PeekMessageW(&received, nullptr, PostedQueueMarker, PostedQueueMarker,
                PM_REMOVE | PM_QS_SENDMESSAGE) || state.character != 's' ||
            !PeekMessageW(&received, window, PostedQueueMarker, PostedQueueMarker,
                PM_REMOVE | PM_QS_POSTMESSAGE) || received.message != PostedQueueMarker)
            return false;

        state.character = 0;
        return QueueSentMessageProbe(window) &&
            !PeekMessageW(&received, window, PostedQueueMarker, PostedQueueMarker,
                PM_REMOVE | PM_QS_PAINT) && state.character == 's' &&
            PeekMessageW(&received, window, PostedQueueMarker, PostedQueueMarker,
                PM_REMOVE | PM_QS_POSTMESSAGE) && received.message == PostedQueueMarker;
    }

    int AnsiWindowCreation(HWND)
    {
        const char className[] = "BridgeValidationAnsiClass";
        WNDCLASSA registered{};
        registered.hInstance = instance;
        registered.lpszClassName = className;
        registered.lpfnWndProc = AnsiContractProcedure;
        if (!RegisterClassA(&registered)) return GetLastError();

        AnsiClassMessages state{};
        const HWND window = CreateWindowExA(0, className, "ANSI creation", WS_OVERLAPPED,
            0, 0, 100, 50, nullptr, nullptr, instance, &state);
        bool passed = false;
        if (window)
        {
            wchar_t wide[32]{};
            const bool textChanged = SendMessageW(window, WM_SETTEXT, 0,
                reinterpret_cast<LPARAM>(L"updated")) && state.receivedText &&
                SendMessageW(window, WM_GETTEXT, ARRAYSIZE(wide), reinterpret_cast<LPARAM>(wide)) == 7 &&
                std::wcscmp(wide, L"updated") == 0;
            MSG message{};
            const bool queued = PostMessageA(window, WM_CHAR, 'x', 0) &&
                PeekMessageA(&message, window, WM_CHAR, WM_CHAR, PM_REMOVE) != FALSE;
            if (queued) DispatchMessageA(&message);
            const char ansi = static_cast<char>(0x80);
            wchar_t expected = 0;
            const bool converted = MultiByteToWideChar(CP_ACP, 0, &ansi, 1, &expected, 1) == 1 &&
                PostThreadMessageA(GetCurrentThreadId(), WM_CHAR, 0x80, 0) &&
                PeekMessageW(&message, reinterpret_cast<HWND>(-1), WM_CHAR, WM_CHAR, PM_REMOVE) &&
                message.hwnd == nullptr && message.wParam == static_cast<WPARAM>(expected);
            const bool rejected = !PostMessageA(window, WM_SETTEXT, 0,
                reinterpret_cast<LPARAM>("must not be queued")) && GetLastError() == ERROR_MESSAGE_SYNC_ONLY;
            passed = state.nonClientCreated && state.created && !IsWindowUnicode(window) &&
                textChanged && queued && state.character == 'x' && converted && rejected &&
                CheckSentMessagePriority(window, state);
            DestroyWindow(window);
        }
        const BOOL unregistered = UnregisterClassA(className, instance);
        return passed && unregistered ? 0 : __LINE__;
    }
    int WindowMessageFilters(HWND owner)
    {
        constexpr UINT Marker = WM_APP + 41;
        const HWND parent = CreateWindowExW(0, L"Static", L"", WS_CHILD,
            0, 0, 32, 32, owner, nullptr, instance, nullptr);
        const HWND otherParent = CreateWindowExW(0, L"Static", L"", WS_CHILD,
            0, 0, 32, 32, owner, nullptr, instance, nullptr);
        const HWND child = parent ? CreateWindowExW(0, L"Static", L"", WS_CHILD,
            0, 0, 16, 16, parent, nullptr, instance, nullptr) : nullptr;
        const HWND grandchild = child ? CreateWindowExW(0, L"Static", L"", WS_CHILD,
            0, 0, 8, 8, child, nullptr, instance, nullptr) : nullptr;
        bool passed = false;
        if (grandchild && otherParent)
        {
            MSG message{};
            const bool posted = PostMessageW(otherParent, Marker, 1, 0) &&
                PostMessageW(grandchild, Marker, 2, 0);
            passed = posted &&
                PeekMessageW(&message, parent, Marker, Marker, PM_NOREMOVE) &&
                message.hwnd == grandchild &&
                GetMessageW(&message, parent, Marker, Marker) > 0 &&
                message.hwnd == grandchild && message.wParam == 2 &&
                PostMessageW(grandchild, Marker, 3, 0) &&
                SetParent(child, otherParent) == parent &&
                !PeekMessageW(&message, parent, Marker, Marker, PM_REMOVE) &&
                PeekMessageW(&message, otherParent, Marker, Marker, PM_REMOVE) &&
                message.hwnd == otherParent && message.wParam == 1 &&
                PeekMessageW(&message, otherParent, Marker, Marker, PM_REMOVE) &&
                message.hwnd == grandchild && message.wParam == 3;
        }
        if (parent) DestroyWindow(parent);
        if (otherParent) DestroyWindow(otherParent);
        if (passed)
        {
            MSG message{};
            passed = !PeekMessageW(&message, parent, Marker, Marker, PM_REMOVE) &&
                GetLastError() == ERROR_INVALID_WINDOW_HANDLE;
        }
        return passed ? 0 : __LINE__;
    }

    DWORD WINAPI QueueOrderProbe(void*)
    {
        constexpr UINT Marker = WM_APP + 42;
        MSG message{};
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
        const UINT_PTR timer = SetTimer(nullptr, 0, 10, nullptr);
        if (!timer) return __LINE__;
        const DWORD thread = GetCurrentThreadId();
        Sleep(50);
        const bool postedFirst = PostThreadMessageW(thread, Marker, 0, 0) &&
            PeekMessageW(&message, nullptr, WM_TIMER, Marker, PM_REMOVE) &&
            message.message == Marker;

        const DWORD started = GetTickCount();
        bool timerReady = false;
        do
        {
            timerReady = PeekMessageW(&message, nullptr, WM_TIMER, WM_TIMER, PM_NOREMOVE) &&
                message.wParam == timer;
            if (!timerReady) Sleep(1);
        } while (!timerReady && GetTickCount() - started < 2000);

        const bool retainedTimer = timerReady && PostThreadMessageW(thread, Marker, 0, 0) &&
            PeekMessageW(&message, nullptr, WM_TIMER, Marker, PM_REMOVE) &&
            message.message == WM_TIMER && message.wParam == timer &&
            PeekMessageW(&message, nullptr, Marker, Marker, PM_REMOVE) &&
            message.message == Marker;
        KillTimer(nullptr, timer);
        if (!postedFirst || !retainedTimer) return __LINE__;

        constexpr LPARAM Tag = static_cast<LPARAM>(0x123456789abULL);
        if (SetMessageExtraInfo(Tag) != 0 || GetMessageExtraInfo() != Tag ||
            !PostThreadMessageW(thread, Marker, 0, 0) ||
            !PeekMessageW(&message, nullptr, Marker, Marker, PM_NOREMOVE) ||
            GetMessageExtraInfo() != 0 ||
            static_cast<DWORD>(GetMessageTime()) != message.time ||
            GetMessagePos() != static_cast<DWORD>(MAKELONG(message.pt.x, message.pt.y)))
            return __LINE__;
        const LONG lastTime = GetMessageTime();
        const DWORD lastPosition = GetMessagePos();
        Sleep(25);
        if (GetMessageTime() != lastTime || GetMessagePos() != lastPosition ||
            !PeekMessageW(&message, nullptr, Marker, Marker, PM_REMOVE))
            return __LINE__;

        PostQuitMessage(1);
        if (!PostThreadMessageW(thread, Marker, 0, 0)) return __LINE__;
        PostQuitMessage(9);
        if (!PeekMessageW(&message, nullptr, Marker, Marker, PM_REMOVE) ||
            message.message != Marker)
            return __LINE__;
        const LONG beforeQuit = GetMessageTime();
        SetMessageExtraInfo(Tag);
        if (!PeekMessageW(&message, nullptr, Marker, Marker, PM_REMOVE) ||
            message.message != WM_QUIT || message.wParam != 9 ||
            GetMessageTime() != beforeQuit || GetMessageExtraInfo() != Tag)
            return __LINE__;

        if (!PostThreadMessageW(thread, WM_QUIT, 7, 0) ||
            PeekMessageW(&message, nullptr, Marker, Marker, PM_REMOVE) ||
            !PeekMessageW(&message, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE) ||
            message.message != WM_QUIT || message.wParam != 7)
            return __LINE__;
        return 0;
    }

    constexpr UINT QueueWaitMarker = WM_APP + 43;

    DWORD WINAPI WakeQueueWaiter(void* parameter)
    {
        Sleep(40);
        return PostMessageW(static_cast<HWND>(parameter), QueueWaitMarker, 0, 0) ? 0 : 1;
    }

    int QueueWaits(HWND owner)
    {
        MSG message{};
        PeekMessageW(&message, nullptr, QueueWaitMarker, QueueWaitMarker, PM_NOREMOVE);
        const HANDLE event = CreateEventW(nullptr, FALSE, TRUE, nullptr);
        if (!event) return GetLastError();

        bool passed =
            MsgWaitForMultipleObjectsEx(1, &event, 0, QS_POSTMESSAGE, MWMO_WAITALL) == WAIT_TIMEOUT &&
            PostThreadMessageW(GetCurrentThreadId(), QueueWaitMarker, 0, 0) &&
            MsgWaitForMultipleObjectsEx(1, &event, 0, QS_POSTMESSAGE, 0) == WAIT_OBJECT_0 + 1 &&
            PeekMessageW(&message, nullptr, QueueWaitMarker, QueueWaitMarker, PM_NOREMOVE) &&
            MsgWaitForMultipleObjectsEx(0, nullptr, 0, QS_POSTMESSAGE, 0) == WAIT_TIMEOUT &&
            MsgWaitForMultipleObjectsEx(1, &event, 0, QS_POSTMESSAGE,
                MWMO_WAITALL | MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 &&
            WaitForSingleObject(event, 0) == WAIT_TIMEOUT;
        PeekMessageW(&message, nullptr, QueueWaitMarker, QueueWaitMarker, PM_REMOVE);
        if (passed)
        {
            const HANDLE worker = CreateThread(nullptr, 0, WakeQueueWaiter, owner, 0, nullptr);
            passed = worker &&
                MsgWaitForMultipleObjectsEx(1, &event, 2000, QS_POSTMESSAGE, 0) == WAIT_OBJECT_0 + 1 &&
                PeekMessageW(&message, owner, QueueWaitMarker, QueueWaitMarker, PM_REMOVE);
            if (worker) CloseHandle(worker);
        }
        CloseHandle(event);
        return passed ? 0 : __LINE__;
    }

    int QueueOrder(HWND)
    {
        const HANDLE worker = CreateThread(nullptr, 0, QueueOrderProbe, nullptr, 0, nullptr);
        if (!worker) return GetLastError();
        DWORD result = __LINE__;
        if (WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0)
            GetExitCodeThread(worker, &result);
        CloseHandle(worker);
        return static_cast<int>(result);
    }

    int Picker(HWND owner)
    {
        wchar_t path[MAX_PATH]{};
        OPENFILENAMEW picker{};
        picker.lStructSize = sizeof(picker); picker.hwndOwner = owner;
        picker.lpstrFilter = L"All files\0*.*\0\0"; picker.lpstrFile = path; picker.nMaxFile = ARRAYSIZE(path);
        picker.lpstrInitialDir = L"C:\\Windows\\test_apps"; picker.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&picker)) return Validation::Manual;
        const DWORD error = CommDlgExtendedError();
        return error ? static_cast<int>(error) : Validation::Manual;
    }
}

int WINAPI wWinMain(HINSTANCE module, HINSTANCE, PWSTR, int)
{
    instance = module;
    Validation::Log log(L"Win32Gallery");
    events = &log;
    constexpr DWORD groups[] = {ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES | ICC_TAB_CLASSES,
        ICC_BAR_CLASSES | ICC_COOL_CLASSES | ICC_PROGRESS_CLASS | ICC_UPDOWN_CLASS,
        ICC_DATE_CLASSES | ICC_INTERNET_CLASSES | ICC_HOTKEY_CLASS | ICC_USEREX_CLASSES, ICC_LINK_CLASS};
    for (DWORD group : groups)
    {
        INITCOMMONCONTROLSEX controls{sizeof(controls), group};
        log.Write(InitCommonControlsEx(&controls) ? L"PASS" : L"FAIL", L"InitCommonControlsEx mask", group);
    }
    const Validation::Button choices[] = {{L"Lists, tree, tabs and context menu", Controls}, {L"GDI drawing and resize", Gdi},
        {L"ANSI window and menu contracts", AnsiWindowContracts},
        {L"ANSI control messages", AnsiControlContracts},
        {L"ListView and its Header", ListViewHeaderContracts},
        {L"ListView notification format", ListViewNotificationContracts},
        {L"ANSI window creation and messages", AnsiWindowCreation},
        {L"ANSI and Unicode window subclassing", SubclassEncodingContracts},
        {L"GUI thread state and caret", GuiThreadInfoContracts},
        {L"Deferred window layout and rectangles", DeferredLayoutContracts},
        {L"Message filters and child windows", WindowMessageFilters},
        {L"Posted messages, timers and quit order", QueueOrder},
        {L"Wait for queue input and guest handles", QueueWaits},
        {L"Registered keyboard shortcuts", HotKeys},
        {L"Modal dialog from PE resources", DialogResource}, {L"Property sheet assertions", Sheets},
        {L"Open-file picker", Picker}, {L"Paint assertions", PaintAssertions},
        {L"Inputs and buttons", Inputs}, {L"Sliders, dates and specialized input", Ranges},
        {L"Toolbar, header and status bar", Commands}, {L"Virtual ListView (10,000 rows)", VirtualList}};
    Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"Win32 control and GDI gallery");
    return 0;
}
