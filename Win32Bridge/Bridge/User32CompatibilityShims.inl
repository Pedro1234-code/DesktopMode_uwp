namespace
{
    struct GuestDrawTextParams
    {
        UINT cbSize;
        int iTabLength;
        int iLeftMargin;
        int iRightMargin;
        UINT uiLengthDrawn;
    };
    using GuestWinEventProc = void (CALLBACK*)(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    using GuestWndEnumProc = BOOL (CALLBACK*)(HWND, LPARAM);
    using GuestMonitorEnumProc = BOOL (CALLBACK*)(HMONITOR, HDC, LPRECT, LPARAM);
    using GuestSendAsyncProc = void (CALLBACK*)(HWND, UINT, ULONG_PTR, LRESULT);
    struct GuestScrollInfo { UINT cbSize; UINT fMask; int nMin; int nMax; UINT nPage; int nPos; int nTrackPos; };
    struct GuestFlashWindowInfo { UINT cbSize; HWND hwnd; DWORD dwFlags; UINT uCount; DWORD dwTimeout; };
    struct GuestComboBoxInfo { DWORD cbSize; RECT rcItem; RECT rcButton; DWORD stateButton; HWND hwndCombo; HWND hwndItem; HWND hwndList; };
    struct GuestMenuBarInfo { DWORD cbSize; RECT rcBar; HMENU hMenu; HWND hwndMenu; BOOL fBarFocused : 1; BOOL fFocused : 1; };
    struct GuestWindowInfo { DWORD cbSize; RECT rcWindow; RECT rcClient; DWORD dwStyle; DWORD dwExStyle; DWORD dwWindowStatus; UINT cxWindowBorders; UINT cyWindowBorders; ATOM atomWindowType; WORD wCreatorVersion; };
    struct GuestIconInfo { BOOL fIcon; DWORD xHotspot; DWORD yHotspot; HBITMAP hbmMask; HBITMAP hbmColor; };
    constexpr UINT GuestGwHwndFirst = 0;
    constexpr UINT GuestGwHwndLast = 1;
    constexpr UINT GuestGwHwndNext = 2;
    constexpr UINT GuestGwHwndPrev = 3;
    constexpr UINT GuestGwOwner = 4;
    constexpr UINT GuestGwChild = 5;

    std::mutex g_registeredMessageLock;
    std::unordered_map<std::wstring, UINT> g_registeredMessages;
    UINT g_nextRegisteredMessage = 0xc000;
    std::mutex g_windowPropertyLock;
    std::unordered_map<ULONG_PTR, std::unordered_map<std::wstring, HANDLE>> g_windowProperties;
    std::atomic<int> g_cursorShowCount{ 0 };

    std::wstring PropertyKey(LPCWSTR name)
    {
        const ULONG_PTR value = reinterpret_cast<ULONG_PTR>(name);
        std::wstring key;
        if (value <= 0xffff)
        {
            key = Win32Bridge::Bridge::GuestAtoms::Shared().Name(static_cast<ATOM>(value));
            if (key.empty()) return L"#" + std::to_wstring(value);
        }
        else key = name;
        std::transform(key.begin(), key.end(), key.begin(), [](wchar_t value)
        {
            return static_cast<wchar_t>(towlower(value));
        });
        return key;
    }

    std::wstring AnsiToWide(LPCSTR text)
    {
        if (!text) return {};
        const int count = BridgeMultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
        if (count <= 1) return {};
        std::wstring result(static_cast<size_t>(count), L'\0');
        BridgeMultiByteToWideChar(CP_ACP, 0, text, -1, &result[0], count);
        result.resize(static_cast<size_t>(count - 1));
        return result;
    }

    LPCWSTR AnsiIdentifierToWide(LPCSTR value, std::wstring& decoded)
    {
        if (reinterpret_cast<ULONG_PTR>(value) <= 0xffff)
            return reinterpret_cast<LPCWSTR>(value);
        decoded = AnsiToWide(value);
        return decoded.c_str();
    }

    int WideToAnsi(LPCWSTR text, LPSTR buffer, int bufferCount)
    {
        if (!buffer || bufferCount <= 0) return 0;
        buffer[0] = '\0';
        if (!text) return 0;
        const int required = BridgeWideCharToMultiByte(CP_ACP, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (required <= 0) return 0;
        std::vector<char> converted(static_cast<size_t>(required));
        if (BridgeWideCharToMultiByte(CP_ACP, 0, text, -1, converted.data(), required,
            nullptr, nullptr) <= 0) return 0;
        const int copied = (std::min)(bufferCount - 1, required - 1);
        if (copied > 0) std::memcpy(buffer, converted.data(), static_cast<size_t>(copied));
        buffer[copied] = '\0';
        return copied;
    }

int WINAPI BridgeDrawTextA(HDC dc, LPSTR text, int length, LPRECT rect, UINT format) try
{
    if (!text || !rect || length < -1)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    constexpr int limit = 1024 * 1024;
    if (length == -1) length = static_cast<int>(strnlen_s(text, limit + 1));
    if (length > limit)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    std::vector<wchar_t> buffer(static_cast<size_t>(length) + 4);
    const int count = length ? BridgeMultiByteToWideChar(CP_ACP, 0, text, length, buffer.data(), length) : 0;
    if (length && !count) return 0;
    const bool modify = (format & GuestAbi::DrawTextModifyString) != 0;
    std::vector<wchar_t> original;
    if (modify) original = buffer;
    const int result = BridgeDrawTextW(dc, buffer.data(), count, rect, format);
    if (modify && original != buffer)
    {
        // Explicit lengths can describe unterminated strings. Never rewrite
        // an unchanged input or exceed the documented four extra bytes.
        if (!BridgeWideCharToMultiByte(CP_ACP, 0, buffer.data(), -1, text, length + 4,
            nullptr, nullptr)) return 0;
    }
    return result;
}
catch (const std::bad_alloc&)
{
    BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

BOOL WINAPI BridgeEqualRect(const RECT* left, const RECT* right)
{
    return left && right && left->left == right->left && left->top == right->top &&
        left->right == right->right && left->bottom == right->bottom;
}

BOOL WINAPI BridgeSetRectEmpty(LPRECT rect)
{
    if (!rect) return FALSE;
    *rect = {};
    return TRUE;
}

BOOL WINAPI BridgeSetRect(LPRECT rect, int left, int top, int right, int bottom)
{
    if (!rect) return FALSE;
    *rect = {left, top, right, bottom};
    return TRUE;
}

BOOL WINAPI BridgeCopyRect(LPRECT destination, const RECT* source)
{
    if (!destination || !source) return FALSE;
    *destination = *source;
    return TRUE;
}

BOOL WINAPI BridgeIsRectEmpty(const RECT* rect)
{
    return !rect || rect->left >= rect->right || rect->top >= rect->bottom;
}

BOOL WINAPI BridgeInflateRect(LPRECT rect, int x, int y)
{
    if (!rect) return FALSE;
    rect->left -= x; rect->right += x;
    rect->top -= y; rect->bottom += y;
    return TRUE;
}

BOOL WINAPI BridgeOffsetRect(LPRECT rect, int x, int y)
{
    if (!rect) return FALSE;
    rect->left += x; rect->right += x;
    rect->top += y; rect->bottom += y;
    return TRUE;
}

BOOL WINAPI BridgePtInRect(const RECT* rect, POINT point)
{
    return rect && point.x >= rect->left && point.x < rect->right &&
        point.y >= rect->top && point.y < rect->bottom;
}

BOOL WINAPI BridgeIntersectRect(LPRECT destination, const RECT* left, const RECT* right)
{
    if (!destination || !left || !right) return FALSE;
    destination->left = (std::max)(left->left, right->left);
    destination->top = (std::max)(left->top, right->top);
    destination->right = (std::min)(left->right, right->right);
    destination->bottom = (std::min)(left->bottom, right->bottom);
    if (destination->left >= destination->right || destination->top >= destination->bottom)
    {
        *destination = {};
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI BridgeUnionRect(LPRECT destination, const RECT* first, const RECT* second)
{
    if (!destination || !first || !second) return FALSE;
    if (BridgeIsRectEmpty(first))
    {
        if (BridgeIsRectEmpty(second)) { *destination = {}; return FALSE; }
        return BridgeCopyRect(destination, second);
    }
    if (BridgeIsRectEmpty(second)) return BridgeCopyRect(destination, first);
    *destination = {(std::min)(first->left, second->left), (std::min)(first->top, second->top),
        (std::max)(first->right, second->right), (std::max)(first->bottom, second->bottom)};
    return TRUE;
}

BOOL WINAPI BridgeSubtractRect(LPRECT destination, const RECT* first, const RECT* second)
{
    if (!destination || !first || !second) return FALSE;
    if (BridgeIsRectEmpty(first)) { *destination = {}; return FALSE; }
    RECT result = *first;
    RECT intersection{};
    if (BridgeIntersectRect(&intersection, first, second))
    {
        if (BridgeEqualRect(first, &intersection)) { *destination = {}; return FALSE; }
        if (intersection.top == result.top && intersection.bottom == result.bottom)
        {
            if (intersection.left == result.left) result.left = intersection.right;
            else if (intersection.right == result.right) result.right = intersection.left;
        }
        if (intersection.left == result.left && intersection.right == result.right)
        {
            if (intersection.top == result.top) result.top = intersection.bottom;
            else if (intersection.bottom == result.bottom) result.bottom = intersection.top;
        }
    }
    *destination = result;
    return TRUE;
}

LPWSTR WINAPI BridgeCharLowerW(LPWSTR text)
{
    if (!text) return nullptr;
    if (reinterpret_cast<ULONG_PTR>(text) <= 0xffff)
        return reinterpret_cast<LPWSTR>(static_cast<ULONG_PTR>(
            towlower(static_cast<wchar_t>(reinterpret_cast<ULONG_PTR>(text)))));
    for (wchar_t* current = text; *current; ++current) *current = towlower(*current);
    return text;
}

BOOL WINAPI BridgeIsCharAlphaW(WCHAR value) { return iswalpha(value) != 0; }
BOOL WINAPI BridgeIsCharAlphaNumericW(WCHAR value) { return iswalnum(value) != 0; }
BOOL WINAPI BridgeIsCharLowerW(WCHAR value) { return iswlower(value) != 0; }

UINT WINAPI BridgeGetDoubleClickTime()
{
    const auto manager = CurrentGuestWindowManager();
    return manager ? manager->GuestDoubleClickTime() : GuestAbi::DefaultDoubleClickTime;
}

BOOL WINAPI BridgeRegisterHotKey(HWND window, int id, UINT modifiers, UINT key)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->RegisterGuestHotKey(window, id, modifiers, key, &error);
    if (!result) BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeUnregisterHotKey(HWND window, int id)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->UnregisterGuestHotKey(window, id, &error);
    if (!result) BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeSetDoubleClickTime(UINT milliseconds)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    manager->SetGuestDoubleClickTime(milliseconds);
    return TRUE;
}
UINT WINAPI BridgeGetCaretBlinkTime()
{
    const auto manager = CurrentGuestWindowManager();
    return manager ? manager->GetGuestCaretBlinkTime() : 0;
}

BOOL WINAPI BridgeSetCaretBlinkTime(UINT milliseconds)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    manager->SetGuestCaretBlinkTime(milliseconds);
    return TRUE;
}

template<typename ReadText>
int ReadGuestWindowTextAnsi(LPSTR buffer, int count, ReadText readText) try
{
    if (!buffer || count <= 0) return 0;
    constexpr char terminator = '\0';
    if (!CopyUser32Value(&terminator, buffer))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return 0;
    }
    std::vector<wchar_t> wide(static_cast<size_t>(count));
    if (!readText(wide.data(), count)) return 0;
    wide.back() = L'\0';
    return WideToAnsi(wide.data(), buffer, count);
}
catch (const std::bad_alloc&)
{
    BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

int WINAPI BridgeGetWindowTextA(HWND window, LPSTR buffer, int count)
{
    return ReadGuestWindowTextAnsi(buffer, count, [window](LPWSTR wide, int capacity)
    {
        return BridgeGetWindowTextW(window, wide, capacity);
    });
}

int WINAPI BridgeGetWindowTextLengthA(HWND window) try
{
    const int length = BridgeGetWindowTextLengthW(window);
    const auto manager = CurrentGuestWindowManager();
    if (length <= 0 || !manager || !manager->IsGuestWindowUnicode(window)) return length;
    if (length == (std::numeric_limits<int>::max)()) return length;

    std::vector<wchar_t> wide(static_cast<size_t>(length) + 1);
    if (!BridgeGetWindowTextW(window, wide.data(), length + 1)) return length;
    wide.back() = L'\0';
    const int size = BridgeWideCharToMultiByte(CP_ACP, 0, wide.data(), -1, nullptr, 0, nullptr, nullptr);
    return size ? size - 1 : length;
}
catch (const std::bad_alloc&)
{
    BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

BOOL WINAPI BridgeSetWindowTextA(HWND window, LPCSTR text)
{
    const std::wstring wide = AnsiToWide(text);
    return BridgeSetWindowTextW(window, text ? wide.c_str() : nullptr);
}

HWND WINAPI BridgeCreateWindowExA(DWORD extendedStyle, LPCSTR className, LPCSTR title,
    DWORD style, int x, int y, int width, int height, HWND parent, HMENU menu,
    HINSTANCE instance, LPVOID parameter)
{
    std::wstring decoded;
    const auto wideClass = AnsiIdentifierToWide(className, decoded);
    const auto wideTitle = AnsiToWide(title);
    return BridgeCreateWindowExW(extendedStyle, wideClass, title ? wideTitle.c_str() : nullptr,
        style, x, y, width, height, parent, menu, instance, parameter);
}

BOOL WINAPI BridgeIsWindowUnicode(HWND window)
{
    const auto manager = CurrentGuestWindowManager();
    return manager && manager->IsGuestWindowUnicode(window);
}

UINT WINAPI BridgeGetDlgItemTextA(HWND parent, int identifier, LPSTR buffer, int count)
{
    return static_cast<UINT>(ReadGuestWindowTextAnsi(buffer, count, [parent, identifier](LPWSTR wide, int capacity)
    {
        return BridgeGetDlgItemTextW(parent, identifier, wide, capacity);
    }));
}

bool IsAnsiCharacterMessage(UINT message)
{
    return message == WM_CHAR || message == WM_DEADCHAR || message == WM_SYSCHAR || message == WM_SYSDEADCHAR;
}

WPARAM DecodeAnsiMessageParameter(UINT message, WPARAM parameter)
{
    if (!IsAnsiCharacterMessage(message)) return parameter;
    const char input = static_cast<char>(parameter);
    wchar_t output = L'?';
    BridgeMultiByteToWideChar(CP_ACP, 0, &input, 1, &output, 1);
    return (parameter & ~WPARAM{0xffff}) | output;
}

void EncodeAnsiMessage(GuestAbi::Message* message)
{
    if (!IsAnsiCharacterMessage(message->message)) return;
    const auto input = static_cast<wchar_t>(message->wParam);
    char output = '?';
    BridgeWideCharToMultiByte(CP_ACP, 0, &input, 1, &output, 1, nullptr, nullptr);
    message->wParam = (message->wParam & ~WPARAM{0xffff}) | static_cast<unsigned char>(output);
}

template<typename Dispatch>
LRESULT DispatchAnsiTextMessage(Dispatch dispatch, HWND window, UINT message,
    WPARAM wParam, LPARAM lParam)
{
    // The bridge's window procedures consume UTF-16 for standard text
    // messages. Private messages retain the caller's argument representation.
    constexpr UINT EditReplaceSelection = 0x00c2; // EM_REPLACESEL
    switch (message)
    {
    case WM_NCCREATE:
    case WM_CREATE:
    {
        std::vector<BYTE> bytes;
        if (!lParam || !CopyGuestByteRange(reinterpret_cast<const BYTE*>(lParam),
            sizeof(GuestAbi::CreateStructA), &bytes)) return message == WM_CREATE ? -1 : FALSE;
        GuestAbi::CreateStructA ansi{};
        GuestAbi::CreateStructW wide{};
        memcpy(&ansi, bytes.data(), sizeof(ansi));
        memcpy(&wide, &ansi, sizeof(wide));
        std::wstring name, className;
        wide.lpszName = AnsiIdentifierToWide(ansi.lpszName, name);
        wide.lpszClass = AnsiIdentifierToWide(ansi.lpszClass, className);
        return dispatch(window, message, wParam, reinterpret_cast<LPARAM>(&wide));
    }
    case WM_SETTEXT:
    case EditReplaceSelection:
    {
        if (!lParam) return dispatch(window, message, wParam, 0);
        const std::wstring text = AnsiToWide(reinterpret_cast<LPCSTR>(lParam));
        return dispatch(window, message, wParam,
            reinterpret_cast<LPARAM>(text.c_str()));
    }
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
    {
        constexpr WPARAM MaximumWindowTextBuffer = 32768;
        WPARAM count = (std::min)(wParam, MaximumWindowTextBuffer);
        if (message == WM_GETTEXTLENGTH)
        {
            const LRESULT length = dispatch(window, WM_GETTEXTLENGTH, 0, 0);
            if (length <= 0) return length;
            count = static_cast<WPARAM>((std::min)(length,
                static_cast<LRESULT>(MaximumWindowTextBuffer - 1))) + 1;
        }
        else if (!count || !lParam)
        {
            return 0;
        }

        std::vector<wchar_t> text(count, L'\0');
        const LRESULT copied = dispatch(window, WM_GETTEXT, count,
            reinterpret_cast<LPARAM>(text.data()));
        if (copied <= 0)
        {
            if (message == WM_GETTEXT) *reinterpret_cast<LPSTR>(lParam) = '\0';
            return copied;
        }
        text.back() = L'\0';
        if (message == WM_GETTEXT)
            return WideToAnsi(text.data(), reinterpret_cast<LPSTR>(lParam), static_cast<int>(count));
        const int required = BridgeWideCharToMultiByte(CP_ACP, 0, text.data(), -1,
            nullptr, 0, nullptr, nullptr);
        return required > 0 ? required - 1 : 0;
    }
    default:
        return dispatch(window, message, DecodeAnsiMessageParameter(message, wParam), lParam);
    }
}

LONG WINAPI BridgeGetWindowLongA(HWND window, int index)
{
    if (index != GuestAbi::GwlpWndProc) return BridgeGetWindowLongW(window, index);
    BridgeSetLastError(ERROR_INVALID_INDEX);
    return 0;
}

LONG WINAPI BridgeSetWindowLongA(HWND window, int index, LONG value)
{
    if (index != GuestAbi::GwlpWndProc) return BridgeSetWindowLongW(window, index, value);
    BridgeSetLastError(ERROR_INVALID_INDEX);
    return 0;
}

LONG_PTR WINAPI BridgeGetWindowLongPtrA(HWND window, int index)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD error = ERROR_SUCCESS;
    const auto result = manager->GetGuestWindowLongPtr(window, index, &error, false);
    BridgeSetLastError(error);
    return result;
}

LONG_PTR WINAPI BridgeSetWindowLongPtrA(HWND window, int index, LONG_PTR value)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD error = ERROR_SUCCESS;
    const auto result = manager->SetGuestWindowLongPtr(window, index, value, &error, false);
    BridgeSetLastError(error);
    return result;
}

LRESULT WINAPI BridgeCallWindowProcA(GuestAbi::WndProc procedure, HWND window, UINT message,
    WPARAM wParam, LPARAM lParam)
{
    bool targetUnicode = false;
    const auto target = DecodeGuestWindowProcedure(procedure, targetUnicode);
    if (!targetUnicode)
        return CallGuestWindowProcedure(target, window, message, wParam, lParam, false, false);
    return DispatchAnsiTextMessage([target](HWND handle, UINT id, WPARAM argument, LPARAM parameter)
    {
        return CallGuestWindowProcedure(target, handle, id, argument, parameter, true, true);
    }, window, message, wParam, lParam);
}

BOOL WINAPI BridgeIsDialogMessageA(HWND dialog, const GuestAbi::Message* message)
{
    GuestAbi::Message copy{};
    if (!message || !CopyUser32Value(message, &copy)) return FALSE;
    copy.wParam = DecodeAnsiMessageParameter(copy.message, copy.wParam);
    return BridgeIsDialogMessageW(dialog, &copy);
}

LRESULT WINAPI BridgeSendMessageA(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DispatchAnsiTextMessage(BridgeSendMessageW, window, message, wParam, lParam);
}

LRESULT WINAPI BridgeDefWindowProcA(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DispatchAnsiTextMessage(BridgeDefWindowProcW, window, message, wParam, lParam);
}

BOOL WINAPI BridgeGetMessageA(GuestAbi::Message* message, HWND window, UINT minimum, UINT maximum)
{
    const BOOL status = BridgeGetMessageW(message, window, minimum, maximum);
    if (status > 0) EncodeAnsiMessage(message);
    return status;
}

BOOL WINAPI BridgePeekMessageA(GuestAbi::Message* message, HWND window, UINT minimum, UINT maximum, UINT flags)
{
    const BOOL status = BridgePeekMessageW(message, window, minimum, maximum, flags);
    if (status) EncodeAnsiMessage(message);
    return status;
}

LRESULT WINAPI BridgeDispatchMessageA(const GuestAbi::Message* message)
{
    if (!message) return BridgeDispatchMessageW(message);
    auto decoded = *message;
    decoded.wParam = DecodeAnsiMessageParameter(decoded.message, decoded.wParam);
    return BridgeDispatchMessageW(&decoded);
}

LRESULT WINAPI BridgeSendDlgItemMessageA(
    HWND parent, int identifier, UINT message, WPARAM wParam, LPARAM lParam)
{
    const HWND child = BridgeGetDlgItem(parent, identifier);
    return child ? BridgeSendMessageA(child, message, wParam, lParam) : 0;
}

UINT WINAPI BridgeGetDlgItemInt(HWND parent, int identifier, BOOL* translated, BOOL signedValue)
{
    constexpr BOOL failure = FALSE;
    if (translated && !CopyUser32Value(&failure, translated))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return 0;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    // The native dialog helper requests at most 46 UTF-16 characters.
    wchar_t input[47]{}, digits[47]{};
    if (!BridgeGetDlgItemTextW(parent, identifier, input, ARRAYSIZE(input))) return 0;
    input[ARRAYSIZE(input) - 1] = L'\0';
    if (!BridgeFoldStringW(MAP_FOLDDIGITS, input, -1, digits, ARRAYSIZE(digits))) return 0;

    const wchar_t* cursor = digits;
    while (*cursor == L' ') ++cursor;
    bool negative = false;
    if (signedValue)
    {
        while (*cursor == L'-' || *cursor == L'\u2212')
        {
            negative = !negative;
            ++cursor;
        }
    }

    constexpr UINT SignedMaximum = (std::numeric_limits<int>::max)();
    const UINT limit = signedValue ? SignedMaximum + (negative ? 1u : 0u) :
        (std::numeric_limits<UINT>::max)();
    const wchar_t* firstDigit = cursor;
    UINT magnitude = 0;
    while (*cursor >= L'0' && *cursor <= L'9')
    {
        const UINT digit = *cursor++ - L'0';
        if (magnitude > (limit - digit) / 10) return 0;
        magnitude = magnitude * 10 + digit;
    }
    if (cursor == firstDigit) return 0;

    // Windows returns INT_MIN intact for a complete input but leaves the
    // translated flag clear. An INT_MIN prefix followed by a suffix fails.
    if (signedValue && negative && magnitude == SignedMaximum + 1u)
        return *cursor == L'\0' ? 0u - magnitude : 0;

    constexpr BOOL success = TRUE;
    if (translated && *cursor == L'\0' && !CopyUser32Value(&success, translated))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return 0;
    }
    return negative ? 0u - magnitude : magnitude;
}

BOOL WINAPI BridgeSetDlgItemInt(HWND parent, int identifier, UINT value, BOOL signedValue)
{
    wchar_t text[32]{};
    if (signedValue) swprintf_s(text, L"%d", static_cast<int>(value));
    else swprintf_s(text, L"%u", value);
    return BridgeSetDlgItemTextW(parent, identifier, text);
}

int WINAPI BridgeLoadStringA(HINSTANCE instance, UINT identifier, LPSTR buffer, int count)
{
    if (!buffer || count <= 0) return 0;
    wchar_t wide[4096]{};
    const int length = BridgeLoadStringW(instance, identifier, wide, static_cast<int>(_countof(wide)));
    return length > 0 ? WideToAnsi(wide, buffer, count) : 0;
}

int WINAPI BridgeMessageBoxA(HWND owner, LPCSTR text, LPCSTR caption, UINT type)
{
    const std::wstring wideText = AnsiToWide(text);
    const std::wstring wideCaption = AnsiToWide(caption);
    return BridgeMessageBoxW(owner, text ? wideText.c_str() : nullptr,
        caption ? wideCaption.c_str() : nullptr, type);
}

BOOL WINAPI BridgeAppendMenuA(HMENU menu, UINT flags, UINT_PTR identifier, LPCSTR text)
{
    if ((flags & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR)) != 0)
        return BridgeAppendMenuW(menu, flags, identifier, reinterpret_cast<LPCWSTR>(text));
    const std::wstring wide = AnsiToWide(text);
    return BridgeAppendMenuW(menu, flags, identifier, text ? wide.c_str() : nullptr);
}

int WINAPI BridgeWsPrintfW(LPWSTR buffer, LPCWSTR format, ...)
{
    if (!buffer || !format) return 0;
    va_list arguments;
    va_start(arguments, format);
    const int result = _vsnwprintf_s(buffer, 1024, _TRUNCATE, format, arguments);
    va_end(arguments);
    return result < 0 ? 0 : result;
}

int WINAPI BridgeGetClassNameW(HWND window, LPWSTR buffer, int count)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const int result = manager ? manager->GetGuestClassName(window, buffer, count, &error) : 0;
    BridgeSetLastError(error);
    return result;
}

