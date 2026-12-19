#include <windows.h>

static_assert(sizeof(void*) == 4, "Win32 only");
static HWND edit, apply, toggle;
static bool alternate;
static wchar_t label[128];
static int length;
static HANDLE logFile = INVALID_HANDLE_VALUE;

template<size_t N> static void Log(const char (&line)[N])
{
    DWORD written;
    if (logFile != INVALID_HANDLE_VALUE) WriteFile(logFile, line, N - 1, &written, nullptr);
}

static LRESULT CALLBACK Window(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    switch (msg)
    {
    case WM_APP + 1:
        return l && *reinterpret_cast<const DWORD*>(l) == 0x12345678 ? LRESULT(w) : 0;
    case WM_CREATE:
    {
        const auto instance = reinterpret_cast<CREATESTRUCTW*>(l)->hInstance;
        const DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP;
        edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", label, style | ES_AUTOHSCROLL,
            20, 20, 300, 30, hwnd, reinterpret_cast<HMENU>(101), instance, nullptr);
        apply = CreateWindowExW(0, L"BUTTON", L"Apply text", style,
            20, 64, 125, 32, hwnd, reinterpret_cast<HMENU>(102), instance, nullptr);
        toggle = CreateWindowExW(0, L"BUTTON", L"Change color", style,
            155, 64, 145, 32, hwnd, reinterpret_cast<HMENU>(103), instance, nullptr);
        if (!edit || !apply || !toggle) { Log("FAIL controls\r\n"); return -1; }
        Log("Created controls\r\n");
        return 0;
    }
    case WM_SIZE:
        if (edit && LOWORD(l) > 40) MoveWindow(edit, 20, 20, LOWORD(l) - 40, 30, TRUE);
        return 0;
    case WM_COMMAND:
        if (HIWORD(w) != BN_CLICKED) return 0;
        if (LOWORD(w) == 102 && reinterpret_cast<HWND>(l) == apply)
        {
            length = GetWindowTextW(edit, label, ARRAYSIZE(label));
            Log("Apply text\r\n");
        }
        else if (LOWORD(w) == 103 && reinterpret_cast<HWND>(l) == toggle)
        {
            alternate = !alternate;
            Log("Change color\r\n");
        }
        else return 0;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        RECT r;
        HDC dc = BeginPaint(hwnd, &ps);
        if (!dc) { Log("FAIL BeginPaint\r\n"); return 0; }
        if (GetClientRect(hwnd, &r))
        {
            r.left += 20; r.right -= 20; r.top += 116; r.bottom -= 20;
            HBRUSH brush = CreateSolidBrush(alternate ? RGB(104,42,145) : RGB(16,78,108));
            if (!brush || !FillRect(dc, &r, brush)) Log("FAIL FillRect\r\n");
            if (brush) DeleteObject(brush);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255,255,255));
            if (length && !TextOutW(dc, 36, 136, label, length)) Log("FAIL TextOutW\r\n");
        }
        if (!EndPaint(hwnd, &ps)) Log("FAIL EndPaint\r\n");
        return 0;
    }
    case WM_DESTROY:
        Log("Destroyed\r\n");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

extern "C" void __cdecl GuestMain()
{
    wchar_t path[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, path);
    static const wchar_t file[] = L"X86Gallery.log";
    if (n && n <= MAX_PATH - ARRAYSIZE(file))
    {
        for (DWORD i = 0; i < ARRAYSIZE(file); ++i) path[n+i] = file[i];
        logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    }
    Log("PE32 entry\r\n");
    static WNDCLASSW wc;
    wc.hInstance = GetModuleHandleW(nullptr);
    length = LoadStringW(wc.hInstance, 17, label, ARRAYSIZE(label));
    if (length != 15) { Log("FAIL LoadStringW\r\n"); ExitProcess(4); }
    wc.lpfnWndProc = Window;
    wc.lpszClassName = L"X86GalleryWindow";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassW(&wc)) { Log("FAIL RegisterClassW\r\n"); ExitProcess(1); }
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"PE32 | USER32 and GDI", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 560, 350, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { Log("FAIL CreateWindowExW\r\n"); ExitProcess(2); }
    const DWORD cookie = 0x12345678;
    if (SendMessageW(hwnd, WM_APP + 1, 42, reinterpret_cast<LPARAM>(&cookie)) == 42)
        Log("PASS private message callback\r\n");
    else Log("FAIL private message callback\r\n");
    DWORD first = 0, last = 0;
    SendMessageW(edit, EM_SETSEL, 1, 4);
    SendDlgItemMessageW(hwnd, 101, EM_GETSEL, reinterpret_cast<WPARAM>(&first), reinterpret_cast<LPARAM>(&last));
    if (first == 1 && last == 4) Log("PASS edit selection\r\n");
    else Log("FAIL edit selection\r\n");
    SendMessageW(edit, EM_SETSEL, 0, 0);
    wchar_t copy[128];
    bool same = GetDlgItemTextW(hwnd, 101, copy, ARRAYSIZE(copy)) == UINT(length);
    for (int i = 0; same && i <= length; ++i) same = copy[i] == label[i];
    if (same) Log("PASS child text\r\n");
    else Log("FAIL child text\r\n");
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    MSG message;
    BOOL status;
    while ((status = GetMessageW(&message, nullptr, 0, 0)) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (status < 0) Log("FAIL GetMessageW\r\n");
    if (logFile != INVALID_HANDLE_VALUE) CloseHandle(logFile);
    ExitProcess(status < 0 ? 3 : 0);
}
