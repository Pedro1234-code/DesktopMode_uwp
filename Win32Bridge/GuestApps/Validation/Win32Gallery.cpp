#include "Panel.h"
#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>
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

    struct WindowTextNotifications
    {
        unsigned reads = 0;
        unsigned lengths = 0;
        unsigned writes = 0;
    };

    LRESULT CALLBACK WindowTextSubclass(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR data)
    {
        auto& notifications = *reinterpret_cast<WindowTextNotifications*>(data);
        if (message == WM_GETTEXTLENGTH)
        {
            ++notifications.lengths;
            return 7;
        }
        if (message == WM_GETTEXT)
        {
            ++notifications.reads;
            if (!lParam || !wParam) return 0;
            auto* output = reinterpret_cast<LPWSTR>(lParam);
            const size_t count = (std::min)(static_cast<size_t>(wParam - 1), size_t{7});
            std::wmemcpy(output, L"dynamic", count);
            output[count] = L'\0';
            return static_cast<LRESULT>(count);
        }
        if (message == WM_SETTEXT)
        {
            ++notifications.writes;
            return FALSE;
        }
        return DefSubclassProc(window, message, wParam, lParam);
    }

    int WindowTextMessageContracts(HWND parent)
    {
        constexpr int id = 0x7a9;
        WindowTextNotifications notifications;
        const HWND child = CreateWindowExW(0, L"STATIC", L"cached", WS_CHILD, 0, 0, 80, 20,
            parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        struct Control
        {
            HWND handle;
            ~Control() { if (handle) DestroyWindow(handle); }
        } control{child};
        if (!child || !SetWindowSubclass(child, WindowTextSubclass, 1,
            reinterpret_cast<DWORD_PTR>(&notifications))) return __LINE__;

        wchar_t wide[16]{};
        char ansi[16]{};
        if (GetWindowTextLengthW(child) != 7 || GetWindowTextLengthA(child) < 7 ||
            GetWindowTextW(child, wide, 4) != 3 || wcscmp(wide, L"dyn") ||
            GetWindowTextA(child, ansi, ARRAYSIZE(ansi)) != 7 || strcmp(ansi, "dynamic") ||
            GetDlgItemTextW(parent, id, wide, ARRAYSIZE(wide)) != 7 || wcscmp(wide, L"dynamic") ||
            GetDlgItemTextA(parent, id, ansi, ARRAYSIZE(ansi)) != 7 || strcmp(ansi, "dynamic"))
            return __LINE__;
        if (notifications.reads != 5 || notifications.lengths != 2 ||
            !SetWindowTextW(child, L"rejected") || !SetDlgItemTextA(parent, id, "rejected") ||
            notifications.writes != 2) return __LINE__;
        return InternalGetWindowText(child, wide, ARRAYSIZE(wide)) == 6 && !wcscmp(wide, L"cached") &&
            notifications.reads == 5 ? 0 : __LINE__;
    }

    int DialogIntegerContracts(HWND parent)
    {
        constexpr int id = 0x7aa;
        struct Controls
        {
            HWND first = nullptr;
            HWND second = nullptr;
            ~Controls()
            {
                if (second) DestroyWindow(second);
                if (first) DestroyWindow(first);
            }
        } controls;
        const auto create = [parent](LPCWSTR text)
        {
            return CreateWindowExW(0, L"EDIT", text, WS_CHILD, 0, 0, 80, 20,
                parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        };
        controls.first = create(L"7");
        controls.second = create(L"8");
        if (!controls.first || !controls.second || GetDlgItem(parent, id) != controls.first ||
            !SetWindowPos(controls.second, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) ||
            GetDlgItem(parent, id) != controls.second) return __LINE__;

        struct Item
        {
            LPCWSTR text;
            BOOL signedValue;
            UINT expected;
            BOOL translated;
        };
        const Item cases[] = {
            {L"0", FALSE, 0, TRUE},
            {L"  42ms", FALSE, 42, FALSE},
            {L"+42", TRUE, 0, FALSE},
            {L"-42", FALSE, 0, FALSE},
            {L"\u2212\uff14\uff12", TRUE, static_cast<UINT>(-42), TRUE},
            {L"\t42", TRUE, 0, FALSE},
            {L"2147483647", TRUE, 2147483647u, TRUE},
            {L"2147483648", TRUE, 0, FALSE},
            {L"-2147483648", TRUE, 2147483648u, FALSE},
            {L"-2147483648x", TRUE, 0, FALSE},
            {L"4294967295", FALSE, 4294967295u, TRUE},
            {L"4294967296", FALSE, 0, FALSE},
        };
        for (const auto& item : cases)
        {
            if (!SetDlgItemTextW(parent, id, item.text)) return __LINE__;
            BOOL translated = !item.translated;
            SetLastError(ERROR_ACCESS_DENIED);
            if (GetDlgItemInt(parent, id, &translated, item.signedValue) != item.expected ||
                translated != item.translated || GetLastError() != ERROR_SUCCESS) return __LINE__;
        }
        if (!SetDlgItemInt(parent, id, static_cast<UINT>(-25), TRUE) ||
            GetDlgItemInt(parent, id, nullptr, TRUE) != static_cast<UINT>(-25)) return __LINE__;
        wchar_t missing[] = L"sentinel";
        BOOL translated = TRUE;
        return GetDlgItemTextW(parent, id + 1, missing, ARRAYSIZE(missing)) == 0 && !missing[0] &&
            GetLastError() == ERROR_CONTROL_ID_NOT_FOUND &&
            GetDlgItemInt(parent, id + 1, &translated, TRUE) == 0 && !translated &&
            GetLastError() == ERROR_CONTROL_ID_NOT_FOUND ? 0 : __LINE__;
    }

    int DialogNavigationContracts(HWND)
    {
        struct TestWindow
        {
            HWND handle = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
                20, 30, 180, 90, nullptr, nullptr, instance, nullptr);
            ~TestWindow() { if (handle) DestroyWindow(handle); }
        } root;
        if (!root.handle) return __LINE__;
        const auto control = [](HWND parent, DWORD extended = 0, DWORD extra = 0)
        {
            return CreateWindowExW(extended, L"STATIC", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | extra,
                0, 0, 20, 20, parent, nullptr, instance, nullptr);
        };
        const HWND dialog = root.handle;
        const HWND first = control(dialog, WS_EX_CONTROLPARENT);
        const HWND nested = first ? control(first) : nullptr;
        const HWND empty = control(dialog, WS_EX_CONTROLPARENT);
        const HWND next = control(dialog);
        const HWND disabled = control(dialog, WS_EX_CONTROLPARENT, WS_DISABLED);
        const HWND inaccessible = disabled ? control(disabled) : nullptr;
        const HWND last = control(dialog);
        const HWND popup = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
            20, 30, 180, 90, dialog, nullptr, instance, nullptr);
        if (!first || !nested || !empty || !next || !disabled || !inaccessible || !last || !popup)
            return __LINE__;

        for (const auto navigate : {&GetNextDlgTabItem, &GetNextDlgGroupItem})
        {
            if (navigate(dialog, nullptr, FALSE) != nested || navigate(dialog, nullptr, TRUE) ||
                navigate(dialog, nested, FALSE) != next || navigate(dialog, next, TRUE) != nested ||
                navigate(dialog, first, FALSE) != next || navigate(dialog, first, TRUE) != last ||
                navigate(dialog, empty, FALSE) != next || navigate(dialog, inaccessible, FALSE) != last ||
                navigate(dialog, last, FALSE) != nested ||
                navigate(dialog, popup, FALSE) != nested || navigate(dialog, popup, TRUE))
                return __LINE__;
            SetLastError(ERROR_SUCCESS);
            if (navigate(nullptr, nullptr, FALSE) || GetLastError() != ERROR_INVALID_WINDOW_HANDLE)
                return __LINE__;
        }
        EnableWindow(disabled, TRUE);
        return GetNextDlgTabItem(dialog, next, FALSE) == inaccessible &&
            GetNextDlgGroupItem(dialog, next, FALSE) == inaccessible ? 0 : __LINE__;
    }

    constexpr UINT DialogFilterProbe = WM_APP + 75;
    constexpr int CustomFilterCode = MSGF_USER + 19;

    struct DialogFilterState
    {
        unsigned calls = 0;
        int code = -1;
        bool consume = false;
    };

    LRESULT CALLBACK DialogFilterHook(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code < 0 || !lParam) return CallNextHookEx(nullptr, code, wParam, lParam);
        auto* message = reinterpret_cast<MSG*>(lParam);
        if (message->message != DialogFilterProbe) return CallNextHookEx(nullptr, code, wParam, lParam);
        auto& state = *reinterpret_cast<DialogFilterState*>(message->lParam);
        ++state.calls;
        state.code = code;
        message->wParam = 0;
        return state.consume ? TRUE : CallNextHookEx(nullptr, code, wParam, lParam);
    }

    int DialogFilterContracts(HWND dialog)
    {
        struct Hook
        {
            HHOOK handle = SetWindowsHookExW(WH_MSGFILTER, DialogFilterHook, nullptr, GetCurrentThreadId());
            ~Hook() { if (handle) UnhookWindowsHookEx(handle); }
        } hook;
        if (!hook.handle) return __LINE__;
        DialogFilterState state{};
        MSG message{};
        message.message = DialogFilterProbe;
        message.wParam = 99;
        message.lParam = reinterpret_cast<LPARAM>(&state);
        if (CallMsgFilterW(&message, CustomFilterCode) || state.calls != 1 ||
            state.code != CustomFilterCode || message.wParam != 99) return __LINE__;
        state.consume = true;
        if (!CallMsgFilterA(&message, CustomFilterCode) || state.calls != 2 ||
            state.code != CustomFilterCode || message.wParam != 99) return __LINE__;
        // The hook is offered a message even when its destination is outside this dialog.
        return IsDialogMessageW(dialog, &message) && state.calls == 3 &&
            state.code == MSGF_DIALOGBOX && message.wParam == 99 ? 0 : __LINE__;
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

    constexpr UINT SubclassChainMessage = WM_APP + 49;

    LRESULT CALLBACK SubclassChainLower(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR data)
    {
        if (message != SubclassChainMessage)
            return DefSubclassProc(window, message, wParam, lParam);
        ++*reinterpret_cast<unsigned int*>(data);
        return static_cast<LRESULT>(wParam) + lParam;
    }

    LRESULT CALLBACK SubclassChainUpper(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
    {
        if (message != SubclassChainMessage)
            return DefSubclassProc(window, message, wParam, lParam);
        const LRESULT first = DefSubclassProc(window, message, 11, 21);
        const LRESULT second = DefSubclassProc(window, message, 12, 22);
        return first * 100 + second;
    }

    int SubclassChainContracts(HWND owner)
    {
        unsigned int calls = 0;
        const HWND child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 100, 25,
            owner, nullptr, instance, nullptr);
        if (!child) return __LINE__;
        const bool passed = SetWindowSubclass(child, SubclassChainLower, 1,
                reinterpret_cast<DWORD_PTR>(&calls)) &&
            SetWindowSubclass(child, SubclassChainUpper, 2, 0) &&
            SendMessageW(child, SubclassChainMessage, 0, 0) == 3234 && calls == 2;
        DestroyWindow(child);
        return passed ? 0 : __LINE__;
    }

    constexpr UINT PostedQueueMarker = WM_APP + 40;

    struct OwnedPopupNotifications
    {
        unsigned hidden = 0;
        unsigned shown = 0;
        bool consumeHide = false;
    };

    LRESULT CALLBACK OwnedPopupSubclass(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR data)
    {
        auto& notifications = *reinterpret_cast<OwnedPopupNotifications*>(data);
        if (message == WM_SHOWWINDOW)
        {
            if (!wParam && lParam == SW_PARENTCLOSING)
            {
                ++notifications.hidden;
                if (notifications.consumeHide) return 0;
            }
            if (wParam && lParam == SW_PARENTOPENING) ++notifications.shown;
        }
        return DefSubclassProc(window, message, wParam, lParam);
    }

    int OwnedPopupVisibilityContracts(HWND gallery)
    {
        OwnedPopupNotifications notifications;
        struct TestOwner
        {
            HWND handle = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
                20, 30, 120, 40, nullptr, nullptr, instance, nullptr);
            ~TestOwner() { if (handle) DestroyWindow(handle); }
        } owner;
        if (!owner.handle) return __LINE__;
        const auto makePopup = [](HWND parent)
        {
            return CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
                40, 50, 120, 40, parent, nullptr, instance, nullptr);
        };
        const HWND popup = makePopup(owner.handle);
        const HWND nested = popup ? makePopup(popup) : nullptr;
        const HWND hidden = makePopup(owner.handle);
        if (!popup || !nested || !hidden || !SetWindowSubclass(popup, OwnedPopupSubclass, 1,
            reinterpret_cast<DWORD_PTR>(&notifications))) return __LINE__;
        ShowWindow(owner.handle, SW_SHOWNA);
        ShowWindow(popup, SW_SHOWNA);
        ShowWindow(nested, SW_SHOWNA);
        if (GetAncestor(nested, GA_ROOT) != nested || GetAncestor(nested, GA_ROOTOWNER) != owner.handle)
            return __LINE__;
        SetActiveWindow(nested);
        if (GetLastActivePopup(owner.handle) != nested || GetLastActivePopup(popup) != popup)
            return __LINE__;
        SetActiveWindow(gallery);
        ShowWindow(nested, SW_HIDE);
        if (GetLastActivePopup(owner.handle) != nested) return __LINE__;
        ShowWindow(nested, SW_SHOWNA);
        SetActiveWindow(owner.handle);
        if (GetLastActivePopup(owner.handle) != owner.handle) return __LINE__;
        if (!ShowOwnedPopups(owner.handle, FALSE) || !ShowOwnedPopups(owner.handle, FALSE) ||
            IsWindowVisible(popup) || IsWindowVisible(nested) || notifications.hidden != 1)
            return __LINE__;
        if (!ShowOwnedPopups(owner.handle, TRUE) || !IsWindowVisible(popup) ||
            !IsWindowVisible(nested) || IsWindowVisible(hidden) || notifications.shown != 1)
            return __LINE__;

        notifications.consumeHide = true;
        if (!ShowOwnedPopups(owner.handle, FALSE) || !IsWindowVisible(popup) ||
            !ShowOwnedPopups(owner.handle, TRUE) || notifications.shown != 1) return __LINE__;
        notifications.consumeHide = false;

        ShowWindow(owner.handle, SW_HIDE);
        if (!IsWindowVisible(popup) || !IsWindowVisible(nested)) return __LINE__;
        ShowWindow(owner.handle, SW_SHOWNA);
        ShowWindow(owner.handle, SW_SHOWMINNOACTIVE);
        if (IsWindowVisible(popup) || IsWindowVisible(nested)) return __LINE__;
        ShowWindow(owner.handle, SW_SHOWNOACTIVATE);
        return IsWindowVisible(popup) && IsWindowVisible(nested) && !IsWindowVisible(hidden) ? 0 : __LINE__;
    }

    DWORD WINAPI HideWindowFromWorker(void* parameter)
    {
        return ShowWindowAsync(static_cast<HWND>(parameter), SW_HIDE) ? 0 : 1;
    }

    int WindowOwnerChangeContracts(HWND)
    {
        struct TestWindows
        {
            HWND first = nullptr, second = nullptr, child = nullptr, popup = nullptr, nested = nullptr;
            ~TestWindows()
            {
                for (HWND window : {nested, popup, child, second, first})
                    if (IsWindow(window)) DestroyWindow(window);
            }
        } windows;
        const auto create = [](DWORD style, HWND parent)
        {
            return CreateWindowExW(0, L"STATIC", L"", style, 20, 30, 120, 40,
                parent, nullptr, instance, nullptr);
        };
        windows.first = create(WS_POPUP, nullptr);
        windows.second = create(WS_POPUP, nullptr);
        if (!windows.first || !windows.second) return __LINE__;
        windows.child = create(WS_CHILD, windows.first);
        if (!windows.child) return __LINE__;
        windows.popup = create(WS_POPUP, windows.child);
        if (!windows.popup || GetWindow(windows.popup, GW_OWNER) != windows.first ||
            GetAncestor(windows.popup, GA_ROOT) != windows.popup) return __LINE__;
        windows.nested = create(WS_POPUP, windows.popup);
        if (!windows.nested) return __LINE__;
        DWORD creatorProcess = 0;
        if (GetWindowThreadProcessId(windows.popup, &creatorProcess) != GetCurrentThreadId() ||
            creatorProcess != GetCurrentProcessId()) return __LINE__;

        RECT before{}, after{};
        if (!GetWindowRect(windows.popup, &before) ||
            SetWindowLongPtrW(windows.popup, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(windows.second)) !=
                reinterpret_cast<LONG_PTR>(windows.first) ||
            GetWindowLongPtrW(windows.popup, GWLP_HWNDPARENT) != reinterpret_cast<LONG_PTR>(windows.second) ||
            GetWindow(windows.popup, GW_OWNER) != windows.second ||
            GetAncestor(windows.nested, GA_ROOTOWNER) != windows.second ||
            IsChild(windows.second, windows.popup) ||
            !GetWindowRect(windows.popup, &after) || !EqualRect(&before, &after)) return __LINE__;

        SetLastError(ERROR_SUCCESS);
        if (SetWindowLongPtrW(windows.popup, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(windows.nested)) ||
            GetLastError() != ERROR_INVALID_PARAMETER || GetWindow(windows.popup, GW_OWNER) != windows.second)
            return __LINE__;
        if (!DestroyWindow(windows.first) || !IsWindow(windows.popup) || !DestroyWindow(windows.second) ||
            IsWindow(windows.popup) || IsWindow(windows.nested)) return __LINE__;
        if (GetWindowThreadProcessId(windows.popup, &creatorProcess) || creatorProcess != GetCurrentProcessId())
            return __LINE__;
        return 0;
    }

    int WindowShowAsyncContracts(HWND)
    {
        struct TestWindow
        {
            HWND handle = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
                20, 30, 120, 40, nullptr, nullptr, instance, nullptr);
            ~TestWindow() { if (handle) DestroyWindow(handle); }
        } window;
        if (!window.handle) return __LINE__;

        SetLastError(ERROR_SUCCESS);
        if (ShowWindowAsync(window.handle, -1) || GetLastError() != ERROR_INVALID_PARAMETER)
            return __LINE__;
        SetLastError(ERROR_ACCESS_DENIED);
        if (!ShowWindowAsync(window.handle, SW_SHOWNOACTIVATE) ||
            GetLastError() != ERROR_ACCESS_DENIED || IsWindowVisible(window.handle)) return __LINE__;

        MSG message{};
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
        if (!IsWindowVisible(window.handle)) return __LINE__;

        const HANDLE worker = CreateThread(nullptr, 0, HideWindowFromWorker, window.handle, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD outcome = 1;
        const bool queued = WaitForSingleObject(worker, 2000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &outcome) && outcome == 0;
        CloseHandle(worker);
        if (!queued || !IsWindowVisible(window.handle)) return __LINE__;

        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
        return IsWindowVisible(window.handle) ? __LINE__ : 0;
    }

    DWORD WINAPI RestoreWindowFromWorker(void* parameter)
    {
        const auto window = static_cast<HWND>(parameter);
        WINDOWPLACEMENT placement{};
        placement.length = sizeof(placement);
        placement.flags = WPF_ASYNCWINDOWPLACEMENT;
        placement.showCmd = SW_HIDE;
        placement.ptMinPosition = {-1, -1};
        placement.ptMaxPosition = {-1, -1};
        placement.rcNormalPosition = {90000, 90000, 90240, 90120};
        return SetWindowPlacement(window, &placement) &&
            PostMessageW(window, PostedQueueMarker, 0, 0) ? 0 : 1;
    }

    int WindowPlacementContracts(HWND owner)
    {
        struct TestWindows
        {
            HWND top = nullptr;
            HWND child = nullptr;
            ~TestWindows()
            {
                if (child) DestroyWindow(child);
                if (top) DestroyWindow(top);
            }
        } windows;
        windows.top = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
            20, 30, 120, 40, nullptr, nullptr, instance, nullptr);
        windows.child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD,
            5, 7, 80, 20, owner, nullptr, instance, nullptr);
        if (!windows.top || !windows.child) return __LINE__;
        WINDOWPLACEMENT before{}, current{};
        before.length = current.length = sizeof(before);
        if (!GetWindowPlacement(windows.top, &before)) return __LINE__;
        const HANDLE worker = CreateThread(nullptr, 0, RestoreWindowFromWorker, windows.top, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD outcome = 1;
        const bool posted = WaitForSingleObject(worker, 2000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &outcome) && outcome == 0;
        CloseHandle(worker);
        if (!posted || !GetWindowPlacement(windows.top, &current) ||
            !EqualRect(&current.rcNormalPosition, &before.rcNormalPosition)) return __LINE__;

        MSG message{};
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
        if (!PeekMessageW(&message, windows.top, PostedQueueMarker, PostedQueueMarker, PM_REMOVE) ||
            !GetWindowPlacement(windows.top, &current)) return __LINE__;
        const auto& restored = current.rcNormalPosition;
        if (restored.left >= 90000 || restored.top >= 90000 ||
            restored.right - restored.left != 240 || restored.bottom - restored.top != 120)
            return __LINE__;

        current.flags = 0;
        current.showCmd = SW_HIDE;
        current.rcNormalPosition = {1000, 1100, 1080, 1120};
        const RECT requested = current.rcNormalPosition;
        return SetWindowPlacement(windows.child, &current) && GetWindowPlacement(windows.child, &current) &&
            EqualRect(&current.rcNormalPosition, &requested) ? 0 : __LINE__;
    }

    struct WindowSizeLimits
    {
        UINT notifications = 0;
        bool allowRestore = true;
        SIZE requestedAtCreate{};
        SIZE actualAtCreate{};
    };

    LRESULT CALLBACK SizeLimitsProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            const auto state = static_cast<WindowSizeLimits*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
            RECT bounds{};
            if (state && GetWindowRect(window, &bounds))
            {
                state->requestedAtCreate = {create->cx, create->cy};
                state->actualAtCreate = {bounds.right - bounds.left, bounds.bottom - bounds.top};
            }
        }
        const auto state = reinterpret_cast<WindowSizeLimits*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_GETMINMAXINFO)
        {
            auto& limits = *reinterpret_cast<MINMAXINFO*>(lParam);
            limits.ptMinTrackSize = {180, 100};
            limits.ptMaxTrackSize = {640, 480};
            limits.ptMaxSize = {420, 260};
            limits.ptMaxPosition = {32, 36};
            if (state) ++state->notifications;
            return 0;
        }
        if (state && message == WM_QUERYOPEN) return state->allowRestore;
        return DefWindowProcW(window, message, wParam, lParam);
    }

    int WindowSizeLimitContracts(HWND)
    {
        constexpr wchar_t name[] = L"Win32BridgeValidationSizeLimits";
        WNDCLASSW windowClass{};
        windowClass.hInstance = instance;
        windowClass.lpszClassName = name;
        windowClass.lpfnWndProc = &SizeLimitsProcedure;
        if (!RegisterClassW(&windowClass)) return __LINE__;
        WindowSizeLimits limits;
        const HWND window = CreateWindowExW(0, name, L"Size limits", WS_OVERLAPPEDWINDOW,
            20, 24, 60, 40, nullptr, nullptr, instance, &limits);
        struct Cleanup
        {
            HWND window;
            LPCWSTR className;
            ~Cleanup()
            {
                if (window) DestroyWindow(window);
                UnregisterClassW(className, instance);
            }
        } cleanup{window, name};
        if (!window || limits.requestedAtCreate.cx != 60 || limits.requestedAtCreate.cy != 40 ||
            limits.actualAtCreate.cx != 180 || limits.actualAtCreate.cy != 100) return __LINE__;
        RECT rect{};
        const UINT initialNotifications = limits.notifications;
        if (!SetWindowPos(window, nullptr, 0, 0, 80, 60, SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE) ||
            limits.notifications <= initialNotifications || !GetWindowRect(window, &rect) ||
            rect.right - rect.left != 180 || rect.bottom - rect.top != 100) return __LINE__;
        ShowWindow(window, SW_SHOWMAXIMIZED);
        if (!IsZoomed(window) || !GetWindowRect(window, &rect) ||
            rect.left != 32 || rect.top != 36 || rect.right - rect.left != 420 || rect.bottom - rect.top != 260)
            return __LINE__;
        ShowWindow(window, SW_MINIMIZE);
        if (!IsIconic(window)) return __LINE__;
        limits.allowRestore = false;
        ShowWindow(window, SW_RESTORE);
        if (!IsIconic(window)) return __LINE__;
        limits.allowRestore = true;
        ShowWindow(window, SW_RESTORE);
        if (!IsZoomed(window) || !CloseWindow(window) || !IsWindow(window) || !IsIconic(window))
            return __LINE__;
        limits.allowRestore = false;
        if (!OpenIcon(window) || !IsIconic(window)) return __LINE__;
        limits.allowRestore = true;
        if (!OpenIcon(window) || IsIconic(window) || IsZoomed(window) ||
            !GetWindowRect(window, &rect) || rect.right - rect.left != 180 || rect.bottom - rect.top != 100)
            return __LINE__;
        return 0;
    }

    struct DestructionSequence
    {
        struct Window { DestructionSequence* sequence; HWND handle = nullptr; UINT id; };
        Window windows[4]{{this, nullptr, 1}, {this, nullptr, 2}, {this, nullptr, 3}, {this, nullptr, 4}};
        UINT order[8]{};
        size_t count = 0;
        bool valid = true;
    };

    LRESULT CALLBACK DestructionProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        const auto data = reinterpret_cast<DestructionSequence::Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (data && (message == WM_DESTROY || message == WM_NCDESTROY))
        {
            auto& sequence = *data->sequence;
            if (sequence.count < ARRAYSIZE(sequence.order))
                sequence.order[sequence.count++] = data->id + (message == WM_NCDESTROY ? 10 : 0);
            else sequence.valid = false;
            if (data->id == 1)
            {
                const bool childrenAlive = IsWindow(sequence.windows[1].handle) && IsWindow(sequence.windows[2].handle);
                sequence.valid = sequence.valid && (childrenAlive == (message == WM_DESTROY)) &&
                    !IsWindow(sequence.windows[3].handle);
            }
            if (data->id == 3 && message == WM_DESTROY)
                sequence.valid = sequence.valid && IsWindow(sequence.windows[1].handle);
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    DWORD WINAPI DestroyForeignWindow(void* parameter)
    {
        return !DestroyWindow(static_cast<HWND>(parameter)) && GetLastError() == ERROR_ACCESS_DENIED ? 0 : 1;
    }

    int WindowDestructionContracts(HWND)
    {
        constexpr wchar_t name[] = L"Win32BridgeValidationDestruction";
        WNDCLASSW windowClass{};
        windowClass.hInstance = instance;
        windowClass.lpszClassName = name;
        windowClass.lpfnWndProc = &DestructionProcedure;
        if (!RegisterClassW(&windowClass)) return __LINE__;
        DestructionSequence sequence;
        struct Cleanup
        {
            DestructionSequence& sequence;
            LPCWSTR name;
            ~Cleanup()
            {
                for (const auto& item : sequence.windows) if (IsWindow(item.handle)) DestroyWindow(item.handle);
                UnregisterClassW(name, instance);
            }
        } cleanup{sequence, name};
        for (auto& item : sequence.windows)
        {
            const DWORD style = item.id == 2 || item.id == 3 ? WS_CHILD : WS_POPUP;
            item.handle = CreateWindowExW(0, name, L"", style, 8, 8, 110, 50,
                sequence.windows[0].handle, nullptr, instance, &item);
            if (!item.handle) return __LINE__;
        }
        const HWND parent = sequence.windows[0].handle;
        const HANDLE worker = CreateThread(nullptr, 0, DestroyForeignWindow, parent, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD outcome = 1;
        const bool denied = WaitForSingleObject(worker, 2000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &outcome) && outcome == 0;
        CloseHandle(worker);
        if (!denied || !DestroyWindow(parent)) return __LINE__;
        constexpr UINT expected[] = {4, 14, 1, 2, 3, 12, 13, 11};
        return sequence.valid && sequence.count == ARRAYSIZE(expected) &&
            std::memcmp(expected, sequence.order, sizeof(expected)) == 0 &&
            !IsWindow(parent) ? 0 : __LINE__;
    }

    int WindowMenuLifetimeContracts(HWND)
    {
        struct Resources
        {
            HWND owner = nullptr;
            HWND popup = nullptr;
            HWND other = nullptr;
            HMENU detached = nullptr;
            HMENU bar = nullptr;
            HMENU submenu = nullptr;
            ~Resources()
            {
                if (IsWindow(owner)) DestroyWindow(owner);
                if (IsWindow(popup)) DestroyWindow(popup);
                if (IsWindow(other)) DestroyWindow(other);
                for (const HMENU menu : {detached, bar, submenu}) if (IsMenu(menu)) DestroyMenu(menu);
            }
        } resources;
        constexpr DWORD style = WS_OVERLAPPEDWINDOW;
        resources.owner = CreateWindowExW(0, L"STATIC", L"", style, 0, 0, 200, 100,
            nullptr, nullptr, instance, nullptr);
        if (!resources.owner) return __LINE__;
        resources.popup = CreateWindowExW(0, L"STATIC", L"", style, 0, 0, 200, 100,
            resources.owner, nullptr, instance, nullptr);
        resources.other = CreateWindowExW(0, L"STATIC", L"", style, 0, 0, 200, 100,
            nullptr, nullptr, instance, nullptr);
        resources.detached = CreateMenu();
        resources.bar = CreateMenu();
        resources.submenu = CreatePopupMenu();
        if (!resources.popup || !resources.other || !resources.detached || !resources.bar || !resources.submenu ||
            !AppendMenuW(resources.bar, MF_POPUP, reinterpret_cast<UINT_PTR>(resources.submenu), L"Submenu"))
            return __LINE__;
        const HMENU system = GetSystemMenu(resources.popup, FALSE);
        if (!system || !SetMenu(resources.popup, resources.detached) ||
            !SetMenu(resources.popup, resources.bar) || !SetMenu(resources.other, resources.bar) ||
            !DestroyWindow(resources.owner) || IsWindow(resources.popup) || IsMenu(system) ||
            !IsMenu(resources.detached) || IsMenu(resources.bar) || !IsMenu(resources.submenu) ||
            GetMenu(resources.other) != resources.bar) return __LINE__;
        return SetMenu(resources.other, nullptr) && !IsMenu(resources.submenu) && IsMenu(resources.detached)
            ? 0 : __LINE__;
    }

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

    int ImageListContracts(HWND)
    {
        struct Images
        {
            HIMAGELIST source = ImageList_Create(2, 2, ILC_COLOR24 | ILC_MASK, 1, 1);
            HIMAGELIST copy = nullptr;
            HDC dc = CreateCompatibleDC(nullptr);
            HBITMAP strip = nullptr;
            HBITMAP mask = nullptr;
            HBITMAP target = nullptr;
            HGDIOBJ previous = nullptr;
            ~Images()
            {
                if (previous && previous != HGDI_ERROR) SelectObject(dc, previous);
                if (target) DeleteObject(target);
                if (strip) DeleteObject(strip);
                if (mask) DeleteObject(mask);
                if (dc) DeleteDC(dc);
                if (copy) ImageList_Destroy(copy);
                if (source) ImageList_Destroy(source);
            }
        } images;
        if (!images.source || !images.dc) return __LINE__;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = 4;
        info.bmiHeader.biHeight = -2;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        images.strip = CreateDIBSection(images.dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!images.strip || !pixels) return __LINE__;
        constexpr DWORD strip[] = {
            0xffff0000u, 0xffff0000u, 0xff0000ffu, 0xff0000ffu,
            0xffff0000u, 0xffff0000u, 0xff0000ffu, 0xff0000ffu
        };
        std::memcpy(pixels, strip, sizeof(strip));
        constexpr BYTE opaqueMask[4]{};
        images.mask = CreateBitmap(4, 2, 1, 1, opaqueMask);
        if (!images.mask || ImageList_Add(images.source, images.strip, images.mask) != 0 ||
            ImageList_GetImageCount(images.source) != 2) return __LINE__;
        images.copy = ImageList_Duplicate(images.source);
        if (!images.copy || !ImageList_SetImageCount(images.copy, 3) ||
            !ImageList_Replace(images.copy, 2, images.strip, images.mask) ||
            !ImageList_Copy(images.copy, 0, images.source, 1, ILCF_MOVE) ||
            ImageList_GetImageCount(images.source) != 2 ||
            ImageList_GetImageCount(images.copy) != 3) return __LINE__;
        info.bmiHeader.biWidth = 2;
        images.target = CreateDIBSection(images.dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!images.target) return __LINE__;
        images.previous = SelectObject(images.dc, images.target);
        if (!images.previous || images.previous == HGDI_ERROR) return __LINE__;
        if (!ImageList_Draw(images.copy, 0, images.dc, 0, 0, ILD_NORMAL) ||
            GetPixel(images.dc, 0, 0) != RGB(0, 0, 255)) return __LINE__;
        const int saved = SaveDC(images.dc);
        if (!saved) return __LINE__;
        const bool drawn = IntersectClipRect(images.dc, 0, 0, 1, 2) > NULLREGION &&
            ImageList_Draw(images.source, 0, images.dc, 0, 0, ILD_NORMAL);
        if (!RestoreDC(images.dc, saved) || !drawn) return __LINE__;
        if (GetPixel(images.dc, 0, 0) != RGB(255, 0, 0) ||
            GetPixel(images.dc, 1, 0) != RGB(0, 0, 255)) return __LINE__;
        const COLORREF background = RGB(128, 96, 80);
        ImageList_SetBkColor(images.source, background);
        if (ImageList_GetBkColor(images.source) != background ||
            !ImageList_SetOverlayImage(images.source, 1, 1)) return __LINE__;
        IMAGELISTDRAWPARAMS draw{};
        draw.cbSize = sizeof(draw);
        draw.himl = images.source;
        draw.hdcDst = images.dc;
        draw.cx = draw.cy = 1;
        draw.rgbBk = CLR_NONE;
        draw.rgbFg = CLR_DEFAULT;
        draw.fStyle = INDEXTOOVERLAYMASK(1);
        return ImageList_DrawIndirect(&draw) && GetPixel(images.dc, 0, 0) == RGB(0, 0, 255)
            ? 0 : __LINE__;
    }

    int ImageListFileContracts(HWND)
    {
        struct ScratchImage
        {
            wchar_t path[MAX_PATH]{};
            HANDLE file = INVALID_HANDLE_VALUE;
            HIMAGELIST list = nullptr;
            ~ScratchImage()
            {
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                if (list) ImageList_Destroy(list);
                if (path[0]) DeleteFileW(path);
            }
        } scratch;
        wchar_t temp[MAX_PATH]{};
        const auto size = GetTempPathW(ARRAYSIZE(temp), temp);
        if (!size || size >= ARRAYSIZE(temp) || !GetTempFileNameW(temp, L"img", 0, scratch.path)) return __LINE__;
        scratch.file = CreateFileW(scratch.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (scratch.file == INVALID_HANDLE_VALUE) return __LINE__;
        constexpr BYTE pixels[] = {
            0, 0, 255, 0, 0, 255, 255, 0, 0, 255, 0, 0,
            0, 0, 255, 0, 0, 255, 255, 0, 0, 255, 0, 0
        };
        BITMAPINFOHEADER info{};
        info.biSize = sizeof(info);
        info.biWidth = 4;
        info.biHeight = 2;
        info.biPlanes = 1;
        info.biBitCount = 24;
        info.biSizeImage = sizeof(pixels);
        BITMAPFILEHEADER header{};
        header.bfType = 0x4d42; // BM
        header.bfOffBits = sizeof(header) + sizeof(info);
        header.bfSize = header.bfOffBits + sizeof(pixels);
        const auto write = [&](const void* data, DWORD count)
        {
            DWORD written = 0;
            return WriteFile(scratch.file, data, count, &written, nullptr) && written == count;
        };
        if (!write(&header, sizeof(header)) || !write(&info, sizeof(info)) || !write(pixels, sizeof(pixels)))
            return __LINE__;
        if (!CloseHandle(scratch.file)) return __LINE__;
        scratch.file = INVALID_HANDLE_VALUE;
        scratch.list = ImageList_LoadImageW(nullptr, scratch.path, 0, 1, CLR_DEFAULT, IMAGE_BITMAP, LR_LOADFROMFILE);
        int width = 0, height = 0;
        return scratch.list && ImageList_GetImageCount(scratch.list) == 2 &&
            ImageList_GetIconSize(scratch.list, &width, &height) && width == 2 && height == 2 ? 0 : __LINE__;
    }

    int ThemeContracts(HWND owner)
    {
        struct ThemeModule
        {
            HMODULE handle = LoadLibraryW(L"uxtheme.dll");
            ~ThemeModule() { if (handle) FreeLibrary(handle); }
        } module;
        if (!module.handle) return __LINE__;
        using AppThemed = BOOL (WINAPI*)();
        using Open = HANDLE (WINAPI*)(HWND, LPCWSTR, DWORD);
        using WindowTheme = HANDLE (WINAPI*)(HWND);
        using Close = HRESULT (WINAPI*)(HANDLE);
        using Set = HRESULT (WINAPI*)(HWND, LPCWSTR, LPCWSTR);
        using Extent = HRESULT (WINAPI*)(HANDLE, HDC, int, int, LPCWSTR, int, DWORD, const RECT*, RECT*);
        const auto appThemed = reinterpret_cast<AppThemed>(GetProcAddress(module.handle, "IsAppThemed"));
        const auto open = reinterpret_cast<Open>(GetProcAddress(module.handle, "OpenThemeDataEx"));
        const auto get = reinterpret_cast<WindowTheme>(GetProcAddress(module.handle, "GetWindowTheme"));
        const auto close = reinterpret_cast<Close>(GetProcAddress(module.handle, "CloseThemeData"));
        const auto set = reinterpret_cast<Set>(GetProcAddress(module.handle, "SetWindowTheme"));
        const auto measure = reinterpret_cast<Extent>(GetProcAddress(module.handle, "GetThemeTextExtent"));
        if (!appThemed || !open || !get || !close || !set || !measure) return __LINE__;
        if (!appThemed()) return Validation::Manual;

        const HWND button = CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | BS_PUSHBUTTON,
            0, 0, 80, 24, owner, nullptr, instance, nullptr);
        if (!button) return __LINE__;
        struct Button
        {
            HWND handle;
            ~Button() { DestroyWindow(handle); }
        } window{button};
        const HANDLE theme = open(button, L"Button", 0);
        if (!theme) return __LINE__;
        const HDC dc = GetDC(button);
        RECT extent{};
        const bool initial = dc && get(button) == theme &&
            SUCCEEDED(measure(theme, dc, 1, 1, L"Theme", -1, DT_SINGLELINE, nullptr, &extent)) &&
            extent.right > extent.left && extent.bottom > extent.top;
        if (dc) ReleaseDC(button, dc);
        if (FAILED(close(theme)) || !initial) return __LINE__;
        if (FAILED(set(button, L"", L""))) return __LINE__;
        const HANDLE disabled = open(button, L"Button", 0);
        if (disabled)
        {
            close(disabled);
            return __LINE__;
        }
        if (FAILED(set(button, nullptr, nullptr))) return __LINE__;
        const HANDLE restored = open(button, L"Button", 0);
        if (!restored) return __LINE__;
        const bool remembered = get(button) == restored;
        return SUCCEEDED(close(restored)) && remembered ? 0 : __LINE__;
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
        {L"Window and dialog text messages", WindowTextMessageContracts},
        {L"Dialog item lookup and integer conversion", DialogIntegerContracts},
        {L"Tab and group navigation in nested controls", DialogNavigationContracts},
        {L"Dialog modal message filters", DialogFilterContracts},
        {L"ANSI control messages", AnsiControlContracts},
        {L"ListView and its Header", ListViewHeaderContracts},
        {L"ListView notification format", ListViewNotificationContracts},
        {L"ANSI window creation and messages", AnsiWindowCreation},
        {L"ANSI and Unicode window subclassing", SubclassEncodingContracts},
        {L"Repeated subclass forwarding", SubclassChainContracts},
        {L"GUI thread state and caret", GuiThreadInfoContracts},
        {L"Deferred window layout and rectangles", DeferredLayoutContracts},
        {L"Saved and asynchronous window placement", WindowPlacementContracts},
        {L"Asynchronous window visibility", WindowShowAsyncContracts},
        {L"Owned popup visibility and restoration", OwnedPopupVisibilityContracts},
        {L"Popup ownership transfer and destruction", WindowOwnerChangeContracts},
        {L"Window sizing limits and maximized geometry", WindowSizeLimitContracts},
        {L"Parent, child and popup destruction order", WindowDestructionContracts},
        {L"Window menu and submenu lifetime", WindowMenuLifetimeContracts},
        {L"Message filters and child windows", WindowMessageFilters},
        {L"Posted messages, timers and quit order", QueueOrder},
        {L"Wait for queue input and guest handles", QueueWaits},
        {L"Registered keyboard shortcuts", HotKeys},
        {L"Modal dialog from PE resources", DialogResource}, {L"Property sheet assertions", Sheets},
        {L"Open-file picker", Picker}, {L"Paint assertions", PaintAssertions},
        {L"Theme handle and text contracts", ThemeContracts},
        {L"Image list bitmap contracts", ImageListContracts},
        {L"Image list bitmap file loading", ImageListFileContracts},
        {L"Inputs and buttons", Inputs}, {L"Sliders, dates and specialized input", Ranges},
        {L"Toolbar, header and status bar", Commands}, {L"Virtual ListView (10,000 rows)", VirtualList}};
    Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"Win32 control and GDI gallery");
    return 0;
}