int WINAPI BridgeGetClassNameA(HWND window, LPSTR buffer, int count)
{
    wchar_t wide[256]{};
    return BridgeGetClassNameW(window, wide, static_cast<int>(_countof(wide))) > 0
        ? WideToAnsi(wide, buffer, count) : 0;
}

HWND WINAPI BridgeFindWindowExW(HWND parent, HWND after, LPCWSTR className, LPCWSTR title)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const HWND result = manager ? manager->FindGuestWindowEx(parent, after, className, title, &error) : nullptr;
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI BridgeFindWindowExA(HWND parent, HWND after, LPCSTR className, LPCSTR title)
{
    std::wstring decodedClass;
    const auto wideClass = AnsiIdentifierToWide(className, decodedClass);
    const auto wideTitle = AnsiToWide(title);
    return BridgeFindWindowExW(parent, after, wideClass, title ? wideTitle.c_str() : nullptr);
}

BOOL WINAPI BridgeIsChild(HWND parent, HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    return manager && manager->IsGuestChild(parent, window);
}

HWND WINAPI BridgeSetParent(HWND window, HWND parent)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const HWND result = manager ? manager->SetGuestParent(window, parent, &error) : nullptr;
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI BridgeGetWindow(HWND window, UINT command)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const HWND result = manager ? manager->GetGuestWindowRelationship(window, command, &error) : nullptr;
    BridgeSetLastError(error);
    return result;
}

BOOL InvokeGuestWindowEnumProc(GuestWndEnumProc callback, HWND window, LPARAM parameter)
{
    __try { return callback(window, parameter); }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BridgeSetLastError(ERROR_EXCEPTION_IN_SERVICE);
        return FALSE;
    }
}

BOOL WINAPI BridgeEnumChildWindows(HWND parent, GuestWndEnumProc callback, LPARAM parameter)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !callback) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (const HWND window : manager->SnapshotGuestWindows(parent, true))
        if (!InvokeGuestWindowEnumProc(callback, window, parameter)) return FALSE;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeEnumWindows(GuestWndEnumProc callback, LPARAM parameter)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !callback) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (const HWND window : manager->SnapshotGuestWindows(nullptr, false))
        if (!InvokeGuestWindowEnumProc(callback, window, parameter)) return FALSE;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeEnumThreadWindows(DWORD threadId, GuestWndEnumProc callback, LPARAM parameter)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !callback || !threadId)
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (const HWND window : manager->SnapshotGuestWindows(nullptr, false))
    {
        DWORD error = ERROR_SUCCESS;
        if (manager->GetGuestWindowThreadId(window, &error) == threadId &&
            !InvokeGuestWindowEnumProc(callback, window, parameter))
            return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HWND WINAPI BridgeGetTopWindow(HWND parent)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    if (parent && !manager->IsGuestWindow(parent))
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    const auto windows = manager->SnapshotGuestWindows(parent, false);
    BridgeSetLastError(ERROR_SUCCESS);
    return windows.empty() ? nullptr : windows.front();
}

BOOL WINAPI BridgeGetWindowInfo(HWND window, GuestWindowInfo* info)
{
    constexpr int WindowStyleIndex = -16;
    constexpr int WindowExStyleIndex = -20;
    constexpr int ClassAtomIndex = -32;
    constexpr int MetricBorderWidth = 5;
    constexpr int MetricBorderHeight = 6;
    if (!info || info->cbSize != sizeof(GuestWindowInfo))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!BridgeIsWindow(window) ||
        !BridgeGetWindowRect(window, &info->rcWindow) ||
        !BridgeGetClientRect(window, &info->rcClient))
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    POINT clientOrigin{ info->rcClient.left, info->rcClient.top };
    POINT clientEnd{ info->rcClient.right, info->rcClient.bottom };
    if (!BridgeClientToScreen(window, &clientOrigin) ||
        !BridgeClientToScreen(window, &clientEnd))
        return FALSE;
    info->rcClient = { clientOrigin.x, clientOrigin.y, clientEnd.x, clientEnd.y };
    info->dwStyle = static_cast<DWORD>(BridgeGetWindowLongW(window, WindowStyleIndex));
    info->dwExStyle = static_cast<DWORD>(BridgeGetWindowLongW(window, WindowExStyleIndex));
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    info->dwWindowStatus = manager->GetGuestForegroundWindow() == window ? 0x0001u : 0u;
    info->cxWindowBorders = static_cast<UINT>((std::max)(0, BridgeGetSystemMetrics(MetricBorderWidth)));
    info->cyWindowBorders = static_cast<UINT>((std::max)(0, BridgeGetSystemMetrics(MetricBorderHeight)));
    info->atomWindowType = static_cast<ATOM>(BridgeGetClassLongPtrW(window, ClassAtomIndex));
    info->wCreatorVersion = 0x0501;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HWND WINAPI BridgeGetActiveWindow()
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    return manager ? manager->GetGuestForegroundWindow() : nullptr;
}

HWND WINAPI BridgeGetLastActivePopup(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const HWND result = manager ? manager->GetGuestLastActivePopup(window, &error) : nullptr;
    if (error) BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeBringWindowToTop(HWND window)
{
    return BridgeSetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
}

DWORD WINAPI BridgeGetWindowThreadProcessId(HWND window, LPDWORD processId)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD error = ERROR_SUCCESS;
    DWORD creatorProcess = 0;
    const DWORD threadId = manager->GetGuestWindowThreadId(window, &error, processId ? &creatorProcess : nullptr);
    if (!threadId)
    {
        BridgeSetLastError(error);
        return 0;
    }
    if (processId && !CopyUser32Value(&creatorProcess, processId))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return 0;
    }
    return threadId;
}

BOOL WINAPI BridgePostThreadMessageW(
    DWORD threadId, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (!CanSendGuestMessageAsynchronously(message, wParam)) return FALSE;

    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager
        ? manager->PostGuestThreadMessage(threadId, message, wParam, lParam, &error)
        : FALSE;
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgePostThreadMessageA(
    DWORD threadId, UINT message, WPARAM wParam, LPARAM lParam)
{
    return BridgePostThreadMessageW(threadId, message,
        DecodeAnsiMessageParameter(message, wParam), lParam);
}

BOOL WINAPI BridgePostMessageA(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return BridgePostMessageW(window, message,
        DecodeAnsiMessageParameter(message, wParam), lParam);
}

LRESULT WINAPI BridgeSendMessageTimeoutW(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, UINT flags, UINT timeout, PDWORD_PTR result)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const BOOL sent = manager ? manager->SendGuestMessageTimeout(window, message,
        wParam, lParam, flags, timeout, result, &error) : FALSE;
    BridgeSetLastError(error);
    return sent;
}

LRESULT WINAPI BridgeSendMessageTimeoutA(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, UINT flags, UINT timeout, PDWORD_PTR result)
{
    return BridgeSendMessageTimeoutW(window, message, wParam, lParam,
        flags, timeout, result);
}

BOOL WINAPI BridgeSendNotifyMessageW(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam)
{
    if (!CanSendGuestMessageAsynchronously(message, wParam)) return FALSE;

    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const BOOL sent = manager ? manager->SendGuestNotifyMessage(
        window, message, wParam, lParam, &error) : FALSE;
    BridgeSetLastError(error);
    return sent;
}

BOOL WINAPI BridgeSendNotifyMessageA(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam)
{
    return BridgeSendNotifyMessageW(window, message,
        DecodeAnsiMessageParameter(message, wParam), lParam);
}

BOOL WINAPI BridgeSendMessageCallbackW(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, GuestSendAsyncProc callback, ULONG_PTR data)
{
    if (!CanSendGuestMessageAsynchronously(message, wParam)) return FALSE;

    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const BOOL sent = manager ? manager->SendGuestMessageCallback(window,
        message, wParam, lParam, callback, data, &error) : FALSE;
    BridgeSetLastError(error);
    return sent;
}

BOOL WINAPI BridgeSendMessageCallbackA(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, GuestSendAsyncProc callback, ULONG_PTR data)
{
    return BridgeSendMessageCallbackW(window, message,
        DecodeAnsiMessageParameter(message, wParam), lParam, callback, data);
}

BOOL WINAPI BridgeInSendMessage()
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    return manager && manager->GuestInSendMessageState() != 0;
}

DWORD WINAPI BridgeInSendMessageEx(LPVOID)
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    return manager ? manager->GuestInSendMessageState() : 0;
}

BOOL WINAPI BridgeSetPropW(HWND window, LPCWSTR name, HANDLE data)
{
    if (!BridgeIsWindow(window) || !name) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    std::lock_guard<std::mutex> guard(g_windowPropertyLock);
    g_windowProperties[reinterpret_cast<ULONG_PTR>(window)][PropertyKey(name)] = data;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HANDLE WINAPI BridgeGetPropW(HWND window, LPCWSTR name)
{
    if (!name) return nullptr;
    std::lock_guard<std::mutex> guard(g_windowPropertyLock);
    const auto owner = g_windowProperties.find(reinterpret_cast<ULONG_PTR>(window));
    if (owner == g_windowProperties.end()) return nullptr;
    const auto property = owner->second.find(PropertyKey(name));
    return property == owner->second.end() ? nullptr : property->second;
}

HANDLE WINAPI BridgeRemovePropW(HWND window, LPCWSTR name)
{
    if (!name) return nullptr;
    std::lock_guard<std::mutex> guard(g_windowPropertyLock);
    const auto owner = g_windowProperties.find(reinterpret_cast<ULONG_PTR>(window));
    if (owner == g_windowProperties.end()) return nullptr;
    const auto property = owner->second.find(PropertyKey(name));
    if (property == owner->second.end()) return nullptr;
    const HANDLE value = property->second;
    owner->second.erase(property);
    if (owner->second.empty()) g_windowProperties.erase(owner);
    return value;
}

BOOL WINAPI BridgeSetPropA(HWND window, LPCSTR name, HANDLE data)
{
    std::wstring decoded;
    return BridgeSetPropW(window, AnsiIdentifierToWide(name, decoded), data);
}

HANDLE WINAPI BridgeGetPropA(HWND window, LPCSTR name)
{
    std::wstring decoded;
    return BridgeGetPropW(window, AnsiIdentifierToWide(name, decoded));
}

HANDLE WINAPI BridgeRemovePropA(HWND window, LPCSTR name)
{
    std::wstring decoded;
    return BridgeRemovePropW(window, AnsiIdentifierToWide(name, decoded));
}

BOOL WINAPI BridgeCreateCaret(HWND window, HBITMAP bitmap, int width, int height)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (manager->CreateGuestCaret(window, bitmap, width, height, &error)) return TRUE;
    BridgeSetLastError(error);
    return FALSE;
}

BOOL WINAPI BridgeDestroyCaret()
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (manager->DestroyGuestCaret(&error)) return TRUE;
    BridgeSetLastError(error);
    return FALSE;
}

BOOL WINAPI BridgeSetCaretPos(int x, int y)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    POINT position{x, y};
    if (manager->GuestCaretPosition(position, true, &error)) return TRUE;
    BridgeSetLastError(error);
    return FALSE;
}

BOOL WINAPI BridgeGetCaretPos(LPPOINT output)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    POINT position{};
    if (!manager->GuestCaretPosition(position, false, &error))
    {
        BridgeSetLastError(error);
        return FALSE;
    }
    __try
    {
        *output = position;
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
}

BOOL ChangeCaretVisibility(HWND window, bool show)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (manager->ChangeGuestCaretVisibility(window, show, &error)) return TRUE;
    BridgeSetLastError(error);
    return FALSE;
}

BOOL WINAPI BridgeShowCaret(HWND window)
{
    return ChangeCaretVisibility(window, true);
}

BOOL WINAPI BridgeHideCaret(HWND window)
{
    return ChangeCaretVisibility(window, false);
}

BOOL WINAPI BridgeGetGUIThreadInfo(DWORD thread, GuestWindowManager::GuiThreadInfo* output)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    GuestWindowManager::GuiThreadInfo info{};
    __try
    {
        if (!output || output->cbSize != sizeof(info))
        { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        if (!manager->GetGuestGuiThreadInfo(thread, info, &error))
        { BridgeSetLastError(error); return FALSE; }
        *output = info;
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
}

BOOL WINAPI BridgeSetWindowContextHelpId(HWND window, DWORD id)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (manager->WindowContextHelpId(window, id, true, &error)) return TRUE;
    BridgeSetLastError(error);
    return FALSE;
}

DWORD WINAPI BridgeGetWindowContextHelpId(HWND window)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD id = 0, error = ERROR_SUCCESS;
    if (manager->WindowContextHelpId(window, id, false, &error)) return id;
    BridgeSetLastError(error);
    return 0;
}

int WINAPI BridgeShowCursor(BOOL show)
{
    return show ? ++g_cursorShowCount : --g_cursorShowCount;
}

BOOL WINAPI BridgeGetKeyboardState(PBYTE state)
{
    if (!state) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (int key = 0; key < 256; ++key) state[key] = static_cast<BYTE>(BridgeGetKeyState(key) >> 8);
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

LONG WINAPI BridgeGetMessageTime()
{
    const auto manager = CurrentGuestWindowManager();
    const auto queue = manager ? manager->CurrentGuestMessageQueue() : nullptr;
    return queue ? static_cast<LONG>(queue->LastRetrieved().time) : 0;
}

DWORD WINAPI BridgeGetMessagePos()
{
    const auto manager = CurrentGuestWindowManager();
    const auto queue = manager ? manager->CurrentGuestMessageQueue() : nullptr;
    if (!queue) return 0;
    const POINT position = queue->LastRetrieved().pt;
    return static_cast<DWORD>(MAKELONG(position.x, position.y));
}

LPARAM WINAPI BridgeGetMessageExtraInfo()
{
    const auto manager = CurrentGuestWindowManager();
    const auto queue = manager ? manager->CurrentGuestMessageQueue() : nullptr;
    return queue ? queue->MessageExtraInfo() : 0;
}

LPARAM WINAPI BridgeSetMessageExtraInfo(LPARAM value)
{
    const auto manager = CurrentGuestWindowManager();
    const auto queue = manager ? manager->CurrentGuestMessageQueue() : nullptr;
    return queue ? queue->SetMessageExtraInfo(value) : 0;
}

DWORD WINAPI BridgeGetQueueStatus(UINT flags)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return 0;
    return manager->GetGuestQueueStatus(flags, true);
}

BOOL WINAPI BridgeGetInputState()
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    return manager && HIWORD(manager->GetGuestQueueStatus(QS_KEY | QS_MOUSEBUTTON, false)) != 0;
}

UINT WINAPI BridgeRegisterClipboardFormatA(LPCSTR name)
{
    if (!name) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    const std::wstring wide = AnsiToWide(name);
    if (wide.empty() && *name) { BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION); return 0; }
    return BridgeRegisterClipboardFormatW(wide.c_str());
}

BOOL WINAPI BridgeIsClipboardFormatAvailable(UINT format)
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    return FindClipboardFormatLocked(format) != g_clipboardData.end() ||
        CanSynthesizeClipboardFormatLocked(format);
}

int WINAPI BridgeCountClipboardFormats()
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    size_t count = g_clipboardData.size();
    for (UINT format : ConvertibleClipboardFormats)
        if (FindClipboardFormatLocked(format) == g_clipboardData.end() &&
            CanSynthesizeClipboardFormatLocked(format)) ++count;
    return static_cast<int>(count);
}

UINT WINAPI BridgeEnumClipboardFormats(UINT previous)
{
    const DWORD thread = BridgeGetCurrentThreadId();
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (g_clipboardOpenThread != thread)
    {
        BridgeSetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return 0;
    }
    try
    {
        const auto formats = ClipboardFormatOrderLocked();
        auto next = formats.begin();
        if (previous)
        {
            next = std::find(formats.begin(), formats.end(), previous);
            if (next != formats.end()) ++next;
        }
        BridgeSetLastError(ERROR_SUCCESS);
        return next == formats.end() ? 0 : *next;
    }
    catch (const std::bad_alloc&)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
}

DWORD WINAPI BridgeGetClipboardSequenceNumber()
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    return g_clipboardSequence;
}

HWND WINAPI BridgeGetClipboardOwner()
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    return g_clipboardOwner;
}

HWND WINAPI BridgeGetOpenClipboardWindow()
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    return g_clipboardOpenWindow;
}

int WINAPI BridgeGetPriorityClipboardFormat(UINT* formats, int count)
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (g_clipboardData.empty()) return 0;
    if (!formats || count <= 0) return -1;
    for (int index = 0; index < count; ++index)
        if (FindClipboardFormatLocked(formats[index]) != g_clipboardData.end() ||
            CanSynthesizeClipboardFormatLocked(formats[index]))
            return static_cast<int>(formats[index]);
    return -1;
}

int WINAPI BridgeGetClipboardFormatNameW(UINT format, LPWSTR name, int count)
{
    if (!name || count <= 0) return 0;
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (format < 0xc000u || format >= g_nextClipboardFormat) return 0;
    const auto& source = g_clipboardFormatNames[format - 0xc000u];
    const auto length = (std::min)(source.size(), static_cast<size_t>(count - 1));
    std::wmemcpy(name, source.c_str(), length);
    name[length] = L'\0';
    return static_cast<int>(length);
}

int WINAPI BridgeGetClipboardFormatNameA(UINT format, LPSTR name, int count)
{
    if (!name || count <= 0) return 0;
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (format < 0xc000u || format >= g_nextClipboardFormat) return 0;
    return WideToAnsi(g_clipboardFormatNames[format - 0xc000u].c_str(), name, count);
}

BOOL WINAPI BridgeAddClipboardFormatListener(HWND window)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    if (!manager->IsGuestWindow(window))
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (std::find(g_clipboardListeners.begin(), g_clipboardListeners.end(), window) != g_clipboardListeners.end())
    {
        BridgeSetLastError(ERROR_ALREADY_EXISTS);
        return FALSE;
    }
    try { g_clipboardListeners.push_back(window); }
    catch (const std::bad_alloc&)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI BridgeRemoveClipboardFormatListener(HWND window)
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    const auto listener = std::find(g_clipboardListeners.begin(), g_clipboardListeners.end(), window);
    if (listener == g_clipboardListeners.end())
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    g_clipboardListeners.erase(listener);
    return TRUE;
}
HWND WINAPI BridgeSetClipboardViewer(HWND window) { return BridgeIsWindow(window) ? nullptr : nullptr; }
BOOL WINAPI BridgeChangeClipboardChain(HWND remove, HWND) { return BridgeIsWindow(remove); }

HMONITOR WINAPI BridgeMonitorFromPoint(POINT point, DWORD flags)
{
    RECT screen{ 0, 0, GuestMetrics::CurrentScreenWidth(), GuestMetrics::CurrentScreenHeight() };
    return BridgePtInRect(&screen, point) || flags != MONITOR_DEFAULTTONULL
        ? reinterpret_cast<HMONITOR>(static_cast<ULONG_PTR>(1)) : nullptr;
}

HMONITOR WINAPI BridgeMonitorFromRect(const RECT* rect, DWORD flags)
{
    if (!rect) return nullptr;
    RECT intersection{};
    RECT screen{ 0, 0, GuestMetrics::CurrentScreenWidth(), GuestMetrics::CurrentScreenHeight() };
    return BridgeIntersectRect(&intersection, rect, &screen) || flags != MONITOR_DEFAULTTONULL
        ? reinterpret_cast<HMONITOR>(static_cast<ULONG_PTR>(1)) : nullptr;
}

BOOL WINAPI BridgeEnumDisplayMonitors(HDC dc, const RECT* clip, GuestMonitorEnumProc callback, LPARAM parameter)
{
    if (!callback) return FALSE;
    RECT screen{ 0, 0, GuestMetrics::CurrentScreenWidth(), GuestMetrics::CurrentScreenHeight() };
    if (clip)
    {
        RECT intersection{};
        if (!BridgeIntersectRect(&intersection, &screen, clip)) return TRUE;
        screen = intersection;
    }
    __try { return callback(reinterpret_cast<HMONITOR>(static_cast<ULONG_PTR>(1)), dc, &screen, parameter); }
    __except (EXCEPTION_EXECUTE_HANDLER) { BridgeSetLastError(ERROR_EXCEPTION_IN_SERVICE); return FALSE; }
}

BOOL WINAPI BridgeSystemParametersInfoA(UINT action, UINT parameter, PVOID value, UINT flags)
{
    if (action == 0x001fu) return QueryGuestIconTitleFont(value, true);
    return BridgeSystemParametersInfoW(action, parameter, value, flags);
}

int WINAPI BridgeGetKeyNameTextW(LONG parameter, LPWSTR output, int capacity)
{
    if (!output || capacity <= 0) return 0;
    output[0] = 0;
    const UINT scan = (static_cast<UINT>(parameter) >> 16) & 0xff;
    if (!scan || capacity == 1) return 0;
    // A few hosts expose USER32 exports that return ERROR_CALL_NOT_IMPLEMENTED.
    // A successful name lookup needs no HWND, layout handle or guest callback.
    using NativeName = int (WINAPI*)(LONG, LPWSTR, int);
    const DWORD saved = ::GetLastError();
    static const NativeName native = []() -> NativeName {
        HMODULE user = nullptr;
        if (!::GetModuleHandleExW(0, L"user32.dll", &user)) return nullptr;
        auto query = reinterpret_cast<NativeName>(::GetProcAddress(user, "GetKeyNameTextW"));
        wchar_t probe[32]{};
        if (query && query(0x001d0000, probe, 32) > 0 && probe[0]) return query;
        ::FreeLibrary(user);
        return nullptr;
    }();
    const int length = native ? native(parameter, output, capacity) : 0;
    ::SetLastError(saved);
    if (length > 0 && length < capacity && output[0]) return length;
    const bool extended = (parameter & 0x01000000) != 0;
    const UINT key = BridgeMapVirtualKeyW(scan | (extended ? 0xe000u : 0u),
        (parameter & 0x02000000) ? 1 : 3);
    struct Key { UINT code; LPCWSTR name; };
    static const Key keys[] = {
        {VK_CONTROL,L"Ctrl"},{VK_LCONTROL,L"Ctrl"},{VK_RCONTROL,L"Right Ctrl"},
        {VK_SHIFT,L"Shift"},{VK_LSHIFT,L"Shift"},{VK_RSHIFT,L"Right Shift"},
        {VK_MENU,L"Alt"},{VK_LMENU,L"Alt"},{VK_RMENU,L"Right Alt"},
        {VK_BACK,L"Backspace"},{VK_ESCAPE,L"Esc"},{VK_TAB,L"Tab"},{VK_RETURN,L"Enter"},
        {VK_SPACE,L"Space"},{VK_PRIOR,L"Page Up"},{VK_NEXT,L"Page Down"},{VK_END,L"End"},
        {VK_HOME,L"Home"},{VK_INSERT,L"Insert"},{VK_DELETE,L"Delete"},{VK_CAPITAL,L"Caps Lock"},
        {VK_LEFT,L"Left"},{VK_RIGHT,L"Right"},{VK_DOWN,L"Down"},{VK_UP,L"Up"},
        {VK_NUMLOCK,L"Num Lock"},{VK_SCROLL,L"Scroll Lock"},{VK_LWIN,L"Left Windows"},
        {VK_RWIN,L"Right Windows"},{VK_APPS,L"Application"}
    };
    wchar_t buffer[16]{};
    LPCWSTR text = buffer;
    if (key >= VK_F1 && key <= VK_F24)
        swprintf_s(buffer, L"F%u", key - VK_F1 + 1);
    else if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9)
        swprintf_s(buffer, L"Num %u", key - VK_NUMPAD0);
    else
    {
        buffer[0] = static_cast<wchar_t>(BridgeMapVirtualKeyW(key, 2));
        for (const auto& item : keys)
            if (item.code == key) { text = item.name; break; }
    }
    const auto count = (std::min)(wcslen(text), static_cast<size_t>(capacity - 1));
    std::copy_n(text, count, output);
    output[count] = 0;
    return static_cast<int>(count);
}

HWND WINAPI BridgeGetDesktopWindow()
{
    return CurrentManagerOrFail() ? GuestWindowManager::DesktopHandle() : nullptr;
}

HDC WINAPI BridgeGetWindowDC(HWND window) { return BridgeGetDC(window); }
HDC WINAPI BridgeGetDCEx(HWND window, HRGN, DWORD) { return BridgeGetDC(window); }

BOOL WINAPI BridgeValidateRect(HWND window, const RECT* rect)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->ValidateGuestRect(window, rect, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeGetUpdateRect(HWND window, RECT* update, BOOL erase)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->GetGuestUpdateRect(window, update, erase, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeInvalidateRgn(HWND window, HRGN region, BOOL erase)
{
    if (!region) return BridgeInvalidateRect(window, nullptr, erase);
    MiniGdi::Region geometry;
    if (!BridgeCopyRegion(region, &geometry))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->InvalidateGuestRegion(window, geometry, erase, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeValidateRgn(HWND window, HRGN region)
{
    if (!region) return BridgeValidateRect(window, nullptr);
    MiniGdi::Region geometry;
    if (!BridgeCopyRegion(region, &geometry))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->ValidateGuestRegion(window, geometry, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeRedrawWindow(HWND window, const RECT* update, HRGN region, UINT flags)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    if (!window)
    {
        // The bridge has no guest desktop HWND. Match the useful Win32 effect:
        // apply a whole-client redraw to every virtual window.
        if ((flags & RDW_INVALIDATE) != 0)
            return manager->InvalidateGuestRect(nullptr, update,
                (flags & RDW_ERASE) != 0, nullptr);
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    }

    bool regionEmpty = false;
    const RECT* damage = update;
    MiniGdi::Region regionGeometry;
    if (region)
    {
        if (!BridgeCopyRegion(region, &regionGeometry))
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        regionEmpty = regionGeometry.Empty();
        damage = nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    if ((flags & RDW_INVALIDATE) != 0 && !regionEmpty)
    {
        const BOOL result = region
            ? manager->InvalidateGuestRegion(window, regionGeometry, (flags & RDW_ERASE) != 0, &error)
            : manager->InvalidateGuestRect(window, damage, (flags & RDW_ERASE) != 0, &error);
        if (!result) goto Failure;
    }
    if ((flags & RDW_VALIDATE) != 0 && !regionEmpty)
    {
        const BOOL result = region
            ? manager->ValidateGuestRegion(window, regionGeometry, &error)
            : manager->ValidateGuestRect(window, damage, &error);
        if (!result) goto Failure;
    }
    if ((flags & RDW_NOERASE) != 0 &&
        !manager->SetGuestErasePending(window, FALSE, &error))
        goto Failure;
    if ((flags & RDW_INTERNALPAINT) != 0 &&
        !manager->SetGuestInternalPaint(window, TRUE, &error))
        goto Failure;
    if ((flags & RDW_NOINTERNALPAINT) != 0 &&
        !manager->SetGuestInternalPaint(window, FALSE, &error))
        goto Failure;

    if ((flags & (RDW_ALLCHILDREN | RDW_NOCHILDREN)) == RDW_ALLCHILDREN)
    {
        POINT parentOrigin{};
        manager->GetGuestClientOrigin(window, &parentOrigin, nullptr);
        for (HWND child : manager->SnapshotGuestWindows(window, true))
        {
            MiniGdi::Region childDamage;
            bool hasSpecificDamage = false;
            if (region || update)
            {
                childDamage = region ? regionGeometry : MiniGdi::RectRegion(
                    { update->left, update->top, update->right, update->bottom });
                POINT childOrigin{};
                manager->GetGuestClientOrigin(child, &childOrigin, nullptr);
                const int offsetX = parentOrigin.x - childOrigin.x;
                const int offsetY = parentOrigin.y - childOrigin.y;
                for (MiniGdi::Rect& rect : childDamage.rectangles)
                {
                    rect.left += offsetX;
                    rect.right += offsetX;
                    rect.top += offsetY;
                    rect.bottom += offsetY;
                }
                hasSpecificDamage = true;
            }
            if ((flags & RDW_INVALIDATE) != 0)
            {
                if (hasSpecificDamage)
                    manager->InvalidateGuestRegion(child, childDamage,
                        (flags & RDW_ERASE) != 0, nullptr);
                else
                    manager->InvalidateGuestRect(child, nullptr,
                        (flags & RDW_ERASE) != 0, nullptr);
            }
            if ((flags & RDW_VALIDATE) != 0)
            {
                if (hasSpecificDamage) manager->ValidateGuestRegion(child, childDamage, nullptr);
                else manager->ValidateGuestRect(child, nullptr, nullptr);
            }
            if ((flags & RDW_NOERASE) != 0)
                manager->SetGuestErasePending(child, FALSE, nullptr);
            if ((flags & RDW_INTERNALPAINT) != 0)
                manager->SetGuestInternalPaint(child, TRUE, nullptr);
            if ((flags & RDW_NOINTERNALPAINT) != 0)
                manager->SetGuestInternalPaint(child, FALSE, nullptr);
        }
    }

    if ((flags & RDW_UPDATENOW) != 0)
    {
        if (!manager->UpdateGuestWindow(window, &error)) goto Failure;
        if ((flags & (RDW_ALLCHILDREN | RDW_NOCHILDREN)) == RDW_ALLCHILDREN)
            for (HWND child : manager->SnapshotGuestWindows(window, true))
                manager->UpdateGuestWindow(child, nullptr);
    }
    else if ((flags & RDW_ERASENOW) != 0)
    {
        // Erase only. Keep the update region pending for the next WM_PAINT.
        manager->GetGuestUpdateRegion(window, nullptr, TRUE, &error);
        if (error != ERROR_SUCCESS) goto Failure;
        if ((flags & (RDW_ALLCHILDREN | RDW_NOCHILDREN)) == RDW_ALLCHILDREN)
            for (HWND child : manager->SnapshotGuestWindows(window, true))
                manager->GetGuestUpdateRegion(child, nullptr, TRUE, nullptr);
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;

Failure:
    BridgeSetLastError(error);
    return FALSE;
}

void WINAPI BridgeNotifyWinEvent(DWORD, HWND, LONG, LONG) {}

HANDLE WINAPI BridgeBeginDeferWindowPos(int count)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HANDLE batch = manager->BeginGuestDeferWindowPos(count, &error);
    if (!batch) BridgeSetLastError(error);
    return batch;
}

HANDLE WINAPI BridgeDeferWindowPos(HANDLE handle, HWND window, HWND after, int x, int y,
    int width, int height, UINT flags)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HANDLE batch = manager->DeferGuestWindowPos(handle, window, after, x, y, width, height, flags, &error);
    if (!batch) BridgeSetLastError(error);
    return batch;
}

BOOL WINAPI BridgeEndDeferWindowPos(HANDLE handle)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (manager->EndGuestDeferWindowPos(handle, &error)) return TRUE;
    BridgeSetLastError(error);
    return FALSE;
}

struct GuestHookRecord final
{
    ULONG_PTR token = 0;
    int type = 0;
    GuestHookProc procedure = nullptr;
    HINSTANCE module = nullptr;
    DWORD threadId = 0;
};

struct GuestHookDispatchFrame final
{
    std::vector<GuestHookRecord> chain;
    size_t next = 0;
    int code = 0;
    WPARAM wParam = 0;
    LPARAM lParam = 0;
    GuestHookDispatchFrame* previous = nullptr;
};

std::mutex g_hookLock;
ULONG_PTR g_nextHook = 0x7fff9000;
std::unordered_map<ULONG_PTR, GuestHookRecord> g_hooks;
thread_local GuestHookDispatchFrame* g_hookDispatchFrame = nullptr;

LRESULT InvokeNextGuestHook(GuestHookDispatchFrame* frame)
{
    if (!frame || frame->next >= frame->chain.size()) return 0;
    const GuestHookRecord record = frame->chain[frame->next++];
    DWORD exceptionCode = ERROR_SUCCESS;
    const LRESULT result = InvokeGuestHookProcedure(record.procedure,
        frame->code, frame->wParam, frame->lParam, &exceptionCode);
    if (exceptionCode != ERROR_SUCCESS)
    {
        RuntimeDiagnostics::Record(
            L"GUEST HOOK EXCEPTION: code " +
            std::to_wstring(static_cast<unsigned long>(exceptionCode)) +
            L", hook " + std::to_wstring(record.type) + L".");
    }
    return result;
}

LRESULT InvokeGuestHookChain(int hookType, int code, WPARAM wParam,
    LPARAM lParam, DWORD targetThreadId)
{
    GuestHookDispatchFrame frame;
    frame.code = code;
    frame.wParam = wParam;
    frame.lParam = lParam;
    {
        std::lock_guard<std::mutex> guard(g_hookLock);
        for (const auto& entry : g_hooks)
        {
            const GuestHookRecord& hook = entry.second;
            if (hook.type == hookType &&
                (hook.threadId == 0 || hook.threadId == targetThreadId))
                frame.chain.push_back(hook);
        }
    }
    // Windows calls the most recently installed matching hook first.
    std::sort(frame.chain.begin(), frame.chain.end(),
        [](const GuestHookRecord& left, const GuestHookRecord& right)
        { return left.token > right.token; });
    frame.previous = g_hookDispatchFrame;
    g_hookDispatchFrame = &frame;
    const LRESULT result = InvokeNextGuestHook(&frame);
    g_hookDispatchFrame = frame.previous;
    return result;
}

void ResetGuestHookState()
{
    std::lock_guard<std::mutex> guard(g_hookLock);
    g_hooks.clear();
    g_nextHook = 0x7fff9000;
    g_hookDispatchFrame = nullptr;
}

HANDLE WINAPI BridgeSetWindowsHookExW(int type, GuestHookProc procedure,
    HINSTANCE module, DWORD threadId)
{
    if (!procedure) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    std::lock_guard<std::mutex> guard(g_hookLock);
    const ULONG_PTR token = ++g_nextHook;
    GuestHookRecord record;
    record.token = token;
    record.type = type;
    record.procedure = procedure;
    record.module = module;
    record.threadId = threadId;
    g_hooks[token] = record;
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HANDLE>(token);
}

BOOL WINAPI BridgeUnhookWindowsHookEx(HANDLE hook)
{
    std::lock_guard<std::mutex> guard(g_hookLock);
    const BOOL removed = g_hooks.erase(reinterpret_cast<ULONG_PTR>(hook)) != 0;
    BridgeSetLastError(removed ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
    return removed;
}

LRESULT WINAPI BridgeCallNextHookEx(HANDLE, int, WPARAM, LPARAM)
{
    return InvokeNextGuestHook(g_hookDispatchFrame);
}

struct GuestScrollState final
{
    int minimum = 0;
    int maximum = 100;
    UINT page = 0;
    int position = 0;
    int trackPosition = 0;
    bool visible = true;
};
std::mutex g_scrollLock;
std::unordered_map<ULONG_PTR, std::array<GuestScrollState, 2>> g_scrollStates;

int ScrollIndex(int bar) { return bar == SB_VERT ? 1 : 0; }

int WINAPI BridgeSetScrollInfo(HWND window, int bar, const GuestScrollInfo* source, BOOL redraw)
{
    if (!BridgeIsWindow(window) || !source || source->cbSize < sizeof(GuestScrollInfo) ||
        (bar != SB_HORZ && bar != SB_VERT && bar != SB_CTL))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    int result = 0;
    {
        std::lock_guard<std::mutex> guard(g_scrollLock);
        auto& state = g_scrollStates[reinterpret_cast<ULONG_PTR>(window)][ScrollIndex(bar)];
        if (source->fMask & SIF_RANGE) { state.minimum = source->nMin; state.maximum = (std::max)(source->nMin, source->nMax); }
        if (source->fMask & SIF_PAGE) state.page = source->nPage;
        if (source->fMask & SIF_POS) state.position = source->nPos;
        if (source->fMask & SIF_TRACKPOS) state.trackPosition = source->nTrackPos;
        const int maximumPosition = state.page > 0
            ? (std::max)(state.minimum, state.maximum - static_cast<int>(state.page) + 1)
            : state.maximum;
        state.position = (std::max)(state.minimum, (std::min)(state.position, maximumPosition));
        result = state.position;
    }
    if (bar == SB_CTL) BridgeSendMessageW(window, 0x00e0u, static_cast<WPARAM>(result), redraw);
    else if (redraw) BridgeInvalidateRect(window, nullptr, FALSE);
    BridgeSetLastError(ERROR_SUCCESS);
    return result;
}

BOOL WINAPI BridgeGetScrollInfo(HWND window, int bar, GuestScrollInfo* target)
{
    if (!BridgeIsWindow(window) || !target || target->cbSize < sizeof(GuestScrollInfo) ||
        (bar != SB_HORZ && bar != SB_VERT && bar != SB_CTL))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_scrollLock);
    const auto found = g_scrollStates.find(reinterpret_cast<ULONG_PTR>(window));
    const GuestScrollState state = found == g_scrollStates.end()
        ? GuestScrollState{} : found->second[ScrollIndex(bar)];
    if (target->fMask & SIF_RANGE) { target->nMin = state.minimum; target->nMax = state.maximum; }
    if (target->fMask & SIF_PAGE) target->nPage = state.page;
    if (target->fMask & SIF_POS) target->nPos = state.position;
    if (target->fMask & SIF_TRACKPOS) target->nTrackPos = state.trackPosition;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

int WINAPI BridgeGetScrollPos(HWND window, int bar)
{
    GuestScrollInfo info{};
    info.cbSize = sizeof(info); info.fMask = SIF_POS;
    return BridgeGetScrollInfo(window, bar, &info) ? info.nPos : 0;
}

BOOL WINAPI BridgeGetScrollRange(HWND window, int bar, LPINT minimum, LPINT maximum)
{
    GuestScrollInfo info{};
    info.cbSize = sizeof(info); info.fMask = SIF_RANGE;
    if (!BridgeGetScrollInfo(window, bar, &info)) return FALSE;
    if (minimum) *minimum = info.nMin;
    if (maximum) *maximum = info.nMax;
    return TRUE;
}

BOOL WINAPI BridgeSetScrollRange(HWND window, int bar, int minimum, int maximum, BOOL redraw)
{
    GuestScrollInfo info{};
    info.cbSize = sizeof(info); info.fMask = SIF_RANGE;
    info.nMin = minimum; info.nMax = maximum;
    BridgeSetScrollInfo(window, bar, &info, redraw);
    return BridgeGetLastError() == ERROR_SUCCESS;
}

BOOL WINAPI BridgeEnableScrollBar(HWND window, UINT bar, UINT flags)
{
    if (bar > SB_BOTH || flags > 3) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (bar == SB_CTL) return static_cast<BOOL>(BridgeSendMessageW(window, 0x00e4u, flags, 0));
    auto* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL changed = manager->EnableGuestScrollBar(window, static_cast<int>(bar), flags, &error);
    if (error) BridgeSetLastError(error);
    return changed;
}

BOOL WINAPI BridgeShowScrollBar(HWND window, int bar, BOOL show)
{
    if (!BridgeIsWindow(window)) return FALSE;
    std::lock_guard<std::mutex> guard(g_scrollLock);
    auto& states = g_scrollStates[reinterpret_cast<ULONG_PTR>(window)];
    if (bar == SB_BOTH) states[0].visible = states[1].visible = show != FALSE;
    else states[ScrollIndex(bar)].visible = show != FALSE;
    BridgeInvalidateRect(window, nullptr, FALSE);
    return TRUE;
}

int WINAPI BridgeScrollWindowEx(HWND window, int dx, int dy, const RECT* scroll, const RECT* clip,
    HRGN updateRegion, RECT* updateRect, UINT flags) try
{
    constexpr UINT moveChildren = 1, invalidate = 2, erase = 4;
    auto* manager = CurrentManagerOrFail();
    RECT client{};
    if (!manager || !BridgeGetClientRect(window, &client)) return ERROR;
    const MiniGdi::Rect bounds{client.left, client.top, client.right, client.bottom};
    auto restrictToClient = [&bounds](const RECT* r) {
        if (!r) return bounds;
        if (r->right <= r->left || r->bottom <= r->top) return MiniGdi::Rect{};
        return MiniGdi::IntersectRect(bounds, {r->left, r->top, r->right, r->bottom});
    };
    const auto source = restrictToClient(scroll);
    const auto targetClip = restrictToClient(clip);
    auto shift = [](int position, int delta) {
        const auto sum = static_cast<long long>(position) + delta;
        return static_cast<int>((std::clamp)(sum, static_cast<long long>(INT_MIN),
            static_cast<long long>(INT_MAX)));
    };
    const MiniGdi::Rect moved{shift(source.left, dx), shift(source.top, dy),
        shift(source.right, dx), shift(source.bottom, dy)};
    const auto destination = MiniGdi::IntersectRect(moved, targetClip);
    auto dirty = MiniGdi::SubtractRegion(MiniGdi::RectRegion(MiniGdi::IntersectRect(source, targetClip)),
        MiniGdi::RectRegion(destination));
    if ((dx || dy) && !destination.Empty() && !source.Empty())
    {
        MiniGdi::Region pending;
        DWORD error = ERROR_SUCCESS;
        manager->GetGuestUpdateRegion(window, &pending, FALSE, &error);
        const auto affected = MiniGdi::RectRegion(destination);
        HDC dc = BridgeGetDC(window);
        if (!dc) return ERROR;
        const BOOL copied = BridgeBitBlt(dc, destination.left, destination.top,
            destination.right - destination.left, destination.bottom - destination.top,
            dc, destination.left - dx, destination.top - dy, GuestAbi::RasterOpSrcCopy);
        BridgeReleaseDC(window, dc);
        if (!copied) return ERROR;
        if (!pending.Empty())
        {
            auto translated = MiniGdi::IntersectRegion(pending, MiniGdi::RectRegion(source));
            for (auto& r : translated.rectangles)
                r = {shift(r.left, dx), shift(r.top, dy), shift(r.right, dx), shift(r.bottom, dy)};
            translated = MiniGdi::IntersectRegion(translated, affected);
            if (!translated.Empty()) manager->InvalidateGuestRegion(window, translated, FALSE, nullptr);
            dirty = MiniGdi::UnionRegion(dirty, translated);
        }
    }
    if ((flags & moveChildren) && (dx || dy))
    {
        for (HWND child : manager->SnapshotGuestWindows(window, false))
        {
            RECT r{};
            if (!BridgeGetWindowRect(child, &r)) continue;
            BridgeMapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&r), 2);
            if (scroll && MiniGdi::IntersectRect(source, {r.left, r.top, r.right, r.bottom}).Empty()) continue;
            BridgeSetWindowPos(child, nullptr, shift(r.left, dx), shift(r.top, dy), 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    if ((flags & invalidate) && !dirty.Empty())
        manager->InvalidateGuestRegion(window, dirty, (flags & erase) != 0, nullptr);
    if (updateRegion && !BridgeAssignRegion(updateRegion, dirty))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    if (updateRect)
    {
        const auto box = dirty.Bounds();
        const RECT out{box.left, box.top, box.right, box.bottom};
        if (!CopyUser32Value(&out, updateRect))
        {
            BridgeSetLastError(ERROR_NOACCESS);
            return ERROR;
        }
    }
    return dirty.Empty() ? NULLREGION : dirty.rectangles.size() == 1 ? SIMPLEREGION : COMPLEXREGION;
}
catch (const std::bad_alloc&)
{
    BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return ERROR;
}

BOOL WINAPI BridgeScrollWindow(HWND window, int dx, int dy, const RECT* scroll, const RECT* clip)
{
    return BridgeScrollWindowEx(window, dx, dy, scroll, clip, nullptr, nullptr,
        scroll ? 6u : 7u) != ERROR;
}

BOOL WINAPI BridgeSetLayeredWindowAttributes(HWND window, COLORREF, BYTE, DWORD)
{
    return BridgeIsWindow(window);
}

std::atomic<ULONG_PTR> g_lockedUpdateWindow{ 0 };
BOOL WINAPI BridgeLockWindowUpdate(HWND window)
{
    const ULONG_PTR requested = reinterpret_cast<ULONG_PTR>(window);
    if (!requested) { g_lockedUpdateWindow.store(0); return TRUE; }
    ULONG_PTR expected = 0;
    return g_lockedUpdateWindow.compare_exchange_strong(expected, requested) || expected == requested;
}

BOOL WINAPI BridgeFlashWindowEx(GuestFlashWindowInfo* info)
{
    return info && info->cbSize >= sizeof(GuestFlashWindowInfo) && BridgeIsWindow(info->hwnd);
}

INT_PTR WINAPI BridgeDialogBoxIndirectParamW(HINSTANCE instance, const void* data,
    HWND parent, DLGPROC procedure, LPARAM parameter)
{
    return ShowGuestDialogFromTemplate(instance, data, parent, procedure, parameter,
        true, nullptr);
}

HWND WINAPI BridgeCreateDialogIndirectParamW(HINSTANCE instance, const void* data,
    HWND parent, DLGPROC procedure, LPARAM parameter)
{
    HWND created = nullptr;
    const INT_PTR result = ShowGuestDialogFromTemplate(instance, data, parent, procedure,
        parameter, false, &created);
    return result < 0 ? nullptr : created;
}

INT_PTR WINAPI BridgeDialogBoxIndirectParamA(HINSTANCE instance, const void* data,
    HWND parent, DLGPROC procedure, LPARAM parameter)
{
    return BridgeDialogBoxIndirectParamW(instance, data, parent, procedure, parameter);
}

HWND WINAPI BridgeCreateDialogIndirectParamA(HINSTANCE instance, const void* data,
    HWND parent, DLGPROC procedure, LPARAM parameter)
{
    return BridgeCreateDialogIndirectParamW(instance, data, parent, procedure, parameter);
}

GuestMenuItemInfoW LegacyMenuItem(UINT flags, UINT_PTR identifier, LPCWSTR text)
{
    GuestMenuItemInfoW info{};
    info.cbSize = sizeof(info);
    info.fMask = kMiimId | kMiimFtype | kMiimState | kMiimSubmenu | kMiimBitmap | kMiimString;
    info.wID = (flags & MF_POPUP) ? 0 : static_cast<UINT>(identifier);
    info.fType = flags;
    info.fState = flags & (kMfGrayed | kMfDisabled | kMfChecked | kMfHighlighted | kMfDefault);
    if (flags & MF_POPUP) info.hSubMenu = reinterpret_cast<HMENU>(identifier);
    if (flags & MF_OWNERDRAW)
    {
        info.fMask |= kMiimData;
        info.dwItemData = reinterpret_cast<ULONG_PTR>(text);
    }
    else if (flags & MF_BITMAP)
        info.hbmpItem = reinterpret_cast<HBITMAP>(const_cast<LPWSTR>(text));
    else if (!(flags & MF_SEPARATOR))
    {
        info.dwTypeData = const_cast<LPWSTR>(text);
        info.cch = text ? static_cast<UINT>(wcslen(text)) : 0;
    }
    return info;
}

BOOL WINAPI BridgeInsertMenuW(HMENU menu, UINT item, UINT flags, UINT_PTR identifier, LPCWSTR text)
{
    const auto info = LegacyMenuItem(flags, identifier, text);
    return BridgeInsertMenuItemW(menu, item, (flags & MF_BYPOSITION) != 0, &info);
}

BOOL WINAPI BridgeModifyMenuW(HMENU menu, UINT item, UINT flags, UINT_PTR identifier, LPCWSTR text)
{
    const auto info = LegacyMenuItem(flags, identifier, text);
    return BridgeSetMenuItemInfoW(menu, item, (flags & MF_BYPOSITION) != 0, &info);
}

BOOL WINAPI BridgeInsertMenuA(HMENU menu, UINT item, UINT flags, UINT_PTR identifier, LPCSTR text)
{
    if (flags & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR))
        return BridgeInsertMenuW(menu, item, flags, identifier, reinterpret_cast<LPCWSTR>(text));
    const auto wide = AnsiToWide(text);
    return BridgeInsertMenuW(menu, item, flags, identifier, text ? wide.c_str() : nullptr);
}

BOOL WINAPI BridgeModifyMenuA(HMENU menu, UINT item, UINT flags, UINT_PTR identifier, LPCSTR text)
{
    if (flags & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR))
        return BridgeModifyMenuW(menu, item, flags, identifier, reinterpret_cast<LPCWSTR>(text));
    const auto wide = AnsiToWide(text);
    return BridgeModifyMenuW(menu, item, flags, identifier, text ? wide.c_str() : nullptr);
}

int WINAPI BridgeGetMenuStringA(HMENU menu, UINT item, LPSTR text, int count, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    auto source = FindMenuLocked(menu);
    const auto entry = source ? FindMenuItemLocked(*source, item, (flags & kMfByPosition) != 0) : nullptr;
    if (!entry)
    {
        if (text && count > 0) text[0] = '\0';
        BridgeSetLastError(source ? ERROR_MENU_ITEM_NOT_FOUND : ERROR_INVALID_MENU_HANDLE);
        return 0;
    }
    if (text && count > 0) return WideToAnsi(entry->text.c_str(), text, count);
    const int required = BridgeWideCharToMultiByte(CP_ACP, 0, entry->text.c_str(), -1,
        nullptr, 0, nullptr, nullptr);
    return required ? required - 1 : 0;
}

HMENU WINAPI BridgeLoadMenuA(HINSTANCE instance, LPCSTR resource)
{
    std::wstring decoded;
    return BridgeLoadMenuW(instance, AnsiIdentifierToWide(resource, decoded));
}

BOOL WINAPI BridgeSetMenuItemBitmaps(HMENU menu, UINT item, UINT flags, HBITMAP unchecked, HBITMAP checked)
{
    GuestMenuItemInfoW info{};
    info.cbSize = sizeof(info); info.fMask = kMiimCheckmarks;
    info.hbmpUnchecked = unchecked; info.hbmpChecked = checked;
    return BridgeSetMenuItemInfoW(menu, item, (flags & MF_BYPOSITION) != 0, &info);
}

int WINAPI BridgeToAscii(UINT virtualKey, UINT, const BYTE* state, LPWORD characters, UINT)
{
    if (!characters) return 0;
    UINT character = BridgeMapVirtualKeyW(virtualKey, 2);
    if (!character) return 0;
    if (character >= L'A' && character <= L'Z' && (!state || (state[VK_SHIFT] & 0x80) == 0))
        character = static_cast<UINT>(towlower(static_cast<wchar_t>(character)));
    characters[0] = static_cast<WORD>(character);
    return 1;
}

HANDLE WINAPI BridgeCreateAcceleratorTableW(GuestAccel* entries, int count)
{
    if (!entries || count <= 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    try
    {
        HANDLE table = StoreAcceleratorTable(std::vector<GuestAccel>(entries, entries + count));
        BridgeSetLastError(table ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
        return table;
    }
    catch (...) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

HANDLE WINAPI BridgeCreateAcceleratorTableA(GuestAccel* entries, int count)
{
    return BridgeCreateAcceleratorTableW(entries, count);
}

BOOL WINAPI BridgeDestroyAcceleratorTable(HANDLE table)
{
    std::lock_guard<std::mutex> guard(g_acceleratorLock);
    if (!table || g_accelerators.erase(reinterpret_cast<ULONG_PTR>(table)) == 0)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

int WINAPI BridgeCopyAcceleratorTableW(HANDLE table, GuestAccel* destination, int count)
{
    const auto source = FindAcceleratorTable(table);
    if (!source) { BridgeSetLastError(1403u); return 0; }
    if (!destination || count == 0)
        return static_cast<int>((std::min)(source->entries.size(),
            static_cast<size_t>((std::numeric_limits<int>::max)())));
    if (count < 0) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    const size_t copied = (std::min)(source->entries.size(), static_cast<size_t>(count));
    memcpy(destination, source->entries.data(), copied * sizeof(GuestAccel));
    BridgeSetLastError(ERROR_SUCCESS);
    return static_cast<int>(copied);
}

int WINAPI BridgeCopyAcceleratorTableA(HANDLE table, GuestAccel* destination, int count)
{
    return BridgeCopyAcceleratorTableW(table, destination, count);
}

BOOL WINAPI BridgeGetComboBoxInfo(HWND window, GuestComboBoxInfo* info)
{
    if (!info || info->cbSize < sizeof(GuestComboBoxInfo) || !BridgeIsWindow(window)) return FALSE;
    RECT client{};
    if (!BridgeGetClientRect(window, &client)) return FALSE;
    info->rcItem = client;
    info->rcButton = client;
    info->rcButton.left = (std::max)(client.left, client.right - BridgeGetSystemMetrics(SM_CXVSCROLL));
    info->stateButton = 0;
    info->hwndCombo = window;
    info->hwndItem = nullptr;
    info->hwndList = nullptr;
    return TRUE;
}

BOOL WINAPI BridgeGetMenuBarInfo(HWND window, LONG objectId, LONG itemId, GuestMenuBarInfo* info)
{
    if (!info || info->cbSize < sizeof(GuestMenuBarInfo) || !BridgeIsWindow(window) ||
        objectId != OBJID_MENU) return FALSE;
    RECT client{};
    if (!BridgeGetClientRect(window, &client)) return FALSE;
    POINT origin{};
    BridgeClientToScreen(window, &origin);
    info->rcBar = { origin.x, origin.y, origin.x + client.right,
        origin.y + GuestMetrics::MenuHeight };
    info->hMenu = BridgeGetMenu(window);
    info->hwndMenu = window;
    info->fBarFocused = BridgeGetFocus() == window;
    info->fFocused = itemId > 0 ? TRUE : FALSE;
    return info->hMenu != nullptr;
}

int ReadWindowShape(HWND window, HRGN destination, RECT* bounds) try
{
    auto* manager = CurrentManagerOrFail();
    if (!manager) return ERROR;
    DWORD error = ERROR_SUCCESS;
    MiniGdi::Region shape;
    if (!manager->GetGuestWindowRegion(window, shape, &error))
    {
        if (error) BridgeSetLastError(error);
        return ERROR;
    }
    if (bounds)
    {
        const auto box = shape.Bounds();
        *bounds = {box.left, box.top, box.right, box.bottom};
    }
    else if (!BridgeAssignRegion(destination, shape))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    return shape.Empty() ? NULLREGION : shape.rectangles.size() == 1 ? SIMPLEREGION : COMPLEXREGION;
}
catch (...) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return ERROR; }

int WINAPI BridgeGetWindowRgn(HWND window, HRGN region)
{
    return ReadWindowShape(window, region, nullptr);
}

int WINAPI BridgeGetWindowRgnBox(HWND window, RECT* bounds)
{
    if (!bounds) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
    return ReadWindowShape(window, nullptr, bounds);
}

int WINAPI BridgeSetWindowRgn(HWND window, HRGN region, BOOL redraw) try
{
    auto* manager = CurrentManagerOrFail();
    if (!manager) return 0;
    MiniGdi::Region shape;
    if (region && !BridgeCopyRegion(region, &shape))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    DWORD error = ERROR_SUCCESS;
    if (!manager->SetGuestWindowRegion(window, region ? &shape : nullptr, redraw, &error))
    {
        BridgeSetLastError(error);
        return 0;
    }
    // SetWindowRgn transfers ownership only on success. The window retains
    // an immutable copy, not a reference to a mutable application handle.
    if (region) BridgeDeleteRegion(region);
    return 1;
}
catch (...) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }

int WINAPI BridgeGetUpdateRgn(HWND window, HRGN region, BOOL erase)
{
    if (!region)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return ERROR;
    MiniGdi::Region update;
    DWORD error = ERROR_SUCCESS;
    const BOOL dirty = manager->GetGuestUpdateRegion(window, &update, erase, &error);
    if (!dirty && error != ERROR_SUCCESS)
    {
        BridgeSetLastError(error);
        return ERROR;
    }
    if (!BridgeAssignRegion(region, update))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return !dirty ? NULLREGION :
        (update.rectangles.size() == 1 ? SIMPLEREGION : COMPLEXREGION);
}

int WINAPI BridgeExcludeUpdateRgn(HDC dc, HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !manager->IsGuestDc(dc))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    MiniGdi::Region update;
    DWORD error = ERROR_SUCCESS;
    const BOOL dirty = manager->GetGuestUpdateRegion(window, &update, FALSE, &error);
    if (error != ERROR_SUCCESS)
    {
        BridgeSetLastError(error);
        return ERROR;
    }

    if (dirty)
    {
        POINT windowOrigin{}, dcOrigin{};
        if (!manager->GetGuestClientOrigin(window, &windowOrigin, &error) ||
            !manager->GetGuestDcOrigin(dc, &dcOrigin, &error))
        {
            BridgeSetLastError(error);
            return ERROR;
        }
        const auto translate = [](int value, LONG from, LONG to)
        {
            const long long offset = static_cast<long long>(value) + from - to;
            return static_cast<int>((std::max)(static_cast<long long>((std::numeric_limits<int>::min)()),
                (std::min)(static_cast<long long>((std::numeric_limits<int>::max)()), offset)));
        };
        for (auto& rect : update.rectangles)
        {
            rect.left = translate(rect.left, windowOrigin.x, dcOrigin.x);
            rect.top = translate(rect.top, windowOrigin.y, dcOrigin.y);
            rect.right = translate(rect.right, windowOrigin.x, dcOrigin.x);
            rect.bottom = translate(rect.bottom, windowOrigin.y, dcOrigin.y);
        }
    }

    MiniGdi::Region clip;
    const MiniGdi::DcHandle guestDc = manager->GuestDcHandle(dc);
    if (!manager->Gdi().GetClipRegion(guestDc, &clip))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    if (dirty && !manager->Gdi().SetClipRegion(guestDc, MiniGdi::SubtractRegion(clip, update)))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    if (dirty && !manager->Gdi().GetClipRegion(guestDc, &clip))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return ERROR;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return clip.Empty() ? NULLREGION :
        (clip.rectangles.size() == 1 ? SIMPLEREGION : COMPLEXREGION);
}

void WINAPI BridgeMouseEvent(DWORD, DWORD, DWORD, DWORD, ULONG_PTR)
{
    // Host pointer events already enter through CoreWindow. Synthetic desktop
    // injection cannot escape the package and therefore intentionally has no
    // host-side effect.
}

HICON WINAPI BridgeCreateIconIndirect(GuestIconInfo* info)
{
    if (!info) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    MiniGdi::Surface* source = info->hbmColor
        ? manager->Gdi().GetBitmapSurface(FromGuestObject(info->hbmColor)) : nullptr;
    if (!source && info->hbmMask)
        source = manager->Gdi().GetBitmapSurface(FromGuestObject(info->hbmMask));
    if (!source) { BridgeSetLastError(ERROR_INVALID_HANDLE); return nullptr; }
    return StoreGuestIconPixels(*source);
}

BOOL WINAPI BridgeGetIconInfo(HICON icon, GuestIconInfo* info)
{
    if (!info) return FALSE;
    MiniGdi::Surface source;
    if (!CopyGuestIconPixels(icon, &source)) return FALSE;
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    const auto color = manager->Gdi().CreateBitmap(source.Width(), source.Height(), MiniGdi::Transparent);
    const auto mask = manager->Gdi().CreateBitmap(source.Width(), source.Height(), MiniGdi::OpaqueBlack);
    MiniGdi::Surface* target = manager->Gdi().GetBitmapSurface(color);
    if (color == MiniGdi::InvalidObject || mask == MiniGdi::InvalidObject || !target) return FALSE;
    target->Pixels() = source.Pixels();
    info->fIcon = TRUE;
    info->xHotspot = 0; info->yHotspot = 0;
    info->hbmColor = reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(color));
    info->hbmMask = reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(mask));
    return TRUE;
}

BOOL WINAPI BridgeUnregisterClassW(LPCWSTR className, HINSTANCE instance)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager ? manager->UnregisterGuestClass(className, instance, &error) : FALSE;
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI BridgeUnregisterClassA(LPCSTR className, HINSTANCE instance)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(className, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    return BridgeUnregisterClassW(converted, instance);
}

BOOL WINAPI BridgeWinHelpW(HWND, LPCWSTR, UINT, ULONG_PTR)
{
    BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

HWND WINAPI BridgeChildWindowFromPoint(HWND parent, POINT point)
{
    return BridgeChildWindowFromPointEx(parent, point, 0);
}

HMENU WINAPI BridgeGetSystemMenu(HWND window, BOOL revert)
{
    constexpr UINT ScSize = 0xf000u;
    constexpr UINT ScMove = 0xf010u;
    constexpr UINT ScMinimize = 0xf020u;
    constexpr UINT ScMaximize = 0xf030u;
    constexpr UINT ScClose = 0xf060u;
    constexpr UINT ScRestore = 0xf120u;
    if (!BridgeIsWindow(window))
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    HMENU duplicate = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        const ULONG_PTR key = reinterpret_cast<ULONG_PTR>(window);
        const auto found = g_systemMenus.find(key);
        if (revert)
        {
            if (found != g_systemMenus.end())
            {
                const HMENU removed = found->second;
                g_systemMenus.erase(found);
                RetireReleasedMenuLocked(removed);
            }
        }
        else if (found != g_systemMenus.end())
        {
            BridgeSetLastError(ERROR_SUCCESS);
            return found->second;
        }
    }
    if (revert)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return nullptr;
    }

    HMENU menu = BridgeCreatePopupMenu();
    if (!menu) return nullptr;
    const bool built =
        BridgeAppendMenuW(menu, MF_STRING, ScRestore, L"&Restore") &&
        BridgeAppendMenuW(menu, MF_STRING, ScMove, L"&Move") &&
        BridgeAppendMenuW(menu, MF_STRING, ScSize, L"&Size") &&
        BridgeAppendMenuW(menu, MF_STRING, ScMinimize, L"Mi&nimize") &&
        BridgeAppendMenuW(menu, MF_STRING, ScMaximize, L"Ma&ximize") &&
        BridgeAppendMenuW(menu, MF_SEPARATOR, 0, nullptr) &&
        BridgeAppendMenuW(menu, MF_STRING, ScClose, L"&Close\tAlt+F4");
    if (!built)
    {
        BridgeDestroyMenu(menu);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        if (!BridgeIsWindow(window))
        {
            RetireReleasedMenuLocked(menu);
            BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        const ULONG_PTR key = reinterpret_cast<ULONG_PTR>(window);
        const auto inserted = g_systemMenus.emplace(key, menu);
        if (!inserted.second)
        {
            HMENU existing = inserted.first->second;
            // Another guest thread won the lazy creation race.
            duplicate = menu;
            menu = existing;
        }
    }
    if (duplicate) BridgeDestroyMenu(duplicate);
    BridgeSetLastError(ERROR_SUCCESS);
    return menu;
}

UINT WINAPI BridgeRegisterWindowMessageW(LPCWSTR text)
{
    if (!text || !*text) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    std::wstring key(text);
    std::transform(key.begin(), key.end(), key.begin(), [](wchar_t value)
    {
        return static_cast<wchar_t>(towlower(value));
    });
    std::lock_guard<std::mutex> guard(g_registeredMessageLock);
    const auto found = g_registeredMessages.find(key);
    if (found != g_registeredMessages.end()) return found->second;
    if (g_nextRegisteredMessage > 0xffff) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    const UINT message = g_nextRegisteredMessage++;
    g_registeredMessages.emplace(std::move(key), message);
    return message;
}

UINT WINAPI BridgeRegisterWindowMessageA(LPCSTR text)
{
    const auto wide = AnsiToWide(text);
    return BridgeRegisterWindowMessageW(wide.c_str());
}

int WINAPI BridgeSetScrollPos(HWND window, int bar, int position, BOOL redraw)
{
    if (bar == SB_CTL)
        BridgeSendMessageW(window, 0x00e0u, static_cast<WPARAM>(position), redraw);
    else if (redraw)
        BridgeInvalidateRect(window, nullptr, FALSE);
    return 0;
}

HWND WINAPI BridgeCreateDialogParamW(
    HINSTANCE instance, LPCWSTR templateName, HWND parent,
    DLGPROC procedure, LPARAM parameter)
{
    HWND created = nullptr;
    const INT_PTR result = ShowGuestDialogFromResourceWithStyles(instance,
        templateName, parent, procedure, parameter, 0, 0, nullptr,
        false, &created);
    return result < 0 ? nullptr : created;
}

INT_PTR WINAPI BridgeDialogBoxParamA(HINSTANCE instance, LPCSTR templateName,
    HWND parent, DLGPROC procedure, LPARAM parameter)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(templateName, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return -1;
    }
    return BridgeDialogBoxParamW(instance, converted, parent, procedure, parameter);
}

HWND WINAPI BridgeCreateDialogParamA(HINSTANCE instance, LPCSTR templateName,
    HWND parent, DLGPROC procedure, LPARAM parameter)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(templateName, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeCreateDialogParamW(instance, converted, parent, procedure, parameter);
}

int WINAPI BridgeDrawTextExW(
    HDC dc, LPWSTR text, int count, LPRECT rect, UINT format, GuestDrawTextParams* parameters)
{
    if (parameters && parameters->cbSize >= sizeof(GuestDrawTextParams))
        parameters->uiLengthDrawn = count < 0 && text ? static_cast<UINT>(wcslen(text)) :
            static_cast<UINT>((std::max)(0, count));
    return BridgeDrawTextW(dc, text, count, rect, format);
}

HWND WINAPI BridgeGetAncestor(HWND window, UINT flags)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HWND ancestor = manager->GetGuestWindowAncestor(window, flags, &error);
    if (error) BridgeSetLastError(error);
    return ancestor;
}

HWND WINAPI BridgeFindWindowW(LPCWSTR className, LPCWSTR title)
{
    const DWORD savedError = BridgeGetLastError();
    const HWND result = BridgeFindWindowExW(nullptr, nullptr, className, title);
    BridgeSetLastError(savedError);
    return result;
}

HWND WINAPI BridgeFindWindowA(LPCSTR className, LPCSTR title)
{
    const DWORD savedError = BridgeGetLastError();
    const HWND result = BridgeFindWindowExA(nullptr, nullptr, className, title);
    BridgeSetLastError(savedError);
    return result;
}

BOOL WINAPI BridgeSetForegroundWindow(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager
        ? manager->SetGuestForegroundWindow(window, false, &error) : FALSE;
    BridgeSetLastError(error);
    return result;
}

HWINEVENTHOOK WINAPI BridgeSetWinEventHook(
    DWORD, DWORD, HMODULE, GuestWinEventProc, DWORD, DWORD, DWORD)
{
    return reinterpret_cast<HWINEVENTHOOK>(static_cast<ULONG_PTR>(1));
}

BOOL WINAPI BridgeUnhookWinEvent(HWINEVENTHOOK hook)
{
    return hook ? TRUE : FALSE;
}

LPWSTR WINAPI BridgeCharNextW(LPCWSTR text)
{
    if (!text) return nullptr;
    return const_cast<LPWSTR>(*text ? text + 1 : text);
}

HKL WINAPI BridgeGetKeyboardLayout(DWORD)
{
    return reinterpret_cast<HKL>(static_cast<ULONG_PTR>(0x04090409));
}

HWND WINAPI BridgeGetForegroundWindow()
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    return manager ? manager->GetGuestForegroundWindow() : nullptr;
}

BOOL WINAPI BridgeMessageBeep(UINT) { return TRUE; }
BOOL WINAPI BridgeIsIconic(HWND window)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const auto style = static_cast<DWORD>(manager->GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, &error));
    BridgeSetLastError(error);
    return (style & GuestAbi::WindowStyleMinimized) != 0;
}

HWND WINAPI BridgeSetActiveWindow(HWND window)
{
    const HWND previous = BridgeGetForegroundWindow();
    if (window) BridgeSetForegroundWindow(window);
    return previous;
}
}
