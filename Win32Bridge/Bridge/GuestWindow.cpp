#include "pch.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge/GuestKernel.h"
#include "Bridge/GuestCodePages.h"
#include "Bridge/GuestRuntime.h"
#include "Bridge/GuestModule.h"
#include "Bridge\\CommonControlsShims.h"
#include "Bridge\\ActivationContext.h"
#include "Bridge\\DialogResources.h"
#include "Bridge\\GuestWindow.h"
#include "Bridge\\Kernel32Shims.h"
#include "Bridge\\MouseInput.h"
#include "Bridge\\User32Shims.h"
#include "Bridge/GuestMetrics.h"
#include "Bridge/GDI/Gdi32Shims.h"
#include "Bridge/RuntimeDiagnostics.h"

#include <wrl.h>
#include <dxgi.h>
#include <windows.ui.xaml.media.dxinterop.h>
#include <windows.system.threading.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <exception>
#include <functional>
#include <limits>
#include <new>
#include <numeric>
#include <optional>
#include <unordered_set>
#include <vector>

using namespace Win32Bridge::Bridge;

using namespace Microsoft::WRL;
using namespace Platform;
using namespace Windows::Devices::Input;
using namespace Windows::Foundation;
using namespace Windows::Storage::Streams;
using namespace Windows::System;
using namespace Windows::System::Threading;
using namespace Windows::UI::Core;
using namespace Windows::UI::Input;
using namespace Windows::UI::Xaml;
using namespace Windows::UI::Xaml::Controls;
using namespace Windows::UI::Xaml::Media;
using namespace Windows::UI::Xaml::Media::Imaging;

namespace
{
    constexpr DWORD GuestExitException = 0xE0424242u;

    constexpr DWORD GroupBoxButtonStyle = 0x0007u;
    constexpr DWORD OwnerDrawStaticStyle = 0x000du;
    constexpr DWORD StaticTypeMask = 0x001fu;
    constexpr DWORD ButtonHorizontalAlignmentMask = 0x0300u;
    constexpr DWORD GuestIsmexSend = 0x00000001u;
    constexpr DWORD GuestIsmexNotify = 0x00000002u;
    constexpr DWORD GuestIsmexCallback = 0x00000004u;
    constexpr UINT HotKeyModifiers = MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN;
    constexpr UINT HotKeyNoRepeat = 0x4000u;
    constexpr UINT GuestHotKeyMessage = 0x0312u;

    UINT HotKeyScan(CorePhysicalKeyStatus status)
    {
        return (status.ScanCode & 0xffu) | (status.IsExtendedKey ? 0x100u : 0u);
    }

    // The UWP partition omits these desktop USER32 declarations, but hook
    // callbacks in an x64 guest still consume their documented binary layout.
    // Keep bridge-local names so the host SDK surface remains irrelevant.
    struct GuestMouseLowLevelHook final
    {
        POINT point;
        DWORD mouseData;
        DWORD flags;
        DWORD time;
        ULONG_PTR extraInformation;
    };
    struct GuestMouseHook final
    {
        POINT point;
        HWND window;
        UINT hitTestCode;
        ULONG_PTR extraInformation;
    };
    struct GuestKeyboardLowLevelHook final
    {
        DWORD virtualKey;
        DWORD scanCode;
        DWORD flags;
        DWORD time;
        ULONG_PTR extraInformation;
    };
    static_assert(sizeof(GuestMouseLowLevelHook) == 32,
        "MSLLHOOKSTRUCT x64 ABI drifted.");
    static_assert(sizeof(GuestMouseHook) == 32,
        "MOUSEHOOKSTRUCT x64 ABI drifted.");
    static_assert(sizeof(GuestKeyboardLowLevelHook) == 24,
        "KBDLLHOOKSTRUCT x64 ABI drifted.");
    constexpr DWORD GuestLowLevelKeyExtended = 0x00000001u;
    constexpr DWORD GuestLowLevelKeyAltDown = 0x00000020u;
    constexpr DWORD GuestLowLevelKeyUp = 0x00000080u;
    // WriteableBitmap exposes its storage through this documented internal
    // interface. The surface data never leaves the UWP app container.
    // IBufferByteAccess is the SDK COM interface behind WriteableBitmap's
    // PixelBuffer. Keep this UUID byte-for-byte aligned with robuffer.h:
    // querying a different interface can appear to succeed but returns an
    // unrelated vtable and, consequently, an invalid pixel address.
    struct __declspec(uuid("905a0fef-bc53-11df-8c49-001e4fc686da")) IBufferByteAccess : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE Buffer(unsigned char** value) = 0;
    };

    HRESULT CopyPixelsToBuffer(
        IBufferByteAccess* access,
        const void* source,
        size_t byteCount,
        DWORD* exceptionCode)
    {
        if (exceptionCode) *exceptionCode = ERROR_SUCCESS;
        if (!access || (!source && byteCount != 0)) return E_POINTER;
        __try
        {
            unsigned char* destination = nullptr;
            const HRESULT result = access->Buffer(&destination);
            if (FAILED(result)) return result;
            if (!destination || reinterpret_cast<ULONG_PTR>(destination) < 0x10000)
                return E_POINTER;
            if (byteCount != 0) memcpy(destination, source, byteCount);
            return S_OK;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (exceptionCode) *exceptionCode = GetExceptionCode();
            return E_FAIL;
        }
    }

    thread_local GuestWindowManager* g_currentGuestWindowManager = nullptr;
    thread_local unsigned g_ownerDataDisplayInfoDiagnostics = 0;
    thread_local unsigned g_listViewPopulationDiagnostics = 0;

    using SehInvocation = void(*)(void*);

    // The function containing __try must stay entirely native. C++/CX
    // tracking handles (^) need unwinding cleanup and are carried by the
    // call-context structs below, outside this SEH leaf.
    DWORD InvokeSehProtected(SehInvocation invocation, void* context)
    {
        __try
        {
            return InvokeCrtFunction<void>(nullptr, invocation, context) ? ERROR_SUCCESS : CrtGuestTerminationCode;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return GetExceptionCode();
        }
    }

    struct PointerInputCall final
    {
        GuestWindowManager* manager;
        PointerEventArgs^ args;
        UINT message;
    };

    struct WheelInputCall final
    {
        GuestWindowManager* manager;
        PointerEventArgs^ args;
    };

    struct KeyInputCall final
    {
        GuestWindowManager* manager;
        KeyEventArgs^ args;
        UINT message;
    };

    struct CharacterInputCall final
    {
        GuestWindowManager* manager;
        CharacterReceivedEventArgs^ args;
    };

    void SetWin32Error(DWORD* output, DWORD value)
    {
        if (output)
        {
            *output = value;
        }
    }

    // Window procedures are allowed to re-enter, but a malformed subclass
    // chain can route the same message back to the same procedure forever.
    // Keep this guard independent from comctl32's subclass bookkeeping: old
    // GWLP_WNDPROC subclasses and nested SendMessage calls do not necessarily
    // pass through DefSubclassProc.
    struct GuestWindowDispatchFrame final
    {
        HWND window = nullptr;
        UINT message = 0;
        GuestAbi::WndProc procedure = nullptr;
        GuestWindowDispatchFrame* previous = nullptr;
    };

    thread_local GuestWindowDispatchFrame* g_guestWindowDispatchFrame = nullptr;
    constexpr unsigned int MaximumGuestWindowDispatchDepth = 64;
    constexpr unsigned int MaximumRepeatedGuestWindowDispatch = 12;

    bool IsRunawayGuestWindowDispatch(
        HWND window,
        UINT message,
        GuestAbi::WndProc procedure)
    {
        unsigned int depth = 0;
        unsigned int repeated = 0;
        for (GuestWindowDispatchFrame* frame = g_guestWindowDispatchFrame;
            frame; frame = frame->previous)
        {
            ++depth;
            if (frame->window == window && frame->message == message &&
                frame->procedure == procedure)
            {
                ++repeated;
            }
        }
        return depth >= MaximumGuestWindowDispatchDepth ||
            repeated >= MaximumRepeatedGuestWindowDispatch;
    }

    class GuestWindowDispatchScope final
    {
    public:
        GuestWindowDispatchScope(
            HWND window,
            UINT message,
            GuestAbi::WndProc procedure)
        {
            m_frame.window = window;
            m_frame.message = message;
            m_frame.procedure = procedure;
            m_frame.previous = g_guestWindowDispatchFrame;
            g_guestWindowDispatchFrame = &m_frame;
        }

        ~GuestWindowDispatchScope()
        {
            g_guestWindowDispatchFrame = m_frame.previous;
        }

        GuestWindowDispatchScope(const GuestWindowDispatchScope&) = delete;
        GuestWindowDispatchScope& operator=(const GuestWindowDispatchScope&) = delete;

    private:
        GuestWindowDispatchFrame m_frame;
    };

    // Guest window procedures are native code from the mapped PE. They run
    // in the same process as the UWP host, so an access violation must never
    // be allowed to tear down CoreShell without leaving diagnostics. Keep the
    // SEH boundary in this tiny leaf function: MSVC forbids __try in functions
    // which need C++ object unwinding.
    LRESULT InvokeGuestWindowProcedure(
        GuestAbi::WndProc procedure,
        HWND window,
        UINT message,
        WPARAM wParam,
        LPARAM lParam,
        DWORD* exceptionCode)
    {
        if (exceptionCode)
        {
            *exceptionCode = ERROR_SUCCESS;
        }

        __try
        {
            LRESULT result = 0;
            if (!InvokeCrtFunction(&result, procedure, window, message, wParam, lParam))
            { if (exceptionCode) *exceptionCode = CrtGuestTerminationCode; }
            return result;
        }
        __except (GetExceptionCode() == GuestExitException
            ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER)
        {
            if (exceptionCode)
            {
                *exceptionCode = GetExceptionCode();
            }
            return 0;
        }
    }

    void InvokeGuestSendAsyncProcedure(
        void (CALLBACK* procedure)(HWND, UINT, ULONG_PTR, LRESULT),
        HWND window, UINT message, ULONG_PTR data, LRESULT result)
    {
        if (!procedure) return;
        __try
        {
            InvokeCrtFunction<void>(nullptr, procedure, window, message, data, result);
        }
        __except (GetExceptionCode() == GuestExitException
            ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER)
        {
            // The callback belongs to the mapped guest. Match the guarded
            // WNDPROC boundary and do not let a stale guest address terminate
            // the UWP host process.
        }
    }

    std::wstring Lowercase(std::wstring value)
    {
        for (auto& character : value)
        {
            character = static_cast<wchar_t>(towlower(character));
        }
        return value;
    }

    std::wstring GuestClassKey(DWORD processId, HINSTANCE instance,
        const std::wstring& lowercaseName)
    {
        return std::to_wstring(processId) + L":" +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(instance)) + L":" + lowercaseName;
    }

    bool IsAtomPointer(LPCWSTR value)
    {
        return reinterpret_cast<ULONG_PTR>(value) != 0 && reinterpret_cast<ULONG_PTR>(value) <= 0xffff;
    }

    // These are bridge-owned equivalents of the small set of predefined
    // USER32 control classes needed by ordinary dialog-style PEs.  They are
    // deliberately not host XAML controls: the resulting pixels, focus and
    // message dispatch all remain in the guest window model.
    enum class BuiltinControlKind : std::uint8_t
    {
        None,
        Static,
        Button,
        Edit,
        ListBox,
        ComboBox,
        ScrollBar,
        ListView,
        Header,
        Toolbar,
        StatusBar,
        Rebar,
        Tab,
        Progress,
        TreeView,
        UpDown,
        ToolTip,
        SysLink,
        DateTime,
        MonthCalendar,
        IpAddress,
        HotKey,
        Pager,
        Animate,
        NativeFont
    };

    BuiltinControlKind BuiltinControlKindForClassName(LPCWSTR className)
    {
        if (!className || IsAtomPointer(className))
        {
            return BuiltinControlKind::None;
        }
        if (_wcsicmp(className, L"static") == 0)
        {
            return BuiltinControlKind::Static;
        }
        if (_wcsicmp(className, L"button") == 0)
        {
            return BuiltinControlKind::Button;
        }
        if (_wcsicmp(className, L"edit") == 0)
        {
            return BuiltinControlKind::Edit;
        }
        if (_wcsicmp(className, L"listbox") == 0)
        {
            return BuiltinControlKind::ListBox;
        }
        if (_wcsicmp(className, L"combobox") == 0)
        {
            return BuiltinControlKind::ComboBox;
        }
        if (_wcsicmp(className, L"comboboxex32") == 0)
        {
            return BuiltinControlKind::ComboBox;
        }
        if (_wcsicmp(className, L"scrollbar") == 0)
        {
            return BuiltinControlKind::ScrollBar;
        }
        // Common-controls window classes are pre-registered by comctl32 on
        // desktop Windows. Applications may create these directly rather
        // than through legacy helper functions, so they stay guest-owned virtual
        // controls; no desktop HWND or host common-control DLL is exposed.
        if (_wcsicmp(className, L"syslistview32") == 0)
        {
            return BuiltinControlKind::ListView;
        }
        if (_wcsicmp(className, L"sysheader32") == 0)
        {
            return BuiltinControlKind::Header;
        }
        if (_wcsicmp(className, L"toolbarwindow32") == 0)
        {
            return BuiltinControlKind::Toolbar;
        }
        if (_wcsicmp(className, L"msctls_statusbar32") == 0)
        {
            return BuiltinControlKind::StatusBar;
        }
        if (_wcsicmp(className, L"rebarwindow32") == 0)
        {
            return BuiltinControlKind::Rebar;
        }
        if (_wcsicmp(className, L"systabcontrol32") == 0)
        {
            return BuiltinControlKind::Tab;
        }
        if (_wcsicmp(className, L"msctls_progress32") == 0)
        {
            return BuiltinControlKind::Progress;
        }
        if (_wcsicmp(className, L"systreeview32") == 0)
        {
            return BuiltinControlKind::TreeView;
        }
        if (_wcsicmp(className, L"msctls_updown32") == 0 ||
            _wcsicmp(className, L"updown") == 0)
        {
            return BuiltinControlKind::UpDown;
        }
        if (_wcsicmp(className, L"tooltips_class32") == 0)
        {
            return BuiltinControlKind::ToolTip;
        }
        if (_wcsicmp(className, L"syslink") == 0)
            return BuiltinControlKind::SysLink;
        if (_wcsicmp(className, L"sysdatetimepick32") == 0)
            return BuiltinControlKind::DateTime;
        if (_wcsicmp(className, L"sysmonthcal32") == 0)
            return BuiltinControlKind::MonthCalendar;
        if (_wcsicmp(className, L"sysipaddress32") == 0)
            return BuiltinControlKind::IpAddress;
        if (_wcsicmp(className, L"msctls_hotkey32") == 0)
            return BuiltinControlKind::HotKey;
        if (_wcsicmp(className, L"syspager") == 0)
            return BuiltinControlKind::Pager;
        if (_wcsicmp(className, L"sysanimate32") == 0)
            return BuiltinControlKind::Animate;
        if (_wcsicmp(className, L"nativefontctl") == 0)
            return BuiltinControlKind::NativeFont;
        return BuiltinControlKind::None;
    }

    HBRUSH BuiltinControlBackground(BuiltinControlKind kind)
    {
        // WNDCLASS's COLOR_* + 1 convention is already interpreted by the
        // class-brush fallback in EraseGuestBackground.
        const ULONG_PTR colorPlusOne = kind == BuiltinControlKind::Button ||
            kind == BuiltinControlKind::Toolbar ||
            kind == BuiltinControlKind::StatusBar ||
            kind == BuiltinControlKind::Rebar ||
            kind == BuiltinControlKind::Pager ||
            kind == BuiltinControlKind::Animate ||
            kind == BuiltinControlKind::Tab ||
            kind == BuiltinControlKind::Progress
            ? 16 // COLOR_BTNFACE + 1
            : 6; // COLOR_WINDOW + 1
        return reinterpret_cast<HBRUSH>(colorPlusOne);
    }

    int DefaultExtent(int value, int fallback)
    {
        if (value == GuestAbi::CwUseDefault)
        {
            return fallback;
        }
        return (std::max)(0, (std::min)(value, 2048));
    }

    int DefaultCoordinate(int value)
    {
        return value == GuestAbi::CwUseDefault ? 0 : value;
    }

    UINT WindowSizeState(DWORD style)
    {
        if (style & GuestAbi::WindowStyleMinimized) return GuestAbi::SizeMinimized;
        if (style & GuestAbi::WindowStyleMaximized) return GuestAbi::SizeMaximized;
        return GuestAbi::SizeRestored;
    }

    int SystemCommandShowMode(WPARAM command)
    {
        switch (command & GuestAbi::ScMask)
        {
        case GuestAbi::ScMinimize: return SW_MINIMIZE;
        case GuestAbi::ScMaximize: return SW_SHOWMAXIMIZED;
        case GuestAbi::ScRestore: return SW_RESTORE;
        default: return -1;
        }
    }

    struct EditVisualLine final
    {
        EditVisualLine() = default;
        EditVisualLine(size_t first, size_t last, size_t following)
            : start(first), end(last), next(following) {}

        size_t start = 0;
        size_t end = 0;
        size_t next = 0;
    };

    std::vector<EditVisualLine> BuildEditVisualLines(
        const std::wstring& text,
        bool wrap,
        int availableWidth,
        const std::function<int(const wchar_t*, size_t)>& measure)
    {
        std::vector<EditVisualLine> lines;
        size_t paragraphStart = 0;
        for (;;)
        {
            size_t paragraphEnd = paragraphStart;
            while (paragraphEnd < text.size() && text[paragraphEnd] != L'\r' &&
                text[paragraphEnd] != L'\n')
                ++paragraphEnd;

            if (paragraphStart == paragraphEnd)
            {
                lines.push_back(EditVisualLine{ paragraphStart, paragraphEnd, paragraphEnd });
            }
            else if (!wrap)
            {
                lines.push_back(EditVisualLine{ paragraphStart, paragraphEnd, paragraphEnd });
            }
            else
            {
                size_t lineStart = paragraphStart;
                while (lineStart < paragraphEnd)
                {
                    size_t low = 1;
                    size_t high = paragraphEnd - lineStart;
                    size_t fitting = 0;
                    while (low <= high)
                    {
                        const size_t middle = low + (high - low) / 2;
                        if (measure(text.data() + lineStart, middle) <= availableWidth)
                        {
                            fitting = middle;
                            low = middle + 1;
                        }
                        else
                        {
                            high = middle - 1;
                        }
                    }
                    if (fitting == 0) fitting = 1;
                    const size_t lineEnd = (std::min)(paragraphEnd, lineStart + fitting);
                    lines.push_back(EditVisualLine{ lineStart, lineEnd, lineEnd });
                    lineStart = lineEnd;
                }
            }

            if (paragraphEnd == text.size()) break;
            size_t nextParagraph = paragraphEnd + 1;
            if (text[paragraphEnd] == L'\r' && nextParagraph < text.size() &&
                text[nextParagraph] == L'\n')
                ++nextParagraph;
            lines.back().next = nextParagraph;
            paragraphStart = nextParagraph;
            if (paragraphStart == text.size())
            {
                lines.push_back(EditVisualLine{ paragraphStart, paragraphStart, paragraphStart });
                break;
            }
        }
        if (lines.empty()) lines.push_back(EditVisualLine{});
        return lines;
    }

    size_t EditLineForPosition(
        const std::vector<EditVisualLine>& lines,
        size_t position)
    {
        if (lines.empty()) return 0;
        for (size_t index = 0; index < lines.size(); ++index)
        {
            if (position < lines[index].next || index + 1 == lines.size()) return index;
        }
        return lines.size() - 1;
    }

    int SaturatingAdd(int value, int delta);

    std::wstring MenuCaptionForDisplay(const std::wstring& source)
    {
        std::wstring result;
        result.reserve(source.size());
        for (size_t index = 0; index < source.size(); ++index)
        {
            if (source[index] != L'&')
            {
                result.push_back(source[index]);
            }
            else if (index + 1 < source.size() && source[index + 1] == L'&')
            {
                result.push_back(L'&');
                ++index;
            }
        }
        return result;
    }

    int MenuBarItemWidth(const GuestMenuVisualItem& item)
    {
        const std::wstring caption = MenuCaptionForDisplay(item.text);
        const size_t cappedCharacters = (std::min)(caption.size(),
            static_cast<size_t>(((std::numeric_limits<int>::max)() - 16) / MiniGdi::DefaultTextGlyphWidth));
        return (std::max)(36, static_cast<int>(cappedCharacters) * MiniGdi::DefaultTextGlyphWidth + 16);
    }

    constexpr UINT MenuFlagGrayed = 0x0001;
    constexpr UINT MenuFlagDisabled = 0x0002;
    constexpr UINT MenuFlagChecked = 0x0008;
    constexpr UINT MenuFlagPopup = 0x0010;
    constexpr UINT MenuFlagHighlighted = 0x0080;
    constexpr UINT MenuFlagRadioCheck = 0x0200;
    constexpr UINT MenuFlagSeparator = 0x0800;
    constexpr UINT MenuFlagDefault = 0x1000;
    constexpr UINT MenuFlagMouseSelect = 0x8000;

    bool IsMenuItemDisabled(const GuestMenuVisualItem& item)
    {
        return (item.state & (MenuFlagGrayed | MenuFlagDisabled)) != 0;
    }

    bool IsMenuItemSeparator(const GuestMenuVisualItem& item)
    {
        return (item.type & MenuFlagSeparator) != 0 ||
            (item.identifier == 0 && !item.subMenu && item.text.empty());
    }

    int PopupMenuWidth(const std::vector<GuestMenuVisualItem>& items)
    {
        size_t captionCharacters = 0;
        size_t shortcutCharacters = 0;
        for (const auto& item : items)
        {
            const std::wstring display = MenuCaptionForDisplay(item.text);
            const size_t tab = display.find(L'\t');
            captionCharacters = (std::max)(captionCharacters,
                tab == std::wstring::npos ? display.size() : tab);
            if (tab != std::wstring::npos)
                shortcutCharacters = (std::max)(shortcutCharacters, display.size() - tab - 1);
        }
        const size_t maximumCharacters = static_cast<size_t>(
            ((std::numeric_limits<int>::max)() - 72) / MiniGdi::DefaultTextGlyphWidth);
        const size_t characters = (std::min)(maximumCharacters,
            captionCharacters + (shortcutCharacters ? shortcutCharacters + 3 : 0));
        return (std::max)(96, static_cast<int>(characters) *
            MiniGdi::DefaultTextGlyphWidth + 56);
    }

    int PopupMenuItemHeight(const GuestMenuVisualItem& item)
    {
        return IsMenuItemSeparator(item) ? (std::max)(5, GuestMetrics::MenuHeight / 3) :
            GuestMetrics::MenuHeight;
    }

    int PopupMenuHeight(const std::vector<GuestMenuVisualItem>& items)
    {
        int result = 0;
        for (const auto& item : items)
            result = SaturatingAdd(result, PopupMenuItemHeight(item));
        return result;
    }

    int PopupMenuItemTop(const std::vector<GuestMenuVisualItem>& items, size_t index)
    {
        int result = 0;
        for (size_t current = 0; current < index && current < items.size(); ++current)
            result = SaturatingAdd(result, PopupMenuItemHeight(items[current]));
        return result;
    }

    int PopupMenuItemAt(const std::vector<GuestMenuVisualItem>& items, int y)
    {
        if (y < 0) return -1;
        int top = 0;
        for (size_t index = 0; index < items.size(); ++index)
        {
            const int bottom = SaturatingAdd(top, PopupMenuItemHeight(items[index]));
            if (y < bottom) return static_cast<int>(index);
            top = bottom;
        }
        return -1;
    }

    wchar_t MenuMnemonic(const std::wstring& source)
    {
        for (size_t index = 0; index + 1 < source.size(); ++index)
        {
            if (source[index] != L'&') continue;
            if (source[index + 1] == L'&') { ++index; continue; }
            return static_cast<wchar_t>(towupper(source[index + 1]));
        }
        return 0;
    }

    int MenuMnemonicDisplayIndex(const std::wstring& source)
    {
        int displayIndex = 0;
        for (size_t index = 0; index < source.size(); ++index)
        {
            if (source[index] == L'\t') break;
            if (source[index] != L'&') { ++displayIndex; continue; }
            if (index + 1 < source.size() && source[index + 1] == L'&')
            {
                ++displayIndex;
                ++index;
                continue;
            }
            return index + 1 < source.size() ? displayIndex : -1;
        }
        return -1;
    }

    UINT MenuSelectFlags(const GuestMenuVisualItem& item, bool mouseSelection)
    {
        UINT flags = item.type | item.state;
        if (item.subMenu) flags |= MenuFlagPopup;
        if (mouseSelection) flags |= MenuFlagMouseSelect;
        return flags & 0xffffu;
    }

    constexpr BYTE ToolbarStyleSeparator = 0x01;

    void DrawToolbarGlyph(MiniGdi::Surface& surface, const MiniGdi::Rect& button, int glyph)
    {
        const MiniGdi::Color ink = MiniGdi::MakeColor(48, 72, 96);
        const int centerX = (button.left + button.right) / 2;
        const int centerY = (button.top + button.bottom) / 2;
        const int radius = (std::max)(3, (std::min)(button.right - button.left, button.bottom - button.top) / 4);
        switch (glyph < 0 ? 0 : glyph % 7)
        {
        case 0: // Back / navigation
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX + radius, centerY }, MiniGdi::Point{ centerX - radius, centerY }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - radius, centerY }, MiniGdi::Point{ centerX - 1, centerY - radius }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - radius, centerY }, MiniGdi::Point{ centerX - 1, centerY + radius }, ink);
            break;
        case 1: // Up
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY + radius }, MiniGdi::Point{ centerX, centerY - radius }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY - radius }, MiniGdi::Point{ centerX - radius, centerY - 1 }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY - radius }, MiniGdi::Point{ centerX + radius, centerY - 1 }, ink);
            break;
        case 2: // Add
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - radius, centerY }, MiniGdi::Point{ centerX + radius, centerY }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY - radius }, MiniGdi::Point{ centerX, centerY + radius }, ink);
            break;
        case 3: // Extract / save
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY - radius }, MiniGdi::Point{ centerX, centerY + radius - 2 }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY + radius - 2 }, MiniGdi::Point{ centerX - radius, centerY + 1 }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX, centerY + radius - 2 }, MiniGdi::Point{ centerX + radius, centerY + 1 }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - radius, centerY + radius }, MiniGdi::Point{ centerX + radius, centerY + radius }, ink);
            break;
        case 4: // Delete
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - radius, centerY - radius }, MiniGdi::Point{ centerX + radius, centerY + radius }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX + radius, centerY - radius }, MiniGdi::Point{ centerX - radius, centerY + radius }, ink);
            break;
        case 5: // Test / verify
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - radius, centerY }, MiniGdi::Point{ centerX - 1, centerY + radius }, ink);
            MiniGdi::DrawLine(surface, MiniGdi::Point{ centerX - 1, centerY + radius }, MiniGdi::Point{ centerX + radius, centerY - radius }, ink);
            break;
        default: // Information
            MiniGdi::DrawEllipse(surface, MiniGdi::Rect{ centerX - radius, centerY - radius, centerX + radius, centerY + radius }, MiniGdi::MakeColor(240, 248, 255), ink);
            MiniGdi::FillRect(surface, MiniGdi::Rect{ centerX, centerY - 1, centerX + 1, centerY + radius - 1 }, ink);
            MiniGdi::FillRect(surface, MiniGdi::Rect{ centerX, centerY - radius + 1, centerX + 1, centerY - radius + 2 }, ink);
            break;
        }
    }

    int ToolbarItemWidth(
        const std::vector<BYTE>& styles,
        const std::vector<int>& bitmaps,
        const std::vector<BYTE>& states,
        size_t index,
        int buttonWidth,
        const std::vector<std::wstring>* texts = nullptr)
    {
        if (index < states.size() && (states[index] & 0x08) != 0) // TBSTATE_HIDDEN
        {
            return 0;
        }
        const BYTE style = index < styles.size() ? styles[index] : 0;
        if ((style & ToolbarStyleSeparator) != 0)
        {
            const int requested = index < bitmaps.size() ? bitmaps[index] : 0;
            return requested > 0 ? (std::min)(requested, 128) : 8;
        }
        int width = (std::max)(GuestMetrics::DefaultBitmapExtent, buttonWidth);
        if (texts && index < texts->size() && !(*texts)[index].empty())
        {
            const size_t boundedLength = (std::min)((*texts)[index].size(),
                static_cast<size_t>((std::numeric_limits<int>::max)() /
                    GuestMetrics::TextWidth));
            const int textWidth = static_cast<int>(boundedLength) * GuestMetrics::TextWidth;
            width = (std::max)(width,
                textWidth + 2 * GuestMetrics::ControlHorizontalPadding);
        }
        return width;
    }

    int ToolbarItemLeft(
        const std::vector<BYTE>& styles,
        const std::vector<int>& bitmaps,
        const std::vector<BYTE>& states,
        size_t index,
        int buttonWidth,
        const std::vector<std::wstring>* texts = nullptr)
    {
        int left = 2;
        for (size_t previous = 0; previous < index; ++previous)
        {
            const int width = ToolbarItemWidth(styles, bitmaps, states,
                previous, buttonWidth, texts);
            if (width != 0)
            {
                left += width + 1;
            }
        }
        return left;
    }

    int ToolbarContentWidth(
        const std::vector<BYTE>& styles,
        const std::vector<int>& bitmaps,
        const std::vector<BYTE>& states,
        size_t itemCount,
        int buttonWidth,
        const std::vector<std::wstring>* texts = nullptr)
    {
        int right = 0;
        for (size_t index = 0; index < itemCount; ++index)
        {
            const int width = ToolbarItemWidth(styles, bitmaps, states,
                index, buttonWidth, texts);
            if (width > 0)
            {
                right = ToolbarItemLeft(styles, bitmaps, states,
                    index, buttonWidth, texts) + width;
            }
        }
        return right > 0 ? right + 2 : 0;
    }

    void DrawToolbarImage(MiniGdi::Surface& destination, const MiniGdi::Rect& destinationRect, const MiniGdi::Surface& source)
    {
        const int width = destinationRect.right - destinationRect.left;
        const int height = destinationRect.bottom - destinationRect.top;
        if (source.Empty() || width <= 0 || height <= 0)
        {
            return;
        }
        for (int y = 0; y < height; ++y)
        {
            const int sourceY = (std::min)(source.Height() - 1, y * source.Height() / height);
            for (int x = 0; x < width; ++x)
            {
                const int sourceX = (std::min)(source.Width() - 1, x * source.Width() / width);
                MiniGdi::Color* target = destination.PixelAt(destinationRect.left + x, destinationRect.top + y);
                const MiniGdi::Color* pixel = source.PixelAt(sourceX, sourceY);
                if (target && pixel && MiniGdi::Alpha(*pixel) != 0)
                {
                    *target = *pixel;
                }
            }
        }
    }

    constexpr UINT GuestSwpNoSize = 0x0001;
    constexpr UINT GuestSwpNoMove = 0x0002;
    constexpr UINT GuestSwpNoZOrder = 0x0004;
    constexpr UINT GuestSwpNoRedraw = 0x0008;
    constexpr UINT GuestSwpNoActivate = 0x0010;
    constexpr UINT GuestSwpFrameChanged = 0x0020;
    constexpr UINT GuestSwpShowWindow = 0x0040;
    constexpr UINT GuestSwpHideWindow = 0x0080;
    constexpr UINT GuestSwpNoCopyBits = 0x0100;
    constexpr UINT GuestSwpNoSendChanging = 0x0400;
    constexpr DWORD GuestWsChild = 0x40000000u;
    constexpr DWORD GuestWsClipSiblings = 0x04000000u;
    constexpr DWORD GuestWsClipChildren = 0x02000000u;
    constexpr int MaximumWindowExtraBytes = 64 * 1024;
    constexpr DWORD GuestWsVisible = 0x10000000u;
    constexpr DWORD GuestWsDisabled = 0x08000000u;
    constexpr ULONG_PTR MaximumSystemColorBrush = 31;
    constexpr size_t MaximumBuiltinControlTextLength = 32767;
    constexpr UINT ListBoxAddString = 0x0180;
    constexpr UINT ListBoxInsertString = 0x0181;
    constexpr UINT ListBoxDeleteString = 0x0182;
    constexpr UINT ListBoxResetContent = 0x0184;
    constexpr UINT ListBoxSetCurrentSelection = 0x0186;
    constexpr UINT ListBoxGetCurrentSelection = 0x0188;
    constexpr UINT ListBoxGetText = 0x0189;
    constexpr UINT ListBoxGetCount = 0x018b;
    constexpr UINT ComboBoxAddString = 0x0143;
    constexpr UINT ComboBoxGetCurrentSelection = 0x0147;
    constexpr UINT ComboBoxGetText = 0x0148;
    constexpr UINT ComboBoxResetContent = 0x014b;
    constexpr UINT ComboBoxSetCurrentSelection = 0x014e;
    constexpr UINT ComboBoxShowDropDown = 0x014f;
    constexpr UINT ComboBoxGetDroppedControlRect = 0x0152;
    constexpr UINT ComboBoxGetDroppedState = 0x0157;
    constexpr UINT ComboBoxSetDroppedWidth = 0x0160;
    constexpr UINT ComboBoxGetCount = 0x0146;
    constexpr UINT ComboNotificationSelectionChange = 1;
    constexpr UINT ComboNotificationDropDown = 7;
    constexpr UINT ComboNotificationCloseUp = 8;
    constexpr DWORD ComboBoxStyleSimple = 0x0001;
    constexpr UINT ComboBoxExSetImageList = 0x0402;
    constexpr UINT ComboBoxExGetImageList = 0x0403;
    constexpr UINT ComboBoxExGetComboControl = 0x0406;
    constexpr UINT ComboBoxExGetEditControl = 0x0407;
    constexpr UINT ComboBoxExInsertItemW = 0x040b;
    constexpr UINT ComboBoxExSetItemW = 0x040c;
    constexpr UINT ComboBoxExGetItemW = 0x040d;
    constexpr UINT ComboBoxExInsertItemA = 0x0401;
    constexpr UINT ComboBoxExGetItemA = 0x0404;
    constexpr UINT ComboBoxExSetItemA = 0x0405;
    constexpr UINT ScrollBarSetPosition = 0x00e0;
    constexpr UINT ScrollBarGetPosition = 0x00e1;
    constexpr UINT EditGetSelection = 0x00b0;
    constexpr UINT EditSetSelection = 0x00b1;
    constexpr UINT EditSetHandle = 0x00bc;
    constexpr UINT EditGetHandle = 0x00bd;
    constexpr UINT EditGetLineCount = 0x00ba;
    constexpr UINT EditLineIndex = 0x00bb;
    constexpr UINT EditLineLength = 0x00c1;
    constexpr UINT EditReplaceSelection = 0x00c2;
    constexpr UINT EditGetLine = 0x00c4;
    constexpr UINT EditLimitText = 0x00c5;
    constexpr UINT EditLineFromCharacter = 0x00c9;
    constexpr UINT EditGetFirstVisibleLine = 0x00ce;
    constexpr UINT EditSetPasswordCharacter = 0x00cc;
    constexpr UINT EditSetReadOnly = 0x00cf;
    constexpr UINT EditGetPasswordCharacter = 0x00d2;
    constexpr UINT EditGetLimitText = 0x00d5;
    constexpr UINT CommonControlSetUnicodeFormat = 0x2005;
    constexpr UINT CommonControlGetUnicodeFormat = 0x2006;
    constexpr UINT CommonControlNotifyFormat = 0x0055;
    constexpr LPARAM NotifyFormatQuery = 3;
    constexpr LPARAM NotifyFormatRequery = 4;
    constexpr LRESULT NotifyFormatAnsi = 1;
    constexpr LRESULT NotifyFormatUnicode = 2;
    constexpr UINT ListViewGetBackgroundColor = 0x1000;
    constexpr UINT ListViewGetImageList = 0x1002;
    constexpr UINT ListViewGetItemCount = 0x1004;
    constexpr UINT ListViewGetItemA = 0x1005;
    constexpr UINT ListViewSetItemA = 0x1006;
    constexpr UINT ListViewInsertItemA = 0x1007;
    constexpr UINT ListViewGetStringWidthA = 0x1011;
    constexpr UINT ListViewEditLabelA = 0x1017;
    constexpr UINT ListViewGetColumnA = 0x1019;
    constexpr UINT ListViewSetColumnA = 0x101a;
    constexpr UINT ListViewInsertColumnA = 0x101b;
    constexpr UINT ListViewGetItemTextA = 0x102d;
    constexpr UINT ListViewSetItemTextA = 0x102e;
    constexpr UINT ListViewGetCallbackMask = 0x100a;
    constexpr UINT ListViewSetBackgroundColor = 0x1001;
    constexpr UINT ListViewSetImageList = 0x1003;
    constexpr UINT ListViewDeleteItem = 0x1008;
    constexpr UINT ListViewDeleteAllItems = 0x1009;
    constexpr UINT ListViewGetNextItem = 0x100c;
    constexpr UINT ListViewSetCallbackMask = 0x100b;
    constexpr UINT ListViewGetItemRect = 0x100e;
    constexpr UINT ListViewGetItemPosition = 0x1010;
    constexpr UINT ListViewHitTest = 0x1012;
    constexpr UINT ListViewRedrawItems = 0x1015;
    constexpr UINT ListViewSetColumnWidth = 0x101e;
    constexpr UINT ListViewGetHeader = 0x101f;
    constexpr UINT ListViewGetColumnWidth = 0x101d;
    constexpr UINT ListViewGetTextColor = 0x1023;
    constexpr UINT ListViewSetTextColor = 0x1024;
    constexpr UINT ListViewGetTextBackgroundColor = 0x1025;
    constexpr UINT ListViewSetTextBackgroundColor = 0x1026;
    constexpr UINT ListViewGetItemState = 0x102c;
    constexpr UINT ListViewSetItemState = 0x102b;
    constexpr UINT ListViewSetItemCount = 0x102f;
    constexpr UINT ListViewEnsureVisible = 0x1013;
    constexpr UINT ListViewScroll = 0x1014;
    constexpr UINT ListViewGetTopIndex = 0x1027;
    constexpr UINT ListViewGetCountPerPage = 0x1028;
    constexpr UINT ListViewSetExtendedStyle = 0x1036;
    constexpr UINT ListViewGetExtendedStyle = 0x1037;
    constexpr UINT ListViewGetSubItemRect = 0x1038;
    constexpr UINT ListViewSubItemHitTest = 0x1039;
    constexpr UINT ListViewSetColumnOrderArray = 0x103a;
    constexpr UINT ListViewGetColumnOrderArray = 0x103b;
    constexpr UINT ListViewGetSelectionMark = 0x1042;
    constexpr UINT ListViewSetSelectionMark = 0x1043;
    constexpr UINT ListViewSortItems = 0x1030;
    constexpr UINT ListViewGetSelectedCount = 0x1032;
    constexpr UINT ListViewDeleteColumn = 0x101c;
    constexpr UINT ListViewInsertItemW = 0x104d;
    constexpr UINT ListViewSetItemW = 0x104c;
    constexpr UINT ListViewSetItemTextW = 0x1074;
    constexpr UINT ListViewEditLabelW = 0x1076;
    constexpr UINT ListViewCancelEditLabel = 0x10b3;
    constexpr UINT ListViewGetEditControl = 0x1018;
    constexpr UINT ListViewGetItemTextW = 0x1073;
    constexpr UINT ListViewGetItemW = 0x104b;
    constexpr UINT ListViewGetColumnW = 0x105f;
    constexpr UINT ListViewGetStringWidthW = 0x1057;
    constexpr UINT ListViewInsertColumnW = 0x1061;
    constexpr UINT ListViewSetColumnW = 0x1060;
    constexpr UINT ToolbarButtonStructSize = 0x041e;
    constexpr UINT ToolbarEnableButton = 0x0401;
    constexpr UINT ToolbarCheckButton = 0x0402;
    constexpr UINT ToolbarPressButton = 0x0403;
    constexpr UINT ToolbarHideButton = 0x0404;
    constexpr UINT ToolbarIndeterminateButton = 0x0405;
    constexpr UINT ToolbarMarkButton = 0x0406;
    constexpr UINT ToolbarIsButtonEnabled = 0x0409;
    constexpr UINT ToolbarIsButtonChecked = 0x040a;
    constexpr UINT ToolbarIsButtonPressed = 0x040b;
    constexpr UINT ToolbarIsButtonHidden = 0x040c;
    constexpr UINT ToolbarIsButtonIndeterminate = 0x040d;
    constexpr UINT ToolbarIsButtonHighlighted = 0x040e;
    constexpr UINT ToolbarSetState = 0x0411;
    constexpr UINT ToolbarGetState = 0x0412;
    constexpr UINT ToolbarDeleteButton = 0x0416;
    constexpr UINT ToolbarGetButton = 0x0417;
    constexpr UINT ToolbarCommandToIndex = 0x0419;
    constexpr UINT ToolbarSetButtonSize = 0x041f;
    constexpr UINT ToolbarSetBitmapSize = 0x0420;
    constexpr UINT ToolbarSetParent = 0x0425;
    constexpr UINT ToolbarAutoSize = 0x0421;
    constexpr UINT ToolbarAddButtonsW = 0x0444;
    constexpr UINT ToolbarGetButtonTextW = 0x044b;
    constexpr UINT ToolbarAddStringW = 0x044d;
    constexpr UINT ToolbarGetButtonCount = 0x0418;
    constexpr UINT ToolbarGetRows = 0x0428;
    constexpr UINT ToolbarGetButtonSize = 0x043a;
    constexpr UINT ToolbarSetImageList = 0x0430;
    constexpr UINT ToolbarGetImageList = 0x0431;
    constexpr UINT ToolbarGetItemRect = 0x041d;
    constexpr UINT ToolbarSetCommandId = 0x042a;
    constexpr UINT ToolbarChangeBitmap = 0x042b;
    constexpr UINT ToolbarGetBitmap = 0x042c;
    constexpr UINT ToolbarGetRect = 0x0433;
    constexpr UINT ToolbarSetButtonWidth = 0x043b;
    constexpr UINT ToolbarInsertButtonW = 0x0443;
    constexpr UINT ToolbarHitTest = 0x0445;
    constexpr UINT ToolbarGetMaxSize = 0x0453;
    constexpr UINT RebarSetBarInfo = 0x0404;
    constexpr UINT RebarInsertBandW = 0x040a;
    constexpr UINT RebarSetBandInfoW = 0x040b;
    constexpr UINT RebarSizeToRect = 0x0417;
    constexpr UINT RebarGetBandCount = 0x040c;
    constexpr UINT RebarGetBarHeight = 0x041b;
    constexpr UINT RebarGetRowHeight = 0x041c;
    constexpr UINT RebarBandMaskStyle = 0x00000001;
    constexpr UINT RebarBandMaskChild = 0x00000010;
    constexpr UINT RebarBandMaskChildSize = 0x00000020;
    constexpr UINT RebarBandMaskSize = 0x00000040;
    constexpr UINT RebarBandStyleBreak = 0x00000001;
    constexpr UINT RebarBandStyleFixedSize = 0x00000002;
    constexpr UINT RebarBandStyleHidden = 0x00000008;
    constexpr UINT StatusBarSetTextW = 0x040b;
    constexpr UINT StatusBarGetTextLengthW = 0x040c;
    constexpr UINT StatusBarGetTextW = 0x040d;
    constexpr UINT StatusBarSetParts = 0x0404;
    constexpr UINT StatusBarGetParts = 0x0406;
    constexpr UINT StatusBarGetRect = 0x040a;
    constexpr UINT StatusBarSetMinimumHeight = 0x0408;
    constexpr UINT StatusBarSetSimple = 0x0409;
    constexpr UINT StatusBarIsSimple = 0x040e;
    constexpr UINT ProgressSetRange = 0x0401;
    constexpr UINT ProgressSetPosition = 0x0402;
    constexpr UINT ProgressDeltaPosition = 0x0403;
    constexpr UINT ProgressSetStep = 0x0404;
    constexpr UINT ProgressStep = 0x0405;
    constexpr UINT ProgressSetRange32 = 0x0406;
    constexpr UINT ProgressGetRange = 0x0407;
    constexpr UINT ProgressGetPosition = 0x0408;
    constexpr UINT ProgressSetBarColor = 0x0409;
    constexpr UINT ProgressSetBackgroundColor = 0x2001;
    constexpr UINT ProgressSetMarquee = 0x040a;
    constexpr UINT ProgressGetStep = 0x040d;
    constexpr UINT ProgressGetBackgroundColor = 0x040e;
    constexpr UINT ProgressGetBarColor = 0x040f;
    constexpr UINT ProgressSetState = 0x0410;
    constexpr UINT ProgressGetState = 0x0411;
    constexpr UINT TabGetImageList = 0x1302;
    constexpr UINT TabSetImageList = 0x1303;
    constexpr UINT TabGetItemCount = 0x1304;
    constexpr UINT TabDeleteItem = 0x1308;
    constexpr UINT TabDeleteAllItems = 0x1309;
    constexpr UINT TabGetItemRect = 0x130a;
    constexpr UINT TabGetCurrentSelection = 0x130b;
    constexpr UINT TabSetCurrentSelection = 0x130c;
    constexpr UINT TabHitTest = 0x130d;
    constexpr UINT TabAdjustRect = 0x1328;
    constexpr UINT TabSetItemSize = 0x1329;
    constexpr UINT TabSetPadding = 0x132b;
    constexpr UINT TabGetRowCount = 0x132c;
    constexpr UINT TabGetTooltips = 0x132d;
    constexpr UINT TabSetTooltips = 0x132e;
    constexpr UINT TabGetCurrentFocus = 0x132f;
    constexpr UINT TabSetCurrentFocus = 0x1330;
    constexpr UINT TabGetItemW = 0x133c;
    constexpr UINT TabSetItemW = 0x133d;
    constexpr UINT TabInsertItemW = 0x133e;
    constexpr UINT TabItemText = 0x0001;
    constexpr UINT TabItemImage = 0x0002;
    constexpr UINT TabItemParam = 0x0008;
    constexpr UINT TabItemState = 0x0010;
    constexpr UINT TabNotifySelectionChange = static_cast<UINT>(-551);
    constexpr UINT TabNotifySelectionChanging = static_cast<UINT>(-552);
    constexpr UINT HeaderGetItemCount = 0x1200;
    constexpr UINT HeaderDeleteItem = 0x1202;
    constexpr UINT HeaderLayout = 0x1205;
    constexpr UINT HeaderHitTest = 0x1206;
    constexpr UINT HeaderGetItemRect = 0x1207;
    constexpr UINT HeaderSetImageList = 0x1208;
    constexpr UINT HeaderGetImageList = 0x1209;
    constexpr UINT HeaderInsertItemW = 0x120a;
    constexpr UINT HeaderGetItemW = 0x120b;
    constexpr UINT HeaderSetItemW = 0x120c;
    constexpr UINT HeaderInsertItemA = 0x1201;
    constexpr UINT HeaderGetItemA = 0x1203;
    constexpr UINT HeaderSetItemA = 0x1204;
    constexpr UINT HeaderOrderToIndex = 0x120f;
    constexpr UINT HeaderGetOrderArray = 0x1211;
    constexpr UINT HeaderSetOrderArray = 0x1212;
    constexpr UINT HeaderItemWidth = 0x0001;
    constexpr UINT HeaderItemText = 0x0002;
    constexpr UINT HeaderItemFormat = 0x0004;
    constexpr UINT HeaderItemParam = 0x0008;
    constexpr UINT HeaderItemImage = 0x0020;
    constexpr UINT HeaderItemOrder = 0x0080;
    constexpr UINT HeaderNotifyItemClickW = static_cast<UINT>(-322);
    constexpr UINT TreeDeleteItem = 0x1101;
    constexpr UINT TreeExpand = 0x1102;
    constexpr UINT TreeGetItemRect = 0x1104;
    constexpr UINT TreeGetCount = 0x1105;
    constexpr UINT TreeGetIndent = 0x1106;
    constexpr UINT TreeSetIndent = 0x1107;
    constexpr UINT TreeGetImageList = 0x1108;
    constexpr UINT TreeSetImageList = 0x1109;
    constexpr UINT TreeGetNextItem = 0x110a;
    constexpr UINT TreeSelectItem = 0x110b;
    constexpr UINT TreeGetVisibleCount = 0x1110;
    constexpr UINT TreeHitTest = 0x1111;
    constexpr UINT TreeEnsureVisible = 0x1114;
    constexpr UINT TreeSetItemHeight = 0x111b;
    constexpr UINT TreeGetItemHeight = 0x111c;
    constexpr UINT TreeSetBackgroundColor = 0x111d;
    constexpr UINT TreeSetTextColor = 0x111e;
    constexpr UINT TreeGetBackgroundColor = 0x111f;
    constexpr UINT TreeGetTextColor = 0x1120;
    constexpr UINT TreeGetItemState = 0x1127;
    constexpr UINT TreeInsertItemW = 0x1132;
    constexpr UINT TreeGetItemW = 0x113e;
    constexpr UINT TreeSetItemW = 0x113f;
    constexpr UINT TreeItemText = 0x0001;
    constexpr UINT TreeItemImage = 0x0002;
    constexpr UINT TreeItemParam = 0x0004;
    constexpr UINT TreeItemState = 0x0008;
    constexpr UINT TreeItemHandle = 0x0010;
    constexpr UINT TreeItemSelectedImage = 0x0020;
    constexpr UINT TreeItemChildren = 0x0040;
    constexpr UINT TreeStateSelected = 0x0002;
    constexpr UINT TreeStateExpanded = 0x0020;
    constexpr UINT TreeExpandCollapse = 0x0001;
    constexpr UINT TreeExpandExpand = 0x0002;
    constexpr UINT TreeExpandToggle = 0x0003;
    constexpr UINT TreeNextRoot = 0x0000;
    constexpr UINT TreeNextSibling = 0x0001;
    constexpr UINT TreePreviousSibling = 0x0002;
    constexpr UINT TreeParent = 0x0003;
    constexpr UINT TreeChild = 0x0004;
    constexpr UINT TreeFirstVisible = 0x0005;
    constexpr UINT TreeNextVisible = 0x0006;
    constexpr UINT TreePreviousVisible = 0x0007;
    constexpr UINT TreeCaret = 0x0009;
    constexpr UINT TreeLastVisible = 0x000a;
    constexpr UINT TreeNotifySelectionChangingW = static_cast<UINT>(-450);
    constexpr UINT TreeNotifySelectionChangedW = static_cast<UINT>(-451);
    constexpr UINT UpDownSetRange = 0x0465;
    constexpr UINT UpDownGetRange = 0x0466;
    constexpr UINT UpDownSetPosition = 0x0467;
    constexpr UINT UpDownGetPosition = 0x0468;
    constexpr UINT UpDownSetBuddy = 0x0469;
    constexpr UINT UpDownGetBuddy = 0x046a;
    constexpr UINT UpDownSetBase = 0x046d;
    constexpr UINT UpDownGetBase = 0x046e;
    constexpr UINT UpDownSetRange32 = 0x046f;
    constexpr UINT UpDownGetRange32 = 0x0470;
    constexpr UINT UpDownSetPosition32 = 0x0471;
    constexpr UINT UpDownGetPosition32 = 0x0472;
    constexpr UINT UpDownNotifyDeltaPosition = static_cast<UINT>(-722);
    constexpr UINT ListViewColumnFormat = 0x0001;
    constexpr UINT ListViewColumnWidth = 0x0002;
    constexpr UINT ListViewColumnText = 0x0004;
    constexpr UINT ListViewColumnSubItem = 0x0008;
    constexpr UINT ListViewColumnImage = 0x0010;
    constexpr UINT ListViewColumnOrder = 0x0020;
    constexpr UINT ListViewItemText = 0x0001;
    constexpr UINT ListViewItemImage = 0x0002;
    constexpr UINT ListViewItemParam = 0x0004;
    constexpr UINT ListViewItemState = 0x0008;
    constexpr UINT ListViewStateSelected = 0x0002;
    constexpr UINT ListViewStateFocused = 0x0001;
    constexpr UINT ListViewHitNowhere = 0x0001;
    constexpr UINT ListViewHitOnItemIcon = 0x0002;
    constexpr UINT ListViewHitOnItemLabel = 0x0004;
    // LVS_OWNERDATA. LVM_SETITEMCOUNT is defined only for this virtual
    // ListView style; applying it to a retained-item view invents blank rows.
    constexpr DWORD ListViewStyleOwnerData = 0x00001000u;
    constexpr DWORD ListViewStyleReport = 0x0001u;
    constexpr DWORD ListViewStyleNoColumnHeader = 0x4000u;
    constexpr DWORD ListViewStyleNoSortHeader = 0x8000u;
    constexpr int ListViewAutosize = -1;
    constexpr int ListViewAutosizeUseHeader = -2;
    constexpr int ListViewLabelPadding = 12;
    constexpr int ListViewHeaderPadding = 11;
    constexpr int ListViewHeaderAdornmentWidth = 10;

    int ListViewCheckBoxSize(int rowHeight)
    {
        return (std::max)(8, (std::min)(13, rowHeight - 4));
    }
    constexpr UINT ListViewExtendedGridLines = 0x00000001;
    constexpr UINT ListViewExtendedCheckBoxes = 0x00000004;
    constexpr UINT ListViewStateImageMask = 0x0000f000;
    constexpr UINT ListViewNextItemSelected = 0x0002;
    constexpr UINT ListViewNotifyGetDisplayInfoW = static_cast<UINT>(-177); // LVN_GETDISPINFOW
    constexpr UINT ListViewNotifyGetDisplayInfoA = static_cast<UINT>(-150);
    constexpr UINT ListViewNotifyItemChanged = static_cast<UINT>(-101); // LVN_ITEMCHANGED
    constexpr UINT ListViewNotifyItemActivate = static_cast<UINT>(-114); // LVN_ITEMACTIVATE
    constexpr UINT ListViewNotifyColumnClick = static_cast<UINT>(-108);
    constexpr UINT ListViewNotifyBeginLabelEditW = static_cast<UINT>(-175); // LVN_BEGINLABELEDITW
    constexpr UINT ListViewNotifyEndLabelEditW = static_cast<UINT>(-176); // LVN_ENDLABELEDITW
    constexpr UINT ListViewNotifyBeginLabelEditA = static_cast<UINT>(-105);
    constexpr UINT ListViewNotifyEndLabelEditA = static_cast<UINT>(-106);
    constexpr UINT ListViewStoreDisplayInfo = 0x1000; // LVIF_DI_SETITEM
    constexpr UINT ListViewNoRecompute = 0x0800;
    constexpr UINT NotifyClick = static_cast<UINT>(-2); // NM_CLICK
    constexpr UINT NotifyDoubleClick = static_cast<UINT>(-3); // NM_DBLCLK
    constexpr UINT NotifyRightDoubleClick = static_cast<UINT>(-6); // NM_RDBLCLK
    constexpr UINT NotifyReleasedCapture = static_cast<UINT>(-16); // NM_RELEASEDCAPTURE
    constexpr BYTE ToolbarStateEnabled = 0x04;
    constexpr BYTE ToolbarStateChecked = 0x01;
    constexpr BYTE ToolbarStatePressed = 0x02;
    constexpr BYTE ToolbarStateHidden = 0x08;
    constexpr BYTE ToolbarStateIndeterminate = 0x10;
    constexpr BYTE ToolbarStateMarked = 0x80;
    constexpr BYTE ToolbarStyleDropDown = 0x08;
    constexpr BYTE ToolbarStyleCheck = 0x02;
    constexpr BYTE ToolbarStyleGroup = 0x04;
    constexpr DWORD ToolbarFlat = 0x0800;
    constexpr DWORD ToolbarList = 0x1000;

    MiniGdi::Color ColorFromGuestColorRef(COLORREF color)
    {
        return MiniGdi::MakeColor(
            static_cast<std::uint8_t>(color & 0xff),
            static_cast<std::uint8_t>((color >> 8) & 0xff),
            static_cast<std::uint8_t>((color >> 16) & 0xff));
    }

    struct GuestListViewColumnW final
    {
        UINT mask;
        int format;
        int width;
        LPWSTR text;
        int textCapacity;
        int subItem;
        int image;
        int order;
    };

    struct GuestListViewItemW final
    {
        UINT mask;
        int item;
        int subItem;
        UINT state;
        UINT stateMask;
        LPWSTR text;
        int textCapacity;
        int image;
        LPARAM itemData;
    };

    struct ListViewCell
    {
        std::wstring text;
        std::uint64_t callbackId = 0;
    };
    using ListViewRows = std::vector<std::vector<ListViewCell>>;

    void MoveListViewColumn(std::vector<int>& orders, size_t column, int position)
    {
        const int old = orders[column];
        for (auto& order : orders)
        {
            if (old < position && order > old && order <= position) --order;
            else if (old > position && order >= position && order < old) ++order;
        }
        orders[column] = position;
    }

    // COMBOBOXEXITEMW through lParam. ComboBoxEx clients use the text field
    // to publish each item's current caption.
    struct GuestComboBoxExItemW final
    {
        UINT mask;
        INT_PTR item;
        LPWSTR text;
        int textCapacity;
        int image;
        int selectedImage;
        int overlay;
        int indent;
        LPARAM itemData;
    };
    static_assert(offsetof(GuestComboBoxExItemW, text) == 16,
        "COMBOBOXEXITEMW x64 text offset mismatch");
    static_assert(sizeof(GuestComboBoxExItemW) == 56,
        "COMBOBOXEXITEMW x64 guest ABI mismatch");

    struct GuestNotifyHeader final
    {
        HWND from;
        UINT_PTR identifier;
        UINT code;
    };

    struct GuestDrawItem final
    {
        UINT controlType;
        UINT controlId;
        UINT itemId;
        UINT itemAction;
        UINT itemState;
        HWND itemWindow;
        HDC dc;
        RECT itemRect;
        ULONG_PTR itemData;
    };
    struct GuestMeasureItem final
    {
        UINT controlType; UINT controlId; UINT itemId;
        UINT itemWidth; UINT itemHeight; ULONG_PTR itemData;
    };

    // NM_CUSTOMDRAW is the common prefix of the control-specific custom-draw
    // notifications. Keep writable trailing storage because applications cast
    // this pointer to NMLVCUSTOMDRAW/NMTVCUSTOMDRAW and related structures.
    struct GuestCustomDrawNotification final
    {
        GuestNotifyHeader header;
        DWORD drawStage;
        DWORD drawStagePadding;
        HDC dc;
        RECT bounds;
        DWORD_PTR itemSpec;
        UINT itemState;
        UINT itemStatePadding;
        LPARAM itemData;
        BYTE controlSpecific[128];
    };
    static_assert(offsetof(GuestCustomDrawNotification, dc) == 32,
        "Guest NMCUSTOMDRAW HDC offset must remain x64-compatible.");
    static_assert(offsetof(GuestCustomDrawNotification, itemData) == 72,
        "Guest NMCUSTOMDRAW LPARAM offset must remain x64-compatible.");

    constexpr UINT NotifyCustomDraw = static_cast<UINT>(-12);
    constexpr DWORD CustomDrawDoDefault = 0x00000000u;
    constexpr DWORD CustomDrawSkipDefault = 0x00000004u;
    constexpr DWORD CustomDrawNotifyPostPaint = 0x00000010u;
    constexpr DWORD CustomDrawNotifyItemDraw = 0x00000020u;
    constexpr DWORD CustomDrawNotifySubItemDraw = 0x00000020u;
    constexpr DWORD CustomDrawPrePaint = 0x00000001u;
    constexpr DWORD CustomDrawPostPaint = 0x00000002u;
    constexpr DWORD CustomDrawItem = 0x00010000u;
    constexpr DWORD CustomDrawSubItem = 0x00020000u;
    constexpr DWORD CustomDrawItemPrePaint = CustomDrawItem | CustomDrawPrePaint;
    constexpr DWORD CustomDrawItemPostPaint = CustomDrawItem | CustomDrawPostPaint;

    struct GuestListViewDisplayInfoW final
    {
        GuestNotifyHeader header;
        GuestListViewItemW item;
        int indent;
        int groupId;
        UINT columnCount;
        UINT* columns;
        int* columnFormats;
        int group;
    };
    static_assert(sizeof(GuestListViewDisplayInfoW) == 112, "NMLVDISPINFO x64 ABI");

    struct GuestListViewHitTestInfo final
    {
        POINT point;
        UINT flags;
        int item;
        int subItem;
        int group;
    };

    // NMLISTVIEW/NMITEMACTIVATE share this prefix.  The compact bridge model
    // deliberately sends the common fields for selection and activation, so
    // owners can keep their usual WM_NOTIFY dispatch rather than special-case
    // UWP input.
    struct GuestListViewNotification final
    {
        GuestNotifyHeader header;
        int item;
        int subItem;
        UINT newState;
        UINT oldState;
        UINT changed;
        POINT action;
        LPARAM itemData;
        UINT keyFlags;
    };
    static_assert(sizeof(GuestListViewNotification) == 72,
        "Guest NMITEMACTIVATE layout must remain x64-compatible.");

    using GuestListViewCompare = int(CALLBACK*)(LPARAM, LPARAM, LPARAM);

    int InvokeGuestListViewCompare(
        GuestListViewCompare compare,
        LPARAM left,
        LPARAM right,
        LPARAM parameter,
        DWORD* exceptionCode)
    {
        if (exceptionCode)
        {
            *exceptionCode = ERROR_SUCCESS;
        }
        __try
        {
            return compare(left, right, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (exceptionCode)
            {
                *exceptionCode = GetExceptionCode();
            }
            return 0;
        }
    }

    struct GuestToolbarButton final
    {
        int bitmap;
        int command;
        BYTE state;
        BYTE style;
        BYTE reserved[6];
        UINT_PTR data;
        INT_PTR text;
    };

    struct GuestRebarBandInfoW final
    {
        UINT size;
        UINT mask;
        UINT style;
        COLORREF foreground;
        COLORREF background;
        LPWSTR text;
        UINT textCapacity;
        int image;
        HWND child;
        UINT minimumChildWidth;
        UINT minimumChildHeight;
        UINT width;
    };

    struct RebarBand final
    {
        HWND child = nullptr;
        UINT style = 0;
        int minimumWidth = GuestMetrics::ToolbarButtonExtent;
        int minimumHeight = GuestMetrics::ToolbarHeight;
        int width = 0;
        int naturalWidth = 0;
        int naturalHeight = 0;
    };

    int SetWindowPosExtent(int value);

    bool IsRebarBandHidden(const RebarBand& band)
    {
        return (band.style & RebarBandStyleHidden) != 0;
    }

    int RebarBandPreferredWidth(const RebarBand& band)
    {
        return (std::max)(band.minimumWidth,
            band.width > 0 ? band.width : band.naturalWidth);
    }

    int RebarBandHeight(const RebarBand& band)
    {
        // REBARBANDINFO permits a zero child height. In that case the common
        // control uses its normal control-strip height rather than collapsing
        // the row to a single pixel.
        if (band.minimumHeight > 0) return band.minimumHeight;
        if (band.naturalHeight > 0) return band.naturalHeight;
        return GuestMetrics::ToolbarHeight;
    }

    int ValidatedRebarDimension(UINT value)
    {
        // Match comctl32's defensive validation. Applications commonly leave
        // unused trailing REBARBANDINFO members uninitialized; Wine and native
        // comctl32 reject implausible values instead of turning them into a
        // gigantic band. Validate before applying the bridge surface limit.
        if (value > 65535u)
        {
            return 0;
        }
        return SetWindowPosExtent(static_cast<int>(value));
    }

    int ValidatedRebarChildHeight(UINT value)
    {
        const int height = ValidatedRebarDimension(value);
        // A horizontal rebar row cannot have a useful minimum taller than the
        // guest desktop. Values such as a ComboBox's requested drop-list
        // height belong to its popup, not to the closed band.
        return height > GuestMetrics::CurrentScreenHeight() ? 0 : height;
    }

    std::vector<int> RebarRowHeights(const std::vector<RebarBand>& bands, int availableWidth)
    {
        const int width = (std::max)(1, availableWidth);
        std::vector<int> heights;
        int rowWidth = 0;
        int rowHeight = 0;
        bool rowHasBand = false;
        for (const auto& band : bands)
        {
            if (IsRebarBandHidden(band) || !band.child) continue;
            const int desiredWidth = (std::min)(width,
                (std::max)(0, band.minimumWidth));
            const bool startsRow = rowHasBand &&
                (((band.style & RebarBandStyleBreak) != 0) || rowWidth + desiredWidth > width);
            if (startsRow)
            {
                heights.push_back(rowHeight);
                rowWidth = 0;
                rowHeight = 0;
                rowHasBand = false;
            }
            rowWidth = SaturatingAdd(rowWidth, desiredWidth);
            rowHeight = (std::max)(rowHeight, RebarBandHeight(band));
            rowHasBand = true;
        }
        if (rowHasBand) heights.push_back(rowHeight);
        return heights;
    }

    int RequiredRebarHeight(const std::vector<RebarBand>& bands, int availableWidth)
    {
        int totalHeight = 0;
        for (const int rowHeight : RebarRowHeights(bands, availableWidth))
        {
            totalHeight = SaturatingAdd(totalHeight, rowHeight);
        }
        return totalHeight > 0 ? totalHeight : GuestMetrics::ToolbarHeight;
    }

    struct GuestProgressRange final
    {
        int low;
        int high;
    };

    struct GuestTabItemW final
    {
        UINT mask;
        DWORD state;
        DWORD stateMask;
        LPWSTR text;
        int textCapacity;
        int image;
        LPARAM itemData;
    };

    struct GuestTabHitTestInfo final
    {
        POINT point;
        UINT flags;
    };

    struct GuestHeaderItemW final
    {
        UINT mask;
        int width;
        LPWSTR text;
        HBITMAP bitmap;
        int textCapacity;
        int format;
        LPARAM itemData;
        int image;
        int order;
    };

    struct GuestHeaderHitTestInfo final
    {
        POINT point;
        UINT flags;
        int item;
    };

    // WINDOWPOS is hidden by some UWP SDK partitions even though HDLAYOUT
    // still carries a pointer to its ABI. Keep the Win32 layout locally so the
    // guest structure remains binary-compatible without depending on that
    // desktop-only declaration.
    struct GuestWindowPosition final
    {
        HWND window;
        HWND insertAfter;
        int x;
        int y;
        int cx;
        int cy;
        UINT flags;
    };
    static_assert(sizeof(GuestWindowPosition) == 40,
        "Guest WINDOWPOS layout must remain x64-compatible.");

    struct GuestNcCalcSizeParams final
    {
        RECT rectangles[3];
        GuestWindowPosition* windowPosition;
    };

    struct GuestHeaderLayout final
    {
        RECT* rect;
        GuestWindowPosition* windowPosition;
    };

    struct GuestHeaderNotification final
    {
        GuestNotifyHeader header;
        int item;
        int button;
        GuestHeaderItemW* headerItem;
    };

    struct GuestTreeItemW final
    {
        UINT mask;
        HANDLE item;
        UINT state;
        UINT stateMask;
        LPWSTR text;
        int textCapacity;
        int image;
        int selectedImage;
        int children;
        LPARAM itemData;
    };

    struct GuestTreeInsertW final
    {
        HANDLE parent;
        HANDLE insertAfter;
        GuestTreeItemW item;
    };

    struct GuestTreeHitTestInfo final
    {
        POINT point;
        UINT flags;
        HANDLE item;
    };

    struct GuestTreeNotification final
    {
        GuestNotifyHeader header;
        UINT action;
        GuestTreeItemW oldItem;
        GuestTreeItemW newItem;
        POINT dragPoint;
    };

    struct GuestUpDownNotification final
    {
        GuestNotifyHeader header;
        int position;
        int delta;
    };

    struct TreeNode final
    {
        ULONG_PTR token = 0;
        ULONG_PTR parent = 0;
        std::vector<ULONG_PTR> children;
        std::wstring text;
        LPARAM itemData = 0;
        UINT state = 0;
        int image = -1;
        int selectedImage = -1;
        int declaredChildren = 0;
    };

    struct VisibleTreeNode final
    {
        ULONG_PTR token = 0;
        int depth = 0;
    };

    const TreeNode* FindTreeNode(const std::vector<TreeNode>& nodes, ULONG_PTR token)
    {
        const auto found = std::find_if(nodes.begin(), nodes.end(), [token](const TreeNode& node)
        {
            return node.token == token;
        });
        return found == nodes.end() ? nullptr : &*found;
    }

    TreeNode* FindTreeNode(std::vector<TreeNode>& nodes, ULONG_PTR token)
    {
        const auto found = std::find_if(nodes.begin(), nodes.end(), [token](const TreeNode& node)
        {
            return node.token == token;
        });
        return found == nodes.end() ? nullptr : &*found;
    }

    void AppendVisibleTreeNodes(
        const std::vector<TreeNode>& nodes,
        ULONG_PTR parent,
        int depth,
        std::vector<VisibleTreeNode>* visible)
    {
        if (!visible || visible->size() >= 4096 || depth > 128)
        {
            return;
        }
        for (const auto& node : nodes)
        {
            if (node.parent != parent)
            {
                continue;
            }
            visible->push_back(VisibleTreeNode{ node.token, depth });
            if (visible->size() >= 4096)
            {
                return;
            }
            if ((node.state & TreeStateExpanded) != 0)
            {
                AppendVisibleTreeNodes(nodes, node.token, depth + 1, visible);
            }
        }
    }

    std::vector<VisibleTreeNode> VisibleTreeNodes(const std::vector<TreeNode>& nodes)
    {
        std::vector<VisibleTreeNode> visible;
        visible.reserve(nodes.size());
        AppendVisibleTreeNodes(nodes, 0, 0, &visible);
        return visible;
    }

    // LVITEM/LVCOLUMN text is a pointer into guest-owned mapped memory.  It
    // is optional even when the structure itself is present, and real-world
    // callers use the (-1) callback sentinel too.  Do not let either an
    // uninitialised optional member or a bad guest pointer take down the host
    // UI thread.  The bounded probe happens before constructing a std::wstring
    // so C++ unwinding never crosses the SEH boundary.
    bool TryReadGuestWideString(LPCWSTR source, std::wstring* destination)
    {
        if (!destination)
        {
            return false;
        }
        destination->clear();
        const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(source);
        if (address <= 0xffff || address == (std::numeric_limits<ULONG_PTR>::max)())
        {
            return false;
        }

        size_t length = 0;
        __try
        {
            while (length < MaximumBuiltinControlTextLength && source[length] != L'\0')
            {
                ++length;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        if (length == MaximumBuiltinControlTextLength)
        {
            return false;
        }

        destination->assign(source, length);
        return true;
    }

    template <typename TValue>
    bool TryReadGuestValue(const TValue* source, TValue* destination)
    {
        if (!source || !destination || reinterpret_cast<ULONG_PTR>(source) <= 0xffff)
        {
            return false;
        }
        __try
        {
            *destination = *source;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool TryWriteGuestWideString(LPWSTR destination, size_t capacity, const std::wstring& source, size_t* written)
    {
        if (written)
        {
            *written = 0;
        }
        if (!destination || capacity == 0 || reinterpret_cast<ULONG_PTR>(destination) <= 0xffff)
        {
            return false;
        }
        const size_t copyCount = (std::min)(source.size(), capacity - 1);
        __try
        {
            if (copyCount != 0)
            {
                memcpy(destination, source.data(), copyCount * sizeof(wchar_t));
            }
            destination[copyCount] = L'\0';
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        if (written)
        {
            *written = copyCount;
        }
        return true;
    }

    template <typename TValue>
    bool TryWriteGuestValue(TValue* destination, const TValue& source)
    {
        if (!destination || reinterpret_cast<ULONG_PTR>(destination) <= 0xffff)
        {
            return false;
        }
        __try
        {
            *destination = source;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool TryMeasureBuiltinAnsiString(LPCSTR source, int* length)
    {
        const auto address = reinterpret_cast<ULONG_PTR>(source);
        if (address <= 0xffff || address == (std::numeric_limits<ULONG_PTR>::max)()) return false;
        __try
        {
            for (size_t i = 0; i < MaximumBuiltinControlTextLength; ++i)
            {
                if (!source[i]) { *length = static_cast<int>(i); return true; }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        return false;
    }

    bool TryCopyBuiltinAnsiString(LPSTR destination, const char* encoded, size_t count)
    {
        const auto address = reinterpret_cast<ULONG_PTR>(destination);
        if (address <= 0xffff || address == (std::numeric_limits<ULONG_PTR>::max)()) return false;
        __try
        {
            memcpy(destination, encoded, count);
            destination[count] = '\0';
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool TryReadBuiltinAnsiString(LPCSTR source, std::wstring& caption)
    {
        int length = 0;
        if (!TryMeasureBuiltinAnsiString(source, &length)) return false;
        if (!length) { caption.clear(); return true; }
        try
        {
            std::string captured(static_cast<size_t>(length) + 1, '\0');
            if (!TryCopyBuiltinAnsiString(&captured[0], source, length)) return false;
            const int required = ::MultiByteToWideChar(GuestAnsiCodePage, 0, captured.data(), length, nullptr, 0);
            if (required <= 0) return false;
            caption.resize(required);
            return ::MultiByteToWideChar(GuestAnsiCodePage, 0, captured.data(), length, &caption[0], required) == required;
        }
        catch (const std::bad_alloc&) { return false; }
    }

    enum class AnsiControlText { Input, Output, OutputLength };

    template <typename TDispatch>
    LRESULT NotifyListViewDisplayInfo(bool unicode, GuestListViewDisplayInfoW& info,
        std::wstring* output, const TDispatch& dispatch)
    {
        wchar_t wideBuffer[260]{};
        char ansiBuffer[260]{};
        std::string ansiLabel;
        if (output && !(info.item.mask & ListViewItemText)) output = nullptr;
        if (!unicode)
        {
            switch (info.header.code)
            {
            case ListViewNotifyGetDisplayInfoW: info.header.code = ListViewNotifyGetDisplayInfoA; break;
            case ListViewNotifyBeginLabelEditW: info.header.code = ListViewNotifyBeginLabelEditA; break;
            case ListViewNotifyEndLabelEditW: info.header.code = ListViewNotifyEndLabelEditA; break;
            }
        }
        if (output)
        {
            info.item.text = unicode ? wideBuffer : reinterpret_cast<LPWSTR>(ansiBuffer);
            info.item.textCapacity = unicode ? static_cast<int>(_countof(wideBuffer)) : static_cast<int>(sizeof(ansiBuffer));
        }
        else if (!unicode && info.item.text)
        {
            const int bytes = ::WideCharToMultiByte(GuestAnsiCodePage, 0, info.item.text, -1, nullptr, 0, nullptr, nullptr);
            if (bytes > 0)
            {
                ansiLabel.resize(bytes);
                if (::WideCharToMultiByte(GuestAnsiCodePage, 0, info.item.text, -1, &ansiLabel[0], bytes,
                    nullptr, nullptr) != bytes) ansiLabel.clear();
            }
            info.item.text = ansiLabel.empty() ? nullptr : reinterpret_cast<LPWSTR>(&ansiLabel[0]);
            info.item.textCapacity = static_cast<int>(ansiLabel.size());
        }
        const auto result = dispatch(reinterpret_cast<LPARAM>(&info));
        if (output)
        {
            // A parent can either fill the supplied buffer or replace pszText.
            wideBuffer[_countof(wideBuffer) - 1] = L'\0';
            ansiBuffer[sizeof(ansiBuffer) - 1] = '\0';
            if (unicode) TryReadGuestWideString(info.item.text, output);
            else TryReadBuiltinAnsiString(reinterpret_cast<LPCSTR>(info.item.text), *output);
        }
        return result;
    }

    template <typename TItem, typename TDispatch>
    LRESULT DispatchAnsiControlItem(LPARAM parameter, UINT textMask, AnsiControlText direction,
        LRESULT failure, const TDispatch& dispatch)
    {
        auto* guest = reinterpret_cast<TItem*>(parameter);
        TItem item{};
        if (!TryReadGuestValue(guest, &item)) return failure;
        const bool textOnly = direction == AnsiControlText::OutputLength;
        const bool hasText = textOnly || !textMask || (item.mask & textMask) != 0;
        const bool output = direction != AnsiControlText::Input;
        const auto oldPointer = item.text;
        const int oldCapacity = item.textCapacity;
        try
        {
            std::wstring text;
            if (hasText)
            {
                if (output)
                {
                    if (oldPointer && oldCapacity > 0)
                    {
                        const auto capacity = (std::min)(static_cast<size_t>(oldCapacity), MaximumBuiltinControlTextLength + 1);
                        text.resize(capacity, L'\0');
                        item.textCapacity = static_cast<int>(capacity);
                        item.text = &text[0];
                    }
                }
                else if (oldPointer && reinterpret_cast<ULONG_PTR>(oldPointer) != (std::numeric_limits<ULONG_PTR>::max)())
                {
                    if (!TryReadBuiltinAnsiString(reinterpret_cast<LPCSTR>(oldPointer), text)) return failure;
                    item.text = const_cast<LPWSTR>(text.c_str());
                }
            }
            const auto result = dispatch(reinterpret_cast<LPARAM>(&item));
            if (!output || (!textOnly && !result)) return result;
            size_t copied = 0;
            const bool callbackPointer = reinterpret_cast<ULONG_PTR>(item.text) == (std::numeric_limits<ULONG_PTR>::max)();
            if (hasText && !callbackPointer)
            {
                if (text.empty()) return failure;
                const int bytes = ::WideCharToMultiByte(GuestAnsiCodePage, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (bytes <= 0) return failure;
                std::string encoded(static_cast<size_t>(bytes), '\0');
                if (::WideCharToMultiByte(GuestAnsiCodePage, 0, text.c_str(), -1, &encoded[0], bytes,
                    nullptr, nullptr) != bytes) return failure;
                copied = (std::min)(static_cast<size_t>(oldCapacity - 1), static_cast<size_t>(bytes - 1));
                if (!TryCopyBuiltinAnsiString(reinterpret_cast<LPSTR>(oldPointer), encoded.data(), copied)) return failure;
            }
            if (textOnly) return static_cast<LRESULT>(copied);
            if (!callbackPointer) item.text = oldPointer;
            item.textCapacity = oldCapacity;
            return TryWriteGuestValue(guest, item) ? result : failure;
        }
        catch (const std::bad_alloc&) { return failure; }
    }

    bool IsValidWindowExtraOffset(int index, size_t available, size_t valueSize)
    {
        // Positive indices are byte offsets, not array indexes. USER32 permits
        // unaligned offsets as long as the complete LONG/LONG_PTR fits in the
        // class/window allocation declared at registration time.
        if (index < 0 || valueSize == 0)
        {
            return false;
        }
        const size_t offset = static_cast<size_t>(index);
        return offset <= available && valueSize <= available - offset;
    }

    int SetWindowPosExtent(int value)
    {
        // The first surface is deliberately bounded to keep an untrusted PE
        // from turning one SetWindowPos call into a huge allocation.  Zero is
        // valid (unlike the CreateWindow default sizing rule).
        const int viewportLimit = (std::max)(GuestMetrics::CurrentScreenWidth(),
            GuestMetrics::CurrentScreenHeight());
        const int maximum = (std::min)(8192, (std::max)(2048, viewportLimit));
        return (std::max)(0, (std::min)(value, maximum));
    }

    int ConstrainWindowExtent(int value, LONG minimum, LONG maximum)
    {
        const int lower = SetWindowPosExtent(minimum);
        const int upper = (std::max)(lower, SetWindowPosExtent(maximum));
        return (std::max)(lower, (std::min)(upper, value));
    }

    bool HasArea(const RECT& rect)
    {
        return rect.left < rect.right && rect.top < rect.bottom;
    }

    RECT ClipToSurface(const RECT* requested, const MiniGdi::Surface& surface)
    {
        const LONG width = static_cast<LONG>((std::max)(0, surface.Width()));
        const LONG height = static_cast<LONG>((std::max)(0, surface.Height()));
        RECT clipped = requested
            ? *requested
            : RECT{ 0, 0, width, height };
        clipped.left = (std::max)(0L, (std::min)(clipped.left, width));
        clipped.top = (std::max)(0L, (std::min)(clipped.top, height));
        clipped.right = (std::max)(0L, (std::min)(clipped.right, width));
        clipped.bottom = (std::max)(0L, (std::min)(clipped.bottom, height));
        return clipped;
    }

    MiniGdi::Color SystemColorBrush(ULONG_PTR encodedBrush)
    {
        // WNDCLASS permits (HBRUSH)(COLOR_* + 1). The guest is deliberately
        // given a small, stable palette rather than host theme handles.
        const ULONG_PTR color = encodedBrush - 1;
        switch (color)
        {
        case 1:  // COLOR_BACKGROUND
        case 6:  // COLOR_WINDOWFRAME
        case 7:  // COLOR_MENUTEXT
        case 8:  // COLOR_WINDOWTEXT
        case 18: // COLOR_BTNTEXT
            return MiniGdi::OpaqueBlack;
        case 9:  // COLOR_CAPTIONTEXT
        case 14: // COLOR_HIGHLIGHTTEXT
        case 20: // COLOR_BTNHIGHLIGHT
            return MiniGdi::OpaqueWhite;
        case 13: // COLOR_HIGHLIGHT
        case 26: // COLOR_HOTLIGHT
            return MiniGdi::MakeColor(0, 120, 215);
        case 16: // COLOR_BTNSHADOW
        case 17: // COLOR_GRAYTEXT
        case 21: // COLOR_3DDKSHADOW
            return MiniGdi::MakeColor(128, 128, 128);
        case 15: // COLOR_BTNFACE / COLOR_3DFACE
        case 22: // COLOR_3DLIGHT
        case 24: // COLOR_INFOBK
            return MiniGdi::MakeColor(240, 240, 240);
        case 5:  // COLOR_WINDOW
        default:
            return MiniGdi::OpaqueWhite;
        }
    }

    bool ToMiniGdiObject(HGDIOBJ object, MiniGdi::ObjectHandle* result)
    {
        if (!result)
        {
            return false;
        }
        const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(object);
        if (raw == 0 || raw > static_cast<ULONG_PTR>((std::numeric_limits<MiniGdi::ObjectHandle>::max)()))
        {
            return false;
        }
        *result = static_cast<MiniGdi::ObjectHandle>(raw);
        return true;
    }

    int SaturatingAdd(int value, int delta)
    {
        const std::int64_t result = static_cast<std::int64_t>(value) + delta;
        if (result > (std::numeric_limits<int>::max)())
        {
            return (std::numeric_limits<int>::max)();
        }
        if (result < (std::numeric_limits<int>::min)())
        {
            return (std::numeric_limits<int>::min)();
        }
        return static_cast<int>(result);
    }

    WORD SignedCoordinateWord(int value)
    {
        const int bounded = (std::max)(static_cast<int>((std::numeric_limits<short>::min)()),
            (std::min)(static_cast<int>((std::numeric_limits<short>::max)()), value));
        return static_cast<WORD>(static_cast<short>(bounded));
    }

    WPARAM MouseKeyState(PointerPointProperties^ properties)
    {
        if (!properties)
        {
            return 0;
        }

        WPARAM result = 0;
        if (properties->IsLeftButtonPressed) result |= GuestAbi::MkLButton;
        if (properties->IsMiddleButtonPressed) result |= GuestAbi::MkMButton;
        if (properties->IsRightButtonPressed) result |= GuestAbi::MkRButton;
        if (properties->IsXButton1Pressed) result |= GuestAbi::MkXButton1;
        if (properties->IsXButton2Pressed) result |= GuestAbi::MkXButton2;
        if (MouseInput().GetKeyState(static_cast<int>(GuestAbi::VkShift)) & 0x8000)
            result |= GuestAbi::MkShift;
        if (MouseInput().GetKeyState(static_cast<int>(GuestAbi::VkControl)) & 0x8000)
            result |= GuestAbi::MkControl;
        return result;
    }

    POINT MapHostPointerToGuestScreen(
        int viewportWidth, int viewportHeight, POINT viewportOrigin,
        const Point& hostPosition, Image^ image)
    {
        double x = hostPosition.X;
        double y = hostPosition.Y;

        // CoreWindow reports positions in root-view coordinates whereas the
        // guest surface is letterboxed inside its XAML Image. Convert to
        // client pixels so a resized/scaled guest sees normal WM_MOUSE*
        // coordinates rather than the app's global coordinates.
        if (image && image->ActualWidth > 0.0 && image->ActualHeight > 0.0)
        {
            try
            {
                GeneralTransform^ transform = image->TransformToVisual(nullptr);
                GeneralTransform^ inverse = transform ? transform->Inverse : nullptr;
                const Point localPosition = inverse
                    ? inverse->TransformPoint(hostPosition)
                    : hostPosition;
                const double scale = (std::min)(
                    image->ActualWidth / static_cast<double>(viewportWidth),
                    image->ActualHeight / static_cast<double>(viewportHeight));
                if (scale > 0.0)
                {
                    const double renderedWidth = viewportWidth * scale;
                    const double renderedHeight = viewportHeight * scale;
                    // Convert the CoreWindow point all the way back into the
                    // Image's local coordinate space first.  Subtracting only
                    // the transformed origin mixes physical view coordinates
                    // with pre-transform ActualWidth/ActualHeight when the
                    // CoreShell desktop has an outer RenderTransform (Xbox).
                    x = (localPosition.X - (image->ActualWidth - renderedWidth) / 2.0) / scale;
                    y = (localPosition.Y - (image->ActualHeight - renderedHeight) / 2.0) / scale;
                }
            }
            catch (...)
            {
                // Fall back to the root coordinates if the visual is being
                // torn down while an input callback is in flight.
            }
        }

        const auto screenCoordinate = [](double pixel, LONG origin)
        {
            if (!std::isfinite(pixel)) return origin;
            const double screen = std::trunc(pixel) + origin;
            return static_cast<LONG>(std::clamp(screen,
                static_cast<double>((std::numeric_limits<LONG>::min)()),
                static_cast<double>((std::numeric_limits<LONG>::max)())));
        };
        return {screenCoordinate(x, viewportOrigin.x), screenCoordinate(y, viewportOrigin.y)};
    }

    int PointerOffset(LONG screen, LONG origin)
    {
        const auto offset = static_cast<std::int64_t>(screen) - origin;
        return static_cast<int>(std::clamp(offset,
            static_cast<std::int64_t>((std::numeric_limits<int>::min)()),
            static_cast<std::int64_t>((std::numeric_limits<int>::max)())));
    }

    WORD XButtonFromUpdate(PointerUpdateKind update)
    {
        switch (update)
        {
        case PointerUpdateKind::XButton2Pressed:
        case PointerUpdateKind::XButton2Released:
            return GuestAbi::XButton2;
        default:
            return GuestAbi::XButton1;
        }
    }

    HDC ToGuestDc(MiniGdi::DcHandle dc)
    {
        return reinterpret_cast<HDC>(static_cast<ULONG_PTR>(dc));
    }

    MiniGdi::DcHandle FromGuestDc(HDC dc)
    {
        const ULONG_PTR value = reinterpret_cast<ULONG_PTR>(dc);
        return value > static_cast<ULONG_PTR>((std::numeric_limits<MiniGdi::DcHandle>::max)())
            ? MiniGdi::InvalidDc
            : static_cast<MiniGdi::DcHandle>(value);
    }

    void QueuePresentation(const std::shared_ptr<GuestPresentationState>& presentation, std::uint64_t ticket);
}

namespace Win32Bridge
{
namespace Bridge
{
struct GuestPresentationState final
{
    std::mutex lock;
    Platform::Agile<CoreDispatcher^> dispatcher;
    Platform::Agile<Image^> image;
    Platform::Agile<Panel^> surfaceHost;
    Platform::Agile<SwapChainPanel^> swapChainPanel;
    HWND swapChainWindow = nullptr;
    std::uint64_t swapChainGeneration = 0;
    std::atomic<bool> swapChainRevealRequested{false};
    Platform::Agile<WriteableBitmap^> bitmap;
    std::shared_ptr<std::vector<MiniGdi::Color>> pixels;
    int width = 0;
    int height = 0;
    std::function<void(int, int)> initialSizeHandler;
    SIZE initialWindowSize{};
    POINT viewportOrigin{};
    std::uint64_t epoch = 0;
    std::uint64_t frameSerial = 0;
    std::uint64_t queuedTicket = 0;
    std::uint64_t nextTicket = 0;
    bool active = false;
    bool presentQueued = false;
};

namespace
{
    void QueueLatestSoftwareFrame(const std::shared_ptr<GuestPresentationState>& presentation)
    {
        std::uint64_t ticket;
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->active || !presentation->pixels || presentation->presentQueued) return;
            presentation->presentQueued = true;
            ticket = ++presentation->nextTicket;
            presentation->queuedTicket = ticket;
        }
        QueuePresentation(presentation, ticket);
    }

    HRESULT UpdateSwapChainPanel(const std::shared_ptr<GuestPresentationState>& presentation,
        std::uint64_t generation, IDXGISwapChain* chain)
    {
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (generation != presentation->swapChainGeneration || (chain && !presentation->active))
                return DXGI_ERROR_INVALID_CALL;
        }
        auto panel = presentation->swapChainPanel.Get();
        if (!panel)
        {
            if (!chain) return S_OK;
            auto host = presentation->surfaceHost.Get();
            if (!host) return DXGI_ERROR_UNSUPPORTED;
            panel = ref new SwapChainPanel();
            panel->Visibility = Visibility::Collapsed;
            panel->IsHitTestVisible = false;
            // Lay out the GPU surface under the software image while the guest prepares its first frame.
            host->Children->InsertAt(0, panel);
            presentation->swapChainPanel = Platform::Agile<SwapChainPanel^>(panel);
        }
        ComPtr<ISwapChainPanelNative> nativePanel;
        auto result = reinterpret_cast<IInspectable*>(panel)->QueryInterface(IID_PPV_ARGS(&nativePanel));
        if (SUCCEEDED(result)) result = nativePanel->SetSwapChain(chain);
        if (!chain || SUCCEEDED(result))
        {
            if (auto image = presentation->image.Get()) image->Opacity = 1.0;
            panel->Visibility = chain ? Visibility::Visible : Visibility::Collapsed;
            QueueLatestSoftwareFrame(presentation);
        }
        return result;
    }

    void RequestSwapChainReveal(const std::shared_ptr<GuestPresentationState>& presentation,
        std::uint64_t generation)
    {
        if (presentation->swapChainRevealRequested.load(std::memory_order_relaxed)) return;
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->active || presentation->swapChainGeneration != generation ||
                presentation->swapChainRevealRequested) return;
            presentation->swapChainRevealRequested = true;
        }
        const auto reveal = [presentation, generation]()
        {
            HWND window;
            {
                std::lock_guard<std::mutex> guard(presentation->lock);
                if (!presentation->active || presentation->swapChainGeneration != generation) return;
                window = presentation->swapChainWindow;
            }
            try
            {
                // Keep the Image in layout because guest input uses its transform.
                if (auto image = presentation->image.Get()) image->Opacity = 0.0;
            }
            catch (...)
            {
                std::lock_guard<std::mutex> guard(presentation->lock);
                if (presentation->swapChainGeneration == generation) presentation->swapChainRevealRequested = false;
                return;
            }
            try
            {
                RuntimeDiagnostics::Record(L"DXGI: first GPU frame submitted for guest window " +
                    std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) + L".");
            }
            catch (...) {}
        };
        try
        {
            if (auto dispatcher = presentation->dispatcher.Get())
            {
                if (dispatcher->HasThreadAccess) reveal();
                else dispatcher->RunAsync(CoreDispatcherPriority::Normal, ref new DispatchedHandler(reveal));
                return;
            }
        }
        catch (...) {}
        std::lock_guard<std::mutex> guard(presentation->lock);
        if (presentation->swapChainGeneration == generation) presentation->swapChainRevealRequested = false;
    }

    void DetachSwapChainPanel(const std::shared_ptr<GuestPresentationState>& presentation,
        HWND window = nullptr, std::uint64_t expected = 0)
    {
        if (!presentation) return;
        std::uint64_t generation;
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->swapChainWindow || (window && presentation->swapChainWindow != window) ||
                (expected && presentation->swapChainGeneration != expected)) return;
            presentation->swapChainWindow = nullptr;
            generation = ++presentation->swapChainGeneration;
        }
        try
        {
            auto dispatcher = presentation->dispatcher.Get();
            if (!dispatcher) return;
            if (dispatcher->HasThreadAccess) UpdateSwapChainPanel(presentation, generation, nullptr);
            else dispatcher->RunAsync(CoreDispatcherPriority::Normal, ref new DispatchedHandler([presentation, generation]()
            {
                try { UpdateSwapChainPanel(presentation, generation, nullptr); } catch (...) {}
            }));
        }
        catch (...) {}
    }
}

struct GuestInputCallbackState final
{
    // Event delegates can outlive GuestWindowManager when CoreWindow
    // unsubscription must be deferred to the UI dispatcher. Holding this
    // lock through the small input-routing operation makes detachment and
    // destruction mutually exclusive with a callback using the raw owner.
    std::mutex lock;
    GuestWindowManager* owner = nullptr;
};

struct GuestTimerKey final
{
    ULONG_PTR window = 0;
    UINT_PTR timerId = 0;

    bool operator==(const GuestTimerKey& other) const
    {
        return window == other.window && timerId == other.timerId;
    }
};

struct GuestTimerKeyHash final
{
    size_t operator()(const GuestTimerKey& key) const
    {
        const size_t windowHash = std::hash<ULONG_PTR>{}(key.window);
        const size_t timerHash = std::hash<UINT_PTR>{}(key.timerId);
        return windowHash ^ (timerHash + static_cast<size_t>(0x9e3779b9u) +
            (windowHash << 6) + (windowHash >> 2));
    }
};

struct GuestTimerEntry final
{
    HWND window = nullptr;
    UINT_PTR timerId = 0;
    std::uint64_t generation = 0;
    ThreadPoolTimer^ timer = nullptr;
};

struct GuestTimerState final
{
    mutable std::mutex lock;
    GuestWindowManager* owner = nullptr;
    std::unordered_map<GuestTimerKey, GuestTimerEntry, GuestTimerKeyHash> entries;
    UINT_PTR nextGeneratedId = 1;
    std::uint64_t nextGeneration = 0;
    bool active = false;

    // The UWP ThreadPoolTimer delegate captures a weak state object rather
    // than GuestWindowManager. Holding this lock across the short queue post
    // makes teardown mutually exclusive with the last in-flight callback.
    void Deliver(const GuestTimerKey& key, std::uint64_t generation)
    {
        std::lock_guard<std::mutex> guard(lock);
        if (!active || !owner)
        {
            return;
        }

        const auto found = entries.find(key);
        if (found == entries.end() || found->second.generation != generation)
        {
            return;
        }

        owner->PostGuestTimerMessage(found->second.window, found->second.timerId);
    }
};

struct GuestMouseTrackingState final : std::enable_shared_from_this<GuestMouseTrackingState>
{
    std::mutex lock;
    HWND window = nullptr;
    LRESULT hit = GuestAbi::HtNowhere;
    POINT screen{};
    POINT client{};
    WPARAM keys = 0;
    DWORD flags = 0;
    DWORD thread = 0;
    DWORD hoverTime = 0;
    POINT hoverAnchor{};
    ULONGLONG deadline = 0;
    std::uint64_t generation = 0;
    std::weak_ptr<GuestMessageQueue> queue;
    ThreadPoolTimer^ timer = nullptr;

    ThreadPoolTimer^ StopHoverLocked()
    {
        ++generation;
        flags &= ~GuestAbi::TrackHover;
        ThreadPoolTimer^ previous = timer;
        timer = nullptr;
        return previous;
    }

    bool ArmHoverLocked(ULONGLONG milliseconds)
    {
        try
        {
            TimeSpan delay{};
            delay.Duration = static_cast<INT64>(milliseconds) * 10000;
            const std::weak_ptr<GuestMouseTrackingState> weak = shared_from_this();
            const auto armedGeneration = ++generation;
            timer = ThreadPoolTimer::CreateTimer(ref new TimerElapsedHandler(
                [weak, armedGeneration](ThreadPoolTimer^)
            {
                if (const auto state = weak.lock()) state->DeliverHover(armedGeneration);
            }), delay);
            return timer != nullptr;
        }
        catch (...) { return false; }
    }

    void DeliverHover(std::uint64_t armedGeneration)
    {
        std::lock_guard<std::mutex> guard(lock);
        if (generation != armedGeneration || !(flags & GuestAbi::TrackHover)) return;
        timer = nullptr;
        const ULONGLONG now = GetTickCount64();
        if (now < deadline && ArmHoverLocked(deadline - now)) return;

        flags &= ~GuestAbi::TrackHover;
        if (now < deadline) return;
        const auto targetQueue = queue.lock();
        if (!targetQueue) return;
        const bool nonClient = hit != GuestAbi::HtClient;
        const POINT point = nonClient ? screen : client;
        try
        {
            targetQueue->Post(window, nonClient ? GuestAbi::WmNcMouseHover : GuestAbi::WmMouseHover,
                nonClient ? static_cast<WPARAM>(hit) : keys,
                GuestAbi::MakeMouseLParam(SignedCoordinateWord(point.x), SignedCoordinateWord(point.y)),
                QS_POSTMESSAGE, screen);
        }
        catch (...)
        {
            RuntimeDiagnostics::Record(L"INPUT: mouse hover delivery failed.");
        }
    }
};
}
}

namespace
{
    constexpr size_t MaximumGuestTimers = 64;

    GuestTimerKey MakeGuestTimerKey(HWND window, UINT_PTR timerId)
    {
        GuestTimerKey key = {};
        key.window = reinterpret_cast<ULONG_PTR>(window);
        key.timerId = timerId;
        return key;
    }

    UINT ClampGuestTimerPeriod(UINT milliseconds)
    {
        if (milliseconds < GuestAbi::UserTimerMinimum)
        {
            return GuestAbi::UserTimerMinimum;
        }
        return (std::min)(milliseconds, GuestAbi::UserTimerMaximum);
    }

    UINT_PTR AllocateGuestTimerIdLocked(GuestTimerState& state, HWND window)
    {
        // The table is bounded, so at most MaximumGuestTimers + 1 probes are
        // needed before a free, nonzero timer ID is found for this HWND.
        for (size_t attempt = 0; attempt <= MaximumGuestTimers; ++attempt)
        {
            UINT_PTR candidate = state.nextGeneratedId++;
            if (candidate == 0)
            {
                candidate = state.nextGeneratedId++;
            }
            if (candidate == 0)
            {
                continue;
            }

            if (state.entries.find(MakeGuestTimerKey(window, candidate)) == state.entries.end())
            {
                return candidate;
            }
        }
        return 0;
    }

    void CancelThreadPoolTimer(ThreadPoolTimer^ timer)
    {
        if (!timer)
        {
            return;
        }
        try
        {
            timer->Cancel();
        }
        catch (Exception^ error)
        {
            RuntimeDiagnostics::Record(
                L"TIMER EXCEPTION: cancellation failed; HRESULT " +
                std::to_wstring(static_cast<unsigned long>(error->HResult)) + L".");
        }
        catch (...)
        {
            RuntimeDiagnostics::Record(L"TIMER EXCEPTION: cancellation raised an unknown exception.");
            // Cancellation is best-effort. The state entry was already
            // removed, so a delayed UWP callback can no longer post work.
        }
    }

    using CancelledTimerList = std::array<ThreadPoolTimer^, MaximumGuestTimers>;

    void CancelThreadPoolTimers(const CancelledTimerList& timers, size_t count)
    {
        for (size_t index = 0; index < count; ++index)
        {
            CancelThreadPoolTimer(timers[index]);
        }
    }

    void ProcessPresentation(
        const std::shared_ptr<GuestPresentationState>& presentation,
        std::uint64_t ticket)
    {
        std::shared_ptr<std::vector<MiniGdi::Color>> pixels;
        int width = 0;
        int height = 0;
        std::uint64_t serial = 0;
        std::function<void(int, int)> initialSizeHandler;
        SIZE initialWindowSize{};
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->active || !presentation->presentQueued ||
                presentation->queuedTicket != ticket)
            {
                return;
            }

            pixels = presentation->pixels;
            width = presentation->width;
            height = presentation->height;
            serial = presentation->frameSerial;
            if (presentation->initialWindowSize.cx > 0)
            {
                initialSizeHandler = std::move(presentation->initialSizeHandler);
                initialWindowSize = presentation->initialWindowSize;
            }
        }

        bool frameUploaded = false;
        bool swapChainVisible = false;
        std::wstring uploadFailure;
        if (pixels && width > 0 && height > 0 && !pixels->empty())
        {
            try
            {
                if (initialSizeHandler)
                    initialSizeHandler(initialWindowSize.cx, initialWindowSize.cy);
                Image^ image = nullptr;
                WriteableBitmap^ bitmap = nullptr;
                bool currentFrame = false;
                {
                    // Snapshot the agile XAML references, but never hold this
                    // mutex while invoking COM or copying pixels. A native
                    // fault at that boundary must not abandon a locked mutex.
                    std::lock_guard<std::mutex> guard(presentation->lock);
                    currentFrame = presentation->active && presentation->presentQueued &&
                        presentation->queuedTicket == ticket;
                }
                if (currentFrame)
                {
                    auto surfaceImage = presentation->image.Get();
                    swapChainVisible = surfaceImage && surfaceImage->Opacity == 0.0;
                    if (!swapChainVisible)
                    {
                        image = surfaceImage;
                        bitmap = presentation->bitmap.Get();
                    }
                }
                if (image)
                {
                    if (!bitmap || bitmap->PixelWidth != width || bitmap->PixelHeight != height)
                    {
                        bitmap = ref new WriteableBitmap(width, height);
                        image->Source = bitmap;
                        Platform::Agile<WriteableBitmap^> agileBitmap(bitmap);
                        std::lock_guard<std::mutex> guard(presentation->lock);
                        if (presentation->active && presentation->presentQueued &&
                            presentation->queuedTicket == ticket)
                        {
                            presentation->bitmap = agileBitmap;
                        }
                    }

                    IBuffer^ pixelBuffer = bitmap->PixelBuffer;
                    const size_t byteCount = pixels->size() * sizeof(MiniGdi::Color);
                    ComPtr<IBufferByteAccess> access;
                    const HRESULT result = pixelBuffer
                        ? reinterpret_cast<IInspectable*>(pixelBuffer)->QueryInterface(IID_PPV_ARGS(&access))
                        : E_POINTER;
                    if (SUCCEEDED(result) && pixelBuffer->Length >= byteCount)
                    {
                        DWORD nativeException = ERROR_SUCCESS;
                        if (SUCCEEDED(CopyPixelsToBuffer(
                            access.Get(), pixels->data(), byteCount, &nativeException)))
                        {
                            bitmap->Invalidate();
                            frameUploaded = true;
                        }
                        else
                        {
                            uploadFailure = nativeException == ERROR_SUCCESS
                                ? L"the bitmap pixel buffer was unavailable"
                                : L"the bitmap pixel copy raised native exception code " +
                                    std::to_wstring(static_cast<unsigned long>(nativeException));
                        }
                    }
                    else
                    {
                        uploadFailure = L"the bitmap pixel-buffer query failed";
                    }
                }
                else if (!swapChainVisible) uploadFailure = L"the XAML image was unavailable";
            }
            catch (Exception^ error)
            {
                // A failed frame must not unwind into the guest. A later paint
                // gets a fresh opportunity to present.
                uploadFailure = L"the XAML bitmap update raised HRESULT " +
                    std::to_wstring(static_cast<unsigned long>(error->HResult));
                RuntimeDiagnostics::Record(L"FRAME EXCEPTION: " + uploadFailure + L".");
            }
            catch (...)
            {
                // A failed frame must not unwind into the guest. A later paint
                // gets a fresh opportunity to present.
                uploadFailure = L"an unknown exception occurred while updating the XAML bitmap";
                RuntimeDiagnostics::Record(L"FRAME EXCEPTION: " + uploadFailure + L".");
            }
        }
        else
        {
            uploadFailure = L"the frame had no pixels";
        }
        if (frameUploaded)
        {
            RuntimeDiagnostics::Record(L"FRAME UPLOAD: WriteableBitmap updated.");
        }
        else if (!swapChainVisible)
        {
            RuntimeDiagnostics::Record(L"FRAME UPLOAD FAILED: " + uploadFailure + L".");
        }

        bool queueAnother = false;
        std::uint64_t nextTicket = 0;
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->active || !presentation->presentQueued ||
                presentation->queuedTicket != ticket)
            {
                return;
            }

            if (presentation->frameSerial != serial)
            {
                nextTicket = ++presentation->nextTicket;
                presentation->queuedTicket = nextTicket;
                queueAnother = true;
            }
            else
            {
                presentation->presentQueued = false;
            }
        }
        if (queueAnother)
        {
            QueuePresentation(presentation, nextTicket);
        }
    }

    struct PresentationCall final
    {
        const std::shared_ptr<GuestPresentationState>* presentation = nullptr;
        std::uint64_t ticket = 0;
    };

    void ProcessPresentationThunk(void* raw)
    {
        const auto* call = static_cast<const PresentationCall*>(raw);
        if (call && call->presentation)
            ProcessPresentation(*call->presentation, call->ticket);
    }

    DWORD ProcessPresentationProtected(
        const std::shared_ptr<GuestPresentationState>& presentation,
        std::uint64_t ticket)
    {
        PresentationCall call{ &presentation, ticket };
        return InvokeSehProtected(&ProcessPresentationThunk, &call);
    }

    void QueuePresentation(
        const std::shared_ptr<GuestPresentationState>& presentation,
        std::uint64_t ticket)
    {
        bool queued = false;
        try
        {
            CoreDispatcher^ dispatcher = presentation->dispatcher.Get();
            if (dispatcher)
            {
                dispatcher->RunAsync(CoreDispatcherPriority::Normal,
                    ref new DispatchedHandler([presentation, ticket]()
                {
                    const DWORD exception = ProcessPresentationProtected(presentation, ticket);
                    if (exception != ERROR_SUCCESS)
                    {
                        RuntimeDiagnostics::Record(
                            L"FRAME SEH: presentation raised native exception code " +
                            std::to_wstring(static_cast<unsigned long>(exception)) + L".");
                        // Never wait here: if the fault happened in an
                        // unforeseen locked section, blocking would turn a
                        // contained rendering failure into a UI deadlock.
                        if (presentation->lock.try_lock())
                        {
                            if (presentation->presentQueued &&
                                presentation->queuedTicket == ticket)
                                presentation->presentQueued = false;
                            presentation->lock.unlock();
                        }
                    }
                }));
                queued = true;
            }
        }
        catch (Exception^ error)
        {
            RuntimeDiagnostics::Record(
                L"FRAME EXCEPTION: dispatcher queue failed; HRESULT " +
                std::to_wstring(static_cast<unsigned long>(error->HResult)) + L".");
        }
        catch (...)
        {
            RuntimeDiagnostics::Record(L"FRAME EXCEPTION: dispatcher queue raised an unknown exception.");
        }

        if (!queued)
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (presentation->presentQueued && presentation->queuedTicket == ticket)
            {
                presentation->presentQueued = false;
            }
        }
    }

    void ClearPresentation(
        const std::shared_ptr<GuestPresentationState>& presentation,
        std::uint64_t epoch, std::uint64_t serial = 0)
    {
        if (!presentation)
        {
            return;
        }

        try
        {
            CoreDispatcher^ dispatcher = presentation->dispatcher.Get();
            if (!dispatcher)
            {
                return;
            }
            dispatcher->RunAsync(CoreDispatcherPriority::Normal,
                ref new DispatchedHandler([presentation, epoch, serial]()
            {
                try
                {
                    std::lock_guard<std::mutex> guard(presentation->lock);
                    if (presentation->epoch != epoch ||
                        (serial && presentation->frameSerial != serial))
                    {
                        return;
                    }
                    Image^ image = presentation->image.Get();
                    if (image)
                    {
                        image->Source = nullptr;
                    }
                    presentation->bitmap = Platform::Agile<WriteableBitmap^>();
                }
                catch (...)
                {
                }
            }));
        }
        catch (...)
        {
        }
    }
}

struct GuestWindowManager::WindowClass final
{
    DWORD processId = 0;
    std::wstring name;
    std::wstring displayName;
    // WNDCLASS owns the menu-resource association for a top-level window.
    // Keep either the resource name or its MAKEINTRESOURCE value so creating
    // the window can materialize the virtual USER32 menu later.
    std::wstring menuResourceName;
    ULONG_PTR menuResourceAtom = 0;
    GuestAbi::WndProc procedure = nullptr;
    bool unicode = true;
    HINSTANCE instance = nullptr;
    HINSTANCE registrationScope = nullptr;
    HICON icon = nullptr;
    HICON smallIcon = nullptr;
    HCURSOR cursor = nullptr;
    HBRUSH background = nullptr;
    UINT style = 0;
    std::vector<BYTE> extraBytes;
    int windowExtraBytes = 0;
    ATOM atom = 0;
    BuiltinControlKind builtinKind = BuiltinControlKind::None;
};

struct GuestWindowManager::WindowRecord final
{
    HWND handle = nullptr;
    DWORD processId = 0;
    DWORD threadId = 0;
    std::shared_ptr<WindowClass> windowClass;
    GuestAbi::WndProc procedure = nullptr;
    bool procedureUnicode = true;
    std::wstring title;
    RECT bounds = {};
    RECT normalBounds = {};
    POINT minPosition{ -1, -1 };
    POINT maxPosition{ -1, -1 };
    bool restoreToMaximized = false;
    bool hiddenByOwner = false;
    RECT clientArea = {};
    DWORD style = 0;
    DWORD extendedStyle = 0;
    DWORD contextHelpId = 0;
    LONG_PTR userData = 0;
    HINSTANCE instance = nullptr;
    HWND parent = nullptr;
    HWND owner = nullptr;
    std::int64_t zOrder = 0;
    bool zTopMost = false;
    UINT_PTR controlId = 0;
    std::vector<BYTE> extraBytes;
    MiniGdi::ObjectHandle controlFont = MiniGdi::InvalidObject;
    bool visualStyles = false;
    HICON staticIcon = nullptr;
    MiniGdi::Surface staticImage;
    int controlTextWidth = GuestMetrics::TextWidth;
    int controlTextHeight = GuestMetrics::TextHeight;
    int listViewHeaderHeight = GuestMetrics::ListViewHeaderHeight;
    int listViewRowHeight = GuestMetrics::TextHeight;
    size_t editCaret = 0;
    size_t editSelectionAnchor = 0;
    size_t editSelectionEnd = 0;
    size_t editTextLimit = MaximumBuiltinControlTextLength;
    size_t editFirstVisibleCharacter = 0;
    size_t editFirstVisibleLine = 0;
    int editHorizontalOffset = 0;
    wchar_t editPasswordCharacter = L'\0';
    HLOCAL editTextHandle = nullptr;
    bool buttonPressed = false;
    bool buttonKeyboardPressed = false;
    UINT buttonCheck = 0;
    std::vector<std::wstring> choiceItems;
    HANDLE comboBoxExImageList = nullptr;
    // ComboBoxEx is a composite common control.  Keep the native hierarchy
    // (outer ComboBoxEx -> ComboBox -> optional Edit) instead of aliasing all
    // three identities to the outer HWND.  Applications commonly subclass the
    // edit HWND returned by CBEM_GETEDITCONTROL.
    HWND comboBoxExCombo = nullptr;
    HWND comboBoxExEdit = nullptr;
    HWND comboBoxExOwner = nullptr;
    int selectedChoice = -1;
    bool comboDropped = false;
    int comboDroppedWidth = 0;
    int scrollPosition = 0;
    UINT disabledScrollArrows[3]{}; // SB_HORZ, SB_VERT, SB_CTL
    std::vector<std::wstring> listViewColumns;
    std::vector<int> listViewColumnWidths;
    std::vector<int> listViewColumnFormats;
    std::vector<int> listViewColumnSubItems;
    std::vector<int> listViewColumnImages;
    std::vector<int> listViewColumnOrders;
    std::uint64_t listViewColumnRevision = 0;
    std::vector<int> listViewHeaderExtraFormats;
    std::vector<LPARAM> listViewHeaderItemData;
    HWND listViewHeader = nullptr;
    bool listViewHeaderCreating = false;
    // Each inner element is one report-view row.  Keeping subitems here is
    // important: file managers populate the name first and then fill size,
    // type and timestamp through LVM_SETITEMTEXTW.
    ListViewRows listViewItems;
    std::uint64_t listViewNextCallbackId = 0;
    std::vector<LPARAM> listViewItemData;
    std::vector<UINT> listViewItemStates;
    std::vector<int> listViewItemImages;
    HANDLE listViewImageLists[3] = {};
    COLORREF listViewBackgroundColor = 0x00ffffff;
    COLORREF listViewTextColor = 0x00000000;
    COLORREF listViewTextBackgroundColor = 0x00ffffff;
    UINT listViewExtendedStyle = 0;
    UINT listViewCallbackMask = 0;
    int listViewSelectedItem = -1;
    int listViewSelectionMark = -1;
    int listViewTopItem = 0;
    int listViewPressedItem = -1;
    int listViewEditItem = -1;
    std::wstring listViewEditText;
    size_t listViewEditCaret = 0;
    std::vector<int> toolbarCommands;
    std::vector<int> toolbarBitmaps;
    std::vector<BYTE> toolbarButtonStates;
    std::vector<BYTE> toolbarButtonStyles;
    std::vector<UINT_PTR> toolbarButtonData;
    std::vector<std::wstring> toolbarStrings;
    std::vector<std::wstring> toolbarButtonTexts;
    std::vector<INT_PTR> toolbarButtonStringRefs;
    int toolbarButtonWidth = GuestMetrics::ToolbarButtonExtent;
    int toolbarButtonHeight = GuestMetrics::ToolbarButtonExtent;
    int toolbarBitmapWidth = GuestMetrics::DefaultBitmapExtent;
    int toolbarBitmapHeight = GuestMetrics::DefaultBitmapExtent;
    int toolbarPressedIndex = -1;
    HWND toolbarNotificationWindow = nullptr;
    HANDLE toolbarImageList = nullptr;
    bool commonControlUnicode = true;
    std::vector<RebarBand> rebarBands;
    std::vector<int> statusBarParts;
    std::vector<std::wstring> statusBarTexts;
    std::vector<UINT> statusBarTextStyles;
    std::wstring statusBarSimpleText;
    UINT statusBarSimpleStyle = 0;
    int statusBarMinimumHeight = GuestMetrics::StatusBarMinimumHeight;
    bool statusBarSimple = false;
    int progressMinimum = 0;
    int progressMaximum = 100;
    int progressPosition = 0;
    int progressStep = 10;
    UINT progressState = 1;
    COLORREF progressBarColor = 0xffffffffu;
    COLORREF progressBackgroundColor = 0xffffffffu;
    bool progressMarquee = false;
    std::vector<std::wstring> tabItems;
    std::vector<LPARAM> tabItemData;
    std::vector<int> tabItemImages;
    std::vector<UINT> tabItemStates;
    HANDLE tabImageList = nullptr;
    HWND tabTooltips = nullptr;
    int tabSelectedItem = -1;
    int tabFocusedItem = -1;
    int tabItemWidth = 0;
    int tabItemHeight = GuestMetrics::TabItemHeight;
    int tabHorizontalPadding = 6;
    int tabVerticalPadding = 3;
    std::vector<std::wstring> headerItems;
    std::vector<int> headerItemWidths;
    HWND headerListView = nullptr;
    std::vector<int> headerItemFormats;
    std::vector<LPARAM> headerItemData;
    std::vector<int> headerItemImages;
    std::vector<int> headerItemOrders;
    HANDLE headerImageList = nullptr;
    int headerPressedItem = -1;
    std::vector<TreeNode> treeNodes;
    ULONG_PTR nextTreeToken = 0x100000;
    ULONG_PTR treeSelectedItem = 0;
    ULONG_PTR treeTopItem = 0;
    HANDLE treeImageLists[2] = {};
    int treeIndent = 16;
    int treeItemHeight = 18;
    COLORREF treeBackgroundColor = 0x00ffffff;
    COLORREF treeTextColor = 0x00000000;
    int upDownMinimum = 0;
    int upDownMaximum = 100;
    int upDownPosition = 0;
    UINT upDownBase = 10;
    HWND upDownBuddy = nullptr;
    bool menuBar = false;
    bool viewportWidthBound = false;
    bool viewportHeightBound = false;
    bool hostResizeQueued = false;
    bool clientLayoutFromHost = false;
    bool clientSizeDispatched = false;
    int openMenuIndex = -1;
    bool visible = false;
    bool enabled = true;
    bool invalidated = false;
    std::uint64_t paintValidationSerial = 0;
    bool erasePending = false;
    bool paintActive = false;
    // Window-relative shape. A null pointer restores the default rectangle.
    std::shared_ptr<const MiniGdi::Region> windowRegion;
    void RefreshWindowClip(MiniGdi::GdiContext& gdi) const;
    MiniGdi::Region updateRegion;
    MiniGdi::GdiContext::ClipSelection paintPreviousClip;
    MiniGdi::GdiContext::ClipSelection paintPreviousApplicationClip;
    std::vector<MiniGdi::GdiContext::ClipSelection> commonDcClipStack;
    bool destroyed = false;
    bool destroying = false;
    bool nonClientCreated = false;
    bool nonClientActive = false;
    HWND lastActivePopup = nullptr;
    MiniGdi::Surface surface;
    MiniGdi::DcHandle dc = MiniGdi::InvalidDc;
    mutable std::mutex lock;
};

struct GuestWindowManager::SentMessageRecord final
{
    HWND window = nullptr;
    UINT message = 0;
    WPARAM wParam = 0;
    LPARAM lParam = 0;
    DWORD targetThread = 0;
    DWORD senderThread = 0;
    DWORD sendState = GuestIsmexSend;
    void (CALLBACK* callback)(HWND, UINT, ULONG_PTR, LRESULT) = nullptr;
    ULONG_PTR callbackData = 0;
    HRESULT(CALLBACK* threadProcedure)(void*) = nullptr;
    void* threadArgument = nullptr;
    bool autoRelease = false;
    bool hostResize = false;
    std::optional<GuestAbi::WindowPlacement> placement;
    std::optional<int> showCommand;
    std::mutex lock;
    std::condition_variable completedChanged;
    LRESULT result = 0;
    bool completed = false;
    bool cancelled = false;
    bool dispatching = false;
};

GuestWindowManager::GuestWindowManager(CoreWindow^ coreWindow, Panel^ surfaceHost)
    : m_coreWindow(coreWindow),
      m_dispatcher(coreWindow ? coreWindow->Dispatcher : nullptr),
      m_timers(std::make_shared<GuestTimerState>()),
      m_mouseTracking(std::make_shared<GuestMouseTrackingState>())
{
    if (!coreWindow || !surfaceHost)
    {
        return;
    }

    const auto hostBounds = coreWindow->Bounds;
    const double availableWidth = surfaceHost->ActualWidth > 0.0
        ? surfaceHost->ActualWidth : hostBounds.Width;
    const double availableHeight = surfaceHost->ActualHeight > 0.0
        ? surfaceHost->ActualHeight : hostBounds.Height;
    const int initialWidth = (std::max)(1, static_cast<int>(std::lround(availableWidth)));
    const int initialHeight = (std::max)(1, static_cast<int>(std::lround(availableHeight)));
    m_viewportWidth.store(initialWidth);
    m_viewportHeight.store(initialHeight);
    GuestMetrics::SetCurrentScreenSize(initialWidth, initialHeight);

    auto image = ref new Image();
    image->Stretch = Stretch::Uniform;
    image->HorizontalAlignment = HorizontalAlignment::Stretch;
    image->VerticalAlignment = VerticalAlignment::Stretch;
    surfaceHost->Children->Append(image);
    m_surfaceHost = Platform::Agile<Panel^>(surfaceHost);
    m_surfaceImage = Platform::Agile<Image^>(image);
    m_presentation = std::make_shared<GuestPresentationState>();
    m_presentation->dispatcher = Platform::Agile<CoreDispatcher^>(coreWindow->Dispatcher);
    m_presentation->image = Platform::Agile<Image^>(image);
    m_presentation->surfaceHost = Platform::Agile<Panel^>(surfaceHost);
    m_inputCallbacks = std::make_shared<GuestInputCallbackState>();
    m_inputCallbacks->owner = this;
    const auto callbacks = m_inputCallbacks;

    m_pointerMovedToken = coreWindow->PointerMoved += ref new TypedEventHandler<CoreWindow^, PointerEventArgs^>(
        [callbacks](CoreWindow^, PointerEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode = GuestWindowManager::InvokePointerInput(callbacks->owner, args, GuestAbi::WmMouseMove);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: PointerMoved code " + std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerMoved HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L"."); }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerMoved raised an unknown exception."); }
    });
    m_pointerPressedToken = coreWindow->PointerPressed += ref new TypedEventHandler<CoreWindow^, PointerEventArgs^>(
        [callbacks](CoreWindow^, PointerEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode = GuestWindowManager::InvokePointerInput(callbacks->owner, args, 0);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: PointerPressed code " + std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerPressed HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L"."); }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerPressed raised an unknown exception."); }
    });
    m_pointerReleasedToken = coreWindow->PointerReleased += ref new TypedEventHandler<CoreWindow^, PointerEventArgs^>(
        [callbacks](CoreWindow^, PointerEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode = GuestWindowManager::InvokePointerInput(callbacks->owner, args, 0);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: PointerReleased code " + std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerReleased HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L"."); }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerReleased raised an unknown exception."); }
    });
    m_pointerWheelToken = coreWindow->PointerWheelChanged += ref new TypedEventHandler<CoreWindow^, PointerEventArgs^>(
        [callbacks](CoreWindow^, PointerEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode = GuestWindowManager::InvokeWheelInput(callbacks->owner, args);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: PointerWheelChanged code " + std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerWheelChanged HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L"."); }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerWheelChanged raised an unknown exception."); }
    });
    m_pointerExitedToken = coreWindow->PointerExited += ref new TypedEventHandler<CoreWindow^, PointerEventArgs^>(
        [callbacks](CoreWindow^, PointerEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            const auto point = args ? args->CurrentPoint : nullptr;
            if (callbacks->owner && point && point->PointerDevice &&
                point->PointerDevice->PointerDeviceType == PointerDeviceType::Mouse)
            {
                const POINT screen = callbacks->owner->UpdateGuestPointerPosition(point->Position);
                callbacks->owner->UpdateTrackedPointer(nullptr, GuestAbi::HtNowhere, 0, screen, {});
            }
        }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: PointerExited failed."); }
    });
    m_keyDownToken = coreWindow->KeyDown += ref new TypedEventHandler<CoreWindow^, KeyEventArgs^>(
        [callbacks](CoreWindow^, KeyEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode = GuestWindowManager::InvokeKeyInput(callbacks->owner, args, GuestAbi::WmKeyDown);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: KeyDown code " + std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: KeyDown HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L"."); }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: KeyDown raised an unknown exception."); }
    });
    m_keyUpToken = coreWindow->KeyUp += ref new TypedEventHandler<CoreWindow^, KeyEventArgs^>(
        [callbacks](CoreWindow^, KeyEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode = GuestWindowManager::InvokeKeyInput(callbacks->owner, args, GuestAbi::WmKeyUp);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: KeyUp code " + std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: KeyUp HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L"."); }
        catch (...) { RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: KeyUp raised an unknown exception."); }
    });
    m_characterReceivedToken = coreWindow->CharacterReceived +=
        ref new TypedEventHandler<CoreWindow^, CharacterReceivedEventArgs^>(
        [callbacks](CoreWindow^, CharacterReceivedEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner)
            {
                const DWORD exceptionCode =
                    GuestWindowManager::InvokeCharacterInput(callbacks->owner, args);
                if (exceptionCode != ERROR_SUCCESS)
                    RuntimeDiagnostics::Record(L"HOST INPUT SEH: CharacterReceived code " +
                        std::to_wstring(static_cast<unsigned long>(exceptionCode)) + L".");
            }
        }
        catch (Exception^ error)
        {
            RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: CharacterReceived HRESULT " +
                std::to_wstring(static_cast<unsigned long>(error->HResult)) + L".");
        }
        catch (...)
        {
            RuntimeDiagnostics::Record(L"HOST INPUT EXCEPTION: CharacterReceived raised an unknown exception.");
        }
    });
    m_sizeChangedToken = coreWindow->SizeChanged +=
        ref new TypedEventHandler<CoreWindow^, WindowSizeChangedEventArgs^>(
        [callbacks](CoreWindow^, WindowSizeChangedEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner && args)
            {
                // CoreWindow covers the entire shell. The embedded runtime
                // viewport is the panel, including when another host window
                // or the shell itself changes size.
                const auto panel = callbacks->owner->m_surfaceHost.Get();
                if (panel && panel->ActualWidth > 0 && panel->ActualHeight > 0)
                    callbacks->owner->HandleHostSizeChanged(
                        static_cast<int>(std::lround(panel->ActualWidth)),
                        static_cast<int>(std::lround(panel->ActualHeight)));
            }
        }
        catch (Exception^ error)
        {
            RuntimeDiagnostics::Record(L"HOST SIZE EXCEPTION: HRESULT " +
                std::to_wstring(static_cast<unsigned long>(error->HResult)) + L".");
        }
        catch (...)
        {
            RuntimeDiagnostics::Record(L"HOST SIZE EXCEPTION: unknown exception.");
        }
    });
    m_surfaceSizeChangedToken = surfaceHost->SizeChanged += ref new SizeChangedEventHandler(
        [callbacks](Platform::Object^, SizeChangedEventArgs^ args)
    {
        try
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            if (callbacks->owner && args)
            {
                callbacks->owner->HandleHostSizeChanged(
                    static_cast<int>(std::lround(args->NewSize.Width)),
                    static_cast<int>(std::lround(args->NewSize.Height)));
            }
        }
        catch (...)
        {
            RuntimeDiagnostics::Record(L"HOST SURFACE SIZE EXCEPTION.");
        }
    });
    m_eventsAttached.store(true);
}

GuestWindowManager::~GuestWindowManager()
{
    Deactivate();
    DetachHostEvents();
}

void GuestWindowManager::SetInitialWindowSizeHandler(std::function<void(int, int)> handler)
{
    if (!m_presentation) return;
    std::lock_guard<std::mutex> guard(m_presentation->lock);
    m_presentation->initialSizeHandler = std::move(handler);
}

POINT GuestWindowManager::ViewportOrigin() const
{
    if (!m_presentation) return {};
    std::lock_guard<std::mutex> guard(m_presentation->lock);
    return m_presentation->viewportOrigin;
}

RECT GuestWindowManager::GetGuestViewportRect() const
{
    const POINT origin = ViewportOrigin();
    return { origin.x, origin.y,
        SaturatingAdd(origin.x, (std::max)(1, m_viewportWidth.load())),
        SaturatingAdd(origin.y, (std::max)(1, m_viewportHeight.load())) };
}

void GuestWindowManager::Activate()
{
    if (m_active.exchange(true))
    {
        return;
    }

    {
        std::lock_guard<std::mutex> guard(m_messageQueuesLock);
        m_messageQueues.clear();
    }
    MessageQueueForThread(BridgeGetCurrentThreadId(), true);
    RecordGuestPointerPosition(ViewportOrigin());
    m_focusWindow.store(0);
    const auto timers = m_timers;
    if (timers)
    {
        std::lock_guard<std::mutex> guard(timers->lock);
        timers->owner = this;
        timers->active = true;
    }
    const auto presentation = m_presentation;
    if (presentation)
    {
        std::lock_guard<std::mutex> guard(presentation->lock);
        presentation->active = true;
        ++presentation->epoch;
        presentation->pixels.reset();
        presentation->width = 0;
        presentation->height = 0;
        presentation->presentQueued = false;
        presentation->queuedTicket = ++presentation->nextTicket;
    }
}

void GuestWindowManager::Deactivate()
{
    m_active.store(false);
    {
        std::lock_guard<std::mutex> guard(m_deferredWindowLayoutLock);
        m_deferredWindowLayouts.clear();
    }
    const auto presentation = m_presentation;
    std::uint64_t presentationEpoch = 0;
    if (presentation)
    {
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            presentation->active = false;
            presentationEpoch = ++presentation->epoch;
            presentation->pixels.reset();
            presentation->width = 0;
            presentation->height = 0;
            presentation->presentQueued = false;
            presentation->queuedTicket = ++presentation->nextTicket;
        }
        DetachSwapChainPanel(presentation);
    }
    MouseInput().ResetKeyState();
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        m_popupMenu.open = false;
    }
    m_popupMenuChanged.notify_all();
    m_foregroundWindow.store(0);
    m_focusWindow.store(0);
    m_captureWindow.store(0);
    {
        std::lock_guard<std::mutex> guard(m_caretLock);
        m_carets.clear();
    }
    StopGuestTimers();
    ClearTrackedPointer();
    {
        std::lock_guard<std::mutex> guard(m_hotKeyLock);
        m_hotKeys.clear();
    }
    m_suppressedHotKeyScan.store(NoHotKeyScan);
    std::vector<std::shared_ptr<SentMessageRecord>> pendingSends;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        for (const auto& entry : m_sentMessages) pendingSends.push_back(entry.second);
        m_sentMessages.clear();
    }
    for (const auto& sent : pendingSends)
    {
        {
            std::lock_guard<std::mutex> guard(sent->lock);
            if (sent->threadProcedure && sent->dispatching && !sent->completed) continue;
            sent->cancelled = true;
            sent->completed = true;
        }
        sent->completedChanged.notify_all();
    }
    std::vector<std::shared_ptr<GuestMessageQueue>> messageQueues;
    {
        std::lock_guard<std::mutex> guard(m_messageQueuesLock);
        for (const auto& entry : m_messageQueues) messageQueues.push_back(entry.second);
        m_messageQueues.clear();
    }
    for (const auto& queue : messageQueues)
    {
        queue->Close();
        queue->Clear();
    }

    // A guest may return without explicitly destroying every window.  Those
    // HWNDs and HDCs are guest-lifetime resources, so tear them down before a
    // later PE run can reuse this manager.  Do not invoke a guest WNDPROC here:
    // cleanup must remain safe even after a malformed guest exits abruptly.
    std::vector<std::shared_ptr<WindowRecord>> abandoned;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows)
        {
            abandoned.push_back(item.second);
        }
        m_windows.clear();
    }
    for (const auto& window : abandoned)
    {
        ForgetGuestWindowSubclasses(window->handle);
        ReleaseGuestWindowMenus(window->handle);
        MiniGdi::DcHandle dc = MiniGdi::InvalidDc;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            window->destroyed = true;
            dc = window->dc;
            window->dc = MiniGdi::InvalidDc;
        }
        if (dc != MiniGdi::InvalidDc)
        {
            m_gdi.DestroyDc(dc);
        }
    }

    // The explicit window-DC destruction above preserves the established
    // teardown order.  A guest can also leave memory DCs, brushes, pens, and
    // bitmaps behind, however; they are scoped to the same guest lifetime.
    // Reset only after every WindowRecord has been made unreachable, so no
    // active guest callback can observe invalidated handles mid-execution.
    m_gdi.Reset();
    {
        std::lock_guard<std::mutex> guard(m_screenDcLock);
        m_screenDc = MiniGdi::InvalidDc;
        m_screenSurface = MiniGdi::Surface();
    }

    {
        std::lock_guard<std::mutex> guard(m_classesLock);
        m_classes.clear();
        m_classesByAtom.clear();
        m_nextAtom = 0xC000;
    }

    if (presentation)
    {
        ClearPresentation(presentation, presentationEpoch);
    }
}

ATOM GuestWindowManager::RegisterGuestClass(const GuestAbi::WndClassExW* windowClass, DWORD* win32Error,
    bool unicode)
{
    if (!windowClass || windowClass->cbSize < sizeof(GuestAbi::WndClassExW) || !windowClass->lpszClassName ||
        IsAtomPointer(windowClass->lpszClassName) ||
        !windowClass->lpfnWndProc || windowClass->cbClsExtra < 0 || windowClass->cbWndExtra < 0 ||
        windowClass->cbWndExtra > MaximumWindowExtraBytes ||
        windowClass->cbClsExtra > MaximumWindowExtraBytes)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }

    const DWORD processId = BridgeGetCurrentProcessId();
    const std::wstring name = Lowercase(windowClass->lpszClassName);
    if (name.empty())
    {
        SetWin32Error(win32Error, ERROR_INVALID_NAME);
        return 0;
    }

    std::unique_lock<std::mutex> guard(m_classesLock);
    const HINSTANCE classScope = (windowClass->style & 0x00004000u) != 0
        ? nullptr : windowClass->hInstance; // CS_GLOBALCLASS
    const std::wstring processClassName = GuestClassKey(processId, classScope, name);
    if (m_classes.find(processClassName) != m_classes.end())
    {
        SetWin32Error(win32Error, ERROR_CLASS_ALREADY_EXISTS);
        return 0;
    }

    auto registered = std::make_shared<WindowClass>();
    registered->processId = processId;
    registered->name = name;
    registered->displayName = windowClass->lpszClassName;
    if (windowClass->lpszMenuName)
    {
        if (IsAtomPointer(windowClass->lpszMenuName))
        {
            registered->menuResourceAtom = reinterpret_cast<ULONG_PTR>(windowClass->lpszMenuName);
        }
        else
        {
            registered->menuResourceName = windowClass->lpszMenuName;
        }
    }
    registered->procedure = windowClass->lpfnWndProc;
    registered->unicode = unicode;
    registered->instance = windowClass->hInstance;
    registered->registrationScope = classScope;
    registered->icon = windowClass->hIcon;
    registered->smallIcon = windowClass->hIconSm;
    registered->cursor = windowClass->hCursor;
    registered->background = windowClass->hbrBackground;
    registered->style = windowClass->style;
    registered->extraBytes.resize(static_cast<size_t>(windowClass->cbClsExtra));
    registered->windowExtraBytes = windowClass->cbWndExtra;
    const ATOM firstCandidate = m_nextAtom;
    do
    {
        registered->atom = m_nextAtom++;
        if (m_nextAtom < 0xc000) m_nextAtom = 0xc000;
        if (registered->atom >= 0xc000 &&
            m_classesByAtom.find(registered->atom) == m_classesByAtom.end())
            break;
        registered->atom = 0;
    } while (m_nextAtom != firstCandidate);
    if (!registered->atom)
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    m_classes.emplace(processClassName, registered);
    m_classesByAtom.emplace(registered->atom, registered);
    const auto procedure = reinterpret_cast<ULONG_PTR>(registered->procedure);
    guard.unlock();
    if (auto* loader = CurrentGuestModuleLoader())
        loader->RetainProcedureProvider(procedure, L"RegisterClass");
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return registered->atom;
}

BOOL GuestWindowManager::IsGuestWindowUnicode(HWND window) const
{
    const auto record = FindWindow(window);
    if (!record) return FALSE;
    std::lock_guard<std::mutex> guard(record->lock);
    return !record->destroyed && record->procedureUnicode;
}

ATOM GuestWindowManager::RegisterGuestClass(const GuestAbi::WndClassW* windowClass, DWORD* win32Error)
{
    if (!windowClass)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }

    GuestAbi::WndClassExW expanded = {};
    expanded.cbSize = sizeof(expanded);
    expanded.style = windowClass->style;
    expanded.lpfnWndProc = windowClass->lpfnWndProc;
    expanded.cbClsExtra = windowClass->cbClsExtra;
    expanded.cbWndExtra = windowClass->cbWndExtra;
    expanded.hInstance = windowClass->hInstance;
    expanded.hIcon = windowClass->hIcon;
    expanded.hCursor = windowClass->hCursor;
    expanded.hbrBackground = windowClass->hbrBackground;
    expanded.lpszMenuName = windowClass->lpszMenuName;
    expanded.lpszClassName = windowClass->lpszClassName;
    return RegisterGuestClass(&expanded, win32Error);
}

BOOL GuestWindowManager::GetGuestClassInfo(HINSTANCE instance, LPCWSTR className,
    GuestAbi::WndClassExW* result, DWORD* win32Error) const
{
    if (!className || !result)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    std::shared_ptr<WindowClass> target = FindClass(className, instance);
    bool synthesizedBuiltin = false;
    if (!target)
    {
        if (IsAtomPointer(className))
        {
            SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
            return FALSE;
        }
        const BuiltinControlKind kind = BuiltinControlKindForClassName(className);
        if (kind == BuiltinControlKind::None)
        {
            SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
            return FALSE;
        }
        target = std::make_shared<WindowClass>();
        target->processId = BridgeGetCurrentProcessId();
        target->name = Lowercase(className);
        target->displayName = className;
        target->background = BuiltinControlBackground(kind);
        target->builtinKind = kind;
        synthesizedBuiltin = true;
    }
    if (instance && target->registrationScope && instance != target->instance)
    {
        SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
        return FALSE;
    }

    GuestAbi::WndClassExW value{};
    value.cbSize = sizeof(value);
    value.style = target->style;
    value.lpfnWndProc = target->procedure ? target->procedure :
        (target->builtinKind != BuiltinControlKind::None
            ? &BridgeBuiltinControlWindowProc : nullptr);
    value.cbClsExtra = static_cast<int>(target->extraBytes.size());
    value.cbWndExtra = target->windowExtraBytes;
    value.hInstance = target->instance;
    value.hIcon = target->icon;
    value.hCursor = target->cursor;
    value.hbrBackground = target->background;
    value.lpszMenuName = target->menuResourceAtom
        ? reinterpret_cast<LPCWSTR>(target->menuResourceAtom)
        : (target->menuResourceName.empty() ? nullptr : target->menuResourceName.c_str());
    value.lpszClassName = synthesizedBuiltin ? className :
        (target->displayName.empty() ? target->name.c_str() : target->displayName.c_str());
    value.hIconSm = target->smallIcon;
    *result = value;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::UnregisterGuestClass(LPCWSTR className, HINSTANCE instance, DWORD* win32Error)
{
    if (!className)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::shared_ptr<WindowClass> target;
    {
        std::lock_guard<std::mutex> guard(m_classesLock);
        if (IsAtomPointer(className))
        {
            const auto found = m_classesByAtom.find(static_cast<ATOM>(reinterpret_cast<ULONG_PTR>(className)));
            if (found != m_classesByAtom.end() &&
                found->second->processId == BridgeGetCurrentProcessId())
                target = found->second;
        }
        else
        {
            const DWORD processId = BridgeGetCurrentProcessId();
            const std::wstring name = Lowercase(className);
            auto found = m_classes.find(GuestClassKey(processId, instance, name));
            if (found == m_classes.end() && instance)
                found = m_classes.find(GuestClassKey(processId, nullptr, name));
            if (found != m_classes.end()) target = found->second;
        }
    }
    if (!target)
    {
        SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
        return FALSE;
    }
    if (instance && target->instance != instance)
    {
        SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
        return FALSE;
    }
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows)
        {
            std::lock_guard<std::mutex> windowGuard(item.second->lock);
            if (!item.second->destroyed && item.second->windowClass == target)
            {
                SetWin32Error(win32Error, ERROR_CLASS_HAS_WINDOWS);
                return FALSE;
            }
        }
    }
    {
        std::lock_guard<std::mutex> guard(m_classesLock);
        m_classesByAtom.erase(target->atom);
        m_classes.erase(GuestClassKey(
            target->processId, target->registrationScope, target->name));
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

std::shared_ptr<GuestWindowManager::WindowClass> GuestWindowManager::FindClass(
    LPCWSTR className, HINSTANCE instance) const
{
    if (!className)
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(m_classesLock);
    const DWORD processId = BridgeGetCurrentProcessId();
    if (IsAtomPointer(className))
    {
        const auto found = m_classesByAtom.find(static_cast<ATOM>(reinterpret_cast<ULONG_PTR>(className)));
        return found == m_classesByAtom.end() || found->second->processId != processId
            ? nullptr : found->second;
    }

    const std::wstring name = Lowercase(className);
    auto found = m_classes.find(GuestClassKey(processId, instance, name));
    if (found == m_classes.end() && instance)
        found = m_classes.find(GuestClassKey(processId, nullptr, name));
    if (found == m_classes.end() && !instance)
    {
        // Compatibility fallback for callers that omit hInstance: select the
        // first local class with this name in the current guest process.
        for (const auto& entry : m_classes)
            if (entry.second->processId == processId && entry.second->name == name)
                return entry.second;
    }
    return found == m_classes.end() ? nullptr : found->second;
}

HWND GuestWindowManager::CreateGuestWindow(
    DWORD extendedStyle,
    LPCWSTR className,
    LPCWSTR windowName,
    DWORD style,
    int x,
    int y,
    int width,
    int height,
    HWND parent,
    HMENU menu,
    HINSTANCE instance,
    LPVOID parameter,
    DWORD* win32Error)
{
    auto registered = FindClass(className, instance);
    if (!registered)
    {
        const BuiltinControlKind builtinKind = BuiltinControlKindForClassName(className);
        if (builtinKind == BuiltinControlKind::None)
        {
            SetWin32Error(win32Error, ERROR_CANNOT_FIND_WND_CLASS);
            RuntimeDiagnostics::Record(
                L"WINDOW FAILED: unregistered class " +
                (className ? std::wstring(className) : L"<null>") + L".");
            return nullptr;
        }

        // Predefined classes are deliberately ephemeral rather than inserted
        // into the guest's RegisterClass map. A PE can therefore still
        // register an ordinary class of the same name for its own process,
        // while unregistered STATIC/BUTTON/EDIT windows retain predictable
        // bridge behavior.
        registered = std::make_shared<WindowClass>();
        registered->processId = BridgeGetCurrentProcessId();
        registered->name = Lowercase(className);
        registered->background = BuiltinControlBackground(builtinKind);
        registered->builtinKind = builtinKind;
        if (builtinKind == BuiltinControlKind::ListView)
            registered->style |= GuestAbi::ClassDoubleClicks;
    }
    if (parent && !IsGuestWindow(parent))
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }

    // CreateWindowEx's hWndParent is an actual parent only for WS_CHILD.
    // For top-level and popup windows the same parameter is the owner. Keeping
    // that distinction is essential: an owned dialog participates in desktop
    // z-order and activation, but is not clipped or laid out as a child.
    const HWND suppliedParent = parent;
    const bool childWindow = (style & GuestWsChild) != 0;
    const HWND owner = childWindow || !suppliedParent ? nullptr :
        GetGuestWindowAncestor(suppliedParent, 2 /* GA_ROOT */, nullptr);
    parent = childWindow ? suppliedParent : nullptr;

    auto window = std::make_shared<WindowRecord>();
    window->processId = BridgeGetCurrentProcessId();
    window->threadId = BridgeGetCurrentThreadId();
    MessageQueueForThread(window->threadId, true);
    window->windowClass = registered;
    window->procedure = registered->procedure;
    window->procedureUnicode = registered->unicode;
    window->title = windowName ? windowName : L"";
    if (registered->builtinKind != BuiltinControlKind::None &&
        window->title.size() > MaximumBuiltinControlTextLength)
    {
        window->title.resize(MaximumBuiltinControlTextLength);
    }
    window->style = style;
    if (registered->builtinKind == BuiltinControlKind::ListView && (style & ListViewStyleNoColumnHeader))
        window->listViewHeaderHeight = 0;
    window->extendedStyle = extendedStyle;
    window->instance = instance;
    window->parent = parent;
    if (registered->builtinKind == BuiltinControlKind::Toolbar)
        window->toolbarNotificationWindow = parent;
    window->owner = owner;
    window->controlId = parent ? reinterpret_cast<UINT_PTR>(menu) : 0;
    // Comctl32 binds a control to the activation context in effect when the
    // window is created. Preserve that choice even if a nested context is
    // activated later while the control is being painted.
    window->visualStyles = CurrentGuestUsesVisualStyles();
    window->editCaret = window->title.size();
    window->editSelectionAnchor = window->editCaret;
    window->editSelectionEnd = window->editCaret;
    if (registered->builtinKind == BuiltinControlKind::Edit &&
        (style & GuestAbi::EsPassword) != 0)
    {
        window->editPasswordCharacter = L'\x25cf';
    }
    window->enabled = (style & GuestWsDisabled) == 0;
    if (registered->builtinKind == BuiltinControlKind::StatusBar)
    {
        window->statusBarParts.push_back(-1);
        window->statusBarTexts.push_back(window->title);
        window->statusBarTextStyles.push_back(0);
    }
    try
    {
        window->extraBytes.resize(static_cast<size_t>(registered->windowExtraBytes));
    }
    catch (const std::bad_alloc&)
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    const bool overlapped = !childWindow && (style & 0x80000000u) == 0; // WS_POPUP
    if (overlapped)
    {
        if (auto runtime = CurrentGuestRuntime())
            runtime->ApplyStartupWindowGeometry(x == GuestAbi::CwUseDefault, width == GuestAbi::CwUseDefault,
                x, y, width, height);
    }
    const bool defaultTopLevelX = overlapped && x == GuestAbi::CwUseDefault;
    const bool defaultTopLevelY = overlapped && y == GuestAbi::CwUseDefault;
    window->viewportWidthBound = overlapped && width == GuestAbi::CwUseDefault;
    // An overlapped window with CW_USEDEFAULT width requests both dimensions.
    const int requestedHeight = window->viewportWidthBound ? GuestAbi::CwUseDefault : height;
    window->viewportHeightBound = overlapped && requestedHeight == GuestAbi::CwUseDefault;
    const int initialWindowWidth = DefaultExtent(width,
        overlapped ? (std::max)(1, m_viewportWidth.load()) : 0);
    const int initialWindowHeight = DefaultExtent(requestedHeight,
        overlapped ? (std::max)(1, m_viewportHeight.load()) : 0);
    const LONG left = defaultTopLevelX && initialWindowWidth < m_viewportWidth.load()
        ? (m_viewportWidth.load() - initialWindowWidth) / 2
        : DefaultCoordinate(x);
    const LONG top = defaultTopLevelY && initialWindowHeight < m_viewportHeight.load()
        ? (m_viewportHeight.load() - initialWindowHeight) / 2
        : DefaultCoordinate(y);
    const RECT requestedBounds{left, top, SaturatingAdd(left, initialWindowWidth), SaturatingAdd(top, initialWindowHeight)};
    const bool needsInitialLimits = overlapped || (style & GuestMetrics::WindowStyleThickFrame) != 0;
    if (!needsInitialLimits)
    {
        window->bounds = window->normalBounds = requestedBounds;
        if (!window->surface.Resize(requestedBounds.right - requestedBounds.left,
            requestedBounds.bottom - requestedBounds.top, MiniGdi::OpaqueWhite))
        {
            SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    window->dc = m_gdi.CreateDc(&window->surface);
    if (window->dc == MiniGdi::InvalidDc)
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        const ULONG_PTR token = m_nextWindow++;
        window->handle = reinterpret_cast<HWND>(token);
        // Win32 inserts a new child below its existing siblings.
        window->zOrder = parent ? m_nextChildBottomZOrder-- : m_nextZOrder++;
        m_windows.emplace(token, window);
    }
    if (parent) InvalidateGuestMessageWindowFilters();

    // CreateWindowEx associates a top-level window with either the supplied
    // menu handle or the menu resource declared in its WNDCLASS.  The old
    // bridge retained neither relationship, so applications could create and
    // query menus but never receive a visible, interactive menu bar.
    if (!parent)
    {
        HMENU effectiveMenu = menu;
        if (!effectiveMenu)
        {
            LPCWSTR menuResource = nullptr;
            if (registered->menuResourceAtom)
            {
                menuResource = reinterpret_cast<LPCWSTR>(registered->menuResourceAtom);
            }
            else if (!registered->menuResourceName.empty())
            {
                menuResource = registered->menuResourceName.c_str();
            }
            if (menuResource)
            {
                effectiveMenu = BridgeLoadMenuW(instance, menuResource);
            }
        }
        if (effectiveMenu && BridgeSetMenu(window->handle, effectiveMenu))
        {
            RuntimeDiagnostics::Record(L"MENU: attached the class/top-level menu to guest window " +
                std::to_wstring(reinterpret_cast<ULONG_PTR>(window->handle)) + L".");
        }
    }

    GuestAbi::CreateStructW create = {};
    create.lpCreateParams = parameter;
    create.hInstance = instance;
    create.hMenu = menu;
    create.hwndParent = suppliedParent;
    create.cy = requestedBounds.bottom - requestedBounds.top;
    create.cx = requestedBounds.right - requestedBounds.left;
    create.y = requestedBounds.top;
    create.x = requestedBounds.left;
    create.style = static_cast<LONG>(style);
    create.lpszName = windowName;
    create.lpszClass = className;
    create.dwExStyle = extendedStyle;

    if (needsInitialLimits)
    {
        // The HWND exists during WM_GETMINMAXINFO, but its window rectangle is still empty.
        // Keep CREATESTRUCT at the requested dimensions and publish the adjusted geometry
        // before the first creation callback uses GetWindowRect.
        GuestAbi::MinMaxInfo limits{};
        const bool queried = QueryGuestMinMaxInfo(window, limits);
        DWORD sizingError = ERROR_SUCCESS;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed || !queried)
                sizingError = ERROR_INVALID_PARAMETER;
            else
            {
                const int boundedWidth = ConstrainWindowExtent(create.cx, limits.minTrackSize.x, limits.maxTrackSize.x);
                const int boundedHeight = ConstrainWindowExtent(create.cy, limits.minTrackSize.y, limits.maxTrackSize.y);
                const RECT bounds{left, top, SaturatingAdd(left, boundedWidth), SaturatingAdd(top, boundedHeight)};
                if (!window->surface.Resize(bounds.right - bounds.left, bounds.bottom - bounds.top, MiniGdi::OpaqueWhite))
                    sizingError = ERROR_NOT_ENOUGH_MEMORY;
                else
                {
                    window->bounds = window->normalBounds = bounds;
                    window->clientArea = {0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top};
                    m_gdi.ResetClip(window->dc);
                }
            }
        }
        if (sizingError != ERROR_SUCCESS)
        {
            DestroyGuestWindow(window->handle, nullptr);
            SetWin32Error(win32Error, sizingError);
            return nullptr;
        }
    }

    RECT initialClient = window->bounds;
    const bool ncCreated = CallWindowProcedure(window, GuestAbi::WmNcCreate, 0,
        reinterpret_cast<LPARAM>(&create)) != FALSE;
    if (ncCreated)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        window->nonClientCreated = true;
    }
    if (ncCreated)
        CallWindowProcedure(window, GuestAbi::WmNcCalcSize, FALSE,
            reinterpret_cast<LPARAM>(&initialClient));
    if (ncCreated)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        if (!window->parent && window->menuBar)
            initialClient.top = (std::min)(initialClient.bottom, (std::max)(initialClient.top,
                static_cast<LONG>(SaturatingAdd(window->bounds.top, GuestMetrics::MenuHeight))));
        window->clientArea = RECT{
            initialClient.left - window->bounds.left,
            initialClient.top - window->bounds.top,
            initialClient.right - window->bounds.left,
            initialClient.bottom - window->bounds.top };
        if (window->windowRegion) window->RefreshWindowClip(m_gdi);
    }
    if (!ncCreated ||
        CallWindowProcedure(window, GuestAbi::WmCreate, 0, reinterpret_cast<LPARAM>(&create)) == -1)
    {
        DWORD ignored = ERROR_SUCCESS;
        DestroyGuestWindow(window->handle, &ignored);
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        RuntimeDiagnostics::Record(
            L"WINDOW FAILED: creation callback rejected " +
            (className ? std::wstring(className) : L"<null>") + L".");
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return nullptr;
        }
    }
    if (registered->builtinKind == BuiltinControlKind::ListView && (style & 3u) == ListViewStyleReport)
        EnsureListViewHeader(window);

    // Native comctl32 (and ReactOS comboex.c) creates a real ComboBox child and
    // an Edit child for editable ComboBoxEx controls.  A bridge-provided class
    // has no external comctl32 procedure to create them, so materialize the
    // same hierarchy here.  If a guest implementation already created the
    // children, adopt those HWNDs instead of duplicating them.
    if (registered->name == L"comboboxex32")
    {
        HWND combo = nullptr;
        HWND edit = nullptr;
        std::vector<std::shared_ptr<WindowRecord>> existing;
        {
            std::lock_guard<std::mutex> guard(m_windowsLock);
            existing.reserve(m_windows.size());
            for (const auto& item : m_windows) existing.push_back(item.second);
        }
        for (const auto& candidate : existing)
        {
            std::lock_guard<std::mutex> guard(candidate->lock);
            if (!candidate->destroyed && candidate->parent == window->handle &&
                candidate->windowClass &&
                candidate->windowClass->builtinKind == BuiltinControlKind::ComboBox)
            {
                combo = candidate->handle;
                break;
            }
        }
        if (combo)
        {
            for (const auto& candidate : existing)
            {
                std::lock_guard<std::mutex> guard(candidate->lock);
                if (!candidate->destroyed && candidate->parent == combo &&
                    candidate->windowClass &&
                    candidate->windowClass->builtinKind == BuiltinControlKind::Edit)
                {
                    edit = candidate->handle;
                    break;
                }
            }
        }

        const int compositeWidth = (std::max)(1, window->surface.Width());
        const int fieldHeight = (std::min)(window->surface.Height(),
            GuestMetrics::ControlHeightForText(window->controlTextHeight));
        const UINT_PTR identifier = window->controlId;
        DWORD ignored = ERROR_SUCCESS;
        if (!combo)
        {
            constexpr DWORD ComboChildStyle = GuestWsChild | GuestWsVisible |
                0x04000000u /* WS_CLIPSIBLINGS */ |
                0x02000000u /* WS_CLIPCHILDREN */ |
                0x00200000u /* WS_VSCROLL */ |
                0x00000400u /* CBS_NOINTEGRALHEIGHT */ |
                0x00000003u /* CBS_DROPDOWNLIST */;
            combo = CreateGuestWindow(0, L"ComboBox", L"", ComboChildStyle,
                0, 0, compositeWidth, fieldHeight, window->handle,
                reinterpret_cast<HMENU>(identifier), instance, nullptr, &ignored);
        }
        const bool editable = (style & 0x0003u) == 0x0002u; // CBS_DROPDOWN
        if (editable && combo && !edit)
        {
            const int buttonWidth = (std::min)(GuestMetrics::ScrollBarExtent,
                (std::max)(1, compositeWidth / 3));
            constexpr int BorderInset = GuestMetrics::Border +
                GuestMetrics::ControlVerticalPadding / 2;
            constexpr DWORD EditChildStyle = GuestWsChild | GuestWsVisible |
                0x04000000u /* WS_CLIPSIBLINGS */ |
                GuestAbi::EsAutoHScroll;
            edit = CreateGuestWindow(0, L"Edit", L"", EditChildStyle,
                BorderInset, BorderInset,
                (std::max)(1, compositeWidth - buttonWidth - BorderInset * 2),
                (std::max)(1, fieldHeight - BorderInset * 2), combo,
                reinterpret_cast<HMENU>(identifier), instance, nullptr, &ignored);
        }
        {
            std::lock_guard<std::mutex> guard(window->lock);
            window->comboBoxExCombo = combo;
            window->comboBoxExEdit = edit;
        }
        if (const auto comboRecord = FindWindow(combo))
        {
            std::lock_guard<std::mutex> guard(comboRecord->lock);
            comboRecord->comboBoxExOwner = window->handle;
        }
        if (const auto editRecord = FindWindow(edit))
        {
            std::lock_guard<std::mutex> guard(editRecord->lock);
            editRecord->comboBoxExOwner = window->handle;
        }
        RuntimeDiagnostics::Record(L"COMBOBOXEX: established distinct combo/edit child HWNDs.");
    }

    // WS_VISIBLE is state, not merely a style bit, in the virtual window
    // manager. Route it through the ordinary show path so creation gets the
    // same focus, invalidation, WM_SHOWWINDOW and initial WM_SIZE behavior as
    // a later ShowWindow call.
    bool initiallyVisible = false;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        initiallyVisible = (window->style & GuestWsVisible) != 0;
    }
    if (initiallyVisible)
    {
        DWORD ignored = ERROR_SUCCESS;
        const UINT state = WindowSizeState(style);
        const int command = state == GuestAbi::SizeMaximized ? SW_SHOWMAXIMIZED :
            (state == GuestAbi::SizeMinimized ? SW_SHOWMINIMIZED : GuestAbi::SwShow);
        ShowGuestWindow(window->handle, command, &ignored);
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    RECT createdBounds = {};
    {
        std::lock_guard<std::mutex> guard(window->lock);
        createdBounds = window->bounds;
    }
    RuntimeDiagnostics::Record(
        L"WINDOW OK: " + (className ? std::wstring(className) : L"<null>") +
        (parent ? L" (child, " : L" (top-level, ") +
        std::to_wstring(createdBounds.right - createdBounds.left) + L"x" +
        std::to_wstring(createdBounds.bottom - createdBounds.top) + L" at " +
        std::to_wstring(createdBounds.left) + L"," + std::to_wstring(createdBounds.top) + L").");
    return window->handle;
}

std::shared_ptr<GuestWindowManager::WindowRecord> GuestWindowManager::FindWindow(HWND window) const
{
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(window);
    if (token == 0)
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(m_windowsLock);
    const auto found = m_windows.find(token);
    return found == m_windows.end() ? nullptr : found->second;
}

void GuestWindowManager::LayoutGuestRebar(HWND rebar)
{
    const auto record = FindWindow(rebar);
    if (!record)
    {
        return;
    }

    std::vector<RebarBand> bands;
    int availableWidth = 0;
    int availableHeight = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || !record->windowClass ||
            record->windowClass->builtinKind != BuiltinControlKind::Rebar)
        {
            return;
        }
        bands = record->rebarBands;
        availableWidth = record->surface.Width();
        availableHeight = record->surface.Height();
    }

    availableWidth = (std::max)(1, availableWidth);
    availableHeight = (std::max)(1, availableHeight);

    bool reparented = false;
    for (auto& band : bands)
    {
        if (!band.child)
        {
            continue;
        }
        const auto child = FindWindow(band.child);
        if (child)
        {
            std::lock_guard<std::mutex> childGuard(child->lock);
            reparented |= child->parent != rebar;
            child->parent = rebar;
            band.naturalWidth = child->surface.Width();
            band.naturalHeight = child->surface.Height();
            if (child->windowClass &&
                child->windowClass->builtinKind == BuiltinControlKind::Toolbar)
            {
                const int contentWidth = ToolbarContentWidth(
                    child->toolbarButtonStyles,
                    child->toolbarBitmaps,
                    child->toolbarButtonStates,
                    child->toolbarCommands.size(),
                    child->toolbarButtonWidth,
                    &child->toolbarButtonTexts);
                if (contentWidth > 0) band.naturalWidth = contentWidth;
            }
            else if (child->windowClass &&
                child->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                (child->style & 0x0003u) != ComboBoxStyleSimple)
            {
                band.naturalHeight = (std::min)(band.naturalHeight,
                    GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight));
            }
        }
        if (IsRebarBandHidden(band))
        {
            DWORD ignored = ERROR_SUCCESS;
            SetGuestWindowPos(band.child, nullptr, 0, 0, 0, 0,
                GuestSwpNoMove | GuestSwpNoSize | GuestSwpNoZOrder | GuestSwpHideWindow,
                &ignored);
        }
    }

    if (reparented) InvalidateGuestMessageWindowFilters();

    int rowTop = 0;
    size_t first = 0;
    std::vector<HWND> laidOutChildren;
    while (first < bands.size() && rowTop < availableHeight)
    {
        while (first < bands.size() &&
            (IsRebarBandHidden(bands[first]) || !bands[first].child))
        {
            ++first;
        }
        if (first >= bands.size())
        {
            break;
        }

        std::vector<size_t> row;
        int preferredTotal = 0;
        int minimumTotal = 0;
        int rowHeight = 1;
        size_t next = first;
        for (; next < bands.size(); ++next)
        {
            const auto& band = bands[next];
            if (IsRebarBandHidden(band) || !band.child)
            {
                continue;
            }
            const int preferred = (std::min)(availableWidth, RebarBandPreferredWidth(band));
            const int minimum = (std::min)(availableWidth,
                (std::max)(0, band.minimumWidth));
            if (!row.empty() && (((band.style & RebarBandStyleBreak) != 0) ||
                SaturatingAdd(minimumTotal, minimum) > availableWidth))
            {
                break;
            }
            row.push_back(next);
            preferredTotal = SaturatingAdd(preferredTotal, preferred);
            minimumTotal = SaturatingAdd(minimumTotal, minimum);
            rowHeight = (std::max)(rowHeight, RebarBandHeight(band));
        }

        rowHeight = (std::min)(rowHeight, availableHeight - rowTop);
        int flexible = -1;
        for (size_t position = 0; position < row.size(); ++position)
        {
            if ((bands[row[position]].style & RebarBandStyleFixedSize) == 0)
            {
                flexible = static_cast<int>(position);
            }
        }

        int cursor = 0;
        for (size_t position = 0; position < row.size(); ++position)
        {
            const auto& band = bands[row[position]];
            const int remaining = (std::max)(0, availableWidth - cursor);
            int laterMinimum = 0;
            for (size_t later = position + 1; later < row.size(); ++later)
            {
                laterMinimum = SaturatingAdd(laterMinimum,
                    (std::max)(0, bands[row[later]].minimumWidth));
            }
            const int maximumHere = (std::max)(0, remaining - laterMinimum);
            int childWidth = (std::min)(maximumHere, RebarBandPreferredWidth(band));
            childWidth = (std::max)(childWidth,
                (std::min)(remaining, (std::max)(0, band.minimumWidth)));
            if (static_cast<int>(position) == flexible && preferredTotal < availableWidth)
            {
                childWidth = SaturatingAdd(childWidth, availableWidth - preferredTotal);
            }
            DWORD ignored = ERROR_SUCCESS;
            SetGuestWindowPos(band.child, nullptr, cursor, rowTop, childWidth, rowHeight,
                GuestSwpNoZOrder | GuestSwpShowWindow, &ignored);
            laidOutChildren.push_back(band.child);
            cursor = SaturatingAdd(cursor, childWidth);
        }

        rowTop = SaturatingAdd(rowTop, rowHeight);
        first = next;
    }

    // SetWindowPos invalidates resized children, but its immediate retained
    // composition can briefly expose the freshly cleared white surface before
    // the queued WM_PAINT runs. Common controls normally redraw as part of the
    // completed rebar layout, so consume those invalid regions now.
    for (const HWND child : laidOutChildren)
    {
        DWORD ignored = ERROR_SUCCESS;
        UpdateGuestWindow(child, &ignored);
    }
    DWORD ignored = ERROR_SUCCESS;
    InvalidateGuestRect(rebar, nullptr, TRUE, &ignored);
    UpdateGuestWindow(rebar, &ignored);

    RuntimeDiagnostics::Record(L"REBAR: laid out " + std::to_wstring(bands.size()) +
        L" band(s) in " + std::to_wstring(availableWidth) + L"x" +
        std::to_wstring(availableHeight) + L".");
}

bool GuestWindowManager::IsGuestWindowVisibleInternal(HWND window, bool includeMinimized) const
{
    if (!window) return false;
    std::unordered_set<ULONG_PTR> visited;
    HWND current = window;
    while (current)
    {
        const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(current);
        if (token == 0 || !visited.emplace(token).second)
        {
            return false;
        }

        const auto record = FindWindow(current);
        if (!record)
        {
            return false;
        }

        HWND parent = nullptr;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->destroyed || !record->visible ||
                (!includeMinimized && (record->style & GuestAbi::WindowStyleMinimized)))
            {
                return false;
            }
            parent = record->parent;
        }
        current = parent;
    }
    return true;
}

bool GuestWindowManager::IsGuestWindowEnabledInternal(HWND window) const
{
    std::unordered_set<ULONG_PTR> visited;
    HWND current = window;
    while (current)
    {
        const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(current);
        if (token == 0 || !visited.emplace(token).second)
        {
            return false;
        }

        const auto record = FindWindow(current);
        if (!record)
        {
            return false;
        }

        HWND parent = nullptr;
        bool isChild = false;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->destroyed || !record->enabled)
            {
                return false;
            }
            parent = record->parent;
            isChild = (record->style & GuestAbi::WsChild) != 0;
        }

        // For WS_CHILD windows, enabled state is inherited from the real
        // parent hierarchy.  A WS_POPUP uses the same retained edge only as
        // its owner/composition anchor: disabling that owner for a modal
        // dialog must not disable the popup dialog or its controls as well.
        current = isChild ? parent : nullptr;
    }
    return true;
}

bool GuestWindowManager::IsGuestWindowDescendantOrSelf(HWND candidate, HWND ancestor) const
{
    if (!candidate || !ancestor)
    {
        return false;
    }

    std::unordered_set<ULONG_PTR> visited;
    HWND current = candidate;
    while (current)
    {
        if (current == ancestor)
        {
            return true;
        }

        const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(current);
        if (token == 0 || !visited.emplace(token).second)
        {
            return false;
        }

        const auto record = FindWindow(current);
        if (!record)
        {
            return false;
        }

        std::lock_guard<std::mutex> guard(record->lock);
        // Deliberately follow the retained parent edge even while a parent is
        // being dismantled. That lets hide/disable/destroy clean up capture
        // and focus owned by a descendant before its record leaves the map.
        current = record->parent;
    }
    return false;
}

void GuestWindowManager::ClearGuestForegroundForSubtree(HWND window)
{
    if (!window)
    {
        return;
    }

    const HWND foreground = reinterpret_cast<HWND>(m_foregroundWindow.load());
    if (!foreground || !IsGuestWindowDescendantOrSelf(foreground, window))
    {
        return;
    }

    ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(foreground);
    if (m_foregroundWindow.compare_exchange_strong(expected, 0))
    {
        const auto record = FindWindow(foreground);
        if (record)
        {
            CallWindowProcedure(record, GuestAbi::WmNcActivate, FALSE, 0);
            CallWindowProcedure(record, GuestAbi::WmActivate,
                GuestAbi::WaInactive, 0);
            CallWindowProcedure(record, GuestAbi::WmActivateApp, FALSE,
                BridgeGetCurrentThreadId());
        }
    }
}

void GuestWindowManager::ClearGuestFocusForSubtree(HWND window)
{
    if (!window)
    {
        return;
    }

    const HWND focus = reinterpret_cast<HWND>(m_focusWindow.load());
    if (!focus || !IsGuestWindowDescendantOrSelf(focus, window))
    {
        return;
    }

    ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(focus);
    if (!m_focusWindow.compare_exchange_strong(expected, 0))
    {
        return;
    }

    const auto record = FindWindow(focus);
    if (!record)
    {
        return;
    }

    bool notify = false;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        // Do not re-enter guest code after DestroyWindow has committed to
        // tearing this HWND down. Hide/disable transitions call this helper
        // before that point and retain the normal WM_KILLFOCUS notification.
        notify = !record->destroyed;
    }
    if (notify)
    {
        CallWindowProcedure(record, GuestAbi::WmKillFocus, 0, 0);
    }
}

bool GuestWindowManager::InvalidGuestRelationshipLocked(HWND window, HWND target) const
{
    size_t remaining = m_windows.size();
    HWND current = target;
    while (current)
    {
        const auto found = m_windows.find(reinterpret_cast<ULONG_PTR>(current));
        if (!remaining-- || current == window || found == m_windows.end()) return true;
        const auto& record = found->second;
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || record->destroying) return true;
        current = record->parent ? record->parent : record->owner;
    }
    return false;
}

namespace
{
    LPCSTR EncodeWindowText(LPCWSTR source, std::string& encoded)
    {
        if (reinterpret_cast<ULONG_PTR>(source) <= 0xffff)
            return reinterpret_cast<LPCSTR>(source);
        const int required = ::WideCharToMultiByte(GuestAnsiCodePage, 0, source, -1,
            nullptr, 0, nullptr, nullptr);
        if (!required) return nullptr;
        encoded.resize(static_cast<size_t>(required));
        return ::WideCharToMultiByte(GuestAnsiCodePage, 0, source, -1, encoded.data(), required,
            nullptr, nullptr) ? encoded.c_str() : nullptr;
    }

}

LRESULT Win32Bridge::Bridge::InvokeGuestAnsiWindowProcedure(GuestAbi::WndProc procedure, HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, DWORD* exception)
{
    const auto invoke = [&](WPARAM argument, LPARAM parameter)
    {
        return InvokeGuestWindowProcedure(procedure, window, message, argument, parameter, exception);
    };
    switch (message)
    {
    case GuestAbi::WmNcCreate:
    case GuestAbi::WmCreate:
    {
        GuestAbi::CreateStructW wide{};
        if (!TryReadGuestValue(reinterpret_cast<const GuestAbi::CreateStructW*>(lParam), &wide))
            return message == GuestAbi::WmCreate ? -1 : FALSE;
        GuestAbi::CreateStructA ansi{};
        std::memcpy(&ansi, &wide, sizeof(ansi));
        std::string name, className;
        ansi.lpszName = EncodeWindowText(wide.lpszName, name);
        ansi.lpszClass = EncodeWindowText(wide.lpszClass, className);
        if ((wide.lpszName && !ansi.lpszName) || (wide.lpszClass && !ansi.lpszClass))
            return message == GuestAbi::WmCreate ? -1 : FALSE;
        return invoke(wParam, reinterpret_cast<LPARAM>(&ansi));
    }
    case GuestAbi::WmSetText:
    case 0x00c2: // EM_REPLACESEL
    {
        std::string text;
        const LPCSTR encoded = EncodeWindowText(reinterpret_cast<LPCWSTR>(lParam), text);
        if (lParam && !encoded) return FALSE;
        return invoke(wParam, reinterpret_cast<LPARAM>(encoded));
    }
    case GuestAbi::WmGetText:
    {
        constexpr WPARAM MaxCapacity = MaximumBuiltinControlTextLength + 1;
        const auto capacity = static_cast<int>((std::min)(wParam, MaxCapacity));
        if (!lParam || !capacity) return 0;
        std::vector<char> text(static_cast<size_t>(capacity));
        const LRESULT copied = invoke(capacity, reinterpret_cast<LPARAM>(text.data()));
        auto* output = reinterpret_cast<LPWSTR>(lParam);
        text.back() = '\0';
        if (*exception || copied <= 0)
        {
            *output = L'\0';
            return 0;
        }
        const int written = ::MultiByteToWideChar(GuestAnsiCodePage, 0, text.data(), -1, output, capacity);
        if (!written) *output = L'\0';
        return written ? written - 1 : 0;
    }
    case WM_CHAR:
    case WM_DEADCHAR:
    case WM_SYSCHAR:
    case WM_SYSDEADCHAR:
    {
        const wchar_t character = static_cast<wchar_t>(wParam);
        char encoded = '?';
        ::WideCharToMultiByte(GuestAnsiCodePage, 0, &character, 1, &encoded, 1, nullptr, nullptr);
        return invoke((wParam & ~WPARAM{0xffff}) | static_cast<unsigned char>(encoded), lParam);
    }
    default:
        return invoke(wParam, lParam);
    }
}

LRESULT GuestWindowManager::CallWindowProcedure(const std::shared_ptr<WindowRecord>& window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (!window)
    {
        return 0;
    }

    GuestAbi::WndProc procedure = nullptr;
    HWND handle = nullptr;
    BuiltinControlKind builtinKind = BuiltinControlKind::None;
    DWORD targetThreadId = 0;
    bool unicode = true;
    std::uint64_t paintValidationSerial = 0;
    std::wstring className;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (message == GuestAbi::WmSize && window->clientLayoutFromHost)
            window->clientSizeDispatched = true;
        procedure = window->procedure;
        unicode = window->procedureUnicode;
        handle = window->handle;
        targetThreadId = window->threadId;
        paintValidationSerial = window->paintValidationSerial;
        if (window->windowClass)
        {
            builtinKind = window->windowClass->builtinKind;
            className = window->windowClass->displayName;
        }
    }
    if (procedure)
    {
        struct GuestCallWndProc final
        {
            LPARAM lParam;
            WPARAM wParam;
            UINT message;
            HWND window;
        } call{ lParam, wParam, message, handle };
        DispatchGuestHook(WH_CALLWNDPROC, HC_ACTION, 0,
            reinterpret_cast<LPARAM>(&call), targetThreadId);

        if (IsRunawayGuestWindowDispatch(handle, message, procedure))
        {
            RuntimeDiagnostics::Record(
                L"WINDOW PROCEDURE: recursive dispatch was stopped for handle " +
                std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)) +
                L", message " + std::to_wstring(message) +
                L", procedure " +
                std::to_wstring(reinterpret_cast<ULONG_PTR>(procedure)) + L".");
            return builtinKind != BuiltinControlKind::None
                ? BuiltinControlProcedure(window, message, wParam, lParam)
                : DefaultGuestWindowProcedure(handle, message, wParam, lParam);
        }

        GuestWindowDispatchScope dispatchScope(handle, message, procedure);
        DWORD guestException = ERROR_SUCCESS;
        const LRESULT result = (unicode ? InvokeGuestWindowProcedure : InvokeGuestAnsiWindowProcedure)(
            procedure,
            handle,
            message,
            wParam,
            lParam,
            &guestException);
        if (guestException != ERROR_SUCCESS)
        {
            RuntimeDiagnostics::Record(
                L"GUEST CALLBACK EXCEPTION: code " +
                std::to_wstring(static_cast<unsigned long>(guestException)) +
                L", message " + std::to_wstring(message) +
                L", window " + std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)) +
                L", class '" + className + L"'.");
            return 0;
        }
        if (message == GuestAbi::WmPaint)
        {
            bool paintActive = false;
            bool paintStillPending = false;
            bool validatedDuringPaint = false;
            int surfaceWidth = 0;
            int surfaceHeight = 0;
            HWND paintParent = nullptr;
            std::int64_t paintZOrder = 0;
            bool paintVisible = false;
            MiniGdi::Color topLeft = MiniGdi::Transparent;
            MiniGdi::Color center = MiniGdi::Transparent;
            MiniGdi::Color bottomRight = MiniGdi::Transparent;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                paintActive = window->paintActive;
                paintStillPending = window->invalidated;
                validatedDuringPaint = window->paintValidationSerial != paintValidationSerial;
                surfaceWidth = window->surface.Width();
                surfaceHeight = window->surface.Height();
                paintParent = window->parent;
                paintZOrder = window->zOrder;
                paintVisible = window->visible;
                if (surfaceWidth > 0 && surfaceHeight > 0 &&
                    window->surface.Pixels().size() ==
                        static_cast<size_t>(surfaceWidth) * static_cast<size_t>(surfaceHeight))
                {
                    const auto& pixels = window->surface.Pixels();
                    topLeft = pixels.front();
                    center = pixels[static_cast<size_t>(surfaceHeight / 2) *
                        static_cast<size_t>(surfaceWidth) + static_cast<size_t>(surfaceWidth / 2)];
                    bottomRight = pixels.back();
                }
            }
            RuntimeDiagnostics::RecordChanged(L"paint:" + std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)),
                L"PAINT CALLBACK: handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)) +
                L", class '" + className + L"', proc " +
                std::to_wstring(reinterpret_cast<ULONG_PTR>(procedure)) +
                L", builtin " + std::to_wstring(static_cast<unsigned int>(builtinKind)) +
                L", parent " + std::to_wstring(reinterpret_cast<ULONG_PTR>(paintParent)) +
                L", z " + std::to_wstring(paintZOrder) +
                L", visible " + (paintVisible ? L"yes" : L"no") +
                L", surface " + std::to_wstring(surfaceWidth) + L"x" +
                std::to_wstring(surfaceHeight) + L", samples " +
                std::to_wstring(static_cast<unsigned long>(topLeft)) + L"/" +
                std::to_wstring(static_cast<unsigned long>(center)) + L"/" +
                std::to_wstring(static_cast<unsigned long>(bottomRight)) +
                L" used a custom procedure (result=" + std::to_wstring(result) +
                L", BeginPaint active=" + (paintActive ? L"yes" : L"no") +
                L", update pending=" + (paintStillPending ? L"yes" : L"no") + L").");

            // A number of common controls install a thin/subclass procedure
            // and rely on the class default procedure to consume WM_PAINT.
            // If that callback neither BeginPaint/EndPaint nor ValidateRect,
            // leaving the update region pending would cause an endless stream
            // of WM_PAINT messages and starve modal/menu loops.  Finish the
            // class paint here, exactly as CallWindowProc(DefWindowProc) would.
            // Do not overwrite a custom control that completed BeginPaint:
            // ListView and other comctl32 controls may have rendered through
            // their own procedure. ComboBoxEx is the exception in this bridge:
            // its guest procedure consumes WM_PAINT but has no host drawing
            // target, so the retained ComboBox renderer must supply its field.
            const bool needsBuiltinFallback = (paintStillPending && !validatedDuringPaint) ||
                builtinKind == BuiltinControlKind::ComboBox;
            if (needsBuiltinFallback && !paintActive)
            {
                if (builtinKind != BuiltinControlKind::None)
                {
                    // A guest ComboBoxEx procedure normally validates its
                    // update region before returning.  Its drawing is not a
                    // replacement for the bridge-owned retained surface, so
                    // the fallback renderer still has to repaint that
                    // surface.  Give the second BeginPaint a real update
                    // region; otherwise it receives an empty clip and every
                    // draw below is silently discarded, leaving the parent
                    // rebar's white background visible.
                    if (!paintStillPending)
                        InvalidateGuestRect(handle, nullptr, FALSE, nullptr);
                    BuiltinControlProcedure(window, message, wParam, lParam);
                }
                else
                    DefaultGuestWindowProcedure(handle, message, wParam, lParam);
            }
        }
        if (message == GuestAbi::WmNcCalcSize)
        {
            const bool extended = wParam != FALSE;
            RECT client{};
            if (TryReadGuestValue(reinterpret_cast<const RECT*>(lParam), &client))
            {
                RuntimeDiagnostics::RecordChanged(
                    L"nonclient:" + std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)),
                    L"WINDOW CLIENT: handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)) +
                    L" '" + className + L"' origin " +
                    std::to_wstring(client.left) + L"," + std::to_wstring(client.top) +
                    L" size " + std::to_wstring(client.right - client.left) + L"x" +
                    std::to_wstring(client.bottom - client.top) +
                    (extended ? L" (NCCALCSIZE_PARAMS)." : L" (RECT)."));
            }
        }
        return result;
    }
    const LRESULT result = builtinKind != BuiltinControlKind::None
        ? BuiltinControlProcedure(window, message, wParam, lParam)
        : DefaultGuestWindowProcedure(handle, message, wParam, lParam);
    if (message == GuestAbi::WmPaint)
    {
        RuntimeDiagnostics::Record(
            L"PAINT CALLBACK: handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(handle)) +
            (builtinKind != BuiltinControlKind::None ? L" used a bridge control." : L" used the default procedure."));
    }
    return result;
}

void GuestWindowManager::CancelGuestTimersForWindow(HWND window)
{
    if (!window)
    {
        return;
    }

    const auto timers = m_timers;
    if (!timers)
    {
        return;
    }

    CancelledTimerList cancelled = {};
    size_t cancelledCount = 0;
    {
        std::lock_guard<std::mutex> guard(timers->lock);
        for (auto entry = timers->entries.begin(); entry != timers->entries.end();)
        {
            if (entry->second.window == window)
            {
                if (entry->second.timer)
                {
                    cancelled[cancelledCount++] = entry->second.timer;
                }
                entry = timers->entries.erase(entry);
            }
            else
            {
                ++entry;
            }
        }
    }
    CancelThreadPoolTimers(cancelled, cancelledCount);
}

void GuestWindowManager::StopGuestTimers()
{
    const auto timers = m_timers;
    if (!timers)
    {
        return;
    }

    CancelledTimerList cancelled = {};
    size_t cancelledCount = 0;
    {
        std::lock_guard<std::mutex> guard(timers->lock);
        // After this point, any delayed ThreadPoolTimer delegate observes no
        // owner and no entry. This barrier is established before the manager
        // closes its guest message queue or releases window records.
        timers->active = false;
        timers->owner = nullptr;
        for (const auto& entry : timers->entries)
        {
            if (entry.second.timer)
            {
                cancelled[cancelledCount++] = entry.second.timer;
            }
        }
        timers->entries.clear();
    }
    CancelThreadPoolTimers(cancelled, cancelledCount);
}

BOOL GuestWindowManager::DestroyGuestWindow(HWND window, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    std::vector<std::shared_ptr<WindowRecord>> finalization;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        finalization.reserve(m_windows.size());
    }
    if (!NotifyGuestWindowDestruction(record, finalization))
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    for (const auto& item : finalization) FinalizeGuestWindowDestruction(item);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

bool GuestWindowManager::NotifyGuestWindowDestruction(const std::shared_ptr<WindowRecord>& record,
    std::vector<std::shared_ptr<WindowRecord>>& finalization)
{
    const HWND window = record->handle;
    HWND parent = nullptr;
    UINT_PTR controlId = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || record->destroying) return false;
        record->destroying = true;
        record->visible = false;
        record->style &= ~GuestWsVisible;
        if (!(record->extendedStyle & WS_EX_NOPARENTNOTIFY)) parent = record->parent;
        controlId = record->controlId;
    }
    if (const auto parentRecord = FindWindow(parent))
    {
        bool notifyParent;
        {
            std::lock_guard<std::mutex> guard(parentRecord->lock);
            notifyParent = !parentRecord->destroyed && !parentRecord->destroying;
        }
        if (notifyParent)
            SendGuestMessage(parent, WM_PARENTNOTIFY,
                GuestAbi::MakeCommandWParam(GuestAbi::WmDestroy, static_cast<WORD>(controlId)),
                reinterpret_cast<LPARAM>(window), nullptr);
    }
    // Complete owned popup destruction before notifying the owner.
    for (const HWND candidate : SnapshotGuestWindows(nullptr, false))
    {
        const auto popup = FindWindow(candidate);
        if (!popup || popup == record) continue;
        bool owned;
        {
            std::lock_guard<std::mutex> guard(popup->lock);
            owned = popup->owner == window && !popup->destroying && !popup->destroyed;
        }
        if (owned) DestroyGuestWindow(candidate, nullptr);
    }
    DetachSwapChainPanel(m_presentation, window);

    // A callback that was already in flight is serialized by the timer-state
    // lock. Removing its entries before ClearForWindow below ensures it cannot
    // append a WM_TIMER after this HWND has been torn down.
    CancelGuestTimersForWindow(window);
    ClearTrackedPointer(window);
    RemoveGuestHotKeys(window, 0);
    ClearGuestClipboardAssociations(window, 0);
    ClearGuestCaret(window, record->threadId);
    ClearGuestCaptureForSubtree(window);
    ClearGuestFocusForSubtree(window);
    ClearGuestForegroundForSubtree(window);

    CallWindowProcedure(record, GuestAbi::WmDestroy, 0, 0);
    // Keep every child handle alive through WM_DESTROY, then finish children
    // before their parents in the same sibling order.
    for (const HWND child : SnapshotGuestWindows(window, false))
    {
        const auto childRecord = FindWindow(child);
        if (!childRecord) continue;
        bool stillChild;
        {
            std::lock_guard<std::mutex> guard(childRecord->lock);
            stillChild = childRecord->parent == window;
        }
        if (stillChild) NotifyGuestWindowDestruction(childRecord, finalization);
    }
    finalization.push_back(record);
    return true;
}

void GuestWindowManager::FinalizeGuestWindowDestruction(const std::shared_ptr<WindowRecord>& record)
{
    const HWND window = record->handle;
    CallWindowProcedure(record, GuestAbi::WmNcDestroy, 0, 0);
    HWND parent, owner;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        parent = record->parent;
        owner = record->owner;
        record->destroyed = true;
    }
    ForgetGuestWindowTheme(window);
    if (const auto queue = MessageQueueForThread(record->threadId, false))
        queue->ClearForWindow(window);
    m_gdi.DestroyDc(record->dc);
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        m_windows.erase(reinterpret_cast<ULONG_PTR>(window));
    }
    ForgetGuestWindowSubclasses(window);
    ReleaseGuestWindowMenus(window);
    InvalidateGuestMessageWindowFilters();
    if (owner && IsGuestWindowVisibleInternal(owner) &&
        IsGuestWindowEnabledInternal(owner))
    {
        DWORD ignored = ERROR_SUCCESS;
        SetGuestForegroundWindow(owner, false, &ignored);
    }
    const HWND repaintTarget = parent ? parent : owner;
    if (repaintTarget)
    {
        const auto parentRecord = FindWindow(repaintTarget);
        if (parentRecord)
        {
            // Once a child leaves the map, rebuilding its parent is the only
            // way to remove the stale child pixels from the composed desktop.
            Present(parentRecord);
        }
    }
}

bool GuestWindowManager::QueryGuestMinMaxInfo(const std::shared_ptr<WindowRecord>& record, GuestAbi::MinMaxInfo& info)
{
    if (!record) return false;
    HWND parent;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed) return false;
        parent = record->parent;
        const auto chrome = GuestMetrics::NonClientForEmbeddedWindow(record->style, record->extendedStyle,
            parent != nullptr || record->owner != nullptr);
        info = {};
        info.reserved = {record->bounds.left, record->bounds.top};
        info.minTrackSize = {chrome.left + chrome.right, chrome.top + chrome.bottom};
        if (!parent && record->menuBar) info.minTrackSize.y += GuestMetrics::MenuHeight;
        info.maxPosition = record->maxPosition;
    }
    RECT area = GetGuestViewportRect();
    if (parent && !GetGuestClientRect(parent, &area, nullptr)) return false;
    info.maxSize = {area.right - area.left, area.bottom - area.top};
    if (info.maxPosition.x == -1 && info.maxPosition.y == -1)
        info.maxPosition = {area.left, area.top};
    const auto maxExtent = SetWindowPosExtent((std::numeric_limits<int>::max)());
    info.maxTrackSize = {maxExtent, maxExtent};
    CallWindowProcedure(record, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&info));
    return true;
}

BOOL GuestWindowManager::ShowGuestWindow(HWND window, int command, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    bool show;
    bool wasVisible = false;
    bool enabled = false;
    HWND parent = nullptr;
    int width = 0;
    int height = 0;
    {
        std::unique_lock<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        if (auto runtime = CurrentGuestRuntime(); runtime && record->processId == BridgeGetCurrentProcessId())
        {
            const bool mainWindowCandidate = !record->parent && !record->owner &&
                (record->style & GuestWsChild) == 0 &&
                (record->style & GuestMetrics::WindowStyleCaption) == GuestMetrics::WindowStyleCaption;
            command = runtime->StartupShowCommand(command, mainWindowCandidate);
        }
        show = command != GuestAbi::SwHide;
        wasVisible = record->visible;
        const UINT previousState = WindowSizeState(record->style);
        UINT state = previousState;
        switch (command)
        {
        case SW_SHOWMINIMIZED:
        case SW_MINIMIZE:
        case SW_SHOWMINNOACTIVE:
        case SW_FORCEMINIMIZE:
            state = GuestAbi::SizeMinimized;
            break;
        case SW_SHOWMAXIMIZED:
            state = GuestAbi::SizeMaximized;
            break;
        case SW_RESTORE:
            state = previousState == GuestAbi::SizeMinimized && record->restoreToMaximized
                ? GuestAbi::SizeMaximized : GuestAbi::SizeRestored;
            break;
        case SW_SHOWNORMAL:
        case SW_SHOWNOACTIVATE:
            state = GuestAbi::SizeRestored;
            break;
        }
        if (show && (state != previousState ||
            (!wasVisible && command == SW_SHOWMAXIMIZED)))
        {
            const RECT normal = record->normalBounds;
            guard.unlock();

            if (previousState == GuestAbi::SizeMinimized && state != GuestAbi::SizeMinimized &&
                !CallWindowProcedure(record, WM_QUERYOPEN, 0, 0))
            {
                SetWin32Error(win32Error, ERROR_SUCCESS);
                return wasVisible ? TRUE : FALSE;
            }
            RECT target = normal;
            if (state == GuestAbi::SizeMaximized)
            {
                GuestAbi::MinMaxInfo limits{};
                if (!QueryGuestMinMaxInfo(record, limits))
                {
                    SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
                    return FALSE;
                }
                target = {limits.maxPosition.x, limits.maxPosition.y,
                    SaturatingAdd(limits.maxPosition.x, SetWindowPosExtent(limits.maxSize.x)),
                    SaturatingAdd(limits.maxPosition.y, SetWindowPosExtent(limits.maxSize.y))};
            }
            UINT flags = GuestSwpNoZOrder | GuestSwpShowWindow;
            if (command == SW_SHOWNOACTIVATE) flags |= GuestSwpNoActivate;
            if (state == GuestAbi::SizeMinimized)
                flags |= GuestSwpNoMove | GuestSwpNoSize | GuestSwpNoActivate;
            if (!SetGuestWindowPos(window, nullptr, target.left, target.top,
                target.right - target.left, target.bottom - target.top, flags, win32Error, state))
                return FALSE;
            return wasVisible ? TRUE : FALSE;
        }
        record->visible = show;
        if (show)
        {
            record->hiddenByOwner = false;
            record->style |= GuestWsVisible;
        }
        else
        {
            record->style &= ~GuestWsVisible;
        }
        enabled = record->enabled;
        parent = record->parent;
        const GuestMetrics::NonClientMetrics nonClient =
            GuestMetrics::NonClientForEmbeddedWindow(
                record->style, record->extendedStyle,
                parent != nullptr || record->owner != nullptr);
        width = (std::max)(0, record->surface.Width() -
            nonClient.left - nonClient.right);
        height = (std::max)(0, record->surface.Height() -
            nonClient.top - nonClient.bottom -
            ((!parent && record->menuBar) ? GuestMetrics::MenuHeight : 0));
    }

    if (show && !wasVisible)
    {
        const bool effectivelyVisible = IsGuestWindowVisibleInternal(window);
        // Showing a child must not make it a new top-level foreground window.
        // Its parent is composed into the same guest desktop and hit-testing
        // selects the child under the pointer.
        CallWindowProcedure(record, GuestAbi::WmShowWindow, TRUE, 0);
        // Visibility alone does not move keyboard focus to a child control.
        // SW_SHOWNOACTIVATE, SW_SHOWMINNOACTIVE and SW_SHOWNA also preserve
        // activation when the requested window is top-level.
        const bool activate = command != 4 && command != 7 && command != 8;
        if (!parent && enabled && effectivelyVisible && activate)
        {
            DWORD ignored = ERROR_SUCCESS;
            SetGuestForegroundWindow(window, false, &ignored);
        }
        const UINT sizeState = WindowSizeState(static_cast<DWORD>(
            GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, nullptr)));
        if (sizeState == GuestAbi::SizeMinimized) width = height = 0;
        PostGuestMessage(window, GuestAbi::WmSize, sizeState,
            GuestAbi::MakeMouseLParam(static_cast<WORD>(width), static_cast<WORD>(height)), nullptr);
        InvalidateGuestRect(window, nullptr, TRUE, nullptr);
        // WS_VISIBLE on a child does not make it screen-visible while one of
        // its ancestors is hidden.  Dialog templates create all visible
        // controls before showing the dialog itself; presenting each child at
        // that point uploaded the unchanged owner frame repeatedly and later
        // exposed the dialog one control at a time as queued paints ran.
        if (effectivelyVisible)
        {
            Present(record);
        }
        RuntimeDiagnostics::Record(
            L"WINDOW SHOW: handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) +
            (parent ? L" (child)." : L" (top-level)."));
    }
    else if (!show && wasVisible)
    {
        // WM_SHOWWINDOW lets dialogs save their focused child before the
        // explicit hide transition clears focus/activation for the subtree.
        CallWindowProcedure(record, GuestAbi::WmShowWindow, FALSE, 0);
        ClearGuestCaptureForSubtree(window);
        ClearGuestFocusForSubtree(window);
        ClearGuestForegroundForSubtree(window);
        if (parent)
        {
            RECT childBounds{};
            {
                std::lock_guard<std::mutex> guard(record->lock);
                childBounds = record->bounds;
            }
            InvalidateGuestRegion(parent, MiniGdi::RectRegion(MiniGdi::Rect{
                childBounds.left, childBounds.top,
                childBounds.right, childBounds.bottom }), TRUE, nullptr);
        }
        // The record is still mapped, so Present can rebuild its visible
        // top-level ancestor without this newly-hidden child layer.
        Present(record);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return wasVisible ? TRUE : FALSE;
}

BOOL GuestWindowManager::ShowGuestWindowAsync(HWND window, int command, DWORD* win32Error)
{
    if (command < SW_HIDE || command > SW_FORCEMINIMIZE)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try
    {
        return QueueAsynchronousSentMessage(window, 0, 0, 0, nullptr, 0, GuestIsmexNotify,
            win32Error, false, nullptr, command);
    }
    catch (const std::bad_alloc&)
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
}

BOOL GuestWindowManager::ShowGuestOwnedPopups(HWND owner, bool show, DWORD* win32Error) try
{
    constexpr LPARAM ParentClosing = 1;
    constexpr LPARAM ParentOpening = 3;
    constexpr UINT OwnerRelationship = 4;
    if (!IsGuestWindow(owner))
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    const auto windows = SnapshotGuestWindows(nullptr, false);
    for (const HWND candidate : windows)
    {
        if (candidate == owner) continue;
        auto ancestor = GetGuestWindowRelationship(candidate, OwnerRelationship, nullptr);
        for (size_t depth = 0; ancestor && ancestor != owner && depth < windows.size(); ++depth)
            ancestor = GetGuestWindowRelationship(ancestor, OwnerRelationship, nullptr);
        if (ancestor != owner) continue;

        const auto popup = FindWindow(candidate);
        if (!popup) continue;
        {
            std::lock_guard<std::mutex> guard(popup->lock);
            if (popup->destroying || popup->destroyed ||
                (show ? !popup->hiddenByOwner || popup->visible : !popup->visible || popup->hiddenByOwner))
                continue;
            popup->hiddenByOwner = !show;
        }

        SendGuestMessage(candidate, GuestAbi::WmShowWindow, show ? TRUE : FALSE,
            show ? ParentOpening : ParentClosing, nullptr);
        if (!show)
        {
            // A window procedure can consume the notification without hiding.
            std::lock_guard<std::mutex> guard(popup->lock);
            if (popup->visible) popup->hiddenByOwner = false;
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}
catch (const std::bad_alloc&)
{
    SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

void GuestWindowManager::ApplyOwnedPopupVisibility(
    const std::shared_ptr<WindowRecord>& window, WPARAM show, LPARAM reason)
{
    if (!window || reason == 0) return;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (!window->owner || window->destroyed || window->visible == (show != 0)) return;
    }
    ShowGuestWindow(window->handle, show ? SW_SHOWNA : SW_HIDE, nullptr);
}

BOOL GuestWindowManager::GetGuestWindowPlacement(HWND window, GuestAbi::WindowPlacement* placement,
    DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    if (!record || !placement)
    {
        SetWin32Error(win32Error, placement ? ERROR_INVALID_WINDOW_HANDLE : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    const UINT state = WindowSizeState(record->style);
    const UINT command = state == GuestAbi::SizeMinimized ? SW_SHOWMINIMIZED :
        (state == GuestAbi::SizeMaximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    *placement = { sizeof(*placement), 0, command, record->minPosition, record->maxPosition,
        state == GuestAbi::SizeRestored ? record->bounds : record->normalBounds };
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::SetGuestWindowPlacement(HWND window, const GuestAbi::WindowPlacement& placement,
    DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    RECT normal = placement.normalPosition;
    const auto width = static_cast<long long>(normal.right) - normal.left;
    const auto height = static_cast<long long>(normal.bottom) - normal.top;
    if (placement.showCmd > SW_FORCEMINIMIZE || width < 0 || height < 0 ||
        width > (std::numeric_limits<int>::max)() || height > (std::numeric_limits<int>::max)())
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    constexpr UINT SetMinPosition = 0x0001;
    constexpr UINT RestoreToMaximized = 0x0002;
    constexpr UINT AsyncPlacement = 0x0004;
    DWORD ownerThread;
    bool topLevel;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        ownerThread = record->threadId;
        topLevel = !record->parent && !(record->style & GuestWsChild);
    }
    if ((placement.flags & AsyncPlacement) && ownerThread != BridgeGetCurrentThreadId())
    {
        auto request = placement;
        request.flags &= ~AsyncPlacement;
        try
        {
            return QueueAsynchronousSentMessage(window, 0, 0, 0, nullptr, 0,
                GuestIsmexNotify, win32Error, false, &request);
        }
        catch (const std::bad_alloc&)
        {
            SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
    }
    if (topLevel)
    {
        const RECT work = GetGuestViewportRect();
        // Preserve the requested size and any placement that already intersects the work area.
        if (normal.right <= work.left)
        {
            normal.left = work.left;
            normal.right = SaturatingAdd(work.left, static_cast<int>(width));
        }
        else if (normal.left >= work.right)
        {
            normal.left = SaturatingAdd(work.right, -static_cast<int>(width));
            normal.right = work.right;
        }
        if (normal.bottom <= work.top)
        {
            normal.top = work.top;
            normal.bottom = SaturatingAdd(work.top, static_cast<int>(height));
        }
        else if (normal.top >= work.bottom)
        {
            normal.top = SaturatingAdd(work.bottom, -static_cast<int>(height));
            normal.bottom = work.bottom;
        }
    }
    bool currentlyNormal;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        currentlyNormal = WindowSizeState(record->style) == GuestAbi::SizeRestored;
        if (!currentlyNormal) record->normalBounds = normal;
        if (placement.flags & SetMinPosition) record->minPosition = placement.minPosition;
        record->maxPosition = placement.maxPosition;
    }
    if (currentlyNormal && !SetGuestWindowPos(window, nullptr, normal.left, normal.top,
        static_cast<int>(width), static_cast<int>(height), GuestSwpNoZOrder | GuestSwpNoActivate,
        win32Error))
        return FALSE;

    DWORD error = ERROR_SUCCESS;
    ShowGuestWindow(window, static_cast<int>(placement.showCmd), &error);
    if (!error && (placement.flags & RestoreToMaximized))
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (WindowSizeState(record->style) == GuestAbi::SizeMinimized) record->restoreToMaximized = true;
    }
    SetWin32Error(win32Error, error);
    return error == ERROR_SUCCESS;
}

BOOL GuestWindowManager::GetGuestClientRect(HWND window, LPRECT rect, DWORD* win32Error) const
{
    if (window == DesktopHandle() && rect)
    {
        *rect = {0, 0, (std::max)(1, m_viewportWidth.load()), (std::max)(1, m_viewportHeight.load())};
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return TRUE;
    }
    const auto record = FindWindow(window);
    if (!record || !rect)
    {
        SetWin32Error(win32Error, !rect ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    rect->left = 0;
    rect->top = 0;
    const bool minimized = (record->style & GuestAbi::WindowStyleMinimized) != 0;
    rect->right = minimized ? 0 : (std::max)(0L, record->clientArea.right - record->clientArea.left);
    rect->bottom = minimized ? 0 : (std::max)(0L, record->clientArea.bottom - record->clientArea.top);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

HRESULT GuestWindowManager::BindGuestSwapChain(HWND window, IDXGISwapChain* chain, GuestSwapChainBinding* binding)
{
    const auto record = FindWindow(window);
    const auto presentation = m_presentation;
    if (!record || !presentation || !chain || !binding) return DXGI_ERROR_INVALID_CALL;

    std::uint64_t generation;
    {
        std::lock_guard<std::mutex> windowGuard(record->lock);
        if (record->destroyed || record->parent) return DXGI_ERROR_INVALID_CALL;
        std::lock_guard<std::mutex> guard(presentation->lock);
        if (!presentation->active || presentation->swapChainWindow) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        presentation->swapChainWindow = window;
        generation = ++presentation->swapChainGeneration;
        presentation->swapChainRevealRequested = false;
    }

    HRESULT result = E_FAIL;
    try
    {
        GuestSwapChainBinding candidate;
        const std::weak_ptr<WindowRecord> weakWindow = record;
        candidate.clientSize = [weakWindow](UINT* width, UINT* height) -> HRESULT
        {
            const auto target = weakWindow.lock();
            if (!target) return DXGI_ERROR_INVALID_CALL;
            std::lock_guard<std::mutex> guard(target->lock);
            if (target->destroyed) return DXGI_ERROR_INVALID_CALL;
            *width = static_cast<UINT>((std::max)(1L, target->clientArea.right - target->clientArea.left));
            *height = static_cast<UINT>((std::max)(1L, target->clientArea.bottom - target->clientArea.top));
            return S_OK;
        };
        candidate.framePresented = [presentation, generation]() { RequestSwapChainReveal(presentation, generation); };
        candidate.detach = [presentation, window, generation]() { DetachSwapChainPanel(presentation, window, generation); };

        if (const auto dispatcher = presentation->dispatcher.Get())
        {
            if (dispatcher->HasThreadAccess) result = UpdateSwapChainPanel(presentation, generation, chain);
            else
            {
                const ComPtr<IDXGISwapChain> retained = chain;
                const auto status = std::make_shared<HRESULT>(E_FAIL);
                concurrency::create_task(dispatcher->RunAsync(CoreDispatcherPriority::Normal,
                    ref new DispatchedHandler([presentation, generation, retained, status]()
                {
                    try { *status = UpdateSwapChainPanel(presentation, generation, retained.Get()); }
                    catch (Platform::Exception^ error) { *status = error->HResult; }
                    catch (...) { *status = E_FAIL; }
                }))).get();
                result = *status;
            }
        }
        if (SUCCEEDED(result))
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (presentation->active && presentation->swapChainGeneration == generation)
            {
                *binding = std::move(candidate);
                return result;
            }
            result = DXGI_ERROR_INVALID_CALL;
        }
    }
    catch (Platform::Exception^ error) { result = error->HResult; }
    catch (const std::bad_alloc&) { result = E_OUTOFMEMORY; }
    catch (...) { result = E_FAIL; }
    DetachSwapChainPanel(presentation, window, generation);
    return result;
}

BOOL GuestWindowManager::SetGuestWindowMenuBar(HWND window, BOOL visible, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    bool changed = false;
    bool topLevel = false;
    int width = 0;
    int height = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        topLevel = !record->parent;
        const bool requested = visible != FALSE;
        changed = topLevel && record->menuBar != requested;
        record->menuBar = topLevel && requested;
        const GuestMetrics::NonClientMetrics nonClient =
            GuestMetrics::NonClientForEmbeddedWindow(
                record->style, record->extendedStyle, false);
        width = (std::max)(0, record->surface.Width() -
            nonClient.left - nonClient.right);
        height = (std::max)(0, record->surface.Height() -
            nonClient.top - nonClient.bottom -
            (record->menuBar ? GuestMetrics::MenuHeight : 0));
    }
    if (changed)
    {
        RECT clientBounds{};
        bool canNotify = false;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            clientBounds = record->bounds;
            canNotify = record->nonClientCreated;
        }
        if (canNotify)
        {
            CallWindowProcedure(record, GuestAbi::WmNcCalcSize, FALSE,
                reinterpret_cast<LPARAM>(&clientBounds));
            {
                std::lock_guard<std::mutex> guard(record->lock);
                if (record->menuBar)
                    clientBounds.top = (std::min)(clientBounds.bottom, (std::max)(clientBounds.top,
                        static_cast<LONG>(SaturatingAdd(record->bounds.top, GuestMetrics::MenuHeight))));
                record->clientArea = RECT{
                    clientBounds.left - record->bounds.left,
                    clientBounds.top - record->bounds.top,
                    clientBounds.right - record->bounds.left,
                    clientBounds.bottom - record->bounds.top };
                if (record->windowRegion) record->RefreshWindowClip(m_gdi);
                width = (std::max)(0L,
                    record->clientArea.right - record->clientArea.left);
                height = (std::max)(0L,
                    record->clientArea.bottom - record->clientArea.top);
            }
        }
        // A menu is non-client chrome. The guest therefore continues to use
        // client coordinates beginning at zero, while composition applies the
        // visual offset below the bar.
        PostGuestMessage(window, GuestAbi::WmSize, GuestAbi::SizeRestored,
            GuestAbi::MakeMouseLParam(static_cast<WORD>(width), static_cast<WORD>(height)), nullptr);
    }
    InvalidateGuestRect(window, nullptr, TRUE, nullptr);
    Present(record);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

UINT GuestWindowManager::TrackGuestPopupMenu(HMENU menu, UINT flags, int x, int y,
    HWND owner, const RECT* excludeRect, DWORD* win32Error)
{
    HWND root = nullptr;
    int rootWidth = 0;
    int rootHeight = 0;
    int ignored = 0;
    if (!menu || !owner || !GetGuestSurfaceGeometry(owner, &root, &rootWidth, &rootHeight,
        &ignored, &ignored, &ignored, &ignored))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }

    // TrackPopupMenuEx initializes the popup before taking its visual snapshot;
    // applications commonly change captions and enabled state from this
    // callback. The bridge never keeps a menu-model lock while invoking guest
    // code, so dynamic InsertMenuItem/SetMenuItemInfo calls are safe here.
    constexpr UINT TpmReturnCommand = 0x0100;
    constexpr UINT TpmNoNotify = 0x0080;
    constexpr UINT TpmRightButton = 0x0002;
    constexpr UINT TpmCenterAlign = 0x0004;
    constexpr UINT TpmRightAlign = 0x0008;
    constexpr UINT TpmVCenterAlign = 0x0010;
    constexpr UINT TpmBottomAlign = 0x0020;
    SendGuestMessage(owner, GuestAbi::WmEnterMenuLoop, TRUE, 0, nullptr);
    SendGuestMessage(owner, GuestAbi::WmInitMenu,
        reinterpret_cast<WPARAM>(menu), 0, nullptr);
    SendGuestMessage(owner, GuestAbi::WmInitMenuPopup,
        reinterpret_cast<WPARAM>(menu), 0, nullptr);
    const std::vector<GuestMenuVisualItem> popupItems = GetGuestMenuItems(menu);
    if (popupItems.empty())
    {
        SendGuestMessage(owner, GuestAbi::WmExitMenuLoop, TRUE, 0, nullptr);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return 0;
    }
    // TrackPopupMenuEx receives screen coordinates.  The retained popup is
    // composed in the complete root surface (including its menu strip), so
    // translate against the root window origin rather than its client origin.
    RECT rootRect{};
    if (!GetGuestWindowRect(root, &rootRect, win32Error))
    {
        return 0;
    }
    int rootX = x - rootRect.left;
    int rootY = y - rootRect.top;
    const int popupWidth = PopupMenuWidth(popupItems);
    const int popupHeight = PopupMenuHeight(popupItems);
    if (flags & TpmRightAlign) rootX -= popupWidth;
    else if (flags & TpmCenterAlign) rootX -= popupWidth / 2;
    if (flags & TpmBottomAlign) rootY -= popupHeight;
    else if (flags & TpmVCenterAlign) rootY -= popupHeight / 2;
    if (excludeRect)
    {
        const RECT local{ excludeRect->left - rootRect.left, excludeRect->top - rootRect.top,
            excludeRect->right - rootRect.left, excludeRect->bottom - rootRect.top };
        const bool overlaps = rootX < local.right && rootX + popupWidth > local.left &&
            rootY < local.bottom && rootY + popupHeight > local.top;
        if (overlaps)
        {
            if (local.bottom + popupHeight <= rootHeight) rootY = local.bottom;
            else if (local.top >= popupHeight) rootY = local.top - popupHeight;
            else if (local.right + popupWidth <= rootWidth) rootX = local.right;
            else rootX = local.left - popupWidth;
        }
    }
    const int popupLeft = (std::max)(0, (std::min)(rootX,
        (std::max)(0, rootWidth - popupWidth)));
    const int popupTop = (std::max)(0, (std::min)(rootY,
        (std::max)(0, rootHeight - popupHeight)));
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        m_popupMenu = PopupMenuSession{};
        m_popupMenu.menu = menu;
        m_popupMenu.owner = owner;
        m_popupMenu.root = root;
        m_popupMenu.left = popupLeft;
        m_popupMenu.top = popupTop;
        m_popupMenu.returnCommand = (flags & TpmReturnCommand) != 0;
        m_popupMenu.notifyOwner = (flags & TpmNoNotify) == 0;
        m_popupMenu.allowRightButton = (flags & TpmRightButton) != 0;
        m_popupMenu.selectedCommand = 0;
        m_popupMenu.open = true;
        m_popupMenu.levels.push_back(PopupMenuLevel{ menu, popupLeft, popupTop, -1, -1 });
    }
    size_t captionCount = 0;
    for (const auto& item : popupItems)
    {
        if (!item.text.empty()) ++captionCount;
    }
    RuntimeDiagnostics::Record(L"MENU: opened a guest popup menu with " +
        std::to_wstring(popupItems.size()) + L" item(s), " +
        std::to_wstring(captionCount) + L" caption(s).");
    InvalidateGuestRect(root, nullptr, FALSE, nullptr);
    Present(FindWindow(root));

    // TrackPopupMenu is a modal loop, not a passive condition wait. Pointer
    // input is delivered by the host UI thread, while WM_INITMENUPOPUP and
    // related synchronous notifications target the guest owner thread. Keep
    // dispatching sent messages while the popup is open so neither side waits
    // forever for the other.
    const DWORD trackingThread = BridgeGetCurrentThreadId();
    std::unique_lock<std::mutex> lock(m_popupMenuLock);
    while (m_popupMenu.open && m_active.load())
    {
        m_popupMenuChanged.wait_for(lock, std::chrono::milliseconds(5));
        if (!m_popupMenu.open || !m_active.load()) break;
        lock.unlock();
        while (DispatchOneSentMessage(trackingThread)) {}
        lock.lock();
    }
    const UINT command = m_popupMenu.selectedCommand;
    const bool returnCommand = m_popupMenu.returnCommand;
    const bool notifyOwner = m_popupMenu.notifyOwner;
    const std::vector<PopupMenuLevel> closedLevels = m_popupMenu.levels;
    m_popupMenu = PopupMenuSession{};
    lock.unlock();
    if (command && !returnCommand && notifyOwner)
    {
        SendGuestMessage(owner, GuestAbi::WmCommand,
            GuestAbi::MakeCommandWParam(static_cast<WORD>(command), 0), 0, nullptr);
    }
    for (auto iterator = closedLevels.rbegin(); iterator != closedLevels.rend(); ++iterator)
        SendGuestMessage(owner, GuestAbi::WmUninitMenuPopup,
            reinterpret_cast<WPARAM>(iterator->menu), 0, nullptr);
    SendGuestMessage(owner, GuestAbi::WmExitMenuLoop, TRUE, 0, nullptr);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return returnCommand ? command : (command ? TRUE : FALSE);
}

HWND GuestWindowManager::GetGuestForegroundWindow() const
{
    const HWND foreground = reinterpret_cast<HWND>(m_foregroundWindow.load());
    return foreground && IsGuestWindow(foreground) ? foreground : nullptr;
}

BOOL GuestWindowManager::SetGuestForegroundWindow(
    HWND window, bool mouseActivation, DWORD* win32Error)
{
    const auto requested = FindWindow(window);
    if (!requested)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    HWND active = window;
    for (;;)
    {
        const auto current = FindWindow(active);
        if (!current) break;
        HWND parent = nullptr;
        {
            std::lock_guard<std::mutex> guard(current->lock);
            if (current->destroyed || !current->visible || !current->enabled ||
                (current->style & GuestAbi::WindowStyleMinimized))
            {
                SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            parent = current->parent;
        }
        if (!parent) break;
        active = parent;
    }

    const HWND previous = reinterpret_cast<HWND>(
        m_foregroundWindow.exchange(reinterpret_cast<ULONG_PTR>(active)));
    const auto rootOwner = FindWindow(GetGuestWindowAncestor(active, 3 /* GA_ROOTOWNER */, nullptr));
    if (rootOwner)
    {
        std::lock_guard<std::mutex> guard(rootOwner->lock);
        if (!rootOwner->destroyed)
            rootOwner->lastActivePopup = active == rootOwner->handle ? nullptr : active;
    }
    if (previous != active)
    {
        const auto oldRecord = FindWindow(previous);
        if (oldRecord)
        {
            CallWindowProcedure(oldRecord, GuestAbi::WmNcActivate, FALSE,
                reinterpret_cast<LPARAM>(active));
            CallWindowProcedure(oldRecord, GuestAbi::WmActivate,
                GuestAbi::WaInactive, reinterpret_cast<LPARAM>(active));
            if (!active)
                CallWindowProcedure(oldRecord, GuestAbi::WmActivateApp, FALSE,
                    BridgeGetCurrentThreadId());
        }
        const auto activeRecord = FindWindow(active);
        if (activeRecord)
        {
            if (!previous)
                CallWindowProcedure(activeRecord, GuestAbi::WmActivateApp, TRUE,
                    BridgeGetCurrentThreadId());
            CallWindowProcedure(activeRecord, GuestAbi::WmNcActivate, TRUE,
                reinterpret_cast<LPARAM>(previous));
            CallWindowProcedure(activeRecord, GuestAbi::WmActivate,
                mouseActivation ? GuestAbi::WaClickActive : GuestAbi::WaActive,
                reinterpret_cast<LPARAM>(previous));
        }
    }
    ReorderGuestWindow(active, nullptr);
    // Activation callbacks (and WM_SHOWWINDOW) may already have chosen an
    // edit/button in this window. Do not replace that valid descendant focus
    // with the frame itself. An explicit child request still focuses it.
    const HWND focused = GetGuestFocus(nullptr);
    if (window != active || !focused || !IsGuestWindowDescendantOrSelf(focused, active))
        SetGuestFocus(window, nullptr);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

HWND GuestWindowManager::GetGuestLastActivePopup(HWND window, DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    HWND popup = nullptr;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (!record->parent && !record->owner) popup = record->lastActivePopup;
    }
    if (popup && GetGuestWindowAncestor(popup, 3 /* GA_ROOTOWNER */, nullptr) == window)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return popup;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return window;
}

HWND GuestWindowManager::GetGuestWindowAncestor(HWND window, UINT flags, DWORD* win32Error) const
{
    constexpr UINT Parent = 1;
    constexpr UINT Root = 2;
    constexpr UINT RootOwner = 3;
    if (flags < Parent || flags > RootOwner)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    if (window == DesktopHandle())
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return flags == Parent ? nullptr : window;
    }
    size_t remaining;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        remaining = m_windows.size();
    }
    HWND current = window;
    while (remaining--)
    {
        const auto record = FindWindow(current);
        if (!record) break;
        HWND next;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->destroyed) break;
            next = record->parent;
            if (!next && flags == RootOwner) next = record->owner;
        }
        if (flags == Parent || !next)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return flags == Parent ? next : current;
        }
        current = next;
    }
    SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
    return nullptr;
}

void GuestWindowManager::DiscardFailedProviderProcedures(ULONG_PTR base, size_t size)
{
    if (!base || !size) return;
    const DWORD process = BridgeGetCurrentProcessId();
    const auto owned = [base, size](GuestAbi::WndProc proc) {
        const auto address = reinterpret_cast<ULONG_PTR>(proc);
        return address >= base && address - base < size;
    };
    // No guest code or destroy messages during unsuccessful DLL initialization.
    // Only retire records whose procedure points inside this particular image.
    {
        std::lock_guard<std::mutex> guard(m_classesLock);
        for (auto it = m_classes.begin(); it != m_classes.end();)
        {
            const auto& entry = it->second;
            if (entry->processId != process || !owned(entry->procedure)) { ++it; continue; }
            entry->procedure = nullptr;
            m_classesByAtom.erase(entry->atom);
            it = m_classes.erase(it);
        }
    }
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows)
        {
            const auto& window = item.second;
            std::lock_guard<std::mutex> windowGuard(window->lock);
            if (window->processId == process && owned(window->procedure))
                window->procedure = nullptr;
        }
    }
    ForgetFailedProviderSubclasses(base, size);
}

void GuestWindowManager::DestroyGuestWindowsForProcess(
    DWORD processId,
    HWND restoreForeground,
    HWND restoreFocus)
{
    if (!processId)
    {
        return;
    }

    // Run has already restored the caller's runtime context. Therefore this is
    // process-exit teardown, not DestroyWindow: release USER/GDI state without
    // calling a departed process's WNDPROC under the parent's shim context.
    std::vector<std::shared_ptr<WindowRecord>> victims;
    std::unordered_set<ULONG_PTR> victimHandles;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows)
        {
            const auto& candidate = item.second;
            std::lock_guard<std::mutex> windowGuard(candidate->lock);
            if (!candidate->destroyed && candidate->processId == processId)
            {
                candidate->destroyed = true;
                victims.push_back(candidate);
                victimHandles.emplace(item.first);
            }
        }
        for (ULONG_PTR handle : victimHandles)
        {
            m_windows.erase(handle);
        }
    }

    for (const auto& victim : victims)
    {
        ForgetGuestWindowSubclasses(victim->handle);
        ReleaseGuestWindowMenus(victim->handle);
        DetachSwapChainPanel(m_presentation, victim->handle);
        CancelGuestTimersForWindow(victim->handle);
        ClearTrackedPointer(victim->handle);
        RemoveGuestHotKeys(victim->handle, 0);
        ClearGuestClipboardAssociations(victim->handle, 0);
        ClearGuestCaret(victim->handle, victim->threadId);
        if (const auto queue = MessageQueueForThread(victim->threadId, false))
            queue->ClearForWindow(victim->handle);
        m_gdi.DestroyDc(victim->dc);
    }
    if (!victims.empty()) InvalidateGuestMessageWindowFilters();

    const auto clearOwnedAtomic = [&victimHandles](std::atomic<ULONG_PTR>& value)
    {
        ULONG_PTR current = value.load();
        while (victimHandles.find(current) != victimHandles.end() &&
            !value.compare_exchange_weak(current, 0))
        {
        }
    };
    clearOwnedAtomic(m_captureWindow);
    clearOwnedAtomic(m_focusWindow);
    clearOwnedAtomic(m_foregroundWindow);
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        if (victimHandles.find(reinterpret_cast<ULONG_PTR>(m_popupMenu.owner)) != victimHandles.end() ||
            victimHandles.find(reinterpret_cast<ULONG_PTR>(m_popupMenu.root)) != victimHandles.end())
        {
            m_popupMenu = PopupMenuSession{};
            m_popupMenuChanged.notify_all();
        }
    }
    {
        std::lock_guard<std::mutex> guard(m_classesLock);
        for (auto iterator = m_classes.begin(); iterator != m_classes.end();)
        {
            if (iterator->second && iterator->second->processId == processId)
                iterator = m_classes.erase(iterator);
            else
                ++iterator;
        }
        for (auto iterator = m_classesByAtom.begin(); iterator != m_classesByAtom.end();)
        {
            if (iterator->second && iterator->second->processId == processId)
                iterator = m_classesByAtom.erase(iterator);
            else
                ++iterator;
        }
    }

    HWND foreground = IsGuestWindowVisibleInternal(restoreForeground) ? restoreForeground : nullptr;
    if (!foreground)
    {
        ULONG_PTR newest = 0;
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows)
        {
            const auto& candidate = item.second;
            std::lock_guard<std::mutex> windowGuard(candidate->lock);
            if (!candidate->destroyed && candidate->visible && !candidate->parent &&
                !(candidate->style & GuestAbi::WindowStyleMinimized) &&
                item.first > newest)
            {
                newest = item.first;
                foreground = candidate->handle;
            }
        }
    }
    m_foregroundWindow.store(reinterpret_cast<ULONG_PTR>(foreground));

    if (IsGuestWindow(restoreFocus))
    {
        DWORD ignored = ERROR_SUCCESS;
        SetGuestFocus(restoreFocus, &ignored);
    }
    else
    {
        m_focusWindow.store(reinterpret_cast<ULONG_PTR>(foreground));
    }

    if (foreground)
    {
        const auto record = FindWindow(foreground);
        if (record)
        {
            InvalidateGuestRect(foreground, nullptr, TRUE, nullptr);
            Present(record);
        }
    }
    RuntimeDiagnostics::Record(L"PROCESS WINDOWS: removed windows for process " +
        std::to_wstring(processId) + L" and restored the previous desktop activation.");
}

BOOL GuestWindowManager::EndGuestMenu(DWORD* win32Error)
{
    PopupMenuSession closing;
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        if (!m_popupMenu.open)
        {
            SetWin32Error(win32Error, ERROR_INVALID_MENU_HANDLE);
            return FALSE;
        }
        m_popupMenu.selectedCommand = 0;
        m_popupMenu.open = false;
        closing = m_popupMenu;
    }
    if (const auto root = FindWindow(closing.root))
    {
        std::lock_guard<std::mutex> guard(root->lock);
        if (!root->destroyed) root->openMenuIndex = -1;
    }
    if (closing.owner)
    {
        SendGuestMessage(closing.owner, GuestAbi::WmMenuSelect,
            GuestAbi::MakeCommandWParam(0, 0xffff), 0, nullptr);
        if (closing.menuBar)
        {
            for (auto iterator = closing.levels.rbegin(); iterator != closing.levels.rend(); ++iterator)
                SendGuestMessage(closing.owner, GuestAbi::WmUninitMenuPopup,
                    reinterpret_cast<WPARAM>(iterator->menu), 0, nullptr);
            SendGuestMessage(closing.owner, GuestAbi::WmExitMenuLoop, FALSE, 0, nullptr);
        }
    }
    m_popupMenuChanged.notify_all();
    InvalidateGuestRect(closing.root, nullptr, FALSE, nullptr);
    Present(FindWindow(closing.root));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::GetGuestWindowRect(HWND window, LPRECT rect, DWORD* win32Error) const
{
    if (window == DesktopHandle() && rect)
    {
        *rect = GetGuestViewportRect();
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return TRUE;
    }
    if (!rect)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    // Win32 GetWindowRect always returns screen coordinates, including for
    // child windows.  WindowRecord::bounds is deliberately parent-client
    // relative because the compositor consumes it that way, so accumulate
    // the complete parent chain here instead of exposing the retained-model
    // representation to guest applications.
    std::unordered_set<ULONG_PTR> visited;
    HWND current = window;
    bool first = true;
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
    while (current)
    {
        const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(current);
        if (token == 0 || !visited.emplace(token).second)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }

        const auto record = FindWindow(current);
        if (!record)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }

        HWND parent = nullptr;
        RECT bounds{};
        RECT clientArea{};
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->destroyed)
            {
                SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
                return FALSE;
            }
            parent = record->parent;
            bounds = record->bounds;
            clientArea = record->clientArea;
        }

        if (first)
        {
            width = bounds.right - bounds.left;
            height = bounds.bottom - bounds.top;
            first = false;
        }
        left = SaturatingAdd(left, bounds.left);
        top = SaturatingAdd(top, bounds.top);

        // A child is positioned in its parent's client coordinates.
        if (current != window)
        {
            left = SaturatingAdd(left, clientArea.left);
            top = SaturatingAdd(top, clientArea.top);
        }
        current = parent;
    }

    rect->left = left;
    rect->top = top;
    rect->right = SaturatingAdd(left, width);
    rect->bottom = SaturatingAdd(top, height);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::GetGuestClientOrigin(HWND window, LPPOINT point, DWORD* win32Error) const
{
    if (window == DesktopHandle() && point)
    {
        *point = ViewportOrigin();
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return TRUE;
    }
    if (!point)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    RECT windowRect{};
    if (!GetGuestWindowRect(window, &windowRect, win32Error))
    {
        return FALSE;
    }

    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    RECT clientArea{};
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        clientArea = record->clientArea;
    }

    point->x = SaturatingAdd(windowRect.left, clientArea.left);
    point->y = SaturatingAdd(windowRect.top, clientArea.top);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::SetGuestWindowText(HWND window, LPCWSTR text, DWORD* win32Error)
{
    DWORD error = ERROR_SUCCESS;
    SendGuestMessage(window, GuestAbi::WmSetText, 0, reinterpret_cast<LPARAM>(text), &error);
    SetWin32Error(win32Error, error);
    return error == ERROR_SUCCESS;
}

BOOL GuestWindowManager::SetGuestWindowCaption(HWND window, LPCWSTR text, DWORD* win32Error) try
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        record->title = text ? text : L"";
    }
    InvalidateGuestRect(window, nullptr, FALSE, nullptr);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}
catch (const std::bad_alloc&)
{
    SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

int GuestWindowManager::GetGuestWindowText(HWND window, LPWSTR buffer, int count, DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    if (!record || !buffer || count <= 0)
    {
        SetWin32Error(win32Error, (!buffer || count <= 0) ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    const size_t copied = (std::min)(record->title.size(), static_cast<size_t>(count - 1));
    memcpy(buffer, record->title.data(), copied * sizeof(wchar_t));
    buffer[copied] = L'\0';
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return static_cast<int>(copied);
}

int GuestWindowManager::GetGuestWindowTextLength(HWND window, DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    if (record->title.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
    {
        SetWin32Error(win32Error, ERROR_ARITHMETIC_OVERFLOW);
        return 0;
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return static_cast<int>(record->title.size());
}

BOOL GuestWindowManager::IsGuestWindow(HWND window) const
{
    return window == DesktopHandle() || FindWindow(window) ? TRUE : FALSE;
}

std::vector<HWND> GuestWindowManager::SnapshotGuestWindows(HWND parent, bool descendants) const
{
    if (parent == DesktopHandle()) parent = nullptr;
    std::vector<std::shared_ptr<WindowRecord>> records;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        records.reserve(m_windows.size());
        for (const auto& item : m_windows) records.push_back(item.second);
    }
    std::vector<std::pair<std::int64_t, HWND>> ordered;
    for (const auto& record : records)
    {
        HWND candidateParent = nullptr;
        bool alive = false;
        std::int64_t zOrder = 0;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            alive = !record->destroyed;
            candidateParent = record->parent;
            zOrder = record->zOrder;
        }
        if (!alive) continue;
        const bool matches = parent
            ? (descendants ? IsGuestWindowDescendantOrSelf(candidateParent, parent)
                           : candidateParent == parent)
            : candidateParent == nullptr;
        if (matches) ordered.emplace_back(zOrder, record->handle);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return left.first > right.first;
    });
    std::vector<HWND> result;
    result.reserve(ordered.size());
    for (const auto& item : ordered) result.push_back(item.second);
    return result;
}

BOOL GuestWindowManager::IsGuestChild(HWND parent, HWND window) const
{
    return parent && window && window != parent && IsGuestWindowDescendantOrSelf(window, parent);
}

int GuestWindowManager::GetGuestClassName(HWND window, LPWSTR buffer, int count, DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    if (!record || !buffer || count <= 0)
    {
        SetWin32Error(win32Error, record ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    std::wstring name;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || !record->windowClass)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
        name = record->windowClass->name;
    }
    const size_t copied = (std::min)(name.size(), static_cast<size_t>(count - 1));
    std::memcpy(buffer, name.data(), copied * sizeof(wchar_t));
    buffer[copied] = L'\0';
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return static_cast<int>(copied);
}

HWND GuestWindowManager::FindGuestWindowEx(HWND parent, HWND after, LPCWSTR className,
    LPCWSTR title, DWORD* win32Error) const
{
    const auto candidates = SnapshotGuestWindows(parent, false);
    bool eligible = after == nullptr;
    for (const HWND candidate : candidates)
    {
        if (!eligible)
        {
            eligible = candidate == after;
            continue;
        }
        const auto record = FindWindow(candidate);
        if (!record) continue;
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed) continue;
        const bool classMatches = !className ||
            (record->windowClass && (reinterpret_cast<ULONG_PTR>(className) <= 0xffff
                ? record->windowClass->atom == LOWORD(reinterpret_cast<ULONG_PTR>(className))
                : _wcsicmp(record->windowClass->name.c_str(), className) == 0));
        if (classMatches && (!title || _wcsicmp(record->title.c_str(), title) == 0))
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return candidate;
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return nullptr;
}

HWND GuestWindowManager::GetGuestWindowRelationship(HWND window, UINT command, DWORD* win32Error) const
{
    constexpr UINT GuestGwHwndFirst = 0;
    constexpr UINT GuestGwHwndLast = 1;
    constexpr UINT GuestGwHwndNext = 2;
    constexpr UINT GuestGwHwndPrev = 3;
    constexpr UINT GuestGwOwner = 4;
    constexpr UINT GuestGwChild = 5;
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    HWND parent = nullptr;
    HWND owner = nullptr;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        parent = record->parent;
        owner = record->owner;
    }
    if (command == GuestGwOwner)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return owner;
    }
    if (command == GuestGwChild)
    {
        const auto children = SnapshotGuestWindows(window, false);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return children.empty() ? nullptr : children.front();
    }
    if (command == GuestGwHwndFirst || command == GuestGwHwndLast || command == GuestGwHwndNext || command == GuestGwHwndPrev)
    {
        const auto siblings = SnapshotGuestWindows(parent, false);
        const auto found = std::find(siblings.begin(), siblings.end(), window);
        if (found == siblings.end()) return nullptr;
        HWND result = nullptr;
        if (command == GuestGwHwndFirst && !siblings.empty()) result = siblings.front();
        else if (command == GuestGwHwndLast && !siblings.empty()) result = siblings.back();
        else if (command == GuestGwHwndNext && std::next(found) != siblings.end()) result = *std::next(found);
        else if (command == GuestGwHwndPrev && found != siblings.begin()) result = *std::prev(found);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return result;
    }
    SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
    return nullptr;
}

HWND GuestWindowManager::SetGuestParent(HWND window, HWND parent, DWORD* win32Error)
{
    HWND previous = nullptr;
    {
        std::lock_guard<std::mutex> windowsGuard(m_windowsLock);
        const auto found = m_windows.find(reinterpret_cast<ULONG_PTR>(window));
        if (found == m_windows.end() || InvalidGuestRelationshipLocked(window, parent))
        {
            SetWin32Error(win32Error, found == m_windows.end() ? ERROR_INVALID_WINDOW_HANDLE : ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        const auto& record = found->second;
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || record->destroying)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        previous = record->parent;
        record->parent = parent;
        if (parent)
        {
            record->style |= WS_CHILD;
            record->owner = nullptr;
            record->hiddenByOwner = false;
        }
        else record->style &= ~WS_CHILD;
    }
    if (previous != parent) InvalidateGuestMessageWindowFilters();
    RECT bounds{};
    GetGuestWindowRect(window, &bounds, nullptr);
    InvalidateGuestRect(window, nullptr, TRUE, nullptr);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

HWND GuestWindowManager::SetGuestOwner(HWND window, HWND owner, DWORD* win32Error)
{
    std::shared_ptr<WindowRecord> record;
    HWND previous;
    {
        std::lock_guard<std::mutex> windowsGuard(m_windowsLock);
        const auto found = m_windows.find(reinterpret_cast<ULONG_PTR>(window));
        if (found == m_windows.end())
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        record = found->second;
        if (InvalidGuestRelationshipLocked(window, owner))
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroying || record->destroyed || record->parent)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        previous = record->owner;
        record->owner = owner;
        if (previous != owner) record->hiddenByOwner = false;
    }
    if (previous != owner)
    {
        InvalidateGuestRect(window, nullptr, TRUE, nullptr);
        if (IsGuestWindowVisibleInternal(window)) Present(record);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

BOOL GuestWindowManager::IsGuestWindowVisible(HWND window, DWORD* win32Error) const
{
    if (window == DesktopHandle()) { SetWin32Error(win32Error, ERROR_SUCCESS); return TRUE; }
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return IsGuestWindowVisibleInternal(window, true) ? TRUE : FALSE;
}

BOOL GuestWindowManager::IsGuestWindowEnabled(HWND window, DWORD* win32Error) const
{
    if (window == DesktopHandle()) { SetWin32Error(win32Error, ERROR_SUCCESS); return TRUE; }
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return IsGuestWindowEnabledInternal(window) ? TRUE : FALSE;
}

BOOL GuestWindowManager::EnableGuestScrollBar(HWND window, int bar, UINT flags, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
    if (!record) return FALSE;
    if (bar < 0 || bar > 3 || flags > 3)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed) return FALSE;
        for (int i = 0; i < 3; ++i)
        {
            if (bar != i && !(bar == 3 && i < 2)) continue;
            if (record->disabledScrollArrows[i] == flags) continue;
            record->disabledScrollArrows[i] = flags;
            changed = true;
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    if (!changed) return FALSE;
    if (bar == 2 && (flags == 0 || flags == 3))
        EnableGuestWindow(window, flags == 0, nullptr);
    PostPaint(record, nullptr, FALSE);
    return TRUE;
}

BOOL GuestWindowManager::EnableGuestWindow(HWND window, BOOL enable, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    const bool requested = enable != FALSE;
    bool previouslyEnabled = false;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        previouslyEnabled = record->enabled;
        record->enabled = requested;
        if (requested)
        {
            record->style &= ~GuestWsDisabled;
        }
        else
        {
            record->style |= GuestWsDisabled;
        }
    }

    if (previouslyEnabled != requested)
    {
        CallWindowProcedure(record, GuestAbi::WmEnable, requested ? TRUE : FALSE, 0);
        if (!requested)
        {
            ClearGuestCaptureForSubtree(window);
            ClearGuestFocusForSubtree(window);
        }
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    // EnableWindow reports whether the target was previously disabled, which
    // lets a guest distinguish a state change from a no-op without exposing
    // host state.
    return previouslyEnabled ? FALSE : TRUE;
}

HWND GuestWindowManager::SetGuestFocus(HWND window, DWORD* win32Error)
{
    if (window)
    {
        const auto requested = FindWindow(window);
        if (!requested)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        {
            std::lock_guard<std::mutex> guard(requested->lock);
            if (requested->destroyed)
            {
                SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
                return nullptr;
            }
        }
        if (!IsGuestWindowEnabledInternal(window))
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return nullptr;
        }
    }

    const ULONG_PTR requestedValue = reinterpret_cast<ULONG_PTR>(window);
    const HWND previous = reinterpret_cast<HWND>(m_focusWindow.exchange(requestedValue));
    if (previous != window)
    {
        const auto previousRecord = FindWindow(previous);
        if (previousRecord)
        {
            CallWindowProcedure(previousRecord, GuestAbi::WmKillFocus, reinterpret_cast<WPARAM>(window), 0);
        }

        const auto requestedRecord = FindWindow(window);
        if (requestedRecord)
        {
            CallWindowProcedure(requestedRecord, GuestAbi::WmSetFocus, reinterpret_cast<WPARAM>(previous), 0);
        }
        bool redrawCaret = false;
        {
            std::lock_guard<std::mutex> guard(m_caretLock);
            redrawCaret = std::any_of(m_carets.begin(), m_carets.end(), [&](const auto& entry)
            {
                const auto& caret = entry.second;
                return caret.visibility >= 0 && (caret.window == previous || caret.window == window);
            });
        }
        if (redrawCaret) Present(requestedRecord ? requestedRecord : previousRecord);
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

HWND GuestWindowManager::GetGuestFocus(DWORD* win32Error)
{
    const HWND focus = reinterpret_cast<HWND>(m_focusWindow.load());
    if (!focus)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return nullptr;
    }

    const auto record = FindWindow(focus);
    bool usable = false;
    if (record)
    {
        std::lock_guard<std::mutex> guard(record->lock);
        usable = !record->destroyed;
    }
    if (!usable || !IsGuestWindowEnabledInternal(focus))
    {
        ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(focus);
        m_focusWindow.compare_exchange_strong(expected, 0);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return nullptr;
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return focus;
}

HWND GuestWindowManager::SetGuestCapture(HWND window, DWORD* win32Error)
{
    if (!m_active.load())
    {
        SetWin32Error(win32Error, ERROR_INVALID_FUNCTION);
        return nullptr;
    }
    if (!window)
    {
        const HWND previous = reinterpret_cast<HWND>(m_captureWindow.exchange(0));
        if (previous)
        {
            const auto previousRecord = FindWindow(previous);
            if (previousRecord)
            {
                CallWindowProcedure(previousRecord, GuestAbi::WmCaptureChanged, 0, 0);
            }
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return previous;
    }

    const auto requested = FindWindow(window);
    if (!requested)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> guard(requested->lock);
        if (requested->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
    }
    if (!IsGuestWindowVisibleInternal(window) || !IsGuestWindowEnabledInternal(window))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const HWND previous = reinterpret_cast<HWND>(
        m_captureWindow.exchange(reinterpret_cast<ULONG_PTR>(window)));
    if (previous && previous != window)
    {
        const auto previousRecord = FindWindow(previous);
        if (previousRecord)
        {
            CallWindowProcedure(
                previousRecord,
                GuestAbi::WmCaptureChanged,
                0,
                reinterpret_cast<LPARAM>(window));
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

BOOL GuestWindowManager::ReleaseGuestCapture(DWORD* win32Error)
{
    const HWND previous = reinterpret_cast<HWND>(m_captureWindow.exchange(0));
    if (previous)
    {
        const auto previousRecord = FindWindow(previous);
        if (previousRecord)
        {
            CallWindowProcedure(previousRecord, GuestAbi::WmCaptureChanged, 0, 0);
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

HWND GuestWindowManager::GetGuestCapture(DWORD* win32Error)
{
    const HWND capture = reinterpret_cast<HWND>(m_captureWindow.load());
    if (!capture)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return nullptr;
    }

    const auto record = FindWindow(capture);
    bool valid = false;
    if (record)
    {
        std::lock_guard<std::mutex> guard(record->lock);
        valid = !record->destroyed;
    }
    if (!valid || !IsGuestWindowVisibleInternal(capture) || !IsGuestWindowEnabledInternal(capture))
    {
        ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(capture);
        m_captureWindow.compare_exchange_strong(expected, 0);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return nullptr;
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return capture;
}

void GuestWindowManager::ClearGuestCapture(HWND window, HWND replacement)
{
    if (!window)
    {
        return;
    }

    ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(window);
    if (!m_captureWindow.compare_exchange_strong(expected, reinterpret_cast<ULONG_PTR>(replacement)))
    {
        return;
    }

    const auto record = FindWindow(window);
    if (record)
    {
        bool notify = false;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            // DestroyGuestWindow intentionally marks a record before tearing
            // down children and queues. Suppress a re-entrant WNDPROC only in
            // that committed teardown state; ordinary hide/disable/replacement
            // paths still observe the normal synchronous notification.
            notify = !record->destroyed;
        }
        if (notify)
        {
            CallWindowProcedure(
                record,
                GuestAbi::WmCaptureChanged,
                0,
                reinterpret_cast<LPARAM>(replacement));
        }
    }
}

void GuestWindowManager::ClearGuestCaptureForSubtree(HWND window, HWND replacement)
{
    if (!window)
    {
        return;
    }

    const HWND capture = reinterpret_cast<HWND>(m_captureWindow.load());
    if (capture && IsGuestWindowDescendantOrSelf(capture, window))
    {
        ClearGuestCapture(capture, replacement);
    }
}

bool GuestWindowManager::GetGuestSurfaceGeometry(
    HWND window,
    HWND* rootWindow,
    int* rootWidth,
    int* rootHeight,
    int* targetWidth,
    int* targetHeight,
    int* targetLeft,
    int* targetTop) const
{
    if (!window || !rootWindow || !rootWidth || !rootHeight || !targetWidth || !targetHeight ||
        !targetLeft || !targetTop)
    {
        return false;
    }

    std::unordered_set<ULONG_PTR> visited;
    HWND current = window;
    bool first = true;
    int accumulatedLeft = 0;
    int accumulatedTop = 0;
    while (current)
    {
        const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(current);
        if (token == 0 || !visited.emplace(token).second)
        {
            return false;
        }

        const auto record = FindWindow(current);
        if (!record)
        {
            return false;
        }

        HWND parent = nullptr;
        int width = 0;
        int height = 0;
        RECT bounds = {};
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->destroyed)
            {
                return false;
            }
            parent = record->parent;
            width = record->surface.Width();
            height = record->surface.Height();
            bounds = record->bounds;
        }

        if (first)
        {
            *targetWidth = width;
            *targetHeight = height;
            first = false;
        }
        if (!parent)
        {
            *rootWindow = current;
            *rootWidth = width;
            *rootHeight = height;
            *targetLeft = SaturatingAdd(bounds.left, accumulatedLeft);
            *targetTop = SaturatingAdd(bounds.top, accumulatedTop);
            return width > 0 && height > 0 && *targetWidth > 0 && *targetHeight > 0;
        }

        accumulatedLeft = SaturatingAdd(accumulatedLeft, bounds.left);
        accumulatedTop = SaturatingAdd(accumulatedTop, bounds.top);
        const auto parentRecord = FindWindow(parent);
        if (!parentRecord) return false;
        {
            std::lock_guard<std::mutex> guard(parentRecord->lock);
            if (parentRecord->destroyed) return false;
            accumulatedLeft = SaturatingAdd(accumulatedLeft,
                parentRecord->clientArea.left);
            accumulatedTop = SaturatingAdd(accumulatedTop,
                parentRecord->clientArea.top);
        }
        current = parent;
    }
    return false;
}

BOOL GuestWindowManager::GetGuestWindowRegion(HWND window, MiniGdi::Region& region, DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
    if (!record) return FALSE;
    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed) return FALSE;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    if (!record->windowRegion) return FALSE;
    region = *record->windowRegion;
    return TRUE;
}

BOOL GuestWindowManager::SetGuestWindowRegion(HWND window, const MiniGdi::Region* region, BOOL redraw, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
    if (!record) return FALSE;
    const auto shape = region ? std::make_shared<const MiniGdi::Region>(*region) : nullptr;
    HWND parent = nullptr;
    RECT bounds{};
    bool visible = false;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed) return FALSE;
        record->windowRegion = shape;
        record->RefreshWindowClip(m_gdi);
        parent = record->parent;
        bounds = record->bounds;
        visible = record->visible;
    }
    if (redraw && visible)
    {
        // The parent may now be visible through holes in the new shape.
        if (parent) InvalidateGuestRect(parent, &bounds, TRUE, nullptr);
        PostPaint(record, nullptr, TRUE);
        Present(record);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

namespace
{
    // Translate a window shape into a different surface's coordinates. Never
    // alter the caller's HRGN or the immutable copy shared with hit testing.
    MiniGdi::Region OffsetWindowShape(MiniGdi::Region shape, int dx, int dy)
    {
        for (auto& rect : shape.rectangles)
        {
            rect.left = SaturatingAdd(rect.left, dx);
            rect.right = SaturatingAdd(rect.right, dx);
            rect.top = SaturatingAdd(rect.top, dy);
            rect.bottom = SaturatingAdd(rect.bottom, dy);
        }
        return shape;
    }
}

void GuestWindowManager::WindowRecord::RefreshWindowClip(MiniGdi::GdiContext& gdi) const
{
    MiniGdi::GdiContext::ClipSelection clip;
    if (windowRegion)
    {
        clip.selected = true;
        clip.region = OffsetWindowShape(*windowRegion, -clientArea.left, -clientArea.top);
    }
    gdi.SetWindowClip(dc, std::move(clip));
}

MiniGdi::Region GuestWindowManager::VisibleRegionForWindow(HWND window, bool clipChildren) const
{
    HWND root = nullptr;
    int rootWidth = 0, rootHeight = 0, width = 0, height = 0, left = 0, top = 0;
    if (!GetGuestSurfaceGeometry(window, &root, &rootWidth, &rootHeight,
        &width, &height, &left, &top))
        return MiniGdi::Region{};

    MiniGdi::Region visible = MiniGdi::RectRegion(MiniGdi::Rect{ 0, 0, width, height });
    const auto target = FindWindow(window);
    if (!target) return MiniGdi::Region{};

    HWND parent = nullptr;
    DWORD style = 0;
    std::int64_t zOrder = 0;
    bool targetTopMost = false;
    {
        std::lock_guard<std::mutex> guard(target->lock);
        if (target->destroyed || !target->visible) return MiniGdi::Region{};
        parent = target->parent;
        style = target->style;
        zOrder = target->zOrder;
        targetTopMost = target->zTopMost;
        if (target->windowRegion) visible = MiniGdi::IntersectRegion(visible, *target->windowRegion);
    }

    // Every ancestor client clips descendants. Coordinates are converted from
    // the common virtual-screen space back into this window's surface space.
    for (HWND ancestor = parent; ancestor;)
    {
        HWND ancestorRoot = nullptr;
        int arw = 0, arh = 0, aw = 0, ah = 0, al = 0, at = 0;
        if (!GetGuestSurfaceGeometry(ancestor, &ancestorRoot, &arw, &arh, &aw, &ah, &al, &at))
            return MiniGdi::Region{};
        RECT client{};
        if (!GetGuestClientRect(ancestor, &client, nullptr)) return MiniGdi::Region{};
        const auto record = FindWindow(ancestor);
        if (!record) return MiniGdi::Region{};
        HWND nextAncestor = nullptr;
        int clientOffsetX = 0;
        int clientOffsetY = 0;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            clientOffsetX = record->clientArea.left;
            clientOffsetY = record->clientArea.top;
            nextAncestor = record->parent;
            if (record->windowRegion)
                visible = MiniGdi::IntersectRegion(visible,
                    OffsetWindowShape(*record->windowRegion, al - left, at - top));
        }
        visible = MiniGdi::IntersectRegion(visible, MiniGdi::RectRegion(MiniGdi::Rect{
            SaturatingAdd(al - left, clientOffsetX + client.left),
            SaturatingAdd(at - top, clientOffsetY + client.top),
            SaturatingAdd(al - left, clientOffsetX + client.right),
            SaturatingAdd(at - top, clientOffsetY + client.bottom) }));
        ancestor = nextAncestor;
    }

    std::vector<std::shared_ptr<WindowRecord>> records;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows) records.push_back(item.second);
    }
    for (const auto& candidate : records)
    {
        HWND candidateParent = nullptr;
        HWND candidateHandle = nullptr;
        bool candidateVisible = false;
        std::int64_t candidateZ = 0;
        bool candidateTopMost = false;
        bool candidateDecorative = false;
        std::shared_ptr<const MiniGdi::Region> shape;
        {
            std::lock_guard<std::mutex> guard(candidate->lock);
            candidateHandle = candidate->handle;
            candidateParent = candidate->parent;
            candidateVisible = candidate->visible && !candidate->destroyed;
            candidateZ = candidate->zOrder;
            candidateTopMost = candidate->zTopMost;
            shape = candidate->windowRegion;
            if (candidate->windowClass)
            {
                const auto kind = candidate->windowClass->builtinKind;
                candidateDecorative = (kind == BuiltinControlKind::Button &&
                    (candidate->style & GuestAbi::BsTypeMask) == GroupBoxButtonStyle) ||
                    (kind == BuiltinControlKind::Static &&
                        (candidate->style & StaticTypeMask) == OwnerDrawStaticStyle);
            }
        }
        const bool aboveTarget = candidateTopMost != targetTopMost
            ? candidateTopMost : candidateZ > zOrder;
        const bool obscuringSibling = (style & GuestWsClipSiblings) != 0 &&
            candidateParent == parent && candidateHandle != window && aboveTarget;
        const bool obscuringChild = clipChildren && (style & GuestWsClipChildren) != 0 &&
            candidateParent == window;
        if (!candidateVisible || candidateDecorative ||
            (!obscuringSibling && !obscuringChild)) continue;

        HWND candidateRoot = nullptr;
        int crw = 0, crh = 0, cw = 0, ch = 0, cl = 0, ct = 0;
        if (GetGuestSurfaceGeometry(candidateHandle, &candidateRoot, &crw, &crh,
            &cw, &ch, &cl, &ct))
        {
            auto area = MiniGdi::RectRegion(MiniGdi::Rect{0, 0, cw, ch});
            if (shape) area = MiniGdi::IntersectRegion(area, *shape);
            visible = MiniGdi::SubtractRegion(visible, OffsetWindowShape(std::move(area), cl - left, ct - top));
        }
    }
    return visible;
}

HWND GuestWindowManager::HitTestGuestWindow(HWND rootWindow, int rootX, int rootY) const
{
    if (!rootWindow)
    {
        return nullptr;
    }

    struct HitTestSnapshot final
    {
        std::shared_ptr<const MiniGdi::Region> shape;
        HWND handle = nullptr;
        HWND parent = nullptr;
        RECT bounds = {};
        bool visible = false;
        bool menuBar = false;
        bool topMost = false;
        std::int64_t zOrder = 0;
        bool zTopMost = false;
        int clientLeft = 0;
        int clientTop = 0;
    };

    std::vector<std::shared_ptr<WindowRecord>> records;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        records.reserve(m_windows.size());
        for (const auto& item : m_windows)
        {
            records.push_back(item.second);
        }
    }

    std::vector<HitTestSnapshot> windows;
    windows.reserve(records.size());
    for (const auto& record : records)
    {
        HitTestSnapshot snapshot = {};
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->destroyed)
            {
                continue;
            }
            snapshot.handle = record->handle;
            snapshot.parent = record->parent;
            snapshot.bounds = record->bounds;
            snapshot.shape = record->windowRegion;
            if (record->windowClass &&
                record->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                !record->comboDropped &&
                (record->style & 0x0003u) != ComboBoxStyleSimple)
            {
                snapshot.bounds.bottom = (std::min<LONG>)(snapshot.bounds.bottom,
                    static_cast<LONG>(SaturatingAdd(snapshot.bounds.top,
                        GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight))));
            }
            snapshot.visible = record->visible && !(record->style & GuestAbi::WindowStyleMinimized);
            if (record->windowClass &&
                record->windowClass->builtinKind == BuiltinControlKind::Button &&
                (record->style & GuestAbi::BsTypeMask) == GroupBoxButtonStyle)
            {
                snapshot.visible = false;
            }
            snapshot.menuBar = record->menuBar;
            snapshot.clientLeft = record->clientArea.left;
            snapshot.clientTop = record->clientArea.top;
            snapshot.topMost = record->windowClass &&
                record->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                record->comboDropped;
            snapshot.zOrder = record->zOrder;
            snapshot.zTopMost = record->zTopMost;
        }
        windows.push_back(snapshot);
    }

    std::sort(
        windows.begin(),
        windows.end(),
        [](const HitTestSnapshot& left, const HitTestSnapshot& right)
        {
            if (left.topMost != right.topMost) return !left.topMost;
            if (left.zTopMost != right.zTopMost) return !left.zTopMost;
            return left.zOrder < right.zOrder;
        });

    std::unordered_set<ULONG_PTR> path;
    std::function<HWND(HWND, int, int)> hitTestChildren;
    hitTestChildren = [&windows, &path, &hitTestChildren](HWND parent, int parentX, int parentY) -> HWND
    {
        const ULONG_PTR parentToken = reinterpret_cast<ULONG_PTR>(parent);
        if (!path.emplace(parentToken).second)
        {
            return nullptr;
        }

        int clientX = parentX;
        int clientY = parentY;
        const auto parentWindow = std::find_if(windows.begin(), windows.end(),
            [parent](const HitTestSnapshot& candidate)
            {
                return candidate.handle == parent;
            });
        if (parentWindow != windows.end())
        {
            clientX -= parentWindow->clientLeft;
            clientY -= parentWindow->clientTop;
        }

        HWND hit = nullptr;
        for (auto current = windows.rbegin(); current != windows.rend(); ++current)
        {
            if (!current->visible || current->parent != parent ||
                clientX < current->bounds.left || clientY < current->bounds.top ||
                clientX >= current->bounds.right || clientY >= current->bounds.bottom)
            {
                continue;
            }

            const int childX = clientX - current->bounds.left;
            const int childY = clientY - current->bounds.top;
            if (current->shape && !current->shape->Contains({childX, childY})) continue;
            hit = hitTestChildren(current->handle, childX, childY);
            if (!hit)
            {
                hit = current->handle;
            }
            break;
        }

        path.erase(parentToken);
        return hit;
    };

    const auto root = std::find_if(
        windows.begin(),
        windows.end(),
        [rootWindow](const HitTestSnapshot& window)
        {
            return window.handle == rootWindow && window.parent == nullptr && window.visible;
        });
    if (root == windows.end() || rootX < 0 || rootY < 0 ||
        (root->shape && !root->shape->Contains({rootX, rootY})) ||
        rootX >= root->bounds.right - root->bounds.left ||
        rootY >= root->bounds.bottom - root->bounds.top)
    {
        return nullptr;
    }

    if (root->menuBar)
    {
        if (rootY < root->clientTop)
        {
            // Menu handling owns this non-client strip. Returning the root
            // prevents its toolbar from receiving clicks shifted by the menu.
            return rootWindow;
        }
    }

    const HWND child = hitTestChildren(rootWindow, rootX, rootY);
    return child ? child : rootWindow;
}

bool GuestWindowManager::HandleGuestMenuPointer(HWND rootWindow, int rootX, int rootY, UINT message)
{
    if (message != GuestAbi::WmMouseMove &&
        message != GuestAbi::WmLButtonDown && message != GuestAbi::WmLButtonUp &&
        message != GuestAbi::WmRButtonDown && message != GuestAbi::WmRButtonUp &&
        message != GuestAbi::WmMButtonDown && message != GuestAbi::WmMButtonUp)
    {
        return false;
    }
    const auto root = FindWindow(rootWindow);
    if (!root)
    {
        return false;
    }

    const auto notifyMenuClosed = [this](HWND owner)
    {
        if (owner)
            PostGuestMessage(owner, GuestAbi::WmMenuSelect,
                GuestAbi::MakeCommandWParam(0, 0xffff), 0, nullptr);
    };
    const auto notifyMenuSelection = [this](HWND owner, HMENU containingMenu,
        const GuestMenuVisualItem& item, size_t index)
    {
        if (!owner) return;
        const UINT selected = item.subMenu ? static_cast<UINT>(index) : item.identifier;
        PostGuestMessage(owner, GuestAbi::WmMenuSelect,
            GuestAbi::MakeCommandWParam(static_cast<WORD>(selected),
                static_cast<WORD>(MenuSelectFlags(item, true))),
            reinterpret_cast<LPARAM>(containingMenu), nullptr);
    };
    const auto dismissPopup = [this, root, rootWindow, &notifyMenuClosed](UINT command)
    {
        PopupMenuSession closing;
        {
            std::lock_guard<std::mutex> guard(m_popupMenuLock);
            if (!m_popupMenu.open || m_popupMenu.root != rootWindow) return;
            m_popupMenu.selectedCommand = command;
            m_popupMenu.open = false;
            closing = m_popupMenu;
        }
        {
            std::lock_guard<std::mutex> guard(root->lock);
            if (!root->destroyed) root->openMenuIndex = -1;
        }
        notifyMenuClosed(closing.owner);
        if (closing.menuBar && closing.owner)
        {
            for (auto iterator = closing.levels.rbegin(); iterator != closing.levels.rend(); ++iterator)
                PostGuestMessage(closing.owner, GuestAbi::WmUninitMenuPopup,
                    reinterpret_cast<WPARAM>(iterator->menu), 0, nullptr);
            PostGuestMessage(closing.owner, GuestAbi::WmExitMenuLoop, FALSE, 0, nullptr);
        }
        RuntimeDiagnostics::Record(command
            ? L"MENU: selected command " + std::to_wstring(command) + L"."
            : L"MENU: dismissed without a command.");
        m_popupMenuChanged.notify_all();
        InvalidateGuestRect(rootWindow, nullptr, FALSE, nullptr);
        Present(root);
        if (command && closing.menuBar && closing.notifyOwner)
        {
            PostGuestMessage(closing.owner, GuestAbi::WmCommand,
                GuestAbi::MakeCommandWParam(static_cast<WORD>(command), 0), 0, nullptr);
        }
    };

    PopupMenuSession popup;
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        popup = m_popupMenu;
    }
    if (popup.open && popup.root == rootWindow)
    {
        // While a menu-bar popup is active, clicking another top-level caption
        // switches menus without first delivering the click to the guest
        // client area.
        if (popup.menuBar && rootY >= 0 && rootY < GuestMetrics::MenuHeight &&
            (message == GuestAbi::WmLButtonDown || message == GuestAbi::WmMouseMove))
        {
            std::vector<GuestMenuVisualItem> barItems = GetGuestMenuBarItems(rootWindow);
            int selected = -1;
            int left = 8;
            for (size_t index = 0; index < barItems.size(); ++index)
            {
                const int width = MenuBarItemWidth(barItems[index]);
                if (rootX >= left && rootX < SaturatingAdd(left, width))
                {
                    selected = static_cast<int>(index);
                    break;
                }
                left = SaturatingAdd(left, width);
            }
            if (selected == popup.topMenuIndex) return true;
            if (selected < 0 || !barItems[static_cast<size_t>(selected)].subMenu ||
                IsMenuItemDisabled(barItems[static_cast<size_t>(selected)]))
            {
                if (message == GuestAbi::WmLButtonDown) dismissPopup(0);
                return true;
            }
            const HMENU child = barItems[static_cast<size_t>(selected)].subMenu;
            SendGuestMessage(rootWindow, GuestAbi::WmInitMenuPopup,
                reinterpret_cast<WPARAM>(child),
                GuestAbi::MakeCommandWParam(static_cast<WORD>(selected), 0), nullptr);
            barItems = GetGuestMenuBarItems(rootWindow);
            if (static_cast<size_t>(selected) >= barItems.size() ||
                !barItems[static_cast<size_t>(selected)].subMenu)
            {
                dismissPopup(0);
                return true;
            }
            left = 8;
            for (int index = 0; index < selected; ++index)
                left = SaturatingAdd(left, MenuBarItemWidth(barItems[static_cast<size_t>(index)]));
            const int switchedWidth = PopupMenuWidth(GetGuestMenuItems(
                barItems[static_cast<size_t>(selected)].subMenu));
            {
                std::lock_guard<std::mutex> guard(root->lock);
                left = (std::max)(0, (std::min)(left,
                    (std::max)(0, root->surface.Width() - switchedWidth)));
            }
            {
                std::lock_guard<std::mutex> guard(m_popupMenuLock);
                if (m_popupMenu.open && m_popupMenu.root == rootWindow)
                {
                    m_popupMenu.menu = barItems[static_cast<size_t>(selected)].subMenu;
                    m_popupMenu.left = left;
                    m_popupMenu.top = GuestMetrics::MenuHeight;
                    m_popupMenu.topMenuIndex = selected;
                    m_popupMenu.levels.clear();
                    m_popupMenu.levels.push_back(PopupMenuLevel{
                        m_popupMenu.menu, left, GuestMetrics::MenuHeight, selected, -1 });
                }
            }
            {
                std::lock_guard<std::mutex> guard(root->lock);
                if (!root->destroyed) root->openMenuIndex = selected;
            }
            notifyMenuSelection(rootWindow, BridgeGetMenu(rootWindow),
                barItems[static_cast<size_t>(selected)], static_cast<size_t>(selected));
            InvalidateGuestRect(rootWindow, nullptr, FALSE, nullptr);
            Present(root);
            return true;
        }
        if (popup.menuBar && rootY >= 0 && rootY < GuestMetrics::MenuHeight)
        {
            // Releasing the click that opened the menu must not immediately
            // close it merely because the pointer is still over its caption.
            return true;
        }

        int hitLevel = -1;
        int hitItem = -1;
        std::vector<GuestMenuVisualItem> hitItems;
        for (size_t reverse = popup.levels.size(); reverse > 0; --reverse)
        {
            const size_t levelIndex = reverse - 1;
            const PopupMenuLevel& level = popup.levels[levelIndex];
            std::vector<GuestMenuVisualItem> items = GetGuestMenuItems(level.menu);
            const int width = PopupMenuWidth(items);
            const int height = PopupMenuHeight(items);
            if (rootX >= level.left && rootX < SaturatingAdd(level.left, width) &&
                rootY >= level.top && rootY < SaturatingAdd(level.top, height))
            {
                hitLevel = static_cast<int>(levelIndex);
                hitItem = PopupMenuItemAt(items, rootY - level.top);
                hitItems = std::move(items);
                break;
            }
        }

        if (hitLevel < 0)
        {
            if (message != GuestAbi::WmMouseMove)
                dismissPopup(0);
            return true;
        }
        if (hitItem < 0 || static_cast<size_t>(hitItem) >= hitItems.size()) return true;
        const GuestMenuVisualItem hit = hitItems[static_cast<size_t>(hitItem)];
        const PopupMenuLevel hitGeometry = popup.levels[static_cast<size_t>(hitLevel)];

        bool hotChanged = false;
        {
            std::lock_guard<std::mutex> guard(m_popupMenuLock);
            if (m_popupMenu.open && m_popupMenu.root == rootWindow &&
                static_cast<size_t>(hitLevel) < m_popupMenu.levels.size())
            {
                PopupMenuLevel& level = m_popupMenu.levels[static_cast<size_t>(hitLevel)];
                hotChanged = level.hotItem != hitItem;
                level.hotItem = hitItem;
                if ((!hit.subMenu || IsMenuItemDisabled(hit) || IsMenuItemSeparator(hit)) &&
                    m_popupMenu.levels.size() > static_cast<size_t>(hitLevel + 1))
                    m_popupMenu.levels.resize(static_cast<size_t>(hitLevel + 1));
            }
        }
        if (hotChanged)
        {
            notifyMenuSelection(popup.owner, hitGeometry.menu, hit,
                static_cast<size_t>(hitItem));
            InvalidateGuestRect(rootWindow, nullptr, FALSE, nullptr);
            Present(root);
        }

        if (IsMenuItemDisabled(hit) || IsMenuItemSeparator(hit)) return true;
        if (hit.subMenu && (message == GuestAbi::WmMouseMove || message == GuestAbi::WmLButtonUp))
        {
            bool alreadyOpen = false;
            {
                std::lock_guard<std::mutex> guard(m_popupMenuLock);
                alreadyOpen = m_popupMenu.open &&
                    m_popupMenu.levels.size() > static_cast<size_t>(hitLevel + 1) &&
                    m_popupMenu.levels[static_cast<size_t>(hitLevel + 1)].menu == hit.subMenu;
            }
            if (!alreadyOpen)
            {
                SendGuestMessage(popup.owner, GuestAbi::WmInitMenuPopup,
                    reinterpret_cast<WPARAM>(hit.subMenu),
                    GuestAbi::MakeCommandWParam(static_cast<WORD>(hitItem), 0), nullptr);
                const std::vector<GuestMenuVisualItem> refreshed = GetGuestMenuItems(hitGeometry.menu);
                if (static_cast<size_t>(hitItem) < refreshed.size() &&
                    refreshed[static_cast<size_t>(hitItem)].subMenu)
                {
                    const HMENU child = refreshed[static_cast<size_t>(hitItem)].subMenu;
                    const std::vector<GuestMenuVisualItem> childItems = GetGuestMenuItems(child);
                    if (childItems.empty()) return true;
                    int rootWidth = 0;
                    int rootHeight = 0;
                    {
                        std::lock_guard<std::mutex> rootGuard(root->lock);
                        rootWidth = root->surface.Width();
                        rootHeight = root->surface.Height();
                    }
                    const int childWidth = PopupMenuWidth(childItems);
                    int childLeft = SaturatingAdd(hitGeometry.left, PopupMenuWidth(refreshed) - 2);
                    if (childLeft + childWidth > rootWidth)
                        childLeft = (std::max)(0, hitGeometry.left - childWidth + 2);
                    const int childHeight = PopupMenuHeight(childItems);
                    const int childTop = (std::max)(0, (std::min)(
                        SaturatingAdd(hitGeometry.top, PopupMenuItemTop(
                            refreshed, static_cast<size_t>(hitItem))),
                        (std::max)(0, rootHeight - childHeight)));
                    {
                        std::lock_guard<std::mutex> guard(m_popupMenuLock);
                        if (!m_popupMenu.open || m_popupMenu.root != rootWindow ||
                            m_popupMenu.owner != popup.owner ||
                            static_cast<size_t>(hitLevel) >= m_popupMenu.levels.size() ||
                            m_popupMenu.levels[static_cast<size_t>(hitLevel)].menu != hitGeometry.menu)
                            return true;
                        m_popupMenu.levels.resize(static_cast<size_t>(hitLevel + 1));
                        m_popupMenu.levels.push_back(PopupMenuLevel{
                            child, childLeft, childTop, hitItem, -1 });
                    }
                    RuntimeDiagnostics::Record(L"MENU: opened nested submenu at level " +
                        std::to_wstring(hitLevel + 1) + L".");
                    InvalidateGuestRect(rootWindow, nullptr, FALSE, nullptr);
                    Present(root);
                }
            }
            return true;
        }
        const bool activate = message == GuestAbi::WmLButtonUp ||
            (message == GuestAbi::WmRButtonUp && popup.allowRightButton);
        if (activate && hit.identifier)
        {
            dismissPopup(hit.identifier);
        }
        return true;
    }
    const std::vector<GuestMenuVisualItem> menuItems = GetGuestMenuBarItems(rootWindow);
    if (menuItems.empty())
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> guard(root->lock);
        if (root->destroyed || !root->menuBar)
        {
            return false;
        }
    }

    int menuLeft = 8;
    if (rootY >= 0 && rootY < GuestMetrics::MenuHeight)
    {
        int selected = -1;
        for (size_t index = 0; index < menuItems.size(); ++index)
        {
            const int width = MenuBarItemWidth(menuItems[index]);
            if (rootX >= menuLeft && rootX < SaturatingAdd(menuLeft, width))
            {
                selected = static_cast<int>(index);
                break;
            }
            menuLeft = SaturatingAdd(menuLeft, width);
        }
        if (message == GuestAbi::WmLButtonUp && selected >= 0)
        {
            const GuestMenuVisualItem& item = menuItems[static_cast<size_t>(selected)];
            if (!item.subMenu && !IsMenuItemDisabled(item) && !IsMenuItemSeparator(item) &&
                item.identifier)
            {
                PostGuestMessage(rootWindow, GuestAbi::WmCommand,
                    GuestAbi::MakeCommandWParam(static_cast<WORD>(item.identifier), 0), 0, nullptr);
            }
            return true;
        }
        if (message == GuestAbi::WmLButtonDown)
        {
            if (selected < 0 || !menuItems[static_cast<size_t>(selected)].subMenu ||
                IsMenuItemDisabled(menuItems[static_cast<size_t>(selected)])) return true;
            HMENU openedSubMenu = menuItems[static_cast<size_t>(selected)].subMenu;
            if (openedSubMenu)
            {
                // Let the guest update enabled state and populate dynamic
                // items before the virtual popup is painted, just as USER32
                // does for every top-level menu.
                const HMENU rootMenu = BridgeGetMenu(rootWindow);
                if (rootMenu)
                {
                    SendGuestMessage(rootWindow, GuestAbi::WmEnterMenuLoop, FALSE, 0, nullptr);
                    SendGuestMessage(rootWindow, GuestAbi::WmInitMenu,
                        reinterpret_cast<WPARAM>(rootMenu), 0, nullptr);
                }
                SendGuestMessage(rootWindow, GuestAbi::WmInitMenuPopup,
                    reinterpret_cast<WPARAM>(openedSubMenu),
                    GuestAbi::MakeCommandWParam(static_cast<WORD>(selected), 0), nullptr);
                const std::vector<GuestMenuVisualItem> refreshed = GetGuestMenuBarItems(rootWindow);
                if (static_cast<size_t>(selected) >= refreshed.size() ||
                    !refreshed[static_cast<size_t>(selected)].subMenu)
                    return true;
                openedSubMenu = refreshed[static_cast<size_t>(selected)].subMenu;
                menuLeft = 8;
                for (int index = 0; index < selected; ++index)
                    menuLeft = SaturatingAdd(menuLeft,
                        MenuBarItemWidth(refreshed[static_cast<size_t>(index)]));
                const int openedWidth = PopupMenuWidth(GetGuestMenuItems(openedSubMenu));
                {
                    std::lock_guard<std::mutex> guard(root->lock);
                    menuLeft = (std::max)(0, (std::min)(menuLeft,
                        (std::max)(0, root->surface.Width() -
                            openedWidth)));
                }
                {
                    std::lock_guard<std::mutex> guard(m_popupMenuLock);
                    m_popupMenu = PopupMenuSession{};
                    m_popupMenu.menu = openedSubMenu;
                    m_popupMenu.owner = rootWindow;
                    m_popupMenu.root = rootWindow;
                    m_popupMenu.left = menuLeft;
                    m_popupMenu.top = GuestMetrics::MenuHeight;
                    m_popupMenu.open = true;
                    m_popupMenu.menuBar = true;
                    m_popupMenu.notifyOwner = true;
                    m_popupMenu.topMenuIndex = selected;
                    m_popupMenu.levels.push_back(PopupMenuLevel{
                        openedSubMenu, menuLeft, GuestMetrics::MenuHeight, selected, -1 });
                }
                {
                    std::lock_guard<std::mutex> guard(root->lock);
                    if (!root->destroyed) root->openMenuIndex = selected;
                }
                notifyMenuSelection(rootWindow, BridgeGetMenu(rootWindow),
                    refreshed[static_cast<size_t>(selected)], static_cast<size_t>(selected));
                RuntimeDiagnostics::Record(L"MENU: initialized top-level submenu " +
                    std::to_wstring(selected) + L".");
            }
            InvalidateGuestRect(rootWindow, nullptr, TRUE, nullptr);
            Present(root);
        }
        return true;
    }

    return false;
}

HWND GuestWindowManager::GetGuestParent(HWND window, DWORD* win32Error) const
{
    if (window == DesktopHandle()) { SetWin32Error(win32Error, ERROR_SUCCESS); return nullptr; }
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return record->parent ? record->parent : record->owner;
}

void GuestWindowManager::ReorderGuestWindow(HWND window, HWND insertAfter)
{
    const auto moving = FindWindow(window);
    if (!moving) return;

    HWND parent = nullptr;
    {
        std::lock_guard<std::mutex> guard(moving->lock);
        if (moving->destroyed) return;
        parent = moving->parent;
    }
    const ULONG_PTR requested = reinterpret_cast<ULONG_PTR>(insertAfter);
    {
        std::lock_guard<std::mutex> guard(moving->lock);
        if (requested == static_cast<ULONG_PTR>(-1)) moving->zTopMost = true;
        else if (requested == static_cast<ULONG_PTR>(-2) || requested == 1)
            moving->zTopMost = false;
    }

    std::vector<std::shared_ptr<WindowRecord>> siblings;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        siblings.reserve(m_windows.size());
        for (const auto& item : m_windows)
        {
            const auto& candidate = item.second;
            std::lock_guard<std::mutex> candidateGuard(candidate->lock);
            if (!candidate->destroyed && candidate->parent == parent)
                siblings.push_back(candidate);
        }
    }
    std::sort(siblings.begin(), siblings.end(), [](const auto& left, const auto& right)
    {
        if (left->zTopMost != right->zTopMost) return !left->zTopMost;
        return left->zOrder < right->zOrder;
    });
    siblings.erase(std::remove(siblings.begin(), siblings.end(), moving), siblings.end());

    bool movingTopMost = false;
    {
        std::lock_guard<std::mutex> guard(moving->lock);
        movingTopMost = moving->zTopMost;
    }
    const auto firstTopMost = std::find_if(siblings.begin(), siblings.end(), [](const auto& item)
    {
        return item->zTopMost;
    });
    auto position = movingTopMost ? siblings.end() : firstTopMost;
    if (requested == 1) // HWND_BOTTOM
        position = movingTopMost ? firstTopMost : siblings.begin();
    else if (requested > 1 && requested < static_cast<ULONG_PTR>(-2))
    {
        const auto after = std::find_if(siblings.begin(), siblings.end(), [insertAfter](const auto& item)
        {
            return item->handle == insertAfter;
        });
        // HWND insertAfter is immediately ABOVE the moved window in Win32.
        // Our vector runs bottom-to-top, so insertion belongs before it.
        if (after != siblings.end()) position = after;
    }
    siblings.insert(position, moving);
    for (const auto& sibling : siblings)
    {
        std::lock_guard<std::mutex> guard(sibling->lock);
        sibling->zOrder = m_nextZOrder++;
    }
}

HWND GuestWindowManager::ChildGuestWindowFromPoint(
    HWND parent,
    POINT point,
    UINT flags,
    DWORD* win32Error) const
{
    const bool desktop = parent == DesktopHandle();
    if (desktop)
    {
        const POINT origin = ViewportOrigin();
        point.x = SaturatingAdd(point.x, origin.x);
        point.y = SaturatingAdd(point.y, origin.y);
    }
    if (!desktop && !FindWindow(parent))
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }

    constexpr UINT SkipInvisible = 0x0001;
    constexpr UINT SkipDisabled = 0x0002;
    constexpr UINT SkipTransparent = 0x0004;
    constexpr DWORD ExTransparent = 0x00000020;

    struct Candidate final
    {
        HWND handle = nullptr;
        RECT bounds{};
        bool visible = false;
        bool enabled = false;
        bool transparent = false;
        std::int64_t zOrder = 0;
        bool zTopMost = false;
    };
    std::vector<Candidate> candidates;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        candidates.reserve(m_windows.size());
        for (const auto& item : m_windows)
        {
            const auto& record = item.second;
            std::lock_guard<std::mutex> recordGuard(record->lock);
            if (record->destroyed || record->parent != (desktop ? nullptr : parent)) continue;
            RECT bounds = record->bounds;
            if (record->windowRegion && !record->windowRegion->Contains(
                {static_cast<int>(point.x - bounds.left), static_cast<int>(point.y - bounds.top)})) continue;
            if (record->windowClass &&
                record->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                !record->comboDropped &&
                (record->style & 0x0003u) != ComboBoxStyleSimple)
            {
                bounds.bottom = (std::min<LONG>)(bounds.bottom,
                    static_cast<LONG>(SaturatingAdd(bounds.top,
                        GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight))));
            }
            candidates.push_back(Candidate{
                record->handle,
                bounds,
                record->visible,
                record->enabled,
                (record->extendedStyle & ExTransparent) != 0,
                record->zOrder,
                record->zTopMost });
        }
    }
    std::sort(candidates.begin(), candidates.end(),
        [](const Candidate& left, const Candidate& right)
        {
            if (left.zTopMost != right.zTopMost) return left.zTopMost;
            return left.zOrder > right.zOrder;
        });

    for (const auto& candidate : candidates)
    {
        if ((flags & SkipInvisible) != 0 && !candidate.visible) continue;
        if ((flags & SkipDisabled) != 0 && !candidate.enabled) continue;
        if ((flags & SkipTransparent) != 0 && candidate.transparent) continue;
        if (point.x >= candidate.bounds.left && point.y >= candidate.bounds.top &&
            point.x < candidate.bounds.right && point.y < candidate.bounds.bottom)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return candidate.handle;
        }
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return parent;
}

HWND GuestWindowManager::GuestWindowFromPoint(POINT point, DWORD* win32Error) const
{
    struct RootCandidate final
    {
        HWND handle = nullptr;
        RECT bounds{};
        bool visible = false;
        bool enabled = false;
        std::int64_t zOrder = 0;
        bool zTopMost = false;
    };
    std::vector<RootCandidate> roots;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        roots.reserve(m_windows.size());
        for (const auto& item : m_windows)
        {
            const auto& record = item.second;
            std::lock_guard<std::mutex> recordGuard(record->lock);
            if (record->destroyed || record->parent) continue;
            roots.push_back(RootCandidate{
                record->handle, record->bounds,
                record->visible && !(record->style & GuestAbi::WindowStyleMinimized), record->enabled,
                record->zOrder, record->zTopMost });
        }
    }
    std::sort(roots.begin(), roots.end(),
        [](const RootCandidate& left, const RootCandidate& right)
        {
            if (left.zTopMost != right.zTopMost) return left.zTopMost;
            return left.zOrder > right.zOrder;
        });

    for (const auto& root : roots)
    {
        if (!root.visible || !root.enabled ||
            point.x < root.bounds.left || point.y < root.bounds.top ||
            point.x >= root.bounds.right || point.y >= root.bounds.bottom)
        {
            continue;
        }
        const HWND hit = HitTestGuestWindow(
            root.handle, point.x - root.bounds.left, point.y - root.bounds.top);
        if (hit && IsGuestWindowVisibleInternal(hit) && IsGuestWindowEnabledInternal(hit))
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return hit;
        }
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return nullptr;
}

HWND GuestWindowManager::GetGuestDlgItem(HWND parent, int identifier, DWORD* win32Error) const try
{
    const auto parentRecord = FindWindow(parent);
    if (!parentRecord)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> guard(parentRecord->lock);
        if (parentRecord->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
    }

    const UINT_PTR requestedId = static_cast<UINT_PTR>(identifier);
    for (const HWND child : SnapshotGuestWindows(parent, false))
    {
        const auto record = FindWindow(child);
        if (!record) continue;
        std::lock_guard<std::mutex> guard(record->lock);
        if (!record->destroyed && record->parent == parent && record->controlId == requestedId)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return child;
        }
    }
    SetWin32Error(win32Error, ERROR_CONTROL_ID_NOT_FOUND);
    return nullptr;
}
catch (const std::bad_alloc&)
{
    SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
    return nullptr;
}

LONG GuestWindowManager::GetGuestWindowLong(HWND window, int index, DWORD* win32Error) const
{
    // The legacy *LongW APIs address four-byte entries in cbWndExtra. On
    // x64, forwarding them to the pointer-sized path would incorrectly reject
    // a perfectly valid four-byte class slot.
    if (index < 0)
    {
        return static_cast<LONG>(GetGuestWindowLongPtr(window, index, win32Error));
    }

    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (!IsValidWindowExtraOffset(index, record->extraBytes.size(), sizeof(LONG)))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }

    LONG value = 0;
    memcpy(&value, record->extraBytes.data() + index, sizeof(value));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return value;
}

ULONG_PTR GuestWindowManager::GetGuestClassLongPtr(
    HWND window, int index, DWORD* win32Error) const
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    std::shared_ptr<WindowClass> windowClass;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
        windowClass = record->windowClass;
    }
    if (!windowClass)
    {
        SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
        return 0;
    }
    std::lock_guard<std::mutex> guard(m_classesLock);
    if (index >= 0)
    {
        if (!IsValidWindowExtraOffset(index, windowClass->extraBytes.size(), sizeof(LONG_PTR)))
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return 0;
        }
        ULONG_PTR value = 0;
        memcpy(&value, windowClass->extraBytes.data() + index, sizeof(value));
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return value;
    }
    ULONG_PTR value = 0;
    switch (index)
    {
    case -8: value = windowClass->menuResourceAtom
        ? windowClass->menuResourceAtom
        : reinterpret_cast<ULONG_PTR>(windowClass->menuResourceName.empty()
            ? nullptr : windowClass->menuResourceName.c_str()); break;
    case -10: value = reinterpret_cast<ULONG_PTR>(windowClass->background); break;
    case -12: value = reinterpret_cast<ULONG_PTR>(windowClass->cursor); break;
    case -14: value = reinterpret_cast<ULONG_PTR>(windowClass->icon); break;
    case -16: value = reinterpret_cast<ULONG_PTR>(windowClass->instance); break;
    case -18: value = static_cast<ULONG_PTR>(windowClass->windowExtraBytes); break;
    case -20: value = windowClass->extraBytes.size(); break;
    case -24: value = reinterpret_cast<ULONG_PTR>(windowClass->procedure
        ? windowClass->procedure : (windowClass->builtinKind != BuiltinControlKind::None
            ? &BridgeBuiltinControlWindowProc : nullptr)); break;
    case -26: value = windowClass->style; break;
    case -32: value = windowClass->atom; break;
    case -34: value = reinterpret_cast<ULONG_PTR>(windowClass->smallIcon); break;
    default:
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return value;
}

ULONG_PTR GuestWindowManager::SetGuestClassLongPtr(
    HWND window, int index, LONG_PTR requested, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    std::shared_ptr<WindowClass> windowClass;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
        windowClass = record->windowClass;
    }
    if (!windowClass)
    {
        SetWin32Error(win32Error, ERROR_CLASS_DOES_NOT_EXIST);
        return 0;
    }
    std::unique_lock<std::mutex> guard(m_classesLock);
    GuestAbi::WndProc previousProcedure = nullptr;
    bool procedureChanged = false;
    if (index >= 0)
    {
        if (!IsValidWindowExtraOffset(index, windowClass->extraBytes.size(), sizeof(LONG_PTR)))
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return 0;
        }
        ULONG_PTR previous = 0;
        memcpy(&previous, windowClass->extraBytes.data() + index, sizeof(previous));
        memcpy(windowClass->extraBytes.data() + index, &requested, sizeof(requested));
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return previous;
    }
    ULONG_PTR previous = 0;
    switch (index)
    {
    case -10: previous = reinterpret_cast<ULONG_PTR>(windowClass->background);
        windowClass->background = reinterpret_cast<HBRUSH>(requested); break;
    case -12: previous = reinterpret_cast<ULONG_PTR>(windowClass->cursor);
        windowClass->cursor = reinterpret_cast<HCURSOR>(requested); break;
    case -14: previous = reinterpret_cast<ULONG_PTR>(windowClass->icon);
        windowClass->icon = reinterpret_cast<HICON>(requested); break;
    case -24:
        if (!requested) { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return 0; }
        previous = reinterpret_cast<ULONG_PTR>(windowClass->procedure
            ? windowClass->procedure : (windowClass->builtinKind != BuiltinControlKind::None
                ? &BridgeBuiltinControlWindowProc : nullptr));
        previousProcedure = windowClass->procedure;
        windowClass->procedure = reinterpret_cast<GuestAbi::WndProc>(requested); break;
    case -26: previous = windowClass->style;
        windowClass->style = static_cast<UINT>(requested); break;
    case -34: previous = reinterpret_cast<ULONG_PTR>(windowClass->smallIcon);
        windowClass->smallIcon = reinterpret_cast<HICON>(requested); break;
    default:
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }
    procedureChanged = index == -24;
    if (procedureChanged)
    {
        const GuestAbi::WndProc replacement = windowClass->procedure;
        guard.unlock();
        if (auto* loader = CurrentGuestModuleLoader())
            loader->RetainProcedureProvider(reinterpret_cast<ULONG_PTR>(replacement), L"SetClassLongPtr");
        std::vector<std::shared_ptr<WindowRecord>> windows;
        {
            std::lock_guard<std::mutex> windowsGuard(m_windowsLock);
            for (const auto& item : m_windows) windows.push_back(item.second);
        }
        for (const auto& candidate : windows)
        {
            std::lock_guard<std::mutex> candidateGuard(candidate->lock);
            if (!candidate->destroyed && candidate->windowClass == windowClass &&
                candidate->procedure == previousProcedure)
                candidate->procedure = replacement;
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

LONG GuestWindowManager::GetGuestClassLong(HWND window, int index, DWORD* win32Error) const
{
    if (index < 0)
        return static_cast<LONG>(GetGuestClassLongPtr(window, index, win32Error));
    const auto record = FindWindow(window);
    if (!record) { SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE); return 0; }
    std::shared_ptr<WindowClass> windowClass;
    { std::lock_guard<std::mutex> lock(record->lock); windowClass = record->windowClass; }
    std::lock_guard<std::mutex> guard(m_classesLock);
    if (!windowClass || !IsValidWindowExtraOffset(index, windowClass->extraBytes.size(), sizeof(LONG)))
    { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return 0; }
    LONG value = 0;
    memcpy(&value, windowClass->extraBytes.data() + index, sizeof(value));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return value;
}

LONG GuestWindowManager::SetGuestClassLong(
    HWND window, int index, LONG requested, DWORD* win32Error)
{
    if (index < 0)
        return static_cast<LONG>(SetGuestClassLongPtr(window, index, requested, win32Error));
    const auto record = FindWindow(window);
    if (!record) { SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE); return 0; }
    std::shared_ptr<WindowClass> windowClass;
    { std::lock_guard<std::mutex> lock(record->lock); windowClass = record->windowClass; }
    std::lock_guard<std::mutex> guard(m_classesLock);
    if (!windowClass || !IsValidWindowExtraOffset(index, windowClass->extraBytes.size(), sizeof(LONG)))
    { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return 0; }
    LONG previous = 0;
    memcpy(&previous, windowClass->extraBytes.data() + index, sizeof(previous));
    memcpy(windowClass->extraBytes.data() + index, &requested, sizeof(requested));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

LONG GuestWindowManager::SetGuestWindowLong(HWND window, int index, LONG value, DWORD* win32Error)
{
    if (index < 0)
    {
        return static_cast<LONG>(SetGuestWindowLongPtr(
            window,
            index,
            static_cast<LONG_PTR>(value),
            win32Error));
    }

    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (!IsValidWindowExtraOffset(index, record->extraBytes.size(), sizeof(LONG)))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }

    LONG previous = 0;
    memcpy(&previous, record->extraBytes.data() + index, sizeof(previous));
    memcpy(record->extraBytes.data() + index, &value, sizeof(value));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

namespace
{
    // Guest executable addresses occupy the low canonical user address range.
    // Reserve the high bits for an opaque CallWindowProc encoding token.
    constexpr ULONG_PTR AnsiWindowProcedureTag = ULONG_PTR{1} << (sizeof(ULONG_PTR) * 8 - 1);
    constexpr ULONG_PTR UnicodeWindowProcedureTag = AnsiWindowProcedureTag >> 1;
    constexpr ULONG_PTR WindowProcedureTagMask = AnsiWindowProcedureTag | UnicodeWindowProcedureTag;

    LONG_PTR EncodeGuestWindowProcedure(GuestAbi::WndProc procedure, bool targetUnicode, bool callerUnicode)
    {
        ULONG_PTR address = reinterpret_cast<ULONG_PTR>(procedure);
        if (address && targetUnicode != callerUnicode)
            address |= targetUnicode ? UnicodeWindowProcedureTag : AnsiWindowProcedureTag;
        return static_cast<LONG_PTR>(address);
    }
}

GuestAbi::WndProc Win32Bridge::Bridge::DecodeGuestWindowProcedure(GuestAbi::WndProc procedure, bool& unicode)
{
    const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(procedure);
    const ULONG_PTR tag = address & WindowProcedureTagMask;
    if (tag == 0 || tag == WindowProcedureTagMask) return procedure;
    unicode = tag == UnicodeWindowProcedureTag;
    return reinterpret_cast<GuestAbi::WndProc>(address & ~WindowProcedureTagMask);
}

LONG_PTR GuestWindowManager::GetGuestWindowLongPtr(HWND window, int index, DWORD* win32Error, bool unicode) const
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (index >= 0)
    {
        if (!IsValidWindowExtraOffset(index, record->extraBytes.size(), sizeof(LONG_PTR)))
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return 0;
        }

        LONG_PTR value = 0;
        memcpy(&value, record->extraBytes.data() + index, sizeof(value));
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return value;
    }
    switch (index)
    {
    case GuestAbi::GwlStyle:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return static_cast<LONG_PTR>(record->style);
    case GuestAbi::GwlExStyle:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return static_cast<LONG_PTR>(record->extendedStyle);
    case GuestAbi::GwlpUserData:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return record->userData;
    case GuestAbi::GwlpHInstance:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return reinterpret_cast<LONG_PTR>(record->instance);
    case GuestAbi::GwlpHwndParent:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return reinterpret_cast<LONG_PTR>(record->parent ? record->parent : record->owner);
    case GuestAbi::GwlpId:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return static_cast<LONG_PTR>(record->controlId);
    case GuestAbi::GwlpWndProc:
        SetWin32Error(win32Error, ERROR_SUCCESS);
        if (record->procedure)
            return EncodeGuestWindowProcedure(record->procedure, record->procedureUnicode, unicode);
        return record->windowClass && record->windowClass->builtinKind != BuiltinControlKind::None
            ? EncodeGuestWindowProcedure(&BridgeBuiltinControlWindowProc, true, unicode) : 0;
    default:
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }
}

LONG_PTR GuestWindowManager::SetGuestWindowLongPtr(HWND window, int index, LONG_PTR value, DWORD* win32Error,
    bool unicode)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    if (index == GuestAbi::GwlpHwndParent)
    {
        bool child;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            child = record->parent != nullptr;
        }
        const auto target = reinterpret_cast<HWND>(value);
        return reinterpret_cast<LONG_PTR>(child
            ? SetGuestParent(window, target, win32Error)
            : SetGuestOwner(window, target, win32Error));
    }
    else if (index == GuestAbi::GwlpWndProc && value == 0)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }

    LONG_PTR previous = 0;
    bool becameVisible = false;
    bool becameHidden = false;
    bool becameDisabled = false;
    bool styleChanged = false;
    bool subclassedBuiltin = false;
    ULONG_PTR publishedProcedure = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }

        if (index >= 0)
        {
            if (!IsValidWindowExtraOffset(index, record->extraBytes.size(), sizeof(LONG_PTR)))
            {
                SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
                return 0;
            }

            memcpy(&previous, record->extraBytes.data() + index, sizeof(previous));
            memcpy(record->extraBytes.data() + index, &value, sizeof(value));
        }
        else
        {
            switch (index)
            {
            case GuestAbi::GwlStyle:
            {
                previous = static_cast<LONG_PTR>(record->style);
                const bool wasVisible = record->visible;
                const bool wasEnabled = record->enabled;
                record->style = static_cast<DWORD>(value);
                // The bridge keeps explicit state for safe input and paint
                // routing. Keep it in sync when a normal Win32 client changes
                // WS_VISIBLE/WS_DISABLED through SetWindowLongPtr.
                record->visible = (record->style & GuestWsVisible) != 0;
                record->enabled = (record->style & GuestWsDisabled) == 0;
                becameVisible = !wasVisible && record->visible;
                becameHidden = wasVisible && !record->visible;
                becameDisabled = wasEnabled && !record->enabled;
                styleChanged = true;
                break;
            }
            case GuestAbi::GwlExStyle:
                previous = static_cast<LONG_PTR>(record->extendedStyle);
                record->extendedStyle = static_cast<DWORD>(value);
                break;
            case GuestAbi::GwlpUserData:
                previous = record->userData;
                record->userData = value;
                break;
            case GuestAbi::GwlpHInstance:
                previous = reinterpret_cast<LONG_PTR>(record->instance);
                record->instance = reinterpret_cast<HINSTANCE>(value);
                break;
            case GuestAbi::GwlpId:
                previous = static_cast<LONG_PTR>(record->controlId);
                record->controlId = static_cast<UINT_PTR>(value);
                break;
            case GuestAbi::GwlpWndProc:
            {
                subclassedBuiltin = record->windowClass &&
                    record->windowClass->builtinKind != BuiltinControlKind::None;
                previous = record->procedure
                    ? EncodeGuestWindowProcedure(record->procedure, record->procedureUnicode, unicode)
                    : (subclassedBuiltin ? EncodeGuestWindowProcedure(&BridgeBuiltinControlWindowProc, true, unicode) : 0);
                bool targetUnicode = unicode;
                const auto procedure = DecodeGuestWindowProcedure(reinterpret_cast<GuestAbi::WndProc>(value),
                    targetUnicode);
                if (!procedure)
                {
                    SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
                    return 0;
                }
                if (subclassedBuiltin && procedure == &BridgeBuiltinControlWindowProc)
                {
                    record->procedure = nullptr;
                    record->procedureUnicode = record->windowClass->unicode;
                }
                else
                {
                    record->procedure = procedure;
                    record->procedureUnicode = targetUnicode;
                    publishedProcedure = reinterpret_cast<ULONG_PTR>(procedure);
                }
                break;
            }
            default:
                SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
                return 0;
            }
        }
    }

    if (publishedProcedure)
        if (auto* loader = CurrentGuestModuleLoader())
            loader->RetainProcedureProvider(publishedProcedure, L"SetWindowLongPtr");
    if (styleChanged)
    {
        // SetWindowLongPtr does not synthesize WM_SHOWWINDOW or WM_ENABLE on
        // desktop Windows. The bridge likewise keeps this transition silent,
        // but must retire stale host-facing focus/capture state immediately.
        if (becameHidden || becameDisabled)
        {
            ClearGuestCaptureForSubtree(window);
            ClearGuestFocusForSubtree(window);
        }
        if (becameHidden)
        {
            ClearGuestForegroundForSubtree(window);
            Present(record);
        }
        if (becameVisible)
        {
            InvalidateGuestRect(window, nullptr, TRUE, nullptr);
            if (IsGuestWindowVisibleInternal(window))
            {
                Present(record);
            }
        }
    }

    if (subclassedBuiltin)
    {
        RuntimeDiagnostics::Record(
            L"CONTROL SUBCLASS: handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) +
            L" changed procedure from " +
            std::to_wstring(static_cast<ULONG_PTR>(previous)) + L" to " +
            std::to_wstring(static_cast<ULONG_PTR>(value)) +
            L" and retained its bridge default procedure.");
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return previous;
}

BOOL GuestWindowManager::SetGuestWindowPos(
    HWND window,
    HWND insertAfter,
    int x,
    int y,
    int width,
    int height,
    UINT flags,
    DWORD* win32Error,
    UINT showState)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    GuestWindowPosition requested{
        window, insertAfter, x, y, width, height, flags };
    if ((flags & GuestSwpNoSendChanging) == 0)
    {
        CallWindowProcedure(record, GuestAbi::WmWindowPosChanging, 0,
            reinterpret_cast<LPARAM>(&requested));
    }

    insertAfter = requested.insertAfter;
    x = requested.x;
    y = requested.y;
    width = requested.cx;
    height = requested.cy;
    flags = requested.flags;
    const bool resize = (flags & GuestSwpNoSize) == 0;
    const bool move = (flags & GuestSwpNoMove) == 0;
    if (resize && (width < 0 || height < 0))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if ((flags & GuestSwpNoZOrder) == 0)
        ReorderGuestWindow(window, insertAfter);
    const bool show = (flags & GuestSwpShowWindow) != 0;
    const bool hide = !show && (flags & GuestSwpHideWindow) != 0;
    bool changedSize = false;
    bool stateChanged = false;
    std::optional<bool> showOwned;
    bool becameVisible = false;
    bool becameHidden = false;
    bool enabled = false;
    HWND parent = nullptr;
    HWND owner = nullptr;
    int currentWidth = 0;
    int currentHeight = 0;
    int currentLeft = 0;
    int currentTop = 0;
    int previousWidth = 0;
    int previousHeight = 0;
    int previousLeft = 0;
    int previousTop = 0;
    std::wstring className;
    bool resizedRebar = false;
    HWND comboBoxExCombo = nullptr;
    HWND comboBoxExEdit = nullptr;

    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }

        const int oldWidth = record->surface.Width();
        const int oldHeight = record->surface.Height();
        previousWidth = oldWidth;
        previousHeight = oldHeight;
        previousLeft = record->bounds.left;
        previousTop = record->bounds.top;
        className = record->windowClass ? record->windowClass->name : L"<unknown>";
        const bool hostedRoot = record->parent == nullptr;
        const int newWidth = resize ? SetWindowPosExtent(width) : oldWidth;
        int newHeight = resize ? SetWindowPosExtent(height) : oldHeight;
        if (resize && record->windowClass &&
            record->windowClass->builtinKind == BuiltinControlKind::Rebar &&
            !record->rebarBands.empty())
        {
            newHeight = RequiredRebarHeight(record->rebarBands, newWidth);
        }
        const int newLeft = move ? x : record->bounds.left;
        const int newTop = move ? y : record->bounds.top;

        // An explicit SetWindowPos/MoveWindow detaches that dimension from the
        // host viewport. Only CW_USEDEFAULT-created roots continue following a
        // later host resize automatically.
        if (hostedRoot && resize && showState == GuestAbi::SizeUnchanged)
        {
            record->viewportWidthBound = false;
            record->viewportHeightBound = false;
        }

        if (resize && (newWidth != oldWidth || newHeight != oldHeight))
        {
            MiniGdi::Surface preserved;
            if ((flags & GuestSwpNoCopyBits) == 0)
                preserved = record->surface;
            if (!record->surface.Resize(newWidth, newHeight, MiniGdi::OpaqueWhite))
            {
                SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
                return FALSE;
            }
            if (!preserved.Empty() && (flags & GuestSwpNoCopyBits) == 0)
            {
                MiniGdi::CopyRect(record->surface, MiniGdi::Point{ 0, 0 }, preserved,
                    MiniGdi::Rect{ 0, 0,
                        (std::min)(oldWidth, newWidth),
                        (std::min)(oldHeight, newHeight) });
            }
            m_gdi.ResetClip(record->dc);
            // A damage rectangle expressed against the old surface cannot be
            // reused after resize. The normal full invalidation below creates
            // a fresh client-sized update region.
            record->invalidated = false;
            record->erasePending = false;
            record->updateRegion = MiniGdi::Region{};
            ChangeQueuedPaintLocked(*record, 0, GuestPaintDirty);
            changedSize = true;
        }

        const UINT previousState = WindowSizeState(record->style);
        if (showState != GuestAbi::SizeUnchanged && showState != previousState)
        {
            stateChanged = true;
            if (!record->parent && (record->style & GuestWsChild) == 0)
            {
                if (showState == GuestAbi::SizeMinimized) showOwned = false;
                else if (previousState == GuestAbi::SizeMinimized) showOwned = true;
            }
            if (previousState == GuestAbi::SizeRestored)
                record->normalBounds = record->bounds;
            if (showState == GuestAbi::SizeMinimized)
                record->restoreToMaximized = previousState == GuestAbi::SizeMaximized;
            else
                record->restoreToMaximized = false;
            record->style &= ~(GuestAbi::WindowStyleMinimized | GuestAbi::WindowStyleMaximized);
            if (showState == GuestAbi::SizeMinimized) record->style |= GuestAbi::WindowStyleMinimized;
            if (showState == GuestAbi::SizeMaximized) record->style |= GuestAbi::WindowStyleMaximized;
        }
        if (move || changedSize)
        {
            record->bounds.left = newLeft;
            record->bounds.top = newTop;
            record->bounds.right = SaturatingAdd(newLeft, newWidth);
            record->bounds.bottom = SaturatingAdd(newTop, newHeight);
        }

        const bool wasVisible = record->visible;
        if (show)
        {
            record->visible = true;
            record->hiddenByOwner = false;
            record->style |= GuestWsVisible;
        }
        else if (hide)
        {
            record->visible = false;
            record->style &= ~GuestWsVisible;
        }
        becameVisible = !wasVisible && record->visible;
        becameHidden = wasVisible && !record->visible;
        enabled = record->enabled;
        parent = record->parent;
        owner = record->owner;
        currentWidth = record->surface.Width();
        currentHeight = record->surface.Height();
        currentLeft = record->bounds.left;
        currentTop = record->bounds.top;
        resizedRebar = changedSize && record->windowClass &&
            record->windowClass->builtinKind == BuiltinControlKind::Rebar;
        if (changedSize)
        {
            comboBoxExCombo = record->comboBoxExCombo;
            comboBoxExEdit = record->comboBoxExEdit;
        }
    }

    if (showOwned)
    {
        ShowGuestOwnedPopups(window, *showOwned, nullptr);
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || record->destroying)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
    }

    if (resizedRebar)
    {
        LayoutGuestRebar(window);
    }
    if (changedSize && comboBoxExCombo)
    {
        const int fieldHeight = (std::min)(currentHeight,
            GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight));
        DWORD ignored = ERROR_SUCCESS;
        SetGuestWindowPos(comboBoxExCombo, nullptr, 0, 0,
            currentWidth, fieldHeight, GuestSwpNoZOrder | GuestSwpNoActivate,
            &ignored);
        if (comboBoxExEdit)
        {
            const int buttonWidth = (std::min)(GuestMetrics::ScrollBarExtent,
                (std::max)(1, currentWidth / 3));
            constexpr int BorderInset = GuestMetrics::Border +
                GuestMetrics::ControlVerticalPadding / 2;
            SetGuestWindowPos(comboBoxExEdit, nullptr, BorderInset, BorderInset,
                (std::max)(1, currentWidth - buttonWidth - BorderInset * 2),
                (std::max)(1, fieldHeight - BorderInset * 2),
                GuestSwpNoZOrder | GuestSwpNoActivate, &ignored);
        }
    }

    if (becameVisible)
    {
        CallWindowProcedure(record, GuestAbi::WmShowWindow, TRUE, 0);
        if (!parent && (flags & GuestSwpNoActivate) == 0 && enabled &&
            IsGuestWindowVisibleInternal(window))
        {
            DWORD ignored = ERROR_SUCCESS;
            SetGuestForegroundWindow(window, false, &ignored);
        }
    }
    else if (becameHidden)
    {
        // WM_SHOWWINDOW lets dialogs save their focused child before the
        // explicit hide transition clears focus/activation for the subtree.
        CallWindowProcedure(record, GuestAbi::WmShowWindow, FALSE, 0);
        ClearGuestCaptureForSubtree(window);
        ClearGuestFocusForSubtree(window);
        ClearGuestForegroundForSubtree(window);
    }
    if (stateChanged && showState == GuestAbi::SizeMinimized)
    {
        ClearGuestCaptureForSubtree(window);
        ClearGuestFocusForSubtree(window);
        ClearGuestForegroundForSubtree(window);
    }
    else if (stateChanged && !becameVisible && !parent && enabled &&
        (flags & GuestSwpNoActivate) == 0 && IsGuestWindowVisibleInternal(window))
    {
        SetGuestForegroundWindow(window, false, nullptr);
    }

    if (move || changedSize)
    {
        RuntimeDiagnostics::Record(
            L"WINDOW LAYOUT: handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) +
            L" (" + className + L", parent " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(parent)) + L", flags 0x" +
            [&flags]()
            {
                wchar_t buffer[16]{};
                swprintf_s(buffer, L"%08X", flags);
                return std::wstring(buffer);
            }() + L") " +
            std::to_wstring(previousWidth) + L"x" + std::to_wstring(previousHeight) +
            L" at " + std::to_wstring(previousLeft) + L"," + std::to_wstring(previousTop) +
            L" -> " + std::to_wstring(currentWidth) + L"x" + std::to_wstring(currentHeight) +
            L" at " + std::to_wstring(currentLeft) + L"," + std::to_wstring(currentTop) + L".");
    }

    const bool changedPosition = move &&
        (currentLeft != previousLeft || currentTop != previousTop);
    if (parent && (flags & GuestSwpNoRedraw) == 0 &&
        (changedPosition || changedSize || becameHidden))
    {
        const MiniGdi::Region oldArea = MiniGdi::RectRegion(MiniGdi::Rect{
            previousLeft, previousTop,
            SaturatingAdd(previousLeft, previousWidth),
            SaturatingAdd(previousTop, previousHeight) });
        MiniGdi::Region exposed = oldArea;
        if (!becameHidden)
        {
            const MiniGdi::Region newArea = MiniGdi::RectRegion(MiniGdi::Rect{
                currentLeft, currentTop,
                SaturatingAdd(currentLeft, currentWidth),
                SaturatingAdd(currentTop, currentHeight) });
            exposed = MiniGdi::SubtractRegion(oldArea, newArea);
        }
        if (!exposed.Empty())
            InvalidateGuestRegion(parent, exposed, TRUE, nullptr);
    }
    if (!parent && owner && (flags & GuestSwpNoRedraw) == 0 &&
        (changedPosition || changedSize || becameHidden))
    {
        const auto ownerRecord = FindWindow(owner);
        if (ownerRecord) Present(ownerRecord);
    }
    if (changedSize || changedPosition || becameVisible || becameHidden || stateChanged ||
        (flags & GuestSwpFrameChanged) != 0)
    {
        if (changedSize || (flags & GuestSwpFrameChanged) != 0)
        {
            GuestNcCalcSizeParams nc{};
            nc.rectangles[0] = RECT{ currentLeft, currentTop,
                SaturatingAdd(currentLeft, currentWidth),
                SaturatingAdd(currentTop, currentHeight) };
            nc.rectangles[1] = RECT{ previousLeft, previousTop,
                SaturatingAdd(previousLeft, previousWidth),
                SaturatingAdd(previousTop, previousHeight) };
            {
                std::lock_guard<std::mutex> guard(record->lock);
                const RECT& client = record->clientArea;
                nc.rectangles[2] = RECT{
                    SaturatingAdd(previousLeft, client.left),
                    SaturatingAdd(previousTop, client.top),
                    SaturatingAdd(previousLeft, client.right),
                    SaturatingAdd(previousTop, client.bottom) };
            }
            GuestWindowPosition ncPosition{ window, insertAfter, currentLeft, currentTop,
                currentWidth, currentHeight, flags };
            nc.windowPosition = &ncPosition;
            CallWindowProcedure(record, GuestAbi::WmNcCalcSize, TRUE,
                reinterpret_cast<LPARAM>(&nc));
            {
                std::lock_guard<std::mutex> guard(record->lock);
                if (!record->parent && record->menuBar)
                    nc.rectangles[0].top = (std::min)(nc.rectangles[0].bottom,
                        (std::max)(nc.rectangles[0].top,
                            static_cast<LONG>(SaturatingAdd(currentTop, GuestMetrics::MenuHeight))));
                record->clientArea = RECT{
                    nc.rectangles[0].left - currentLeft,
                    nc.rectangles[0].top - currentTop,
                    nc.rectangles[0].right - currentLeft,
                    nc.rectangles[0].bottom - currentTop };
                if (record->windowRegion) record->RefreshWindowClip(m_gdi);
            }
        }
        GuestWindowPosition completed{
            window,
            insertAfter,
            currentLeft,
            currentTop,
            currentWidth,
            currentHeight,
            flags };
        CallWindowProcedure(record, GuestAbi::WmWindowPosChanged, 0,
            reinterpret_cast<LPARAM>(&completed));
        if ((changedSize || (flags & GuestSwpFrameChanged) != 0) &&
            (flags & GuestSwpNoRedraw) == 0)
            CallWindowProcedure(record, GuestAbi::WmNcPaint, 1, 0);
    }

    if ((becameVisible && !parent && showState == GuestAbi::SizeUnchanged) || (stateChanged && !resize))
    {
        // A top-level window can be shown through SetWindowPos or
        // SetWindowPlacement without passing through ShowWindow.  Do not
        // depend on the guest procedure forwarding WM_WINDOWPOSCHANGED to
        // DefWindowProc before its first frame: finish the initial client
        // layout synchronously, with menu/non-client chrome excluded.
        RECT client{};
        if (GetGuestClientRect(window, &client, nullptr))
        {
            const int clientWidth = (std::max)(0L, client.right - client.left);
            const int clientHeight = (std::max)(0L, client.bottom - client.top);
            const UINT state = WindowSizeState(static_cast<DWORD>(
                GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, nullptr)));
            CallWindowProcedure(record, GuestAbi::WmSize, state,
                GuestAbi::MakeMouseLParam(
                    static_cast<WORD>((std::min)(clientWidth, 0xffff)),
                    static_cast<WORD>((std::min)(clientHeight, 0xffff))));
        }
    }

    if ((changedSize || becameVisible || stateChanged || (flags & GuestSwpFrameChanged) != 0) &&
        (flags & GuestSwpNoRedraw) == 0)
    {
        InvalidateGuestRect(window, nullptr, TRUE, nullptr);
        if (IsGuestWindowVisibleInternal(window))
        {
            Present(record);
        }
        else if (stateChanged && showState == GuestAbi::SizeMinimized &&
            (GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, nullptr) & GuestAbi::WindowStyleMinimized))
        {
            if (parent)
            {
                Present(FindWindow(parent));
            }
            else
            {
                HWND replacement = GetGuestForegroundWindow();
                if (!IsGuestWindowVisibleInternal(replacement))
                {
                    for (const HWND candidate : SnapshotGuestWindows(nullptr, false))
                    {
                        if (IsGuestWindowVisibleInternal(candidate) && IsGuestWindowEnabledInternal(candidate))
                        {
                            replacement = candidate;
                            SetGuestForegroundWindow(candidate, false, nullptr);
                            break;
                        }
                    }
                }
                if (IsGuestWindowVisibleInternal(replacement))
                {
                    Present(FindWindow(replacement));
                }
                else if (const auto presentation = m_presentation)
                {
                    std::uint64_t epoch, serial;
                    {
                        std::lock_guard<std::mutex> guard(presentation->lock);
                        presentation->pixels.reset();
                        epoch = presentation->epoch;
                        serial = ++presentation->frameSerial;
                    }
                    ClearPresentation(presentation, epoch, serial);
                }
            }
        }
    }
    else if (becameHidden && (flags & GuestSwpNoRedraw) == 0)
    {
        // A hidden child has no paint of its own, but removing its composed
        // layer still changes the visible root desktop.
        Present(record);
    }
    else if ((changedPosition || (flags & GuestSwpNoZOrder) == 0) &&
        (flags & GuestSwpNoRedraw) == 0)
    {
        // Moving/reordering does not damage the retained window bitmap, but it
        // exposes a different part of its parent/desktop and must recompose it.
        Present(record);
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

HANDLE GuestWindowManager::BeginGuestDeferWindowPos(int count, DWORD* error)
{
    if (count < 0) { SetWin32Error(error, ERROR_INVALID_PARAMETER); return nullptr; }
    static std::atomic<ULONG_PTR> next{0x7fff00000000ull};
    try
    {
        DeferredWindowLayout batch;
        batch.entries.reserve(count > 0 ? static_cast<size_t>(count) : 8);
        const auto handle = reinterpret_cast<HANDLE>(next.fetch_add(1));
        std::lock_guard<std::mutex> guard(m_deferredWindowLayoutLock);
        m_deferredWindowLayouts.emplace(handle, std::move(batch));
        SetWin32Error(error, ERROR_SUCCESS);
        return handle;
    }
    catch (const std::bad_alloc&)
    {
        SetWin32Error(error, ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

DWORD GuestWindowManager::ValidateDeferredWindowPosition(const DeferredWindowLayout::Entry& entry,
    HWND& parent) const
{
    constexpr UINT supported = SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOREDRAW |
        SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_HIDEWINDOW |
        SWP_NOCOPYBITS | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
    if (entry.flags & ~supported) return ERROR_INVALID_PARAMETER;
    if (!(entry.flags & SWP_NOSIZE) && (entry.width < 0 || entry.height < 0))
        return ERROR_INVALID_PARAMETER;
    const auto target = FindWindow(entry.window);
    if (!target) return ERROR_INVALID_WINDOW_HANDLE;
    {
        std::lock_guard<std::mutex> lock(target->lock);
        if (target->destroyed) return ERROR_INVALID_WINDOW_HANDLE;
        parent = target->parent;
    }
    if (entry.flags & SWP_NOZORDER) return ERROR_SUCCESS;
    const ULONG_PTR after = reinterpret_cast<ULONG_PTR>(entry.after);
    if (after == 0 || after == 1 || after == static_cast<ULONG_PTR>(-1) ||
        after == static_cast<ULONG_PTR>(-2)) return ERROR_SUCCESS;
    const auto sibling = FindWindow(entry.after);
    if (!sibling) return ERROR_INVALID_WINDOW_HANDLE;
    std::lock_guard<std::mutex> lock(sibling->lock);
    return !sibling->destroyed && sibling->parent == parent ? ERROR_SUCCESS : ERROR_INVALID_WINDOW_HANDLE;
}

HANDLE GuestWindowManager::DeferGuestWindowPos(HANDLE handle, HWND window, HWND after, int x, int y,
    int width, int height, UINT flags, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_deferredWindowLayoutLock);
    const auto found = m_deferredWindowLayouts.find(handle);
    if (found == m_deferredWindowLayouts.end())
    { SetWin32Error(error, ERROR_INVALID_DWP_HANDLE); return nullptr; }
    auto& batch = found->second;
    const DeferredWindowLayout::Entry entry{window, after, x, y, width, height, flags};
    HWND parent = nullptr;
    DWORD status = ValidateDeferredWindowPosition(entry, parent);
    if (status == ERROR_SUCCESS && !batch.entries.empty() && batch.parent != parent)
        status = ERROR_INVALID_PARAMETER;
    if (status != ERROR_SUCCESS)
    {
        m_deferredWindowLayouts.erase(found);
        SetWin32Error(error, status);
        return nullptr;
    }

    auto previous = std::find_if(batch.entries.begin(), batch.entries.end(),
        [window](const auto& queued) { return queued.window == window; });
    if (previous != batch.entries.end())
    {
        constexpr UINT suppression = SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOREDRAW |
            SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
        if (!(flags & SWP_NOZORDER)) previous->after = after;
        if (!(flags & SWP_NOMOVE)) { previous->x = x; previous->y = y; }
        if (!(flags & SWP_NOSIZE)) { previous->width = width; previous->height = height; }
        previous->flags &= flags | ~suppression;
        previous->flags |= flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW | SWP_FRAMECHANGED);
    }
    else
    {
        try
        {
            batch.entries.push_back(entry);
            batch.parent = parent;
        }
        catch (const std::bad_alloc&)
        {
            m_deferredWindowLayouts.erase(found);
            SetWin32Error(error, ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    SetWin32Error(error, ERROR_SUCCESS);
    return handle;
}

void GuestWindowManager::EndDeferredLayoutPresentation()
{
    std::shared_ptr<WindowRecord> redraw;
    {
        std::lock_guard<std::mutex> guard(m_layoutPresentationLock);
        if (--m_layoutPresentationDepth != 0) return;
        redraw = std::move(m_pendingLayoutPresentation);
    }
    if (redraw) Present(redraw);
}

BOOL GuestWindowManager::EndGuestDeferWindowPos(HANDLE handle, DWORD* error)
{
    DeferredWindowLayout batch;
    {
        std::lock_guard<std::mutex> guard(m_deferredWindowLayoutLock);
        const auto found = m_deferredWindowLayouts.find(handle);
        if (found == m_deferredWindowLayouts.end())
        { SetWin32Error(error, ERROR_INVALID_DWP_HANDLE); return FALSE; }
        batch = std::move(found->second);
        m_deferredWindowLayouts.erase(found);
    }
    for (const auto& entry : batch.entries)
    {
        HWND parent = nullptr;
        const DWORD status = ValidateDeferredWindowPosition(entry, parent);
        if (status != ERROR_SUCCESS || parent != batch.parent)
        {
            SetWin32Error(error, status == ERROR_SUCCESS ? ERROR_INVALID_PARAMETER : status);
            return FALSE;
        }
    }
    {
        std::lock_guard<std::mutex> composition(m_compositionLock);
        std::lock_guard<std::mutex> layout(m_layoutPresentationLock);
        ++m_layoutPresentationDepth;
    }
    const auto finishPresentation = [](GuestWindowManager* manager) { manager->EndDeferredLayoutPresentation(); };
    const std::unique_ptr<GuestWindowManager, decltype(finishPresentation)> scope(this, finishPresentation);
    for (const auto& entry : batch.entries)
    {
        if (!SetGuestWindowPos(entry.window, entry.after, entry.x, entry.y, entry.width, entry.height,
            entry.flags, error)) return FALSE;
    }
    SetWin32Error(error, ERROR_SUCCESS);
    return TRUE;
}

UINT_PTR GuestWindowManager::SetGuestTimer(
    HWND window,
    UINT_PTR timerId,
    UINT elapseMilliseconds,
    GuestAbi::TimerProc timerProcedure,
    DWORD* win32Error)
{
    // A guest TIMERPROC would otherwise run from a UWP thread-pool callback,
    // outside the guest's runtime scope and without its normal message-loop
    // serialization. Preserve safe USER32-style WM_TIMER delivery instead.
    (void)timerProcedure;

    if (window)
    {
        const auto record = FindWindow(window);
        if (!record)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
    }

    const auto timers = m_timers;
    if (!timers || !m_active.load())
    {
        SetWin32Error(win32Error, ERROR_INVALID_FUNCTION);
        return 0;
    }

    ThreadPoolTimer^ replaced = nullptr;
    UINT_PTR resolvedId = timerId;
    ThreadPoolTimer^ scheduled = nullptr;
    try
    {
        std::lock_guard<std::mutex> guard(timers->lock);
        if (!timers->active || timers->owner != this || !m_active.load())
        {
            SetWin32Error(win32Error, ERROR_INVALID_FUNCTION);
            return 0;
        }

        if (resolvedId == 0)
        {
            // Returning zero conventionally means failure, so allocate a
            // stable nonzero ID for either a window or a thread timer.
            resolvedId = AllocateGuestTimerIdLocked(*timers, window);
            if (resolvedId == 0)
            {
                SetWin32Error(win32Error, ERROR_NOT_ENOUGH_QUOTA);
                return 0;
            }
        }

        const GuestTimerKey key = MakeGuestTimerKey(window, resolvedId);
        const auto existing = timers->entries.find(key);
        if (existing == timers->entries.end() && timers->entries.size() >= MaximumGuestTimers)
        {
            SetWin32Error(win32Error, ERROR_NOT_ENOUGH_QUOTA);
            return 0;
        }

        std::uint64_t generation = ++timers->nextGeneration;
        if (generation == 0)
        {
            generation = ++timers->nextGeneration;
        }

        TimeSpan period = {};
        period.Duration = static_cast<INT64>(ClampGuestTimerPeriod(elapseMilliseconds)) * 10000;
        const std::weak_ptr<GuestTimerState> weakTimers(timers);
        scheduled = ThreadPoolTimer::CreatePeriodicTimer(
            ref new TimerElapsedHandler([weakTimers, key, generation](ThreadPoolTimer^)
        {
            const auto state = weakTimers.lock();
            if (state)
            {
                state->Deliver(key, generation);
            }
        }), period);
        if (!scheduled)
        {
            SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }

        GuestTimerEntry replacement = {};
        replacement.window = window;
        replacement.timerId = resolvedId;
        replacement.generation = generation;
        replacement.timer = scheduled;
        if (existing != timers->entries.end())
        {
            replaced = existing->second.timer;
            existing->second = replacement;
        }
        else
        {
            timers->entries.emplace(key, replacement);
        }
    }
    catch (...)
    {
        if (scheduled)
        {
            try
            {
                scheduled->Cancel();
            }
            catch (...)
            {
            }
        }
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    if (replaced)
    {
        CancelThreadPoolTimer(replaced);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return resolvedId;
}

BOOL GuestWindowManager::KillGuestTimer(HWND window, UINT_PTR timerId, DWORD* win32Error)
{
    if (timerId == 0)
    {
        SetWin32Error(win32Error, ERROR_NOT_FOUND);
        return FALSE;
    }

    if (window)
    {
        const auto record = FindWindow(window);
        if (!record)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
    }

    const auto timers = m_timers;
    if (!timers || !m_active.load())
    {
        SetWin32Error(win32Error, ERROR_INVALID_FUNCTION);
        return FALSE;
    }

    ThreadPoolTimer^ cancelledTimer = nullptr;
    {
        std::lock_guard<std::mutex> guard(timers->lock);
        if (!timers->active || timers->owner != this || !m_active.load())
        {
            SetWin32Error(win32Error, ERROR_INVALID_FUNCTION);
            return FALSE;
        }

        const auto found = timers->entries.find(MakeGuestTimerKey(window, timerId));
        if (found == timers->entries.end())
        {
            SetWin32Error(win32Error, ERROR_NOT_FOUND);
            return FALSE;
        }

        cancelledTimer = found->second.timer;
        timers->entries.erase(found);
    }

    if (cancelledTimer)
    {
        CancelThreadPoolTimer(cancelledTimer);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

LRESULT GuestWindowManager::DefaultNonClientProcedure(
    const std::shared_ptr<WindowRecord>& window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam)
{
    if (!window) return 0;
    DWORD style = 0, extendedStyle = 0;
    bool child = false, embeddedOrChild = false, menuBar = false;
    RECT bounds{};
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed) return 0;
        style = window->style;
        extendedStyle = window->extendedStyle;
        child = window->parent != nullptr;
        embeddedOrChild = child || window->owner != nullptr;
        menuBar = !child && window->menuBar;
        bounds = window->bounds;
    }
    const GuestMetrics::NonClientMetrics metrics =
        GuestMetrics::NonClientForEmbeddedWindow(style, extendedStyle,
            embeddedOrChild);

    if (message == GuestAbi::WmNcActivate)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        window->nonClientActive = wParam != FALSE;
        return TRUE;
    }

    if (message == GuestAbi::WmNcCalcSize)
    {
        RECT requested{};
        RECT* destination = nullptr;
        GuestNcCalcSizeParams parameters{};
        if (wParam)
        {
            auto guest = reinterpret_cast<GuestNcCalcSizeParams*>(lParam);
            if (!TryReadGuestValue(guest, &parameters)) return 0;
            requested = parameters.rectangles[0];
            destination = &guest->rectangles[0];
        }
        else
        {
            destination = reinterpret_cast<RECT*>(lParam);
            if (!TryReadGuestValue(destination, &requested)) return 0;
        }
        requested.left = SaturatingAdd(requested.left, metrics.left);
        requested.top = SaturatingAdd(requested.top, metrics.top +
            (menuBar ? GuestMetrics::MenuHeight : 0));
        requested.right = (std::max)(requested.left, requested.right - metrics.right);
        requested.bottom = (std::max)(requested.top, requested.bottom - metrics.bottom);
        return TryWriteGuestValue(destination, requested) ? 0 : 0;
    }
    if (message == GuestAbi::WmNcPaint)
    {
        // Chrome is rendered by the software compositor after the client
        // bitmap. Acknowledge the message so custom procedures can override it.
        return 0;
    }
    if (message == GuestAbi::WmNcLButtonUp && wParam == GuestAbi::HtClose)
    {
        PostGuestMessage(window->handle, GuestAbi::WmSysCommand,
            GuestAbi::ScClose, lParam, nullptr);
        return 0;
    }
    if (message == WM_NCLBUTTONDBLCLK && wParam == GuestAbi::HtCaption &&
        !child && (style & WS_MAXIMIZEBOX))
    {
        return SendGuestMessage(window->handle, GuestAbi::WmSysCommand,
            (style & GuestAbi::WindowStyleMaximized) ? GuestAbi::ScRestore : GuestAbi::ScMaximize,
            lParam, nullptr);
    }
    if (message == GuestAbi::WmNcLButtonDown ||
        message == GuestAbi::WmNcLButtonUp ||
        message == GuestAbi::WmNcMouseMove ||
        message == GuestAbi::WmNcRButtonDown ||
        message == GuestAbi::WmNcRButtonUp ||
        message == GuestAbi::WmNcMButtonDown ||
        message == GuestAbi::WmNcMButtonUp)
        return 0;
    if (message != GuestAbi::WmNcHitTest) return 0;

    const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
    const int y = static_cast<int>(static_cast<SHORT>(
        (static_cast<ULONG_PTR>(lParam) >> 16) & 0xffff));
    if (x < bounds.left || y < bounds.top || x >= bounds.right || y >= bounds.bottom)
        return GuestAbi::HtNowhere;
    const int localX = x - bounds.left;
    const int localY = y - bounds.top;
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    if (metrics.left > 0 && localX < metrics.left)
        return localY < metrics.top ? GuestAbi::HtTopLeft :
            localY >= height - metrics.bottom ? GuestAbi::HtBottomLeft : GuestAbi::HtLeft;
    if (metrics.right > 0 && localX >= width - metrics.right)
        return localY < metrics.top ? GuestAbi::HtTopRight :
            localY >= height - metrics.bottom ? GuestAbi::HtBottomRight : GuestAbi::HtRight;
    if (metrics.top > 0 && localY < metrics.top)
    {
        if (metrics.closeButton && localX >= width - metrics.right - GuestMetrics::CaptionHeight)
            return GuestAbi::HtClose;
        return metrics.caption ? GuestAbi::HtCaption : GuestAbi::HtTop;
    }
    if (metrics.bottom > 0 && localY >= height - metrics.bottom)
        return GuestAbi::HtBottom;
    if (menuBar && localY < metrics.top + GuestMetrics::MenuHeight)
        return GuestAbi::HtMenu;
    return GuestAbi::HtClient;
}

HWND GuestWindowManager::EnsureListViewHeader(const std::shared_ptr<WindowRecord>& window)
{
    HWND previous = nullptr;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        previous = window->listViewHeader;
    }
    if (previous && IsGuestWindow(previous)) return previous;
    HWND parent = nullptr;
    HINSTANCE instance = nullptr;
    DWORD style = 0;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed || (window->style & 3u) != ListViewStyleReport) return nullptr;
        if (window->listViewHeader != previous || window->listViewHeaderCreating) return window->listViewHeader;
        window->listViewHeader = nullptr;
        window->listViewHeaderCreating = true;
        parent = window->handle;
        instance = window->instance;
        style = window->style;
    }
    constexpr DWORD HeaderButtons = 0x0002;
    const DWORD headerStyle = GuestWsChild | ((style & ListViewStyleNoSortHeader) ? 0 : HeaderButtons);
    const auto handle = CreateGuestWindow(0, L"SysHeader32", L"", headerStyle,
        0, 0, 1, 1, parent, nullptr, instance, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> guard(window->lock);
        window->listViewHeaderCreating = false;
        if (!window->destroyed) window->listViewHeader = handle;
    }
    if (const auto header = FindWindow(handle))
    {
        std::lock_guard<std::mutex> guard(header->lock);
        header->headerListView = parent;
    }
    if (handle) SyncListViewHeader(window, true);
    return IsGuestWindow(handle) ? handle : nullptr;
}

void GuestWindowManager::SyncListViewHeader(const std::shared_ptr<WindowRecord>& window, bool layout)
{
    HWND handle = nullptr;
    HWND parent = nullptr;
    int height = 0;
    decltype(window->controlFont) font{};
    int textWidth = 0, textHeight = 0;
    bool show = false;
    std::vector<std::wstring> captions;
    std::vector<int> widths, formats, images, orders;
    std::vector<LPARAM> data;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        handle = window->listViewHeader;
        if (!handle || window->destroyed) return;
        parent = window->handle;
        height = window->listViewHeaderHeight;
        font = window->controlFont;
        textWidth = window->controlTextWidth;
        textHeight = window->controlTextHeight;
        show = (window->style & (3u | ListViewStyleNoColumnHeader)) == ListViewStyleReport;
        captions = window->listViewColumns;
        widths = window->listViewColumnWidths;
        formats = window->listViewHeaderExtraFormats;
        formats.resize(captions.size());
        for (size_t i = 0; i < formats.size(); ++i)
            formats[i] = (formats[i] & ~3) | (window->listViewColumnFormats[i] & 3);
        images = window->listViewColumnImages;
        orders = window->listViewColumnOrders;
        data = window->listViewHeaderItemData;
        data.resize(captions.size());
    }
    const auto header = FindWindow(handle);
    if (!header) return;
    {
        std::lock_guard<std::mutex> guard(header->lock);
        if (header->destroyed) return;
        header->headerItems = std::move(captions);
        header->headerItemWidths = std::move(widths);
        header->headerItemFormats = std::move(formats);
        header->headerItemImages = std::move(images);
        header->headerItemOrders = std::move(orders);
        header->headerItemData = std::move(data);
        header->listViewHeaderHeight = height;
        header->controlFont = font;
        header->controlTextWidth = textWidth;
        header->controlTextHeight = textHeight;
    }
    if (layout)
    {
        RECT client{};
        if (GetGuestClientRect(parent, &client, nullptr))
            SetGuestWindowPos(handle, nullptr, 2, 0, (std::max)(1, static_cast<int>(client.right) - 2),
                (std::max)(1, (std::min)(height, static_cast<int>(client.bottom))),
                GuestSwpNoZOrder | GuestSwpNoActivate | (show ? GuestSwpShowWindow : GuestSwpHideWindow), nullptr);
    }
    InvalidateGuestRect(handle, nullptr, TRUE, nullptr);
}

int GuestWindowManager::MeasureControlText(const std::shared_ptr<WindowRecord>& window, const std::wstring& text)
{
    if (text.empty()) return 0;
    int averageWidth = GuestMetrics::TextWidth;
    MiniGdi::DcHandle dc = MiniGdi::InvalidDc;
    MiniGdi::ObjectHandle font = MiniGdi::InvalidObject;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        averageWidth = (std::max)(1, window->controlTextWidth);
        dc = window->dc;
        font = window->controlFont;
    }
    MiniGdi::ObjectHandle previous = MiniGdi::InvalidObject;
    if (dc != MiniGdi::InvalidDc && m_gdi.SelectFont(dc, font, &previous))
    {
        MiniGdi::Size measured{};
        const bool succeeded = m_gdi.GetTextExtentW(dc, text.data(), text.size(), &measured);
        m_gdi.SelectFont(dc, previous, nullptr);
        if (succeeded) return measured.width;
    }
    const auto maximumCharacters = static_cast<size_t>((std::numeric_limits<int>::max)() / averageWidth);
    return static_cast<int>((std::min)(text.size(), maximumCharacters) * averageWidth);
}

bool GuestWindowManager::SetListViewColumnWidth(const std::shared_ptr<WindowRecord>& window, int column, int requested)
{
    if (column < 0) return false;
    const auto index = static_cast<size_t>(column);
    if (requested < ListViewAutosizeUseHeader) requested = ListViewAutosize;
    HWND handle = nullptr, header = nullptr;
    HANDLE images = nullptr, stateImages = nullptr;
    std::uint64_t revision = 0;
    int headerFormat = 0, rowHeight = 0, precedingWidth = 0;
    bool ownerData = false, fillRemainder = false, checkBoxes = false;
    std::wstring heading;
    std::vector<ListViewCell> cells;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed || index >= window->listViewColumnWidths.size()) return false;
        revision = window->listViewColumnRevision;
        handle = window->handle;
        if (requested < 0)
        {
            rowHeight = window->listViewRowHeight;
            header = window->listViewHeader;
            ownerData = (window->style & ListViewStyleOwnerData) != 0;
            fillRemainder = requested == ListViewAutosizeUseHeader && index + 1 == window->listViewColumnWidths.size();
            if (fillRemainder)
            {
                const int order = window->listViewColumnOrders[index];
                for (size_t i = 0; i < window->listViewColumnWidths.size(); ++i)
                    if (window->listViewColumnOrders[i] < order)
                        precedingWidth = SaturatingAdd(precedingWidth, window->listViewColumnWidths[i]);
            }
            else
            {
                heading = window->listViewColumns[index];
                headerFormat = window->listViewHeaderExtraFormats[index];
                constexpr int ColumnFormatImage = 0x0800;
                if (!index || (window->listViewColumnFormats[index] & ColumnFormatImage))
                    images = window->listViewImageLists[1];
                if (!index)
                {
                    stateImages = window->listViewImageLists[2];
                    checkBoxes = (window->listViewExtendedStyle & ListViewExtendedCheckBoxes) != 0;
                }
                cells.resize(window->listViewItems.size());
                if (!ownerData)
                    for (size_t i = 0; i < cells.size(); ++i)
                        if (index < window->listViewItems[i].size()) cells[i] = window->listViewItems[i][index];
            }
        }
    }

    int width = requested;
    if (fillRemainder)
    {
        RECT client{};
        if (!GetGuestClientRect(handle, &client, nullptr)) return false;
        width = (std::max)(0, static_cast<int>(client.right) - precedingWidth);
    }
    else if (requested < 0)
    {
        width = 0;
        for (size_t item = 0; item < cells.size(); ++item)
        {
            auto& cell = cells[item];
            if (ownerData || cell.callbackId) RequestListViewText(window, static_cast<int>(item), column, cell.callbackId, cell.text);
            width = (std::max)(width, MeasureControlText(window, cell.text));
        }
        width = SaturatingAdd(width, ListViewLabelPadding);
        int imageWidth = 0, imageHeight = 0;
        if (images && BridgeImageListGetIconSize(images, &imageWidth, &imageHeight))
            width = SaturatingAdd(width, imageWidth);
        if (stateImages && BridgeImageListGetIconSize(stateImages, &imageWidth, &imageHeight))
            width = SaturatingAdd(width, imageWidth);
        else if (checkBoxes) width = SaturatingAdd(width, ListViewCheckBoxSize(rowHeight) + 4);

        if (requested == ListViewAutosizeUseHeader)
        {
            int headerWidth = SaturatingAdd(MeasureControlText(window, heading), ListViewHeaderPadding);
            constexpr int HeaderSortFlags = 0x0600;
            if (headerFormat & HeaderSortFlags) headerWidth = SaturatingAdd(headerWidth, ListViewHeaderAdornmentWidth);
            if (const auto record = FindWindow(header))
            {
                HANDLE headerImages = nullptr;
                {
                    std::lock_guard<std::mutex> guard(record->lock);
                    if (index < record->headerItemImages.size() && record->headerItemImages[index] >= 0)
                        headerImages = record->headerImageList;
                }
                if (headerImages && BridgeImageListGetIconSize(headerImages, &imageWidth, &imageHeight))
                    headerWidth = SaturatingAdd(headerWidth, imageWidth);
            }
            width = (std::max)(width, headerWidth);
        }
    }

    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed || revision != window->listViewColumnRevision) return false;
        window->listViewColumnWidths[index] = width;
        ++window->listViewColumnRevision;
    }
    SyncListViewHeader(window);
    InvalidateGuestRect(handle, nullptr, TRUE, nullptr);
    return true;
}

void GuestWindowManager::StoreListViewText(const std::shared_ptr<WindowRecord>& window, size_t item, size_t subItem,
    std::uint64_t callbackId, const std::wstring& text)
{
    if (!callbackId || subItem) return;
    std::lock_guard<std::mutex> guard(window->lock);
    if (window->destroyed || (window->style & ListViewStyleOwnerData) || item >= window->listViewItems.size()) return;
    auto& row = window->listViewItems[item];
    // The owner may change or reorder items while handling WM_NOTIFY.
    if (subItem < row.size() && row[subItem].callbackId == callbackId)
        row[subItem] = {text, 0};
}

void GuestWindowManager::RequestListViewText(const std::shared_ptr<WindowRecord>& window, int item, int subItem,
    std::uint64_t callbackId, std::wstring& text)
{
    GuestListViewDisplayInfoW info{};
    HWND parent = nullptr;
    bool unicode = true;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed || item < 0 || subItem < 0 || static_cast<size_t>(item) >= window->listViewItems.size()) return;
        const auto& row = window->listViewItems[item];
        if (callbackId && (static_cast<size_t>(subItem) >= row.size() || row[subItem].callbackId != callbackId)) return;
        parent = window->parent;
        unicode = window->commonControlUnicode;
        info.header = {window->handle, window->controlId, ListViewNotifyGetDisplayInfoW};
        if (!(window->style & ListViewStyleOwnerData) && static_cast<size_t>(item) < window->listViewItemData.size())
            info.item.itemData = window->listViewItemData[item];
    }
    if (!parent) return;
    info.item.mask = ListViewItemText;
    info.item.item = item;
    info.item.subItem = subItem;
    NotifyListViewDisplayInfo(unicode, info, &text, [&](LPARAM notification)
    {
        return SendGuestMessage(parent, GuestAbi::WmNotify, static_cast<WPARAM>(info.header.identifier), notification, nullptr);
    });
    if ((info.item.mask & (ListViewStoreDisplayInfo | ListViewItemText)) == (ListViewStoreDisplayInfo | ListViewItemText))
        StoreListViewText(window, static_cast<size_t>(item), static_cast<size_t>(subItem), callbackId, text);
}

LRESULT GuestWindowManager::BuiltinControlProcedure(
    const std::shared_ptr<WindowRecord>& window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam)
{
    if (!window)
    {
        return 0;
    }

    BuiltinControlKind controlKind = BuiltinControlKind::None;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed || !window->windowClass)
        {
            return 0;
        }
        controlKind = window->windowClass->builtinKind;
    }
    if (controlKind == BuiltinControlKind::None)
    {
        return 0;
    }
    if (message == WM_QUERYOPEN) return TRUE;
    if (message == GuestAbi::WmShowWindow)
    {
        ApplyOwnedPopupVisibility(window, wParam, lParam);
        return 0;
    }

    // WM_GETDLGCODE is the contract used by IsDialogMessage to decide which
    // keys remain with a control and which participate in dialog navigation.
    if (message == 0x0087)
    {
        constexpr LRESULT WantArrows = 0x0001;
        constexpr LRESULT WantChars = 0x0080;
        constexpr LRESULT DefPushButton = 0x0010;
        constexpr LRESULT UndefPushButton = 0x0020;
        constexpr LRESULT RadioButton = 0x0040;
        constexpr LRESULT Static = 0x0100;
        constexpr LRESULT Button = 0x2000;
        DWORD style = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            style = window->style;
        }
        switch (controlKind)
        {
        case BuiltinControlKind::Button:
            switch (style & GuestAbi::BsTypeMask)
            {
            case 0: case 8: return Button | UndefPushButton; // BS_PUSHBUTTON / BS_USERBUTTON
            case 1: return Button | DefPushButton; // BS_DEFPUSHBUTTON
            case 4: case 9: return Button | RadioButton;
            case GroupBoxButtonStyle: return Static;
            default: return Button; // Checkbox/three-state/owner-draw are not pushbuttons.
            }
        case BuiltinControlKind::Edit:
            return WantChars | WantArrows | 0x0008u | // DLGC_HASSETSEL
                ((style & GuestAbi::EsMultiline) ? 0x0004u : 0u); // DLGC_WANTALLKEYS
        case BuiltinControlKind::ComboBox:
            return WantChars | WantArrows;
        case BuiltinControlKind::IpAddress:
        case BuiltinControlKind::HotKey:
            return WantChars;
        case BuiltinControlKind::ListBox:
        case BuiltinControlKind::ListView:
        case BuiltinControlKind::TreeView:
        case BuiltinControlKind::Tab:
            return WantArrows | WantChars;
        case BuiltinControlKind::Static:
        case BuiltinControlKind::SysLink:
        case BuiltinControlKind::NativeFont:
            return Static;
        default:
            return 0;
        }
    }

    // Snapshot parent-notification data before calling guest code because a
    // WM_COMMAND handler may destroy or reparent this control.
    const auto notifyParent = [this, window](WORD notification)
    {
        HWND parent = nullptr;
        HWND handle = nullptr;
        UINT_PTR identifier = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed) return;
            parent = window->parent;
            handle = window->handle;
            identifier = window->controlId;
        }
        if (parent)
        {
            SendGuestMessage(parent, GuestAbi::WmCommand,
                GuestAbi::MakeCommandWParam(static_cast<WORD>(identifier), notification),
                reinterpret_cast<LPARAM>(handle), nullptr);
        }
    };

    const auto invalidate = [this, window]()
    {
        HWND handle = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed) return;
            handle = window->handle;
        }
        InvalidateGuestRect(handle, nullptr, TRUE, nullptr);
    };

    const auto activateButton = [this, window, invalidate]()
    {
        constexpr DWORD AutoCheckBox = 0x00000003u;
        constexpr DWORD AutoThreeState = 0x00000006u;
        constexpr DWORD AutoRadio = 0x00000009u;
        HWND handle = nullptr;
        HWND parent = nullptr;
        DWORD type = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed) return;
            handle = window->handle;
            parent = window->parent;
            type = window->style & GuestAbi::BsTypeMask;
            if (type == AutoCheckBox) window->buttonCheck = window->buttonCheck ? 0u : 1u;
            else if (type == AutoThreeState) window->buttonCheck = (window->buttonCheck + 1u) % 3u;
            else if (type == AutoRadio) window->buttonCheck = 1u;
        }
        if (type == AutoRadio && parent)
        {
            // Native auto-radio behavior uses dialog groups, which can cross
            // control-parent containers and include manual radio buttons.
            // BM_SETCHECK also maintains WS_TABSTOP for the selected radio.
            const size_t maximum = SnapshotGuestWindows(parent, true).size() + 1;
            std::vector<HWND> visited;
            HWND sibling = handle;
            while (sibling && visited.size() < maximum &&
                std::find(visited.begin(), visited.end(), sibling) == visited.end())
            {
                visited.push_back(sibling);
                const LRESULT code = SendGuestMessage(sibling, 0x0087u, 0, 0, nullptr);
                if ((code & (0x2000u | 0x0040u)) == (0x2000u | 0x0040u))
                    SendGuestMessage(sibling, 0x00f1u, sibling == handle ? 1 : 0, 0, nullptr);
                sibling = FindNextGuestDialogGroupItem(parent, sibling, FALSE);
            }
        }
        invalidate();
    };

    // Multiline EDIT controls expose their backing local-memory buffer through
    // EM_GETHANDLE.  Keep the ordinary std::wstring representation used by the
    // renderer synchronized with that Win32-compatible buffer.
    const auto syncEditHandleFromTitle = [window]()
    {
        HLOCAL handle = nullptr;
        std::wstring text;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed || !window->editTextHandle) return;
            handle = window->editTextHandle;
            text = window->title;
        }
        const SIZE_T bytes = BridgeLocalSize(handle);
        auto* destination = static_cast<wchar_t*>(BridgeLocalLock(handle));
        if (!destination || bytes < sizeof(wchar_t)) return;
        const size_t capacity = bytes / sizeof(wchar_t);
        const size_t copied = (std::min)(text.size(), capacity - 1);
        if (copied) memcpy(destination, text.data(), copied * sizeof(wchar_t));
        destination[copied] = L'\0';
        BridgeLocalUnlock(handle);
    };

    const auto syncEditTitleFromHandle = [window]()
    {
        HLOCAL handle = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed || !window->editTextHandle) return;
            handle = window->editTextHandle;
        }
        const SIZE_T bytes = BridgeLocalSize(handle);
        auto* source = static_cast<const wchar_t*>(BridgeLocalLock(handle));
        if (!source || bytes < sizeof(wchar_t)) return;
        const size_t capacity = bytes / sizeof(wchar_t);
        size_t length = 0;
        while (length < capacity && source[length]) ++length;
        std::wstring text(source, length);
        BridgeLocalUnlock(handle);
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed || window->editTextHandle != handle) return;
            window->title = std::move(text);
            window->editCaret = (std::min)(window->editCaret, window->title.size());
            window->editSelectionAnchor = (std::min)(
                window->editSelectionAnchor, window->title.size());
            window->editSelectionEnd = (std::min)(
                window->editSelectionEnd, window->title.size());
        }
    };

    if (controlKind == BuiltinControlKind::ListView && (message == GuestAbi::WmCreate ||
        (message == CommonControlNotifyFormat && lParam == NotifyFormatRequery)))
    {
        HWND parent = nullptr, handle = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            parent = window->parent;
            handle = window->handle;
        }
        const auto format = parent ? SendGuestMessage(parent, CommonControlNotifyFormat,
            reinterpret_cast<WPARAM>(handle), NotifyFormatQuery, nullptr) : NotifyFormatUnicode;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (!window->destroyed) window->commonControlUnicode = format == NotifyFormatUnicode;
        }
        return message == GuestAbi::WmCreate ? 0 : format;
    }
    if (message == CommonControlNotifyFormat && lParam == NotifyFormatQuery)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        return window->commonControlUnicode ? NotifyFormatUnicode : NotifyFormatAnsi;
    }
    if (message == CommonControlSetUnicodeFormat)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        const bool previous = window->commonControlUnicode;
        window->commonControlUnicode = wParam != FALSE;
        return previous ? TRUE : FALSE;
    }
    if (message == CommonControlGetUnicodeFormat)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        return window->commonControlUnicode ? TRUE : FALSE;
    }

    const bool textEditor = controlKind == BuiltinControlKind::Edit ||
        controlKind == BuiltinControlKind::ComboBox;
    if (controlKind == BuiltinControlKind::Edit && message == GuestAbi::WmKeyDown &&
        (MouseInput().GetKeyState(VK_CONTROL) & 0x8000) &&
        !(MouseInput().GetKeyState(VK_MENU) & 0x8000))
    {
        const UINT command = wParam == 'C' ? WM_COPY : wParam == 'X' ? WM_CUT :
            wParam == 'V' ? WM_PASTE : 0;
        if (command) return CallWindowProcedure(window, command, 0, 0);
    }
    if (controlKind == BuiltinControlKind::Edit &&
        (message == WM_COPY || message == WM_CUT || message == WM_PASTE || message == WM_CLEAR))
    {
        std::wstring selection;
        DWORD style = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed) return 0;
            style = window->style;
            if (message != WM_COPY && (style & GuestAbi::EsReadOnly)) return 0;
            if (message == WM_COPY || message == WM_CUT)
            {
                if (window->editPasswordCharacter || (style & GuestAbi::EsPassword)) return 0;
                const auto start = (std::min)(window->title.size(),
                    (std::min)(window->editSelectionAnchor, window->editSelectionEnd));
                const auto end = (std::min)(window->title.size(),
                    (std::max)(window->editSelectionAnchor, window->editSelectionEnd));
                if (start == end) return 0;
                selection = window->title.substr(start, end - start);
            }
        }

        if (message == WM_COPY || message == WM_CUT)
        {
            const size_t bytes = (selection.size() + 1) * sizeof(wchar_t);
            const HGLOBAL memory = BridgeGlobalAlloc(0, bytes);
            if (!memory) return 0;
            std::memcpy(memory, selection.c_str(), bytes);
            bool transferred = false;
            if (BridgeOpenClipboard(window->handle))
            {
                transferred = BridgeEmptyClipboard() && BridgeSetClipboardData(CF_UNICODETEXT, memory);
                BridgeCloseClipboard();
            }
            if (!transferred) BridgeGlobalFree(memory);
            if (!transferred || message == WM_COPY) return 0;
        }
        std::wstring pasted;
        if (message == WM_PASTE)
        {
            if (!BridgeOpenClipboard(window->handle)) return 0;
            const auto memory = static_cast<HGLOBAL>(BridgeGetClipboardData(CF_UNICODETEXT));
            const auto length = memory ? BridgeGlobalSize(memory) / sizeof(wchar_t) : 0;
            const auto text = length ? static_cast<const wchar_t*>(BridgeGlobalLock(memory)) : nullptr;
            try
            {
                if (text)
                {
                    const auto end = std::wmemchr(text, L'\0', length);
                    pasted.assign(text, end ? end : text + length);
                }
            }
            catch (const std::bad_alloc&)
            {
                if (text) BridgeGlobalUnlock(memory);
                BridgeCloseClipboard();
                return 0;
            }
            if (text) BridgeGlobalUnlock(memory);
            BridgeCloseClipboard();
            if (!text) return 0;
            if (!(style & GuestAbi::EsMultiline))
            {
                const auto lineEnd = pasted.find_first_of(L"\r\n");
                if (lineEnd != std::wstring::npos) pasted.resize(lineEnd);
            }
        }
        BuiltinControlProcedure(window, EditReplaceSelection, TRUE,
            reinterpret_cast<LPARAM>(pasted.c_str()));
        return 0;
    }
    if (controlKind == BuiltinControlKind::Edit && message == EditGetHandle)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed ||
            (window->style & GuestAbi::EsMultiline) == 0)
            return 0;
        if (!window->editTextHandle)
        {
            const size_t characters = MaximumBuiltinControlTextLength + 1;
            HLOCAL handle = BridgeLocalAlloc(
                LMEM_MOVEABLE | LMEM_ZEROINIT,
                characters * sizeof(wchar_t));
            if (!handle) return 0;
            auto* destination = static_cast<wchar_t*>(BridgeLocalLock(handle));
            if (!destination)
            {
                BridgeLocalFree(handle);
                return 0;
            }
            const size_t copied = (std::min)(window->title.size(), characters - 1);
            if (copied)
                memcpy(destination, window->title.data(), copied * sizeof(wchar_t));
            destination[copied] = L'\0';
            BridgeLocalUnlock(handle);
            window->editTextHandle = handle;
        }
        RuntimeDiagnostics::Record(L"EDIT: EM_GETHANDLE returned a virtual local buffer.");
        return reinterpret_cast<LRESULT>(window->editTextHandle);
    }
    if (controlKind == BuiltinControlKind::Edit && message == EditSetHandle)
    {
        HLOCAL handle = reinterpret_cast<HLOCAL>(wParam);
        if (!handle) return 0;
        const SIZE_T bytes = BridgeLocalSize(handle);
        auto* source = static_cast<const wchar_t*>(BridgeLocalLock(handle));
        if (!source || bytes < sizeof(wchar_t)) return 0;
        const size_t capacity = bytes / sizeof(wchar_t);
        size_t length = 0;
        while (length < capacity && source[length]) ++length;
        std::wstring text(source, length);
        BridgeLocalUnlock(handle);
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed ||
                (window->style & GuestAbi::EsMultiline) == 0)
                return 0;
            window->editTextHandle = handle;
            window->title = std::move(text);
            window->editCaret = 0;
            window->editSelectionAnchor = 0;
            window->editSelectionEnd = 0;
            window->editFirstVisibleCharacter = 0;
            window->editFirstVisibleLine = 0;
            window->editHorizontalOffset = 0;
        }
        invalidate();
        return 0;
    }
    if (textEditor && message == EditGetSelection)
    {
        size_t start = 0;
        size_t end = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            start = (std::min)(window->editSelectionAnchor, window->editSelectionEnd);
            end = (std::max)(window->editSelectionAnchor, window->editSelectionEnd);
        }
        const DWORD start32 = static_cast<DWORD>((std::min)(start,
            static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
        const DWORD end32 = static_cast<DWORD>((std::min)(end,
            static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
        if (wParam) TryWriteGuestValue(reinterpret_cast<DWORD*>(wParam), start32);
        if (lParam) TryWriteGuestValue(reinterpret_cast<DWORD*>(lParam), end32);
        return MAKELONG(static_cast<WORD>((std::min)(start32,
            static_cast<DWORD>(0xffff))),
            static_cast<WORD>((std::min)(end32, static_cast<DWORD>(0xffff))));
    }
    if (textEditor && message == EditSetSelection)
    {
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const size_t length = window->title.size();
            const LONG requestedStart = static_cast<LONG>(wParam);
            const LONG requestedEnd = static_cast<LONG>(lParam);
            if (requestedStart == -1)
            {
                window->editSelectionAnchor = window->editCaret;
                window->editSelectionEnd = window->editCaret;
            }
            else
            {
                const size_t start = (std::min)(static_cast<size_t>((std::max)(0L, requestedStart)), length);
                const size_t end = requestedEnd == -1
                    ? length
                    : (std::min)(static_cast<size_t>((std::max)(0L, requestedEnd)), length);
                window->editSelectionAnchor = start;
                window->editSelectionEnd = end;
                window->editCaret = end;
            }
        }
        invalidate();
        return 0;
    }
    if (textEditor && (message == EditGetLineCount || message == EditLineIndex ||
        message == EditLineLength || message == EditGetLine ||
        message == EditLineFromCharacter || message == EditGetFirstVisibleLine))
    {
        std::wstring text;
        size_t caret = 0;
        size_t firstVisibleLine = 0;
        int characterWidth = GuestMetrics::TextWidth;
        int availableWidth = 1;
        bool wrap = false;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed) return 0;
            text = window->title;
            caret = (std::min)(window->editCaret, text.size());
            firstVisibleLine = window->editFirstVisibleLine;
            characterWidth = (std::max)(1, window->controlTextWidth);
            availableWidth = (std::max)(1, window->surface.Width() - 4 -
                ((window->style & 0x00200000u /* WS_VSCROLL */) != 0
                    ? GuestMetrics::ScrollBarExtent : 0));
            wrap = controlKind == BuiltinControlKind::Edit &&
                (window->style & GuestAbi::EsMultiline) != 0 &&
                (window->style & GuestAbi::EsAutoHScroll) == 0 &&
                (window->style & 0x00100000u /* WS_HSCROLL */) == 0;
        }
        const auto lines = BuildEditVisualLines(text, wrap, availableWidth,
            [characterWidth](const wchar_t*, size_t count)
        {
            return static_cast<int>((std::min)(count, static_cast<size_t>(
                (std::numeric_limits<int>::max)() / characterWidth))) * characterWidth;
        });

        if (message == EditGetLineCount)
            return static_cast<LRESULT>((std::min)(lines.size(), static_cast<size_t>(
                (std::numeric_limits<LRESULT>::max)())));
        if (message == EditGetFirstVisibleLine)
            return static_cast<LRESULT>((std::min)(firstVisibleLine, lines.size() - 1));

        if (message == EditLineIndex)
        {
            const LRESULT requested = static_cast<LRESULT>(wParam);
            const size_t line = requested < 0
                ? EditLineForPosition(lines, caret)
                : static_cast<size_t>(requested);
            return line < lines.size() ? static_cast<LRESULT>(lines[line].start) : -1;
        }

        const LRESULT requestedCharacter = static_cast<LRESULT>(wParam);
        const size_t character = requestedCharacter < 0
            ? caret
            : (std::min)(static_cast<size_t>(requestedCharacter), text.size());
        const size_t line = EditLineForPosition(lines, character);
        if (message == EditLineFromCharacter)
            return static_cast<LRESULT>(line);
        if (message == EditLineLength)
            return static_cast<LRESULT>(lines[line].end - lines[line].start);

        if (message == EditGetLine)
        {
            WCHAR* destination = reinterpret_cast<WCHAR*>(lParam);
            WCHAR capacityValue = 0;
            if (!destination || !TryReadGuestValue(destination, &capacityValue) ||
                capacityValue == 0)
                return 0;
            const WORD capacity = static_cast<WORD>(capacityValue);
            const size_t requestedLine = static_cast<size_t>(wParam);
            if (requestedLine >= lines.size()) return 0;
            const EditVisualLine& source = lines[requestedLine];
            const size_t copied = (std::min)(source.end - source.start,
                static_cast<size_t>(capacity));
            for (size_t index = 0; index < copied; ++index)
            {
                const WCHAR characterValue = text[source.start + index];
                if (!TryWriteGuestValue(destination + index, characterValue)) return 0;
            }
            return static_cast<LRESULT>(copied);
        }
    }
    if (textEditor && message == EditReplaceSelection)
    {
        std::wstring replacement;
        if (lParam && !TryReadGuestWideString(reinterpret_cast<LPCWSTR>(lParam), &replacement))
            return FALSE;
        bool changed = false;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed || (window->style & GuestAbi::EsReadOnly) != 0)
                return FALSE;
            size_t start = (std::min)(window->editSelectionAnchor, window->editSelectionEnd);
            size_t end = (std::max)(window->editSelectionAnchor, window->editSelectionEnd);
            start = (std::min)(start, window->title.size());
            end = (std::min)(end, window->title.size());
            const size_t capacity = window->editTextLimit > window->title.size() - (end - start)
                ? window->editTextLimit - (window->title.size() - (end - start))
                : 0;
            if (replacement.size() > capacity) replacement.resize(capacity);
            window->title.replace(start, end - start, replacement);
            window->editCaret = start + replacement.size();
            window->editSelectionAnchor = window->editCaret;
            window->editSelectionEnd = window->editCaret;
            changed = end != start || !replacement.empty();
        }
        if (changed)
        {
            if (controlKind == BuiltinControlKind::Edit) syncEditHandleFromTitle();
            invalidate();
            notifyParent(GuestAbi::EnChange);
        }
        return TRUE;
    }
    if (textEditor && message == EditLimitText)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        window->editTextLimit = wParam == 0
            ? MaximumBuiltinControlTextLength
            : (std::min)(static_cast<size_t>(wParam), MaximumBuiltinControlTextLength);
        return TRUE;
    }
    if (textEditor && message == EditGetLimitText)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        return static_cast<LRESULT>(window->editTextLimit);
    }
    if (controlKind == BuiltinControlKind::Edit &&
        message == EditSetPasswordCharacter)
    {
        {
            std::lock_guard<std::mutex> guard(window->lock);
            window->editPasswordCharacter = static_cast<wchar_t>(wParam);
        }
        invalidate();
        return 0;
    }
    if (controlKind == BuiltinControlKind::Edit &&
        message == EditGetPasswordCharacter)
    {
        std::lock_guard<std::mutex> guard(window->lock);
        return static_cast<LRESULT>(window->editPasswordCharacter);
    }
    if (textEditor && message == EditSetReadOnly)
    {
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (wParam) window->style |= GuestAbi::EsReadOnly;
            else window->style &= ~GuestAbi::EsReadOnly;
        }
        invalidate();
        return TRUE;
    }

    if (controlKind == BuiltinControlKind::Rebar &&
        (message == GuestAbi::WmCommand || message == GuestAbi::WmNotify))
    {
        HWND parent = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            parent = window->parent;
        }
        if (parent)
        {
            // ReBar is a container. Forward child control notifications to
            // the panel that owns the address bar, as native comctl32 does.
            return SendGuestMessage(parent, message, wParam, lParam, nullptr);
        }
        return 0;
    }

    const bool choiceControl = controlKind == BuiltinControlKind::ListBox ||
        controlKind == BuiltinControlKind::ComboBox;
    const bool listBox = controlKind == BuiltinControlKind::ListBox;
    const bool comboBox = controlKind == BuiltinControlKind::ComboBox;
    if (choiceControl)
    {
        if (comboBox && (message == ComboBoxExInsertItemA || message == ComboBoxExSetItemA || message == ComboBoxExGetItemA))
        {
            const UINT wide = message == ComboBoxExInsertItemA ? ComboBoxExInsertItemW :
                message == ComboBoxExSetItemA ? ComboBoxExSetItemW : ComboBoxExGetItemW;
            return DispatchAnsiControlItem<GuestComboBoxExItemW>(lParam, 1,
                message == ComboBoxExGetItemA ? AnsiControlText::Output : AnsiControlText::Input,
                message == ComboBoxExInsertItemA ? -1 : FALSE,
                [&](LPARAM item) { return BuiltinControlProcedure(window, wide, wParam, item); });
        }
        if (comboBox && message == ComboBoxShowDropDown)
        {
            const bool requested = wParam != 0;
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed) return FALSE;
                changed = window->comboDropped != requested;
                window->comboDropped = requested;
            }
            if (changed)
            {
                invalidate();
                notifyParent(requested ? ComboNotificationDropDown : ComboNotificationCloseUp);
            }
            return TRUE;
        }
        if (comboBox && message == ComboBoxGetDroppedState)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->comboDropped ? TRUE : FALSE;
        }
        if (comboBox && message == ComboBoxSetDroppedWidth)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const int previous = window->comboDroppedWidth;
            window->comboDroppedWidth = SetWindowPosExtent(static_cast<int>((std::min)(wParam,
                static_cast<WPARAM>((std::numeric_limits<int>::max)()))));
            return previous;
        }
        if (comboBox && message == ComboBoxGetDroppedControlRect)
        {
            RECT rect = {};
            if (!GetGuestWindowRect(window->handle, &rect, nullptr)) return FALSE;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->comboDroppedWidth > rect.right - rect.left)
                {
                    rect.right = SaturatingAdd(rect.left, window->comboDroppedWidth);
                }
            }
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), rect) ? TRUE : FALSE;
        }
        if (comboBox && (message == ComboBoxExInsertItemW || message == ComboBoxExSetItemW ||
            message == ComboBoxExGetItemW || message == ComboBoxExSetImageList ||
            message == ComboBoxExGetImageList || message == ComboBoxExGetComboControl ||
            message == ComboBoxExGetEditControl))
        {
            if (message == ComboBoxExSetImageList)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const HANDLE previous = window->comboBoxExImageList;
                window->comboBoxExImageList = reinterpret_cast<HANDLE>(lParam);
                return reinterpret_cast<LRESULT>(previous);
            }
            if (message == ComboBoxExGetImageList)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                return reinterpret_cast<LRESULT>(window->comboBoxExImageList);
            }
            if (message == ComboBoxExGetComboControl || message == ComboBoxExGetEditControl)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const HWND child = message == ComboBoxExGetComboControl
                    ? window->comboBoxExCombo : window->comboBoxExEdit;
                return reinterpret_cast<LRESULT>(child);
            }

            GuestComboBoxExItemW item = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestComboBoxExItemW*>(lParam), &item) ||
                item.item < -1)
            {
                return message == ComboBoxExInsertItemW ? -1 : FALSE;
            }

            if (message == ComboBoxExGetItemW)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (item.item == -1)
                {
                    if ((item.mask & 0x00000001u) != 0)
                        return TryWriteGuestWideString(item.text,
                            static_cast<size_t>((std::max)(0, item.textCapacity)),
                            window->title, nullptr) ? TRUE : FALSE;
                    return TRUE;
                }
                if (static_cast<size_t>(item.item) >= window->choiceItems.size())
                {
                    return FALSE;
                }
                if ((item.mask & 0x00000001u) != 0)
                {
                    TryWriteGuestWideString(item.text, static_cast<size_t>((std::max)(0, item.textCapacity)),
                        window->choiceItems[static_cast<size_t>(item.item)], nullptr);
                }
                return TRUE;
            }

            std::wstring caption;
            if ((item.mask & 0x00000001u) != 0 && !TryReadGuestWideString(item.text, &caption))
            {
                return message == ComboBoxExInsertItemW ? -1 : FALSE;
            }
            int result = -1;
            std::vector<std::wstring> mirroredItems;
            int mirroredSelection = -1;
            std::wstring mirroredText;
            HWND mirroredCombo = nullptr;
            HWND mirroredEdit = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed)
                {
                    return message == ComboBoxExInsertItemW ? -1 : FALSE;
                }
                if (message == ComboBoxExInsertItemW)
                {
                    // CBEM_INSERTITEM documents iItem == -1 as append. This is
                    // the normal path used by address/history ComboBoxEx
                    // controls and must not be treated as an invalid index.
                    const size_t insertion = item.item == -1
                        ? window->choiceItems.size()
                        : (std::min)(static_cast<size_t>(item.item),
                            window->choiceItems.size());
                    window->choiceItems.insert(window->choiceItems.begin() + insertion, std::move(caption));
                    result = static_cast<int>(insertion);
                    if (window->selectedChoice < 0)
                    {
                        window->selectedChoice = result;
                        window->title = window->choiceItems[insertion];
                    }
                }
                else if (item.item == -1)
                {
                    // ComboBoxEx reserves -1 for the edit field rather than
                    // an entry in the drop-down list (ReactOS COMBOEX_SetItemW).
                    if ((item.mask & 0x00000001u) != 0)
                        window->title = std::move(caption);
                    result = TRUE;
                }
                else if (static_cast<size_t>(item.item) < window->choiceItems.size())
                {
                    if ((item.mask & 0x00000001u) != 0)
                    {
                        window->choiceItems[static_cast<size_t>(item.item)] = std::move(caption);
                        if (window->selectedChoice == item.item)
                        {
                            window->title = window->choiceItems[static_cast<size_t>(item.item)];
                        }
                    }
                    result = TRUE;
                }
                if (result >= 0)
                {
                    mirroredItems = window->choiceItems;
                    mirroredSelection = window->selectedChoice;
                    mirroredText = window->title;
                    mirroredCombo = window->comboBoxExCombo;
                    mirroredEdit = window->comboBoxExEdit;
                }
            }
            if (result >= 0)
            {
                if (const auto comboRecord = FindWindow(mirroredCombo))
                {
                    std::lock_guard<std::mutex> guard(comboRecord->lock);
                    if (!comboRecord->destroyed)
                    {
                        comboRecord->choiceItems = mirroredItems;
                        comboRecord->selectedChoice = mirroredSelection;
                        comboRecord->title = mirroredText;
                    }
                }
                if (const auto editRecord = FindWindow(mirroredEdit))
                {
                    std::lock_guard<std::mutex> guard(editRecord->lock);
                    if (!editRecord->destroyed)
                    {
                        editRecord->title = mirroredText;
                        editRecord->editCaret = mirroredText.size();
                        editRecord->editSelectionAnchor = editRecord->editCaret;
                        editRecord->editSelectionEnd = editRecord->editCaret;
                    }
                }
                if (mirroredCombo) InvalidateGuestRect(mirroredCombo, nullptr, TRUE, nullptr);
                if (mirroredEdit) InvalidateGuestRect(mirroredEdit, nullptr, TRUE, nullptr);
                InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            }
            return result;
        }
        const bool add = (listBox && message == ListBoxAddString) || (comboBox && message == ComboBoxAddString);
        const bool insert = listBox && message == ListBoxInsertString;
        const bool reset = (listBox && message == ListBoxResetContent) || (comboBox && message == ComboBoxResetContent);
        const bool setSelection = (listBox && message == ListBoxSetCurrentSelection) || (comboBox && message == ComboBoxSetCurrentSelection);
        const bool getSelection = (listBox && message == ListBoxGetCurrentSelection) || (comboBox && message == ComboBoxGetCurrentSelection);
        const bool getCount = (listBox && message == ListBoxGetCount) || (comboBox && message == ComboBoxGetCount);
        const bool getText = (listBox && message == ListBoxGetText) || (comboBox && message == ComboBoxGetText);
        const bool remove = listBox && message == ListBoxDeleteString;

        if (add || insert)
        {
            const LPCWSTR source = reinterpret_cast<LPCWSTR>(lParam);
            if (!source) return -1;
            size_t length = 0;
            while (length < MaximumBuiltinControlTextLength && source[length] != L'\0') ++length;
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed) return -1;
            const size_t requested = insert && static_cast<INT_PTR>(wParam) >= 0 ? static_cast<size_t>(wParam) : window->choiceItems.size();
            const size_t position = (std::min)(requested, window->choiceItems.size());
            window->choiceItems.insert(window->choiceItems.begin() + position, std::wstring(source, length));
            if (window->selectedChoice >= static_cast<int>(position)) ++window->selectedChoice;
            if (window->selectedChoice < 0) window->title = window->choiceItems.front();
            return static_cast<LRESULT>(position);
        }
        if (reset)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->choiceItems.clear();
                window->selectedChoice = -1;
                window->title.clear();
            }
            invalidate();
            return 0;
        }
        if (remove)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const INT_PTR index = static_cast<INT_PTR>(wParam);
            if (index < 0 || static_cast<size_t>(index) >= window->choiceItems.size()) return -1;
            window->choiceItems.erase(window->choiceItems.begin() + index);
            if (window->selectedChoice >= static_cast<int>(window->choiceItems.size())) window->selectedChoice = -1;
            return static_cast<LRESULT>(window->choiceItems.size());
        }
        if (setSelection)
        {
            const INT_PTR index = static_cast<INT_PTR>(wParam);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                // Win32 accepts -1 to clear the current selection.  Do not
                // cast it to size_t before testing it.
                if (index < -1 || (index >= 0 &&
                    static_cast<size_t>(index) >= window->choiceItems.size()))
                    return -1;
                window->selectedChoice = static_cast<int>(index);
                window->title = index >= 0
                    ? window->choiceItems[static_cast<size_t>(index)]
                    : std::wstring();
            }
            invalidate();
            return static_cast<LRESULT>(index);
        }
        if (getSelection)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->selectedChoice;
        }
        if (getCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->choiceItems.size());
        }
        if (getText)
        {
            LPWSTR destination = reinterpret_cast<LPWSTR>(lParam);
            std::lock_guard<std::mutex> guard(window->lock);
            const INT_PTR index = static_cast<INT_PTR>(wParam);
            if (!destination || index < 0 || static_cast<size_t>(index) >= window->choiceItems.size()) return -1;
            const auto& value = window->choiceItems[static_cast<size_t>(index)];
            memcpy(destination, value.c_str(), (value.size() + 1) * sizeof(wchar_t));
            return static_cast<LRESULT>(value.size());
        }
    }
    if (controlKind == BuiltinControlKind::ScrollBar)
    {
        if (message == 0x00e4u) // SBM_ENABLE_ARROWS
            return EnableGuestScrollBar(window->handle, 2, static_cast<UINT>(wParam), nullptr);
        if (message == ScrollBarSetPosition)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const int previous = window->scrollPosition;
            window->scrollPosition = static_cast<int>(wParam);
            return previous;
        }
        if (message == ScrollBarGetPosition)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->scrollPosition;
        }
    }

    if (controlKind == BuiltinControlKind::ListView)
    {
        if (message == ListViewGetHeader) return reinterpret_cast<LRESULT>(EnsureListViewHeader(window));
        if (message == GuestAbi::WmSize)
        {
            SyncListViewHeader(window, true);
            return 0;
        }
        if (message == GuestAbi::WmNotify)
        {
            GuestHeaderNotification header{};
            if (!TryReadGuestValue(reinterpret_cast<const GuestNotifyHeader*>(lParam), &header.header) ||
                header.header.code != HeaderNotifyItemClickW ||
                !TryReadGuestValue(reinterpret_cast<const GuestHeaderNotification*>(lParam), &header)) return 0;
            HWND parent = nullptr;
            GuestListViewNotification notification{};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (header.header.from != window->listViewHeader || (window->style & ListViewStyleNoSortHeader)) return 0;
                parent = window->parent;
                notification.header = {window->handle, window->controlId, ListViewNotifyColumnClick};
                notification.item = -1;
                notification.subItem = header.item;
            }
            return parent ? SendGuestMessage(parent, GuestAbi::WmNotify, notification.header.identifier,
                reinterpret_cast<LPARAM>(&notification), nullptr) : 0;
        }
        UINT wide = 0;
        switch (message)
        {
        case ListViewGetItemA: wide = ListViewGetItemW; break;
        case ListViewSetItemA: wide = ListViewSetItemW; break;
        case ListViewInsertItemA: wide = ListViewInsertItemW; break;
        case ListViewGetItemTextA: wide = ListViewGetItemTextW; break;
        case ListViewSetItemTextA: wide = ListViewSetItemTextW; break;
        }
        if (wide)
        {
            const auto direction = message == ListViewGetItemTextA ? AnsiControlText::OutputLength :
                message == ListViewGetItemA ? AnsiControlText::Output : AnsiControlText::Input;
            return DispatchAnsiControlItem<GuestListViewItemW>(lParam, message == ListViewSetItemTextA ? 0 : ListViewItemText,
                direction, message == ListViewInsertItemA ? -1 : FALSE,
                [&](LPARAM item) { return BuiltinControlProcedure(window, wide, wParam, item); });
        }
        if (message == ListViewGetColumnA || message == ListViewSetColumnA || message == ListViewInsertColumnA)
        {
            const UINT columnMessage = message == ListViewGetColumnA ? ListViewGetColumnW :
                message == ListViewSetColumnA ? ListViewSetColumnW : ListViewInsertColumnW;
            return DispatchAnsiControlItem<GuestListViewColumnW>(lParam, ListViewColumnText,
                message == ListViewGetColumnA ? AnsiControlText::Output : AnsiControlText::Input,
                message == ListViewInsertColumnA ? -1 : FALSE,
                [&](LPARAM item) { return BuiltinControlProcedure(window, columnMessage, wParam, item); });
        }
        if (message == ListViewGetStringWidthA)
        {
            std::wstring text;
            if (!TryReadBuiltinAnsiString(reinterpret_cast<LPCSTR>(lParam), text)) return 0;
            return BuiltinControlProcedure(window, ListViewGetStringWidthW, wParam, reinterpret_cast<LPARAM>(text.c_str()));
        }
        if (message == ListViewEditLabelA)
            return BuiltinControlProcedure(window, ListViewEditLabelW, wParam, lParam);
        if (message == ListViewGetEditControl)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->listViewEditItem >= 0
                ? reinterpret_cast<LRESULT>(window->handle) : 0;
        }
        if (message == ListViewEditLabelW)
        {
            const int item = static_cast<int>(wParam);
            HWND parent = nullptr;
            HWND handle = nullptr;
            UINT_PTR controlId = 0;
            LPARAM itemData = 0;
            bool notifyUnicode = true;
            std::wstring text;
            std::uint64_t callbackId = 0;
            bool ownerData = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || item < 0 ||
                    static_cast<size_t>(item) >= window->listViewItems.size())
                    return 0;
                parent = window->parent;
                handle = window->handle;
                controlId = window->controlId;
                notifyUnicode = window->commonControlUnicode;
                ownerData = (window->style & ListViewStyleOwnerData) != 0;
                const auto& row = window->listViewItems[static_cast<size_t>(item)];
                if (!row.empty())
                {
                    text = row[0].text;
                    callbackId = row[0].callbackId;
                }
                if (static_cast<size_t>(item) < window->listViewItemData.size())
                    itemData = window->listViewItemData[static_cast<size_t>(item)];
            }
            if (ownerData || callbackId) RequestListViewText(window, item, 0, callbackId, text);
            GuestListViewDisplayInfoW notification = {};
            notification.header.from = handle;
            notification.header.identifier = controlId;
            notification.header.code = ListViewNotifyBeginLabelEditW;
            notification.item.mask = ListViewItemText | ListViewItemParam;
            notification.item.item = item;
            notification.item.text = text.empty() ? nullptr : const_cast<LPWSTR>(text.c_str());
            notification.item.textCapacity = static_cast<int>(text.size() + 1);
            notification.item.itemData = itemData;
            if (parent && NotifyListViewDisplayInfo(notifyUnicode, notification, nullptr, [&](LPARAM info)
                { return SendGuestMessage(parent, GuestAbi::WmNotify, static_cast<WPARAM>(controlId), info, nullptr); }))
                return 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed) return 0;
                window->listViewEditItem = item;
                window->listViewEditText = text;
                window->listViewEditCaret = text.size();
            }
            SetGuestFocus(handle, nullptr);
            InvalidateGuestRect(handle, nullptr, TRUE, nullptr);
            RuntimeDiagnostics::Record(L"LISTVIEW: began in-place label editing for row " +
                std::to_wstring(item) + L".");
            return reinterpret_cast<LRESULT>(handle);
        }
        if (message == ListViewGetItemCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->listViewItems.size());
        }
        if (message == ListViewDeleteAllItems)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->listViewItems.clear();
                window->listViewItemData.clear();
                window->listViewItemStates.clear();
                window->listViewItemImages.clear();
                window->listViewSelectedItem = -1;
                window->listViewSelectionMark = -1;
                window->listViewTopItem = 0;
                window->listViewPressedItem = -1;
                window->listViewEditItem = -1;
                window->listViewEditText.clear();
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewDeleteItem)
        {
            const int item = static_cast<int>(wParam);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (item < 0 || static_cast<size_t>(item) >= window->listViewItems.size())
                {
                    return FALSE;
                }
                window->listViewItems.erase(window->listViewItems.begin() + item);
                if (window->listViewEditItem == item)
                {
                    window->listViewEditItem = -1;
                    window->listViewEditText.clear();
                }
                else if (window->listViewEditItem > item)
                    --window->listViewEditItem;
                if (static_cast<size_t>(item) < window->listViewItemData.size())
                {
                    window->listViewItemData.erase(window->listViewItemData.begin() + item);
                }
                if (static_cast<size_t>(item) < window->listViewItemStates.size())
                {
                    window->listViewItemStates.erase(window->listViewItemStates.begin() + item);
                }
                if (static_cast<size_t>(item) < window->listViewItemImages.size())
                {
                    window->listViewItemImages.erase(window->listViewItemImages.begin() + item);
                }
                if (window->listViewSelectedItem == item)
                {
                    window->listViewSelectedItem = -1;
                }
                else if (window->listViewSelectedItem > item)
                {
                    --window->listViewSelectedItem;
                }
                if (window->listViewSelectionMark == item)
                {
                    window->listViewSelectionMark = -1;
                }
                else if (window->listViewSelectionMark > item)
                {
                    --window->listViewSelectionMark;
                }
                window->listViewTopItem = (std::min)(window->listViewTopItem,
                    (std::max)(0, static_cast<int>(window->listViewItems.size()) - 1));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewDeleteColumn)
        {
            const int column = static_cast<int>(wParam);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (column < 0 || static_cast<size_t>(column) >= window->listViewColumns.size())
                {
                    return FALSE;
                }
                window->listViewColumns.erase(window->listViewColumns.begin() + column);
                window->listViewColumnWidths.erase(window->listViewColumnWidths.begin() + column);
                window->listViewColumnFormats.erase(window->listViewColumnFormats.begin() + column);
                window->listViewColumnSubItems.erase(window->listViewColumnSubItems.begin() + column);
                window->listViewColumnImages.erase(window->listViewColumnImages.begin() + column);
                window->listViewHeaderExtraFormats.erase(window->listViewHeaderExtraFormats.begin() + column);
                window->listViewHeaderItemData.erase(window->listViewHeaderItemData.begin() + column);
                const int deletedOrder = window->listViewColumnOrders[static_cast<size_t>(column)];
                window->listViewColumnOrders.erase(window->listViewColumnOrders.begin() + column);
                for (auto& position : window->listViewColumnOrders)
                    if (position > deletedOrder) --position;
                ++window->listViewColumnRevision;
                for (auto& row : window->listViewItems)
                {
                    if (static_cast<size_t>(column) < row.size())
                    {
                        row.erase(row.begin() + column);
                    }
                }
            }
            SyncListViewHeader(window);
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewGetSelectedCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(std::count_if(
                window->listViewItemStates.begin(),
                window->listViewItemStates.end(),
                [](UINT state) { return (state & ListViewStateSelected) != 0; }));
        }
        if (message == ListViewGetSelectionMark)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->listViewSelectionMark;
        }
        if (message == ListViewSetSelectionMark)
        {
            const int requested = static_cast<int>(lParam);
            std::lock_guard<std::mutex> guard(window->lock);
            const int previous = window->listViewSelectionMark;
            window->listViewSelectionMark = requested >= 0 &&
                static_cast<size_t>(requested) < window->listViewItems.size()
                ? requested
                : -1;
            return previous;
        }
        if (message == ListViewGetNextItem)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const UINT requestedState = static_cast<UINT>(lParam) &
                (ListViewStateFocused | ListViewStateSelected);
            const int first = static_cast<int>(wParam) + 1;
            for (int item = (std::max)(0, first);
                static_cast<size_t>(item) < window->listViewItemStates.size(); ++item)
            {
                const UINT state = window->listViewItemStates[static_cast<size_t>(item)];
                if (requestedState == 0 || (state & requestedState) == requestedState)
                {
                    return item;
                }
            }
            return -1;
        }
        if (message == ListViewGetItemTextW || message == ListViewGetItemW)
        {
            const auto guestItem = reinterpret_cast<GuestListViewItemW*>(lParam);
            GuestListViewItemW request = {};
            if (!TryReadGuestValue(guestItem, &request))
            {
                return message == ListViewGetItemTextW ? 0 : FALSE;
            }
            const int item = message == ListViewGetItemTextW ? static_cast<int>(wParam) : request.item;
            const int subItem = request.subItem;
            std::wstring text;
            UINT itemState = 0;
            LPARAM itemData = 0;
            int itemImage = -1;
            std::uint64_t callbackId = 0;
            bool ownerData = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (item < 0 || subItem < 0 || static_cast<size_t>(item) >= window->listViewItems.size())
                {
                    return message == ListViewGetItemTextW ? 0 : FALSE;
                }
                ownerData = (window->style & ListViewStyleOwnerData) != 0;
                if (ownerData && message == ListViewGetItemTextW) return 0;
                const auto& row = window->listViewItems[static_cast<size_t>(item)];
                if (static_cast<size_t>(subItem) < row.size())
                {
                    const auto& cell = row[static_cast<size_t>(subItem)];
                    text = cell.text;
                    callbackId = cell.callbackId;
                }
                if (static_cast<size_t>(item) < window->listViewItemStates.size())
                {
                    itemState = window->listViewItemStates[static_cast<size_t>(item)];
                }
                if (!ownerData && static_cast<size_t>(item) < window->listViewItemData.size())
                {
                    itemData = window->listViewItemData[static_cast<size_t>(item)];
                }
                if (static_cast<size_t>(item) < window->listViewItemImages.size())
                {
                    itemImage = window->listViewItemImages[static_cast<size_t>(item)];
                }
            }
            size_t copied = 0;
            if ((request.mask & ListViewItemText) != 0 || message == ListViewGetItemTextW)
            {
                const bool needsCallback = ownerData || callbackId != 0;
                if (needsCallback && (request.mask & ListViewNoRecompute) && message == ListViewGetItemW)
                    request.text = reinterpret_cast<LPWSTR>((std::numeric_limits<ULONG_PTR>::max)());
                else
                {
                    if (needsCallback) RequestListViewText(window, item, subItem, callbackId, text);
                    if (!TryWriteGuestWideString(request.text, (std::max)(0, request.textCapacity), text, &copied))
                        return message == ListViewGetItemTextW ? 0 : FALSE;
                }
            }
            if (message == ListViewGetItemW)
            {
                if ((request.mask & ListViewItemState) != 0)
                {
                    request.state = itemState & request.stateMask;
                }
                if ((request.mask & ListViewItemParam) != 0)
                {
                    request.itemData = itemData;
                }
                if ((request.mask & ListViewItemImage) != 0)
                {
                    request.image = itemImage;
                }
                if (!TryWriteGuestValue(guestItem, request))
                {
                    return FALSE;
                }
                return TRUE;
            }
            return static_cast<LRESULT>(copied);
        }
        if (message == ListViewGetBackgroundColor)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->listViewBackgroundColor);
        }
        if (message == ListViewGetTextColor)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->listViewTextColor);
        }
        if (message == ListViewGetTextBackgroundColor)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->listViewTextBackgroundColor);
        }
        if (message == ListViewSetBackgroundColor ||
            message == ListViewSetTextColor ||
            message == ListViewSetTextBackgroundColor)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const COLORREF color = static_cast<COLORREF>(lParam);
                if (message == ListViewSetBackgroundColor)
                {
                    window->listViewBackgroundColor = color;
                }
                else if (message == ListViewSetTextColor)
                {
                    window->listViewTextColor = color;
                }
                else
                {
                    window->listViewTextBackgroundColor = color;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewSetImageList)
        {
            const size_t imageList = static_cast<size_t>(wParam);
            if (imageList >= _countof(window->listViewImageLists))
            {
                return 0;
            }
            HANDLE previous = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->listViewImageLists[imageList];
                window->listViewImageLists[imageList] = reinterpret_cast<HANDLE>(lParam);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == ListViewGetImageList)
        {
            const size_t imageList = static_cast<size_t>(wParam);
            std::lock_guard<std::mutex> guard(window->lock);
            return imageList < _countof(window->listViewImageLists)
                ? reinterpret_cast<LRESULT>(window->listViewImageLists[imageList])
                : 0;
        }
        if (message == ListViewSetColumnOrderArray || message == ListViewGetColumnOrderArray)
        {
            const size_t count = static_cast<size_t>(wParam);
            auto values = reinterpret_cast<int*>(lParam);
            if (!values || count > 256)
            {
                return FALSE;
            }
            std::vector<int> order(count);
            if (message == ListViewSetColumnOrderArray)
            {
                for (size_t position = 0; position < count; ++position)
                {
                    if (!TryReadGuestValue(values + position, &order[position]) ||
                        order[position] < 0 || static_cast<size_t>(order[position]) >= count)
                    {
                        return FALSE;
                    }
                }
                std::vector<bool> seen(count, false);
                for (const int column : order)
                {
                    if (seen[static_cast<size_t>(column)])
                    {
                        return FALSE;
                    }
                    seen[static_cast<size_t>(column)] = true;
                }
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (count != window->listViewColumns.size())
                    {
                        return FALSE;
                    }
                    for (size_t position = 0; position < count; ++position)
                    {
                        window->listViewColumnOrders[static_cast<size_t>(order[position])] =
                            static_cast<int>(position);
                    }
                    ++window->listViewColumnRevision;
                }
                SyncListViewHeader(window);
                InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
                return TRUE;
            }

            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (count != window->listViewColumns.size())
                {
                    return FALSE;
                }
                for (size_t column = 0; column < count; ++column)
                {
                    const int position = window->listViewColumnOrders[column];
                    if (position < 0 || static_cast<size_t>(position) >= count)
                    {
                        return FALSE;
                    }
                    order[static_cast<size_t>(position)] = static_cast<int>(column);
                }
            }
            for (size_t position = 0; position < count; ++position)
            {
                if (!TryWriteGuestValue(values + position, order[position]))
                {
                    return FALSE;
                }
            }
            return TRUE;
        }
        if (message == ListViewGetCallbackMask)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->listViewCallbackMask;
        }
        if (message == ListViewSetCallbackMask)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            window->listViewCallbackMask = static_cast<UINT>(wParam);
            return TRUE;
        }
        if (message == ListViewSetExtendedStyle)
        {
            UINT previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->listViewExtendedStyle;
                const UINT mask = static_cast<UINT>(wParam);
                const UINT requested = static_cast<UINT>(lParam);
                window->listViewExtendedStyle = mask == 0
                    ? requested
                    : ((window->listViewExtendedStyle & ~mask) | (requested & mask));
                if ((window->listViewExtendedStyle & ListViewExtendedCheckBoxes) != 0 &&
                    (previous & ListViewExtendedCheckBoxes) == 0)
                {
                    for (UINT& state : window->listViewItemStates)
                        if ((state & ListViewStateImageMask) == 0) state |= 0x1000;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == ListViewGetTopIndex)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->listViewTopItem;
        }
        if (message == ListViewGetCountPerPage)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const int height = (std::max)(0, static_cast<int>(window->bounds.bottom - window->bounds.top));
            return (std::max)(0,
                (height - window->listViewHeaderHeight) /
                    window->listViewRowHeight);
        }
        if (message == ListViewGetStringWidthW)
        {
            std::wstring text;
            if (!TryReadGuestWideString(reinterpret_cast<LPCWSTR>(lParam), &text))
            {
                return 0;
            }
            return MeasureControlText(window, text);
        }
        if (message == ListViewGetItemRect || message == ListViewGetSubItemRect)
        {
            RECT result = {};
            if (!TryReadGuestValue(reinterpret_cast<const RECT*>(lParam), &result))
            {
                return FALSE;
            }
            const int item = static_cast<int>(wParam);
            int topItem = 0;
            int clientWidth = 0;
            int headerHeight = GuestMetrics::ListViewHeaderHeight;
            int rowHeight = GuestMetrics::TextHeight;
            size_t itemCount = 0;
            std::vector<int> widths;
            std::vector<int> orders;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                topItem = window->listViewTopItem;
                clientWidth = window->surface.Width();
                headerHeight = window->listViewHeaderHeight;
                rowHeight = window->listViewRowHeight;
                itemCount = window->listViewItems.size();
                widths = window->listViewColumnWidths;
                orders = window->listViewColumnOrders;
            }
            if (item < 0 || static_cast<size_t>(item) >= itemCount)
            {
                return FALSE;
            }

            const int rowTop = headerHeight + (item - topItem) * rowHeight;
            int column = 0;
            const int portion = result.left;
            if (message == ListViewGetSubItemRect)
            {
                column = result.top;
                if (column < 0 || static_cast<size_t>(column) >= widths.size())
                {
                    return FALSE;
                }
            }
            int columnLeft = 1;
            std::vector<size_t> displayColumns(widths.size());
            std::iota(displayColumns.begin(), displayColumns.end(), static_cast<size_t>(0));
            if (orders.size() == displayColumns.size())
            {
                std::stable_sort(displayColumns.begin(), displayColumns.end(), [&orders](size_t left, size_t right)
                {
                    return orders[left] < orders[right];
                });
            }
            for (const size_t displayedColumn : displayColumns)
            {
                if (displayedColumn == static_cast<size_t>(column))
                {
                    break;
                }
                columnLeft = SaturatingAdd(columnLeft, widths[displayedColumn]);
            }
            const int columnWidth = static_cast<size_t>(column) < widths.size()
                ? widths[static_cast<size_t>(column)]
                : (std::max)(1, clientWidth - columnLeft - 1);

            result.top = rowTop;
            result.bottom = rowTop + rowHeight;
            if (portion == 0) // LVIR_BOUNDS
            {
                result.left = message == ListViewGetSubItemRect ? columnLeft : 1;
                result.right = message == ListViewGetSubItemRect
                    ? columnLeft + columnWidth
                    : (std::max)(1, clientWidth - 1);
            }
            else if (portion == 1) // LVIR_ICON
            {
                result.left = columnLeft + 2;
                result.right = (std::min)(columnLeft + columnWidth, columnLeft + 20);
            }
            else // LVIR_LABEL / LVIR_SELECTBOUNDS
            {
                result.left = columnLeft + 2;
                result.right = columnLeft + columnWidth;
            }
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
        }
        if (message == ListViewGetItemPosition)
        {
            const int item = static_cast<int>(wParam);
            POINT result = {};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (item < 0 || static_cast<size_t>(item) >= window->listViewItems.size())
                {
                    return FALSE;
                }
                result.x = 1;
                result.y = window->listViewHeaderHeight +
                    (item - window->listViewTopItem) * window->listViewRowHeight;
            }
            return TryWriteGuestValue(reinterpret_cast<POINT*>(lParam), result) ? TRUE : FALSE;
        }
        if (message == ListViewHitTest || message == ListViewSubItemHitTest)
        {
            auto destination = reinterpret_cast<GuestListViewHitTestInfo*>(lParam);
            GuestListViewHitTestInfo result = {};
            if (!TryReadGuestValue(destination, &result))
            {
                return -1;
            }
            int topItem = 0;
            int clientWidth = 0;
            int clientHeight = 0;
            int headerHeight = GuestMetrics::ListViewHeaderHeight;
            int rowHeight = GuestMetrics::TextHeight;
            size_t itemCount = 0;
            std::vector<int> widths;
            std::vector<int> orders;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                topItem = window->listViewTopItem;
                clientWidth = window->surface.Width();
                clientHeight = window->surface.Height();
                headerHeight = window->listViewHeaderHeight;
                rowHeight = window->listViewRowHeight;
                itemCount = window->listViewItems.size();
                widths = window->listViewColumnWidths;
                orders = window->listViewColumnOrders;
            }
            result.flags = ListViewHitNowhere;
            result.item = -1;
            result.subItem = 0;
            result.group = -1;
            if (result.point.x >= 0 && result.point.x < clientWidth &&
                result.point.y >= headerHeight &&
                result.point.y < clientHeight)
            {
                const int item = topItem +
                    (result.point.y - headerHeight) / rowHeight;
                if (item >= 0 && static_cast<size_t>(item) < itemCount)
                {
                    result.item = item;
                    result.flags = result.point.x < 20
                        ? ListViewHitOnItemIcon
                        : ListViewHitOnItemLabel;
                    int right = 1;
                    std::vector<size_t> displayColumns(widths.size());
                    std::iota(displayColumns.begin(), displayColumns.end(), static_cast<size_t>(0));
                    if (orders.size() == displayColumns.size())
                    {
                        std::stable_sort(displayColumns.begin(), displayColumns.end(),
                            [&orders](size_t left, size_t right)
                        {
                            return orders[left] < orders[right];
                        });
                    }
                    for (const size_t column : displayColumns)
                    {
                        right = SaturatingAdd(right, widths[column]);
                        if (result.point.x < right)
                        {
                            result.subItem = static_cast<int>(column);
                            break;
                        }
                    }
                }
            }
            if (!TryWriteGuestValue(destination, result))
            {
                return -1;
            }
            return result.item;
        }
        if (message == ListViewRedrawItems)
        {
            const int first = static_cast<int>(wParam);
            const int last = static_cast<int>(lParam);
            size_t itemCount = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                itemCount = window->listViewItems.size();
            }
            if (first < 0 || last < first || static_cast<size_t>(last) >= itemCount)
            {
                return FALSE;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewEnsureVisible)
        {
            const int requested = static_cast<int>(wParam);
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (requested < 0 || static_cast<size_t>(requested) >= window->listViewItems.size())
                {
                    return FALSE;
                }
                const int height = (std::max)(0, static_cast<int>(window->bounds.bottom - window->bounds.top));
                const int rowsPerPage = (std::max)(1,
                    (height - window->listViewHeaderHeight) /
                        window->listViewRowHeight);
                const int previous = window->listViewTopItem;
                if (requested < window->listViewTopItem)
                {
                    window->listViewTopItem = requested;
                }
                else if (requested >= window->listViewTopItem + rowsPerPage)
                {
                    window->listViewTopItem = requested - rowsPerPage + 1;
                }
                changed = previous != window->listViewTopItem;
            }
            if (changed)
            {
                InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            }
            return TRUE;
        }
        if (message == ListViewGetExtendedStyle)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->listViewExtendedStyle;
        }
        if (message == ListViewScroll)
        {
            // Report view scrolls in pixels in the desktop API.  This
            // retained renderer is row-based, so translate a vertical pixel
            // delta into the smallest whole-row movement that preserves the
            // visible ordering.
            const int verticalPixels = static_cast<int>(lParam);
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                int delta = verticalPixels / window->listViewRowHeight;
                if (verticalPixels != 0 && verticalPixels % window->listViewRowHeight != 0)
                {
                    delta += verticalPixels > 0 ? 1 : -1;
                }
                const int maximumTop = (std::max)(0, static_cast<int>(window->listViewItems.size()) - 1);
                const int next = (std::max)(0, (std::min)(maximumTop, window->listViewTopItem + delta));
                changed = next != window->listViewTopItem;
                window->listViewTopItem = next;
            }
            if (changed)
            {
                InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            }
            return TRUE;
        }
        if (message == ListViewSetItemCount)
        {
            const size_t requested = (std::min)(static_cast<size_t>(wParam), static_cast<size_t>(65536));
            bool ownerData = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                ownerData = (window->style & ListViewStyleOwnerData) != 0;
                if (!ownerData)
                {
                    // Windows ignores this request for a normal retained-item
                    // ListView. Do not turn a stale folder count into synthetic
                    // duplicate rows.
                    if (g_listViewPopulationDiagnostics < 64)
                    {
                        ++g_listViewPopulationDiagnostics;
                        RuntimeDiagnostics::Record(
                            L"LISTVIEW: ignored LVM_SETITEMCOUNT for a retained-item view; requested " +
                            std::to_wstring(requested) + L" rows.");
                    }
                    return FALSE;
                }
                // Owner-data list views establish their row count before asking
                // for text.  Materialise empty rows so later LVM_SETITEMTEXTW
                // updates have a stable target without unbounded allocation.
                window->listViewItems.resize(requested);
                window->listViewItemData.resize(requested);
                window->listViewItemStates.resize(requested);
                window->listViewItemImages.resize(requested, -1);
                if (window->listViewSelectedItem >= static_cast<int>(requested))
                {
                    window->listViewSelectedItem = -1;
                }
                window->listViewTopItem = (std::min)(window->listViewTopItem,
                    (std::max)(0, static_cast<int>(requested) - 1));
            }
            if (g_listViewPopulationDiagnostics < 64)
            {
                ++g_listViewPopulationDiagnostics;
                RuntimeDiagnostics::Record(
                    L"LISTVIEW: accepted owner-data row count " + std::to_wstring(requested) + L".");
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewSortItems)
        {
            const auto compare = reinterpret_cast<GuestListViewCompare>(lParam);
            if (!compare)
            {
                return FALSE;
            }

            ListViewRows rows;
            std::vector<LPARAM> itemData;
            std::vector<UINT> itemStates;
            std::vector<int> itemImages;
            int selectedItem = -1;
            int selectionMark = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                rows = window->listViewItems;
                itemData = window->listViewItemData;
                itemStates = window->listViewItemStates;
                itemImages = window->listViewItemImages;
                selectedItem = window->listViewSelectedItem;
                selectionMark = window->listViewSelectionMark;
            }
            if (rows.size() != itemData.size() || rows.size() != itemStates.size() ||
                rows.size() != itemImages.size())
            {
                return FALSE;
            }

            std::vector<size_t> order(rows.size());
            std::iota(order.begin(), order.end(), static_cast<size_t>(0));
            DWORD callbackException = ERROR_SUCCESS;
            std::stable_sort(order.begin(), order.end(), [&](size_t left, size_t right)
            {
                if (callbackException != ERROR_SUCCESS)
                {
                    return false;
                }
                DWORD currentException = ERROR_SUCCESS;
                const int comparison = InvokeGuestListViewCompare(
                    compare,
                    itemData[left],
                    itemData[right],
                    static_cast<LPARAM>(wParam),
                    &currentException);
                if (currentException != ERROR_SUCCESS)
                {
                    callbackException = currentException;
                    return false;
                }
                return comparison < 0;
            });
            if (callbackException != ERROR_SUCCESS)
            {
                RuntimeDiagnostics::Record(
                    L"LISTVIEW: comparison callback raised exception " +
                    std::to_wstring(static_cast<unsigned long>(callbackException)) + L".");
                return FALSE;
            }

            ListViewRows sortedRows;
            std::vector<LPARAM> sortedData;
            std::vector<UINT> sortedStates;
            std::vector<int> sortedImages;
            sortedRows.reserve(order.size());
            sortedData.reserve(order.size());
            sortedStates.reserve(order.size());
            sortedImages.reserve(order.size());
            int sortedSelectedItem = -1;
            int sortedSelectionMark = -1;
            for (size_t position = 0; position < order.size(); ++position)
            {
                const size_t original = order[position];
                sortedRows.push_back(std::move(rows[original]));
                sortedData.push_back(itemData[original]);
                sortedStates.push_back(itemStates[original]);
                sortedImages.push_back(itemImages[original]);
                if (static_cast<int>(original) == selectedItem)
                {
                    sortedSelectedItem = static_cast<int>(position);
                }
                if (static_cast<int>(original) == selectionMark)
                {
                    sortedSelectionMark = static_cast<int>(position);
                }
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->listViewItems.size() != order.size() ||
                    window->listViewItemData != itemData)
                {
                    return FALSE;
                }
                window->listViewItems = std::move(sortedRows);
                window->listViewItemData = std::move(sortedData);
                window->listViewItemStates = std::move(sortedStates);
                window->listViewItemImages = std::move(sortedImages);
                window->listViewSelectedItem = sortedSelectedItem;
                window->listViewSelectionMark = sortedSelectionMark;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewSetItemState)
        {
            GuestListViewItemW source = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestListViewItemW*>(lParam), &source))
            {
                return FALSE;
            }
            const UINT stateMask = source.stateMask;
            if (stateMask != 0)
            {
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    const int item = static_cast<int>(wParam);
                    if (item == -1)
                    {
                        for (auto& state : window->listViewItemStates)
                        {
                            state = (state & ~stateMask) | (source.state & stateMask);
                        }
                        if ((stateMask & ListViewStateSelected) != 0 &&
                            (source.state & ListViewStateSelected) == 0)
                        {
                            window->listViewSelectedItem = -1;
                        }
                    }
                    else if (item >= 0 && static_cast<size_t>(item) < window->listViewItemStates.size())
                    {
                        auto& state = window->listViewItemStates[static_cast<size_t>(item)];
                        state = (state & ~stateMask) | (source.state & stateMask);
                        if ((stateMask & (ListViewStateSelected | ListViewStateFocused)) != 0 &&
                            (state & (ListViewStateSelected | ListViewStateFocused)) != 0)
                        {
                            window->listViewSelectedItem = item;
                            window->listViewSelectionMark = item;
                        }
                        else if (window->listViewSelectedItem == item)
                        {
                            window->listViewSelectedItem = -1;
                        }
                    }
                    else
                    {
                        return FALSE;
                    }
                }
                InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            }
            return TRUE;
        }
        if (message == ListViewGetItemState)
        {
            const int item = static_cast<int>(wParam);
            const UINT mask = static_cast<UINT>(lParam);
            std::lock_guard<std::mutex> guard(window->lock);
            return item >= 0 && static_cast<size_t>(item) < window->listViewItemStates.size()
                ? static_cast<LRESULT>(window->listViewItemStates[static_cast<size_t>(item)] & mask)
                : 0;
        }
        if (message == ListViewSetColumnWidth)
        {
            return SetListViewColumnWidth(window, static_cast<int>(wParam), static_cast<SHORT>(LOWORD(lParam)));
        }
        if (message == ListViewGetColumnWidth)
        {
            const int column = static_cast<int>(wParam);
            std::lock_guard<std::mutex> guard(window->lock);
            return column >= 0 && static_cast<size_t>(column) < window->listViewColumnWidths.size()
                ? window->listViewColumnWidths[static_cast<size_t>(column)]
                : 0;
        }
        if (message == ListViewGetColumnW)
        {
            auto guestColumn = reinterpret_cast<GuestListViewColumnW*>(lParam);
            GuestListViewColumnW result = {};
            const int column = static_cast<int>(wParam);
            if (column < 0 || !TryReadGuestValue(guestColumn, &result))
            {
                return FALSE;
            }

            std::wstring caption;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const size_t index = static_cast<size_t>(column);
                if (index >= window->listViewColumns.size())
                {
                    return FALSE;
                }
                caption = window->listViewColumns[index];
                if ((result.mask & ListViewColumnFormat) != 0)
                {
                    result.format = window->listViewColumnFormats[index];
                }
                if ((result.mask & ListViewColumnWidth) != 0)
                {
                    result.width = window->listViewColumnWidths[index];
                }
                if ((result.mask & ListViewColumnSubItem) != 0)
                {
                    result.subItem = window->listViewColumnSubItems[index];
                }
                if ((result.mask & ListViewColumnImage) != 0)
                {
                    result.image = window->listViewColumnImages[index];
                }
                if ((result.mask & ListViewColumnOrder) != 0)
                {
                    result.order = window->listViewColumnOrders[index];
                }
            }
            if ((result.mask & ListViewColumnText) != 0 &&
                !TryWriteGuestWideString(result.text,
                    static_cast<size_t>((std::max)(0, result.textCapacity)), caption, nullptr))
            {
                return FALSE;
            }
            return TryWriteGuestValue(guestColumn, result) ? TRUE : FALSE;
        }
        if (message == ListViewSetColumnW)
        {
            GuestListViewColumnW source = {};
            const int column = static_cast<int>(wParam);
            if (column < 0 || !TryReadGuestValue(reinterpret_cast<const GuestListViewColumnW*>(lParam), &source))
            {
                return FALSE;
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (static_cast<size_t>(column) >= window->listViewColumns.size())
                {
                    return FALSE;
                }
                if ((source.mask & ListViewColumnOrder) && (source.order < 0 ||
                    static_cast<size_t>(source.order) >= window->listViewColumns.size())) return FALSE;
                if ((source.mask & ListViewColumnText) != 0)
                {
                    std::wstring caption;
                    if (TryReadGuestWideString(source.text, &caption))
                    {
                        window->listViewColumns[static_cast<size_t>(column)] = std::move(caption);
                    }
                }
                const size_t index = static_cast<size_t>(column);
                if ((source.mask & ListViewColumnFormat) != 0)
                {
                    window->listViewColumnFormats[index] = source.format;
                }
                if ((source.mask & ListViewColumnWidth) != 0)
                {
                    window->listViewColumnWidths[index] = (std::max)(0, source.width);
                }
                if ((source.mask & ListViewColumnSubItem) != 0)
                {
                    window->listViewColumnSubItems[index] = source.subItem;
                }
                if ((source.mask & ListViewColumnImage) != 0)
                {
                    window->listViewColumnImages[index] = source.image;
                }
                if ((source.mask & ListViewColumnOrder) != 0)
                {
                    MoveListViewColumn(window->listViewColumnOrders, index, source.order);
                }
                ++window->listViewColumnRevision;
            }
            SyncListViewHeader(window);
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ListViewInsertColumnW)
        {
            GuestListViewColumnW source = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestListViewColumnW*>(lParam), &source))
            {
                return -1;
            }
            const int requested = static_cast<int>(wParam);
            std::wstring columnText;
            if ((source.mask & ListViewColumnText) && source.text && !TryReadGuestWideString(source.text, &columnText)) return -1;
            const int columnWidth = (source.mask & ListViewColumnWidth) ? (std::max)(0, source.width) : 120;
            int inserted = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const size_t position = requested < 0
                    ? window->listViewColumns.size()
                    : (std::min)(static_cast<size_t>(requested), window->listViewColumns.size());
                const int order = (source.mask & ListViewColumnOrder) ? source.order : static_cast<int>(position);
                if (order < 0 || static_cast<size_t>(order) > window->listViewColumns.size()) return -1;
                inserted = static_cast<int>(position);
                window->listViewColumns.insert(window->listViewColumns.begin() + position, columnText);
                window->listViewColumnWidths.insert(window->listViewColumnWidths.begin() + position, columnWidth);
                window->listViewColumnFormats.insert(window->listViewColumnFormats.begin() + position,
                    (source.mask & ListViewColumnFormat) != 0 ? source.format : 0);
                window->listViewColumnSubItems.insert(window->listViewColumnSubItems.begin() + position,
                    (source.mask & ListViewColumnSubItem) != 0 ? source.subItem : static_cast<int>(position));
                window->listViewColumnImages.insert(window->listViewColumnImages.begin() + position,
                    (source.mask & ListViewColumnImage) != 0 ? source.image : -1);
                for (auto& previous : window->listViewColumnOrders)
                    if (previous >= order) ++previous;
                window->listViewColumnOrders.insert(window->listViewColumnOrders.begin() + position, order);
                window->listViewHeaderExtraFormats.insert(window->listViewHeaderExtraFormats.begin() + position, 0x4000);
                window->listViewHeaderItemData.insert(window->listViewHeaderItemData.begin() + position, 0);
                ++window->listViewColumnRevision;
                for (auto& row : window->listViewItems)
                {
                    row.insert(row.begin() + (std::min)(position, row.size()), ListViewCell{});
                }
            }
            SyncListViewHeader(window);
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return inserted;
        }
        if (message == ListViewInsertItemW || message == ListViewSetItemW || message == ListViewSetItemTextW)
        {
            GuestListViewItemW source = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestListViewItemW*>(lParam), &source) || source.subItem < 0)
            {
                return message == ListViewInsertItemW ? -1 : FALSE;
            }
            // Per the comctl32 contract, SETITEMTEXT uses wParam for the row;
            // INSERTITEM and SETITEM use LVITEM::iItem.
            int itemIndex = message == ListViewSetItemTextW
                ? static_cast<int>(wParam)
                : source.item;
            const int subItem = source.subItem;
            std::wstring itemText;
            const bool setsText = (source.mask & ListViewItemText) != 0 || message == ListViewSetItemTextW;
            const bool callback = setsText && (!source.text ||
                reinterpret_cast<ULONG_PTR>(source.text) == (std::numeric_limits<ULONG_PTR>::max)());
            if (setsText && !callback && !TryReadGuestWideString(source.text, &itemText))
                return message == ListViewInsertItemW ? -1 : FALSE;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                ListViewCell cell{std::move(itemText), callback ? ++window->listViewNextCallbackId : 0};
                if (message == ListViewInsertItemW)
                {
                    // Windows requires iSubItem == 0 on insertion.  Refusing
                    // a malformed insert prevents a sparse phantom row.
                    if (subItem != 0)
                    {
                        return -1;
                    }
                    const size_t position = itemIndex < 0
                        ? window->listViewItems.size()
                        : (std::min)(static_cast<size_t>(itemIndex), window->listViewItems.size());
                    const size_t columnCount = (std::max)(
                        static_cast<size_t>(1), window->listViewColumns.size());
                    if (window->listViewSelectedItem >= static_cast<int>(position))
                    {
                        ++window->listViewSelectedItem;
                    }
                    if (window->listViewSelectionMark >= static_cast<int>(position))
                    {
                        ++window->listViewSelectionMark;
                    }
                    std::vector<ListViewCell> row(columnCount);
                    row[0] = std::move(cell);
                    window->listViewItems.insert(window->listViewItems.begin() + position, std::move(row));
                    window->listViewItemData.insert(window->listViewItemData.begin() + position,
                        (source.mask & ListViewItemParam) != 0 ? source.itemData : 0);
                    window->listViewItemStates.insert(window->listViewItemStates.begin() + position,
                        (source.mask & ListViewItemState) != 0
                            ? source.state & source.stateMask
                            : 0);
                    if ((window->listViewExtendedStyle & ListViewExtendedCheckBoxes) != 0 &&
                        (window->listViewItemStates[position] & ListViewStateImageMask) == 0)
                        window->listViewItemStates[position] |= 0x1000;
                    window->listViewItemImages.insert(window->listViewItemImages.begin() + position,
                        (source.mask & ListViewItemImage) != 0 ? source.image : -1);
                    if ((window->listViewItemStates[position] &
                        (ListViewStateSelected | ListViewStateFocused)) != 0)
                    {
                        window->listViewSelectedItem = static_cast<int>(position);
                        window->listViewSelectionMark = static_cast<int>(position);
                    }
                    itemIndex = static_cast<int>(position);
                }
                else if (itemIndex >= 0 && static_cast<size_t>(itemIndex) < window->listViewItems.size())
                {
                    if (setsText)
                    {
                        auto& row = window->listViewItems[static_cast<size_t>(itemIndex)];
                        const size_t requiredColumns = (std::max)(static_cast<size_t>(subItem) + 1,
                            window->listViewColumns.size());
                        if (row.size() < requiredColumns) row.resize(requiredColumns);
                        row[static_cast<size_t>(subItem)] = std::move(cell);
                    }
                    if ((source.mask & ListViewItemParam) != 0 &&
                        static_cast<size_t>(itemIndex) < window->listViewItemData.size())
                    {
                        window->listViewItemData[static_cast<size_t>(itemIndex)] = source.itemData;
                    }
                    if ((source.mask & ListViewItemState) != 0 &&
                        static_cast<size_t>(itemIndex) < window->listViewItemStates.size())
                    {
                        auto& state = window->listViewItemStates[static_cast<size_t>(itemIndex)];
                        state = (state & ~source.stateMask) | (source.state & source.stateMask);
                    }
                    if ((source.mask & ListViewItemImage) != 0 &&
                        static_cast<size_t>(itemIndex) < window->listViewItemImages.size())
                    {
                        window->listViewItemImages[static_cast<size_t>(itemIndex)] = source.image;
                    }
                }
                else
                {
                    return FALSE;
                }
            }
            if (g_listViewPopulationDiagnostics < 64)
            {
                ++g_listViewPopulationDiagnostics;
                const wchar_t* operation = message == ListViewInsertItemW
                    ? L"inserted" : (message == ListViewSetItemW ? L"updated" : L"set text for");
                RuntimeDiagnostics::Record(
                    std::wstring(L"LISTVIEW: ") + operation + L" row " +
                    std::to_wstring(itemIndex) + L", column " + std::to_wstring(subItem) +
                    L", item-data " + std::to_wstring(static_cast<unsigned long long>(source.itemData)) + L".");
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return message == ListViewInsertItemW ? itemIndex : TRUE;
        }
    }

    if (controlKind == BuiltinControlKind::Toolbar)
    {
        if (message == ToolbarSetParent)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const HWND previous = window->toolbarNotificationWindow;
            window->toolbarNotificationWindow = reinterpret_cast<HWND>(wParam);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == ToolbarButtonStructSize)
        {
            return wParam == sizeof(GuestToolbarButton) ? TRUE : FALSE;
        }
        if (message == ToolbarAddStringW)
        {
            std::vector<std::wstring> strings;
            if ((static_cast<ULONG_PTR>(lParam) >> 16) == 0)
            {
                wchar_t resource[512] = {};
                const int length = LoadGuestStringResource(
                    reinterpret_cast<HINSTANCE>(wParam), static_cast<UINT>(lParam),
                    resource, static_cast<int>(_countof(resource)));
                if (length > 1)
                {
                    const wchar_t delimiter = resource[0];
                    const wchar_t* begin = resource + 1;
                    const wchar_t* end = resource + length;
                    while (begin < end)
                    {
                        const wchar_t* next = std::find(begin, end, delimiter);
                        if (next == end) break;
                        strings.emplace_back(begin, next);
                        begin = next + 1;
                    }
                }
                else if (length == 0)
                {
                    return -1;
                }
            }
            else
            {
                const wchar_t* source = reinterpret_cast<const wchar_t*>(lParam);
                if (!source) return -1;
                size_t offset = 0;
                for (size_t count = 0; count < 256; ++count)
                {
                    std::wstring value;
                    if (!TryReadGuestWideString(source + offset, &value)) return -1;
                    if (value.empty()) break;
                    offset += value.size() + 1;
                    strings.push_back(std::move(value));
                }
            }
            std::lock_guard<std::mutex> guard(window->lock);
            const LRESULT first = static_cast<LRESULT>(window->toolbarStrings.size());
            window->toolbarStrings.insert(window->toolbarStrings.end(),
                strings.begin(), strings.end());
            for (size_t index = 0; index < window->toolbarButtonStringRefs.size() &&
                index < window->toolbarButtonTexts.size(); ++index)
            {
                const INT_PTR reference = window->toolbarButtonStringRefs[index];
                if (reference >= 0 && static_cast<size_t>(reference) < window->toolbarStrings.size())
                {
                    window->toolbarButtonTexts[index] =
                        window->toolbarStrings[static_cast<size_t>(reference)];
                }
            }
            if (std::any_of(window->toolbarButtonTexts.begin(), window->toolbarButtonTexts.end(),
                [](const std::wstring& value) { return !value.empty(); }))
            {
                window->toolbarButtonHeight = (std::max)(window->toolbarButtonHeight,
                    window->toolbarBitmapHeight + GuestMetrics::TextHeight +
                    3 * GuestMetrics::ControlVerticalPadding);
            }
            return first;
        }
        if (message == ToolbarGetButtonTextW)
        {
            std::wstring text;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const auto found = std::find(window->toolbarCommands.begin(),
                    window->toolbarCommands.end(), static_cast<int>(wParam));
                if (found == window->toolbarCommands.end()) return -1;
                const size_t index = static_cast<size_t>(found - window->toolbarCommands.begin());
                if (index < window->toolbarButtonTexts.size())
                    text = window->toolbarButtonTexts[index];
            }
            if (lParam && !TryWriteGuestWideString(reinterpret_cast<wchar_t*>(lParam),
                text.size() + 1, text, nullptr)) return -1;
            return static_cast<LRESULT>(text.size());
        }
        if (message == ToolbarEnableButton || message == ToolbarCheckButton ||
            message == ToolbarPressButton || message == ToolbarHideButton ||
            message == ToolbarIndeterminateButton || message == ToolbarMarkButton ||
            message == ToolbarSetState)
        {
            bool updated = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const auto found = std::find(
                    window->toolbarCommands.begin(), window->toolbarCommands.end(),
                    static_cast<int>(wParam));
                if (found == window->toolbarCommands.end())
                {
                    return FALSE;
                }
                const size_t index = static_cast<size_t>(found - window->toolbarCommands.begin());
                BYTE& state = window->toolbarButtonStates[index];
                if (message == ToolbarSetState)
                {
                    state = static_cast<BYTE>(LOWORD(lParam));
                }
                else
                {
                    BYTE bit = ToolbarStateEnabled;
                    if (message == ToolbarCheckButton) bit = ToolbarStateChecked;
                    else if (message == ToolbarPressButton) bit = ToolbarStatePressed;
                    else if (message == ToolbarHideButton) bit = ToolbarStateHidden;
                    else if (message == ToolbarIndeterminateButton) bit = ToolbarStateIndeterminate;
                    else if (message == ToolbarMarkButton) bit = ToolbarStateMarked;
                    state = LOWORD(lParam) != FALSE
                        ? static_cast<BYTE>(state | bit)
                        : static_cast<BYTE>(state & ~bit);
                }
                updated = true;
            }
            if (updated)
            {
                InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            }
            return TRUE;
        }
        if (message == ToolbarGetState || message == ToolbarIsButtonEnabled ||
            message == ToolbarIsButtonChecked || message == ToolbarIsButtonPressed ||
            message == ToolbarIsButtonHidden || message == ToolbarIsButtonIndeterminate ||
            message == ToolbarIsButtonHighlighted)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const auto found = std::find(
                window->toolbarCommands.begin(), window->toolbarCommands.end(),
                static_cast<int>(wParam));
            if (found == window->toolbarCommands.end())
            {
                return message == ToolbarGetState ? -1 : FALSE;
            }
            const size_t index = static_cast<size_t>(found - window->toolbarCommands.begin());
            const BYTE state = window->toolbarButtonStates[index];
            if (message == ToolbarGetState) return state;
            if (message == ToolbarIsButtonEnabled) return (state & ToolbarStateEnabled) != 0;
            if (message == ToolbarIsButtonChecked) return (state & ToolbarStateChecked) != 0;
            if (message == ToolbarIsButtonPressed) return (state & ToolbarStatePressed) != 0;
            if (message == ToolbarIsButtonHidden) return (state & ToolbarStateHidden) != 0;
            if (message == ToolbarIsButtonIndeterminate) return (state & ToolbarStateIndeterminate) != 0;
            return (state & ToolbarStateMarked) != 0;
        }
        if (message == ToolbarSetButtonSize)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->toolbarButtonWidth = (std::max)(
                    GuestMetrics::DefaultBitmapExtent, static_cast<int>(LOWORD(lParam)));
                window->toolbarButtonHeight = (std::max)(
                    GuestMetrics::DefaultBitmapExtent, static_cast<int>(HIWORD(lParam)));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarSetBitmapSize)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->toolbarBitmapWidth = (std::max)(1, static_cast<int>(LOWORD(lParam)));
                window->toolbarBitmapHeight = (std::max)(1, static_cast<int>(HIWORD(lParam)));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarSetButtonWidth)
        {
            const int minimum = static_cast<int>(LOWORD(lParam));
            const int maximum = static_cast<int>(HIWORD(lParam));
            {
                std::lock_guard<std::mutex> guard(window->lock);
                int requested = (std::max)(window->toolbarButtonWidth,
                    (std::max)(GuestMetrics::DefaultBitmapExtent, minimum));
                if (maximum > 0)
                {
                    requested = (std::min)(requested, maximum);
                }
                window->toolbarButtonWidth = requested;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarAddButtonsW)
        {
            const auto buttons = reinterpret_cast<const GuestToolbarButton*>(lParam);
            const size_t count = static_cast<size_t>(wParam);
            if (!buttons || count > 256)
            {
                return FALSE;
            }
            std::vector<GuestToolbarButton> copiedButtons;
            std::vector<std::wstring> knownStrings;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                knownStrings = window->toolbarStrings;
            }
            std::vector<std::wstring> copiedTexts;
            copiedButtons.reserve(count);
            copiedTexts.reserve(count);
            for (size_t index = 0; index < count; ++index)
            {
                GuestToolbarButton button = {};
                if (!TryReadGuestValue(buttons + index, &button))
                {
                    return FALSE;
                }
                copiedButtons.push_back(button);
                std::wstring buttonText;
                if (button.text >= 0 && static_cast<size_t>(button.text) < knownStrings.size())
                {
                    buttonText = knownStrings[static_cast<size_t>(button.text)];
                }
                else if (button.text > 0xffff)
                {
                    TryReadGuestWideString(reinterpret_cast<LPCWSTR>(button.text), &buttonText);
                }
                copiedTexts.push_back(std::move(buttonText));
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                for (size_t index = 0; index < copiedButtons.size(); ++index)
                {
                    const auto& button = copiedButtons[index];
                    window->toolbarCommands.push_back(button.command);
                    window->toolbarBitmaps.push_back(button.bitmap);
                    window->toolbarButtonStates.push_back(button.state);
                    window->toolbarButtonStyles.push_back(button.style);
                    window->toolbarButtonData.push_back(button.data);
                    window->toolbarButtonTexts.push_back(copiedTexts[index]);
                    window->toolbarButtonStringRefs.push_back(button.text);
                }
                if (std::any_of(copiedTexts.begin(), copiedTexts.end(),
                    [](const std::wstring& value) { return !value.empty(); }))
                {
                    window->toolbarButtonHeight = (std::max)(window->toolbarButtonHeight,
                        window->toolbarBitmapHeight + GuestMetrics::TextHeight +
                        3 * GuestMetrics::ControlVerticalPadding);
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarInsertButtonW)
        {
            GuestToolbarButton button = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestToolbarButton*>(lParam), &button))
            {
                return FALSE;
            }
            std::wstring buttonText;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (button.text >= 0 && static_cast<size_t>(button.text) < window->toolbarStrings.size())
                    buttonText = window->toolbarStrings[static_cast<size_t>(button.text)];
            }
            if (buttonText.empty() && button.text > 0xffff)
                TryReadGuestWideString(reinterpret_cast<LPCWSTR>(button.text), &buttonText);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const size_t position = (std::min)(
                    static_cast<size_t>(wParam), window->toolbarCommands.size());
                window->toolbarCommands.insert(window->toolbarCommands.begin() + position, button.command);
                window->toolbarBitmaps.insert(window->toolbarBitmaps.begin() + position, button.bitmap);
                window->toolbarButtonStates.insert(window->toolbarButtonStates.begin() + position, button.state);
                window->toolbarButtonStyles.insert(window->toolbarButtonStyles.begin() + position, button.style);
                window->toolbarButtonData.insert(window->toolbarButtonData.begin() + position, button.data);
                window->toolbarButtonTexts.insert(window->toolbarButtonTexts.begin() + position,
                    std::move(buttonText));
                window->toolbarButtonStringRefs.insert(
                    window->toolbarButtonStringRefs.begin() + position, button.text);
                if (!window->toolbarButtonTexts[position].empty())
                {
                    window->toolbarButtonHeight = (std::max)(window->toolbarButtonHeight,
                        window->toolbarBitmapHeight + GuestMetrics::TextHeight +
                        3 * GuestMetrics::ControlVerticalPadding);
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarDeleteButton)
        {
            const size_t index = static_cast<size_t>(wParam);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (index >= window->toolbarCommands.size())
                {
                    return FALSE;
                }
                window->toolbarCommands.erase(window->toolbarCommands.begin() + index);
                window->toolbarBitmaps.erase(window->toolbarBitmaps.begin() + index);
                window->toolbarButtonStates.erase(window->toolbarButtonStates.begin() + index);
                window->toolbarButtonStyles.erase(window->toolbarButtonStyles.begin() + index);
                window->toolbarButtonData.erase(window->toolbarButtonData.begin() + index);
                if (index < window->toolbarButtonTexts.size())
                    window->toolbarButtonTexts.erase(window->toolbarButtonTexts.begin() + index);
                if (index < window->toolbarButtonStringRefs.size())
                    window->toolbarButtonStringRefs.erase(window->toolbarButtonStringRefs.begin() + index);
                window->toolbarPressedIndex = -1;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarGetButton)
        {
            const size_t index = static_cast<size_t>(wParam);
            GuestToolbarButton result = {};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (index >= window->toolbarCommands.size())
                {
                    return FALSE;
                }
                result.bitmap = window->toolbarBitmaps[index];
                result.command = window->toolbarCommands[index];
                result.state = window->toolbarButtonStates[index];
                result.style = window->toolbarButtonStyles[index];
                result.data = window->toolbarButtonData[index];
                result.text = index < window->toolbarButtonStringRefs.size()
                    ? window->toolbarButtonStringRefs[index] : -1;
            }
            return TryWriteGuestValue(reinterpret_cast<GuestToolbarButton*>(lParam), result)
                ? TRUE : FALSE;
        }
        if (message == ToolbarCommandToIndex)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const auto found = std::find(
                window->toolbarCommands.begin(), window->toolbarCommands.end(),
                static_cast<int>(wParam));
            return found == window->toolbarCommands.end()
                ? -1
                : static_cast<LRESULT>(found - window->toolbarCommands.begin());
        }
        if (message == ToolbarSetCommandId)
        {
            const size_t index = static_cast<size_t>(wParam);
            std::lock_guard<std::mutex> guard(window->lock);
            if (index >= window->toolbarCommands.size())
            {
                return FALSE;
            }
            window->toolbarCommands[index] = static_cast<int>(lParam);
            return TRUE;
        }
        if (message == ToolbarChangeBitmap || message == ToolbarGetBitmap)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const auto found = std::find(
                    window->toolbarCommands.begin(), window->toolbarCommands.end(),
                    static_cast<int>(wParam));
                if (found == window->toolbarCommands.end())
                {
                    return message == ToolbarGetBitmap ? -1 : FALSE;
                }
                const size_t index = static_cast<size_t>(found - window->toolbarCommands.begin());
                if (message == ToolbarGetBitmap)
                {
                    return window->toolbarBitmaps[index];
                }
                window->toolbarBitmaps[index] = static_cast<int>(lParam);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == ToolbarAutoSize)
        {
            HWND toolbar = nullptr;
            HWND parent = nullptr;
            int toolbarWidth = 0;
            int desiredHeight = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                toolbar = window->handle;
                parent = window->parent;
                toolbarWidth = (std::max)(1, window->surface.Width());
                desiredHeight = (std::min)(GuestMetrics::MaximumControlStripHeight,
                    (std::max)(GuestMetrics::StatusBarMinimumHeight,
                        window->toolbarButtonHeight + 2 * GuestMetrics::Border));
            }
            const auto parentWindow = FindWindow(parent);
            if (parentWindow)
            {
                int parentWidth = 0;
                bool rebarParent = false;
                {
                    std::lock_guard<std::mutex> parentGuard(parentWindow->lock);
                    parentWidth = (std::max)(1, parentWindow->surface.Width());
                    rebarParent = parentWindow->windowClass &&
                        parentWindow->windowClass->builtinKind == BuiltinControlKind::Rebar;
                    if (rebarParent)
                    {
                        for (auto& band : parentWindow->rebarBands)
                        {
                            if (band.child == toolbar)
                            {
                                band.minimumHeight = desiredHeight;
                            }
                        }
                    }
                }
                DWORD ignored = ERROR_SUCCESS;
                if (rebarParent)
                {
                    SetGuestWindowPos(parent, nullptr, 0, 0, parentWidth, desiredHeight,
                        GuestSwpNoMove | GuestSwpNoZOrder, &ignored);
                }
                else
                {
                    // A standalone toolbar is a horizontal control strip.
                    // TB_AUTOSIZE uses its parent's current client width and
                    // the button-derived height; this also keeps it aligned
                    // when the host viewport changes.
                    SetGuestWindowPos(toolbar, nullptr, 0, 0, parentWidth, desiredHeight,
                        GuestSwpNoMove | GuestSwpNoZOrder, &ignored);
                }
            }
            else
            {
                DWORD ignored = ERROR_SUCCESS;
                SetGuestWindowPos(toolbar, nullptr, 0, 0, toolbarWidth, desiredHeight,
                    GuestSwpNoMove | GuestSwpNoZOrder, &ignored);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            RuntimeDiagnostics::Record(L"TOOLBAR: autosized to " + std::to_wstring(desiredHeight) + L"px high.");
            return 0;
        }
        if (message == ToolbarGetButtonCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->toolbarCommands.size());
        }
        if (message == ToolbarGetRows)
        {
            return 1;
        }
        if (message == ToolbarGetButtonSize)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return MAKELONG(window->toolbarButtonWidth, window->toolbarButtonHeight);
        }
        if (message == ToolbarGetMaxSize)
        {
            SIZE result{};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                result.cx = ToolbarContentWidth(
                    window->toolbarButtonStyles,
                    window->toolbarBitmaps,
                    window->toolbarButtonStates,
                    window->toolbarCommands.size(),
                    window->toolbarButtonWidth,
                    &window->toolbarButtonTexts);
                result.cy = (std::min)(GuestMetrics::MaximumControlStripHeight,
                    (std::max)(GuestMetrics::StatusBarMinimumHeight,
                        window->toolbarButtonHeight + 2 * GuestMetrics::Border));
            }
            return TryWriteGuestValue(reinterpret_cast<SIZE*>(lParam), result) ? TRUE : FALSE;
        }
        if (message == ToolbarGetItemRect || message == ToolbarGetRect)
        {
            RECT result = {};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                int index = static_cast<int>(wParam);
                if (message == ToolbarGetRect)
                {
                    const auto found = std::find(
                        window->toolbarCommands.begin(), window->toolbarCommands.end(), index);
                    index = found == window->toolbarCommands.end()
                        ? -1
                        : static_cast<int>(found - window->toolbarCommands.begin());
                }
                if (index < 0 || static_cast<size_t>(index) >= window->toolbarCommands.size())
                {
                    return FALSE;
                }
                const int left = ToolbarItemLeft(window->toolbarButtonStyles, window->toolbarBitmaps,
                    window->toolbarButtonStates, static_cast<size_t>(index), window->toolbarButtonWidth,
                    &window->toolbarButtonTexts);
                result.left = left;
                result.top = 1;
                result.right = left + ToolbarItemWidth(window->toolbarButtonStyles, window->toolbarBitmaps,
                    window->toolbarButtonStates, static_cast<size_t>(index), window->toolbarButtonWidth,
                    &window->toolbarButtonTexts);
                result.bottom = result.top + (std::max)(
                    GuestMetrics::DefaultBitmapExtent, window->toolbarButtonHeight);
            }
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
        }
        if (message == ToolbarHitTest)
        {
            POINT point = {};
            if (!TryReadGuestValue(reinterpret_cast<const POINT*>(lParam), &point))
            {
                return -1;
            }
            std::lock_guard<std::mutex> guard(window->lock);
            for (size_t index = 0; index < window->toolbarCommands.size(); ++index)
            {
                const BYTE state = window->toolbarButtonStates[index];
                if ((state & ToolbarStateHidden) != 0)
                {
                    continue;
                }
                const int left = ToolbarItemLeft(window->toolbarButtonStyles, window->toolbarBitmaps,
                    window->toolbarButtonStates, index, window->toolbarButtonWidth,
                    &window->toolbarButtonTexts);
                const int right = left + ToolbarItemWidth(window->toolbarButtonStyles,
                    window->toolbarBitmaps, window->toolbarButtonStates, index, window->toolbarButtonWidth,
                    &window->toolbarButtonTexts);
                if (point.x >= left && point.x < right && point.y >= 0 &&
                    point.y < window->toolbarButtonHeight + 2 * GuestMetrics::Border)
                {
                    return static_cast<LRESULT>(index);
                }
            }
            return -1;
        }
        if (message == ToolbarSetImageList)
        {
            HANDLE previous = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->toolbarImageList;
                window->toolbarImageList = reinterpret_cast<HANDLE>(lParam);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == ToolbarGetImageList)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return reinterpret_cast<LRESULT>(window->toolbarImageList);
        }
    }

    if (controlKind == BuiltinControlKind::Rebar &&
        (message == RebarInsertBandW || message == RebarSetBandInfoW))
    {
        GuestRebarBandInfoW source = {};
        if (!TryReadGuestValue(reinterpret_cast<const GuestRebarBandInfoW*>(lParam), &source) ||
            source.size < offsetof(GuestRebarBandInfoW, width) + sizeof(source.width))
        {
            return FALSE;
        }

        RuntimeDiagnostics::Record(L"REBAR BAND INFO: mask " +
            std::to_wstring(source.mask) + L", style " +
            std::to_wstring(source.style) + L", minimum " +
            std::to_wstring(source.minimumChildWidth) + L"x" +
            std::to_wstring(source.minimumChildHeight) + L", width " +
            std::to_wstring(source.width) + L".");
        int rebarWidth = GuestMetrics::CurrentScreenWidth();
        int rebarHeight = GuestMetrics::ToolbarHeight;
        HWND rebar = nullptr;
        HWND hostedChild = nullptr;
        size_t affectedIndex = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const size_t requestedIndex = static_cast<size_t>(wParam);
            if (message == RebarInsertBandW)
            {
                RebarBand inserted;
                if ((source.mask & RebarBandMaskChild) != 0) inserted.child = source.child;
                if ((source.mask & RebarBandMaskStyle) != 0) inserted.style = source.style;
                if ((source.mask & RebarBandMaskChildSize) != 0)
                {
                    inserted.minimumWidth = ValidatedRebarDimension(source.minimumChildWidth);
                    inserted.minimumHeight = ValidatedRebarChildHeight(source.minimumChildHeight);
                }
                if ((source.mask & RebarBandMaskSize) != 0)
                {
                    inserted.width = ValidatedRebarDimension(source.width);
                }
                const size_t insertion = (std::min)(requestedIndex, window->rebarBands.size());
                window->rebarBands.insert(window->rebarBands.begin() + insertion, inserted);
                hostedChild = inserted.child;
                affectedIndex = insertion;
            }
            else
            {
                if (requestedIndex >= window->rebarBands.size())
                {
                    return FALSE;
                }
                RebarBand& existing = window->rebarBands[requestedIndex];
                if ((source.mask & RebarBandMaskChild) != 0)
                {
                    existing.child = source.child;
                }
                if ((source.mask & RebarBandMaskStyle) != 0)
                {
                    existing.style = source.style;
                }
                if ((source.mask & RebarBandMaskChildSize) != 0)
                {
                    existing.minimumWidth = ValidatedRebarDimension(source.minimumChildWidth);
                    existing.minimumHeight = ValidatedRebarChildHeight(source.minimumChildHeight);
                }
                if ((source.mask & RebarBandMaskSize) != 0)
                {
                    existing.width = ValidatedRebarDimension(source.width);
                }
                hostedChild = existing.child;
                affectedIndex = requestedIndex;
            }
            rebarWidth = (std::max)(1, window->surface.Width());
            rebar = window->handle;
        }

        int naturalWidth = 0;
        int naturalHeight = 0;
        if (const auto child = FindWindow(hostedChild))
        {
            std::lock_guard<std::mutex> childGuard(child->lock);
            if (!child->destroyed)
            {
                naturalWidth = child->surface.Width();
                naturalHeight = child->surface.Height();
                if (child->windowClass &&
                    child->windowClass->builtinKind == BuiltinControlKind::Toolbar)
                {
                    const int contentWidth = ToolbarContentWidth(
                        child->toolbarButtonStyles,
                        child->toolbarBitmaps,
                        child->toolbarButtonStates,
                        child->toolbarCommands.size(),
                        child->toolbarButtonWidth,
                        &child->toolbarButtonTexts);
                    if (contentWidth > 0) naturalWidth = contentWidth;
                }
                else if (child->windowClass &&
                    child->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                    (child->style & 0x0003u) != ComboBoxStyleSimple)
                {
                    naturalHeight = (std::min)(naturalHeight,
                        GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight));
                }
            }
        }
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (affectedIndex < window->rebarBands.size() &&
                window->rebarBands[affectedIndex].child == hostedChild)
            {
                window->rebarBands[affectedIndex].naturalWidth = naturalWidth;
                window->rebarBands[affectedIndex].naturalHeight = naturalHeight;
            }
            rebarHeight = RequiredRebarHeight(window->rebarBands, rebarWidth);
        }
        DWORD ignored = ERROR_SUCCESS;
        SetGuestWindowPos(rebar, nullptr, 0, 0, rebarWidth, rebarHeight, GuestSwpNoZOrder, &ignored);
        LayoutGuestRebar(rebar);
        RuntimeDiagnostics::Record(L"REBAR: inserted or updated a band" +
            std::wstring(hostedChild ? L" with a hosted child." : L"."));
        InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
        return TRUE;
    }

    if (controlKind == BuiltinControlKind::Rebar)
    {
        if (message == RebarSetBarInfo)
        {
            // RB_SETBARINFO only establishes optional image-list metadata.
            // The bridge keeps image data guest-local, but success is needed
            // for callers to continue into their normal band/layout setup.
            return TRUE;
        }
        if (message == RebarGetBandCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->rebarBands.size());
        }
        if (message == RebarGetBarHeight)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return RequiredRebarHeight(window->rebarBands, window->surface.Width());
        }
        if (message == RebarGetRowHeight)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const auto heights = RebarRowHeights(window->rebarBands, window->surface.Width());
            const size_t row = static_cast<size_t>(wParam);
            return row < heights.size() ? heights[row] : 0;
        }
        if (message == RebarSizeToRect)
        {
            RECT requested = {};
            if (!TryReadGuestValue(reinterpret_cast<const RECT*>(lParam), &requested))
            {
                return FALSE;
            }
            int height = GuestMetrics::ToolbarHeight;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                height = RequiredRebarHeight(window->rebarBands,
                    (std::max)(1L, requested.right - requested.left));
            }
            requested.top += height;
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), requested) ? TRUE : FALSE;
        }
    }

    if (controlKind == BuiltinControlKind::StatusBar)
    {
        if (message == GuestAbi::WmSize)
        {
            HWND status = nullptr;
            HWND parent = nullptr;
            int currentLeft = 0;
            int currentTop = 0;
            int currentWidth = 0;
            int currentHeight = 0;
            int desiredHeight = GuestMetrics::StatusBarHeight;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->style & 0x0004u) return 0; // CCS_NORESIZE
                status = window->handle;
                parent = window->parent;
                currentLeft = window->bounds.left;
                currentTop = window->bounds.top;
                currentWidth = window->surface.Width();
                currentHeight = window->surface.Height();
                desiredHeight = (std::max)(window->statusBarMinimumHeight,
                    GuestMetrics::StatusBarHeight);
            }
            RECT parentClient = {};
            DWORD ignored = ERROR_SUCCESS;
            if (parent && GetGuestClientRect(parent, &parentClient, &ignored))
            {
                const int desiredWidth = (std::max)(0,
                    static_cast<int>(parentClient.right - parentClient.left));
                const int desiredTop = (std::max)(0,
                    static_cast<int>(parentClient.bottom - parentClient.top) - desiredHeight);
                if (currentLeft != 0 || currentTop != desiredTop ||
                    currentWidth != desiredWidth || currentHeight != desiredHeight)
                {
                    SetGuestWindowPos(status, nullptr, 0, desiredTop,
                        desiredWidth, desiredHeight,
                        GuestSwpNoZOrder | GuestSwpNoActivate, &ignored);
                }
            }
            InvalidateGuestRect(status, nullptr, TRUE, nullptr);
            return 0;
        }
        if (message == StatusBarSetParts)
        {
            const size_t count = static_cast<size_t>(wParam);
            const auto source = reinterpret_cast<const int*>(lParam);
            if (count == 0 || count > 256 || !source)
            {
                return FALSE;
            }
            std::vector<int> parts(count);
            for (size_t index = 0; index < count; ++index)
            {
                if (!TryReadGuestValue(source + index, &parts[index]))
                {
                    return FALSE;
                }
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->statusBarParts = std::move(parts);
                window->statusBarTexts.resize(count);
                window->statusBarTextStyles.resize(count);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == StatusBarGetParts)
        {
            std::vector<int> parts;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                parts = window->statusBarParts;
            }
            const size_t requested = static_cast<size_t>(wParam);
            auto destination = reinterpret_cast<int*>(lParam);
            if (destination)
            {
                const size_t count = (std::min)(requested, parts.size());
                for (size_t index = 0; index < count; ++index)
                {
                    if (!TryWriteGuestValue(destination + index, parts[index]))
                    {
                        return 0;
                    }
                }
            }
            return static_cast<LRESULT>(parts.size());
        }
        if (message == StatusBarSetTextW)
        {
            const UINT part = LOBYTE(wParam);
            const UINT style = static_cast<UINT>(wParam) & 0xff00u;
            std::wstring text;
            if (lParam && !TryReadGuestWideString(reinterpret_cast<LPCWSTR>(lParam), &text))
            {
                return FALSE;
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (part == 0xffu)
                {
                    window->statusBarSimpleText = std::move(text);
                    window->statusBarSimpleStyle = style;
                }
                else
                {
                    if (part >= window->statusBarTexts.size())
                    {
                        return FALSE;
                    }
                    window->statusBarTexts[part] = std::move(text);
                    window->statusBarTextStyles[part] = style;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == StatusBarGetTextW || message == StatusBarGetTextLengthW)
        {
            const UINT part = LOWORD(wParam);
            std::wstring text;
            UINT style = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (part == 0xffu)
                {
                    text = window->statusBarSimpleText;
                    style = window->statusBarSimpleStyle;
                }
                else
                {
                    if (part >= window->statusBarTexts.size())
                    {
                        return 0;
                    }
                    text = window->statusBarTexts[part];
                    style = window->statusBarTextStyles[part];
                }
            }
            if (message == StatusBarGetTextW &&
                !TryWriteGuestWideString(reinterpret_cast<LPWSTR>(lParam), text.size() + 1, text, nullptr))
            {
                return 0;
            }
            return MAKELONG(static_cast<WORD>((std::min)(text.size(), static_cast<size_t>(0xffff))),
                static_cast<WORD>(style));
        }
        if (message == StatusBarGetRect)
        {
            const size_t part = static_cast<size_t>(wParam);
            RECT result = {};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (part >= window->statusBarParts.size())
                {
                    return FALSE;
                }
                result.left = part == 0 ? 0 : window->statusBarParts[part - 1];
                result.right = window->statusBarParts[part] < 0
                    ? window->surface.Width()
                    : window->statusBarParts[part];
                result.top = 0;
                result.bottom = window->surface.Height();
            }
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
        }
        if (message == StatusBarSetMinimumHeight)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            window->statusBarMinimumHeight = (std::max)(1, static_cast<int>(wParam));
            return 0;
        }
        if (message == StatusBarSetSimple)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->statusBarSimple = wParam != FALSE;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == StatusBarIsSimple)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->statusBarSimple ? TRUE : FALSE;
        }
    }

    if (controlKind == BuiltinControlKind::Header)
    {
        HWND listView = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            listView = window->headerListView;
        }
        const auto list = listView ? FindWindow(listView) : nullptr;
        if (list && message == HeaderDeleteItem)
            return BuiltinControlProcedure(list, ListViewDeleteColumn, wParam, 0);
        if (list && message == HeaderSetOrderArray)
            return BuiltinControlProcedure(list, ListViewSetColumnOrderArray, wParam, lParam);
        if (message == HeaderInsertItemA || message == HeaderGetItemA || message == HeaderSetItemA)
        {
            const UINT wide = message == HeaderInsertItemA ? HeaderInsertItemW :
                message == HeaderSetItemA ? HeaderSetItemW : HeaderGetItemW;
            return DispatchAnsiControlItem<GuestHeaderItemW>(lParam, HeaderItemText,
                message == HeaderGetItemA ? AnsiControlText::Output : AnsiControlText::Input,
                message == HeaderInsertItemA ? -1 : FALSE,
                [&](LPARAM item) { return BuiltinControlProcedure(window, wide, wParam, item); });
        }
        if (message == HeaderGetItemCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->headerItems.size());
        }
        if (message == HeaderSetImageList || message == HeaderGetImageList)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (message == HeaderGetImageList) return reinterpret_cast<LRESULT>(window->headerImageList);
            const HANDLE previous = window->headerImageList;
            window->headerImageList = reinterpret_cast<HANDLE>(lParam);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == HeaderInsertItemW || message == HeaderSetItemW || message == HeaderGetItemW)
        {
            auto guestItem = reinterpret_cast<GuestHeaderItemW*>(lParam);
            GuestHeaderItemW item = {};
            if (!TryReadGuestValue(guestItem, &item))
                return message == HeaderInsertItemW ? -1 : FALSE;
            const int requested = static_cast<int>(wParam);
            if (message == HeaderGetItemW)
            {
                std::wstring text;
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (requested < 0 || static_cast<size_t>(requested) >= window->headerItems.size()) return FALSE;
                    const size_t index = static_cast<size_t>(requested);
                    text = window->headerItems[index];
                    if ((item.mask & HeaderItemWidth) != 0) item.width = window->headerItemWidths[index];
                    if ((item.mask & HeaderItemFormat) != 0) item.format = window->headerItemFormats[index];
                    if ((item.mask & HeaderItemParam) != 0) item.itemData = window->headerItemData[index];
                    if ((item.mask & HeaderItemImage) != 0) item.image = window->headerItemImages[index];
                    if ((item.mask & HeaderItemOrder) != 0) item.order = window->headerItemOrders[index];
                }
                if ((item.mask & HeaderItemText) != 0 &&
                    !TryWriteGuestWideString(item.text,
                        static_cast<size_t>((std::max)(0, item.textCapacity)), text, nullptr)) return FALSE;
                return TryWriteGuestValue(guestItem, item) ? TRUE : FALSE;
            }
            std::wstring text;
            if ((item.mask & HeaderItemText) != 0 && !TryReadGuestWideString(item.text, &text))
                return message == HeaderInsertItemW ? -1 : FALSE;
            if (list)
            {
                int column = requested;
                if (message == HeaderInsertItemW)
                {
                    GuestListViewColumnW source{};
                    source.mask = ListViewColumnText | ListViewColumnWidth | ListViewColumnFormat | ListViewColumnImage;
                    source.text = const_cast<LPWSTR>(text.c_str());
                    source.width = (item.mask & HeaderItemWidth) ? item.width : 120;
                    source.format = (item.mask & HeaderItemFormat) ? item.format & 3 : 0;
                    source.image = (item.mask & HeaderItemImage) ? item.image : -1;
                    if (item.mask & HeaderItemOrder)
                    { source.mask |= ListViewColumnOrder; source.order = item.order; }
                    column = static_cast<int>(BuiltinControlProcedure(list, ListViewInsertColumnW, wParam,
                        reinterpret_cast<LPARAM>(&source)));
                    if (column < 0) return -1;
                }
                {
                    std::lock_guard<std::mutex> guard(list->lock);
                    if (list->destroyed || column < 0 || static_cast<size_t>(column) >= list->listViewColumns.size() ||
                        ((item.mask & HeaderItemOrder) && (item.order < 0 ||
                            static_cast<size_t>(item.order) >= list->listViewColumns.size()))) return FALSE;
                    const auto index = static_cast<size_t>(column);
                    if (item.mask & HeaderItemText) list->listViewColumns[index] = std::move(text);
                    if (item.mask & HeaderItemWidth) list->listViewColumnWidths[index] = (std::max)(0, item.width);
                    if (item.mask & HeaderItemFormat)
                    {
                        list->listViewColumnFormats[index] = (list->listViewColumnFormats[index] & ~3) | (item.format & 3);
                        list->listViewHeaderExtraFormats[index] = item.format & ~3;
                    }
                    if (item.mask & HeaderItemParam) list->listViewHeaderItemData[index] = item.itemData;
                    if (item.mask & HeaderItemImage) list->listViewColumnImages[index] = item.image;
                    if (item.mask & HeaderItemOrder) MoveListViewColumn(list->listViewColumnOrders, index, item.order);
                    ++list->listViewColumnRevision;
                }
                SyncListViewHeader(list);
                InvalidateGuestRect(listView, nullptr, TRUE, nullptr);
                return message == HeaderInsertItemW ? column : TRUE;
            }
            int result = FALSE;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (message == HeaderInsertItemW)
                {
                    const size_t position = requested < 0 ? window->headerItems.size() :
                        (std::min)(static_cast<size_t>(requested), window->headerItems.size());
                    window->headerItems.insert(window->headerItems.begin() + position, std::move(text));
                    window->headerItemWidths.insert(window->headerItemWidths.begin() + position,
                        (item.mask & HeaderItemWidth) != 0 ? (std::max)(0, item.width) : 120);
                    window->headerItemFormats.insert(window->headerItemFormats.begin() + position,
                        (item.mask & HeaderItemFormat) != 0 ? item.format : 0);
                    window->headerItemData.insert(window->headerItemData.begin() + position,
                        (item.mask & HeaderItemParam) != 0 ? item.itemData : 0);
                    window->headerItemImages.insert(window->headerItemImages.begin() + position,
                        (item.mask & HeaderItemImage) != 0 ? item.image : -1);
                    window->headerItemOrders.insert(window->headerItemOrders.begin() + position,
                        (item.mask & HeaderItemOrder) != 0 ? item.order : static_cast<int>(position));
                    result = static_cast<int>(position);
                }
                else
                {
                    if (requested < 0 || static_cast<size_t>(requested) >= window->headerItems.size()) return FALSE;
                    const size_t index = static_cast<size_t>(requested);
                    if ((item.mask & HeaderItemText) != 0) window->headerItems[index] = std::move(text);
                    if ((item.mask & HeaderItemWidth) != 0) window->headerItemWidths[index] = (std::max)(0, item.width);
                    if ((item.mask & HeaderItemFormat) != 0) window->headerItemFormats[index] = item.format;
                    if ((item.mask & HeaderItemParam) != 0) window->headerItemData[index] = item.itemData;
                    if ((item.mask & HeaderItemImage) != 0) window->headerItemImages[index] = item.image;
                    if ((item.mask & HeaderItemOrder) != 0) window->headerItemOrders[index] = item.order;
                    result = TRUE;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return result;
        }
        if (message == HeaderDeleteItem)
        {
            const size_t index = static_cast<size_t>(wParam);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (index >= window->headerItems.size()) return FALSE;
                window->headerItems.erase(window->headerItems.begin() + index);
                window->headerItemWidths.erase(window->headerItemWidths.begin() + index);
                window->headerItemFormats.erase(window->headerItemFormats.begin() + index);
                window->headerItemData.erase(window->headerItemData.begin() + index);
                window->headerItemImages.erase(window->headerItemImages.begin() + index);
                window->headerItemOrders.erase(window->headerItemOrders.begin() + index);
                for (size_t item = 0; item < window->headerItemOrders.size(); ++item)
                    window->headerItemOrders[item] = static_cast<int>(item);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == HeaderGetItemRect || message == HeaderHitTest)
        {
            std::vector<int> widths;
            std::vector<int> orders;
            int headerHeight = GuestMetrics::ListViewHeaderHeight;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                widths = window->headerItemWidths;
                orders = window->headerItemOrders;
                headerHeight = window->listViewHeaderHeight;
            }
            std::vector<size_t> display(widths.size());
            std::iota(display.begin(), display.end(), static_cast<size_t>(0));
            if (orders.size() == display.size())
                std::stable_sort(display.begin(), display.end(), [&orders](size_t left, size_t right)
                { return orders[left] < orders[right]; });
            int left = 0;
            if (message == HeaderGetItemRect)
            {
                const size_t requested = static_cast<size_t>(wParam);
                if (requested >= widths.size()) return FALSE;
                for (const size_t item : display)
                {
                    if (item == requested) break;
                    left += widths[item];
                }
                RECT result{ left, 0, left + widths[requested], headerHeight };
                return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
            }
            auto destination = reinterpret_cast<GuestHeaderHitTestInfo*>(lParam);
            GuestHeaderHitTestInfo hit = {};
            if (!TryReadGuestValue(destination, &hit)) return -1;
            hit.item = -1;
            hit.flags = 1;
            for (const size_t item : display)
            {
                const int right = left + widths[item];
                if (hit.point.x >= left && hit.point.x < right && hit.point.y >= 0 &&
                    hit.point.y < headerHeight)
                {
                    hit.item = static_cast<int>(item);
                    hit.flags = 2;
                    break;
                }
                left = right;
            }
            TryWriteGuestValue(destination, hit);
            return hit.item;
        }
        if (message == HeaderLayout)
        {
            GuestHeaderLayout layout = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestHeaderLayout*>(lParam), &layout)) return FALSE;
            RECT available = {};
            GuestWindowPosition position = {};
            if (!TryReadGuestValue(layout.rect, &available) ||
                !TryReadGuestValue(layout.windowPosition, &position)) return FALSE;
            int headerHeight = GuestMetrics::ListViewHeaderHeight;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                headerHeight = window->listViewHeaderHeight;
            }
            position.x = available.left;
            position.y = available.top;
            position.cx = (std::max)(0L, available.right - available.left);
            position.cy = headerHeight;
            position.flags = 0;
            available.top = (std::min)(available.bottom, available.top + headerHeight);
            return TryWriteGuestValue(layout.rect, available) &&
                TryWriteGuestValue(layout.windowPosition, position) ? TRUE : FALSE;
        }
        if (message == HeaderOrderToIndex)
        {
            const int requested = static_cast<int>(wParam);
            std::lock_guard<std::mutex> guard(window->lock);
            const auto found = std::find(window->headerItemOrders.begin(),
                window->headerItemOrders.end(), requested);
            return found == window->headerItemOrders.end()
                ? -1 : static_cast<LRESULT>(found - window->headerItemOrders.begin());
        }
        if (message == HeaderGetOrderArray || message == HeaderSetOrderArray)
        {
            const size_t count = static_cast<size_t>(wParam);
            auto values = reinterpret_cast<int*>(lParam);
            if (!values || count > 256) return FALSE;
            if (message == HeaderSetOrderArray)
            {
                std::vector<int> display(count);
                for (size_t position = 0; position < count; ++position)
                    if (!TryReadGuestValue(values + position, &display[position])) return FALSE;
                std::lock_guard<std::mutex> guard(window->lock);
                if (count != window->headerItems.size()) return FALSE;
                for (size_t position = 0; position < count; ++position)
                {
                    const int item = display[position];
                    if (item < 0 || static_cast<size_t>(item) >= count) return FALSE;
                    window->headerItemOrders[static_cast<size_t>(item)] = static_cast<int>(position);
                }
                return TRUE;
            }
            std::vector<int> display(count);
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (count != window->headerItems.size()) return FALSE;
                for (size_t item = 0; item < count; ++item)
                    display[static_cast<size_t>(window->headerItemOrders[item])] = static_cast<int>(item);
            }
            for (size_t position = 0; position < count; ++position)
                if (!TryWriteGuestValue(values + position, display[position])) return FALSE;
            return TRUE;
        }
    }

    if (controlKind == BuiltinControlKind::TreeView)
    {
        const auto treeToken = [](HANDLE item)
        {
            return reinterpret_cast<ULONG_PTR>(item);
        };
        const auto isTreeRoot = [&treeToken](HANDLE item)
        {
            return item == nullptr || static_cast<INT_PTR>(treeToken(item)) == -0x10000;
        };

        if (message == TreeGetCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->treeNodes.size());
        }
        if (message == TreeGetIndent || message == TreeSetIndent)
        {
            if (message == TreeGetIndent)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                return window->treeIndent;
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->treeIndent = (std::max)(0, static_cast<int>(wParam));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return 0;
        }
        if (message == TreeGetItemHeight || message == TreeSetItemHeight)
        {
            int previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->treeItemHeight;
                if (message == TreeGetItemHeight) return previous;
                window->treeItemHeight = wParam == static_cast<WPARAM>(-1)
                    ? 18 : (std::max)(1, static_cast<int>(wParam));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == TreeGetImageList || message == TreeSetImageList)
        {
            const size_t imageList = static_cast<size_t>(wParam);
            if (imageList >= 2) return 0;
            if (message == TreeGetImageList)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                return reinterpret_cast<LRESULT>(window->treeImageLists[imageList]);
            }
            HANDLE previous = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->treeImageLists[imageList];
                window->treeImageLists[imageList] = reinterpret_cast<HANDLE>(lParam);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == TreeSetBackgroundColor || message == TreeSetTextColor ||
            message == TreeGetBackgroundColor || message == TreeGetTextColor)
        {
            if (message == TreeGetBackgroundColor || message == TreeGetTextColor)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                return message == TreeGetBackgroundColor
                    ? window->treeBackgroundColor : window->treeTextColor;
            }
            COLORREF previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                COLORREF* target = message == TreeSetBackgroundColor
                    ? &window->treeBackgroundColor : &window->treeTextColor;
                previous = *target;
                *target = static_cast<COLORREF>(lParam);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == TreeInsertItemW)
        {
            GuestTreeInsertW insertion = {};
            if (!TryReadGuestValue(reinterpret_cast<const GuestTreeInsertW*>(lParam), &insertion))
                return 0;
            std::wstring text;
            if ((insertion.item.mask & TreeItemText) != 0 &&
                reinterpret_cast<INT_PTR>(insertion.item.text) != -1 &&
                !TryReadGuestWideString(insertion.item.text, &text))
                return 0;

            ULONG_PTR result = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const ULONG_PTR parent = isTreeRoot(insertion.parent) ? 0 : treeToken(insertion.parent);
                if (parent != 0 && !FindTreeNode(window->treeNodes, parent)) return 0;
                do
                {
                    result = window->nextTreeToken++;
                } while (result == 0 || FindTreeNode(window->treeNodes, result));
                TreeNode node;
                node.token = result;
                node.parent = parent;
                node.text = std::move(text);
                node.itemData = (insertion.item.mask & TreeItemParam) != 0
                    ? insertion.item.itemData : 0;
                node.state = (insertion.item.mask & TreeItemState) != 0
                    ? insertion.item.state & insertion.item.stateMask : 0;
                node.image = (insertion.item.mask & TreeItemImage) != 0
                    ? insertion.item.image : -1;
                node.selectedImage = (insertion.item.mask & TreeItemSelectedImage) != 0
                    ? insertion.item.selectedImage : -1;
                node.declaredChildren = (insertion.item.mask & TreeItemChildren) != 0
                    ? insertion.item.children : 0;

                const INT_PTR insertAfter = reinterpret_cast<INT_PTR>(insertion.insertAfter);
                auto position = window->treeNodes.end();
                if (insertAfter == -0xffff)
                {
                    position = std::find_if(window->treeNodes.begin(), window->treeNodes.end(),
                        [parent](const TreeNode& candidate) { return candidate.parent == parent; });
                }
                else if (insertAfter == -0xfffd)
                {
                    position = std::find_if(window->treeNodes.begin(), window->treeNodes.end(),
                        [&node, parent](const TreeNode& candidate)
                        {
                            return candidate.parent == parent && _wcsicmp(candidate.text.c_str(), node.text.c_str()) > 0;
                        });
                }
                else if (insertAfter > 0)
                {
                    const ULONG_PTR afterToken = treeToken(insertion.insertAfter);
                    const auto found = std::find_if(window->treeNodes.begin(), window->treeNodes.end(),
                        [afterToken, parent](const TreeNode& candidate)
                        {
                            return candidate.token == afterToken && candidate.parent == parent;
                        });
                    if (found != window->treeNodes.end()) position = found + 1;
                }
                window->treeNodes.insert(position, std::move(node));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return reinterpret_cast<LRESULT>(reinterpret_cast<HANDLE>(result));
        }
        if (message == TreeGetItemW || message == TreeSetItemW)
        {
            auto destination = reinterpret_cast<GuestTreeItemW*>(lParam);
            GuestTreeItemW item = {};
            if (!TryReadGuestValue(destination, &item)) return FALSE;
            const ULONG_PTR token = treeToken(item.item);
            if (message == TreeGetItemW)
            {
                std::wstring text;
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    const TreeNode* node = FindTreeNode(window->treeNodes, token);
                    if (!node) return FALSE;
                    text = node->text;
                    if ((item.mask & TreeItemHandle) != 0) item.item = reinterpret_cast<HANDLE>(node->token);
                    if ((item.mask & TreeItemState) != 0) item.state = node->state & item.stateMask;
                    if ((item.mask & TreeItemImage) != 0) item.image = node->image;
                    if ((item.mask & TreeItemSelectedImage) != 0) item.selectedImage = node->selectedImage;
                    if ((item.mask & TreeItemChildren) != 0)
                    {
                        const bool actualChildren = std::any_of(window->treeNodes.begin(), window->treeNodes.end(),
                            [token](const TreeNode& candidate) { return candidate.parent == token; });
                        item.children = actualChildren ? 1 : node->declaredChildren;
                    }
                    if ((item.mask & TreeItemParam) != 0) item.itemData = node->itemData;
                }
                if ((item.mask & TreeItemText) != 0 &&
                    !TryWriteGuestWideString(item.text,
                        static_cast<size_t>((std::max)(0, item.textCapacity)), text, nullptr)) return FALSE;
                return TryWriteGuestValue(destination, item) ? TRUE : FALSE;
            }

            std::wstring text;
            if ((item.mask & TreeItemText) != 0 &&
                reinterpret_cast<INT_PTR>(item.text) != -1 &&
                !TryReadGuestWideString(item.text, &text)) return FALSE;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                TreeNode* node = FindTreeNode(window->treeNodes, token);
                if (!node) return FALSE;
                if ((item.mask & TreeItemText) != 0) node->text = std::move(text);
                if ((item.mask & TreeItemState) != 0)
                    node->state = (node->state & ~item.stateMask) | (item.state & item.stateMask);
                if ((item.mask & TreeItemImage) != 0) node->image = item.image;
                if ((item.mask & TreeItemSelectedImage) != 0) node->selectedImage = item.selectedImage;
                if ((item.mask & TreeItemChildren) != 0) node->declaredChildren = item.children;
                if ((item.mask & TreeItemParam) != 0) node->itemData = item.itemData;
                if ((node->state & TreeStateSelected) != 0) window->treeSelectedItem = token;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == TreeDeleteItem)
        {
            const HANDLE requested = reinterpret_cast<HANDLE>(lParam);
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (isTreeRoot(requested))
                {
                    changed = !window->treeNodes.empty();
                    window->treeNodes.clear();
                    window->treeSelectedItem = 0;
                    window->treeTopItem = 0;
                }
                else
                {
                    const ULONG_PTR token = treeToken(requested);
                    if (!FindTreeNode(window->treeNodes, token)) return FALSE;
                    std::vector<ULONG_PTR> removal{ token };
                    for (size_t index = 0; index < removal.size(); ++index)
                    {
                        const ULONG_PTR parent = removal[index];
                        for (const auto& node : window->treeNodes)
                            if (node.parent == parent) removal.push_back(node.token);
                    }
                    window->treeNodes.erase(std::remove_if(window->treeNodes.begin(), window->treeNodes.end(),
                        [&removal](const TreeNode& node)
                        {
                            return std::find(removal.begin(), removal.end(), node.token) != removal.end();
                        }), window->treeNodes.end());
                    if (std::find(removal.begin(), removal.end(), window->treeSelectedItem) != removal.end())
                        window->treeSelectedItem = 0;
                    if (std::find(removal.begin(), removal.end(), window->treeTopItem) != removal.end())
                        window->treeTopItem = 0;
                    changed = true;
                }
            }
            if (changed) InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == TreeExpand)
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                TreeNode* node = FindTreeNode(window->treeNodes, treeToken(reinterpret_cast<HANDLE>(lParam)));
                if (!node) return FALSE;
                const UINT operation = static_cast<UINT>(wParam) & 0x000f;
                const UINT previous = node->state;
                if (operation == TreeExpandCollapse) node->state &= ~TreeStateExpanded;
                else if (operation == TreeExpandExpand) node->state |= TreeStateExpanded;
                else if (operation == TreeExpandToggle) node->state ^= TreeStateExpanded;
                changed = previous != node->state;
            }
            if (changed) InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == TreeGetItemState)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const TreeNode* node = FindTreeNode(window->treeNodes, treeToken(reinterpret_cast<HANDLE>(wParam)));
            return node ? node->state & static_cast<UINT>(lParam) : 0;
        }
        if (message == TreeGetNextItem)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const UINT relation = static_cast<UINT>(wParam);
            const ULONG_PTR token = treeToken(reinterpret_cast<HANDLE>(lParam));
            const auto visible = VisibleTreeNodes(window->treeNodes);
            ULONG_PTR result = 0;
            if (relation == TreeCaret) result = window->treeSelectedItem;
            else if (relation == TreeFirstVisible || relation == TreeLastVisible)
            {
                size_t first = 0;
                if (window->treeTopItem)
                {
                    const auto found = std::find_if(visible.begin(), visible.end(), [window](const VisibleTreeNode& item)
                    { return item.token == window->treeTopItem; });
                    if (found != visible.end()) first = static_cast<size_t>(found - visible.begin());
                }
                if (!visible.empty())
                {
                    const size_t rows = static_cast<size_t>((std::max)(1,
                        window->surface.Height() / (std::max)(1, window->treeItemHeight)));
                    const size_t last = (std::min)(visible.size() - 1, first + rows - 1);
                    result = relation == TreeFirstVisible ? visible[first].token : visible[last].token;
                }
            }
            else if (relation == TreeNextRoot)
            {
                const auto found = std::find_if(window->treeNodes.begin(), window->treeNodes.end(),
                    [](const TreeNode& node) { return node.parent == 0; });
                if (found != window->treeNodes.end()) result = found->token;
            }
            else if (relation == TreeParent)
            {
                const TreeNode* node = FindTreeNode(window->treeNodes, token);
                result = node ? node->parent : 0;
            }
            else if (relation == TreeChild)
            {
                const auto found = std::find_if(window->treeNodes.begin(), window->treeNodes.end(),
                    [token](const TreeNode& node) { return node.parent == token; });
                if (found != window->treeNodes.end()) result = found->token;
            }
            else if (relation == TreeNextVisible || relation == TreePreviousVisible)
            {
                const auto found = std::find_if(visible.begin(), visible.end(),
                    [token](const VisibleTreeNode& item) { return item.token == token; });
                if (found != visible.end())
                {
                    if (relation == TreeNextVisible && found + 1 != visible.end()) result = (found + 1)->token;
                    if (relation == TreePreviousVisible && found != visible.begin()) result = (found - 1)->token;
                }
            }
            else if (relation == TreeNextSibling || relation == TreePreviousSibling)
            {
                const TreeNode* node = FindTreeNode(window->treeNodes, token);
                if (node)
                {
                    std::vector<ULONG_PTR> siblings;
                    for (const auto& candidate : window->treeNodes)
                        if (candidate.parent == node->parent) siblings.push_back(candidate.token);
                    const auto found = std::find(siblings.begin(), siblings.end(), token);
                    if (found != siblings.end())
                    {
                        if (relation == TreeNextSibling && found + 1 != siblings.end()) result = *(found + 1);
                        if (relation == TreePreviousSibling && found != siblings.begin()) result = *(found - 1);
                    }
                }
            }
            return reinterpret_cast<LRESULT>(reinterpret_cast<HANDLE>(result));
        }
        if (message == TreeSelectItem)
        {
            const ULONG_PTR requested = treeToken(reinterpret_cast<HANDLE>(lParam));
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (requested && !FindTreeNode(window->treeNodes, requested)) return FALSE;
                if (wParam == TreeCaret)
                {
                    for (auto& node : window->treeNodes) node.state &= ~TreeStateSelected;
                    TreeNode* node = FindTreeNode(window->treeNodes, requested);
                    if (node) node->state |= TreeStateSelected;
                    window->treeSelectedItem = requested;
                }
                else if (wParam == TreeFirstVisible)
                {
                    window->treeTopItem = requested;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == TreeGetVisibleCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->treeItemHeight > 0
                ? (std::max)(1, window->surface.Height() / window->treeItemHeight) : 1;
        }
        if (message == TreeGetItemRect)
        {
            HANDLE requested = nullptr;
            if (!TryReadGuestValue(reinterpret_cast<const HANDLE*>(lParam), &requested)) return FALSE;
            RECT result = {};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const auto visible = VisibleTreeNodes(window->treeNodes);
                const ULONG_PTR token = treeToken(requested);
                const auto found = std::find_if(visible.begin(), visible.end(),
                    [token](const VisibleTreeNode& item) { return item.token == token; });
                if (found == visible.end()) return FALSE;
                size_t top = 0;
                if (window->treeTopItem)
                {
                    const auto topFound = std::find_if(visible.begin(), visible.end(), [window](const VisibleTreeNode& item)
                    { return item.token == window->treeTopItem; });
                    if (topFound != visible.end()) top = static_cast<size_t>(topFound - visible.begin());
                }
                const size_t itemIndex = static_cast<size_t>(found - visible.begin());
                const size_t visibleRows = static_cast<size_t>((std::max)(1,
                    window->surface.Height() / (std::max)(1, window->treeItemHeight)));
                if (itemIndex < top || itemIndex >= top + visibleRows) return FALSE;
                const int row = static_cast<int>(itemIndex - top);
                result.left = wParam ? found->depth * window->treeIndent + window->treeIndent + 2 : 0;
                result.top = row * window->treeItemHeight;
                result.right = window->surface.Width();
                result.bottom = result.top + window->treeItemHeight;
            }
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
        }
        if (message == TreeHitTest)
        {
            auto destination = reinterpret_cast<GuestTreeHitTestInfo*>(lParam);
            GuestTreeHitTestInfo hit = {};
            if (!TryReadGuestValue(destination, &hit)) return 0;
            hit.flags = 1;
            hit.item = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const auto visible = VisibleTreeNodes(window->treeNodes);
                size_t top = 0;
                if (window->treeTopItem)
                {
                    const auto topFound = std::find_if(visible.begin(), visible.end(), [window](const VisibleTreeNode& item)
                    { return item.token == window->treeTopItem; });
                    if (topFound != visible.end()) top = static_cast<size_t>(topFound - visible.begin());
                }
                const int row = hit.point.y >= 0 && window->treeItemHeight > 0
                    ? hit.point.y / window->treeItemHeight : -1;
                const size_t index = row < 0 ? visible.size() : top + static_cast<size_t>(row);
                if (index < visible.size())
                {
                    hit.item = reinterpret_cast<HANDLE>(visible[index].token);
                    hit.flags = 0x0046;
                }
            }
            TryWriteGuestValue(destination, hit);
            return reinterpret_cast<LRESULT>(hit.item);
        }
        if (message == TreeEnsureVisible)
        {
            const ULONG_PTR requested = treeToken(reinterpret_cast<HANDLE>(lParam));
            {
                std::lock_guard<std::mutex> guard(window->lock);
                TreeNode* node = FindTreeNode(window->treeNodes, requested);
                if (!node) return FALSE;
                ULONG_PTR parent = node->parent;
                while (parent)
                {
                    TreeNode* ancestor = FindTreeNode(window->treeNodes, parent);
                    if (!ancestor) break;
                    ancestor->state |= TreeStateExpanded;
                    parent = ancestor->parent;
                }
                window->treeTopItem = requested;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
    }

    if (controlKind == BuiltinControlKind::Progress)
    {
        if (message == ProgressSetRange || message == ProgressSetRange32)
        {
            int low = message == ProgressSetRange
                ? static_cast<int>(LOWORD(lParam))
                : static_cast<int>(wParam);
            int high = message == ProgressSetRange
                ? static_cast<int>(HIWORD(lParam))
                : static_cast<int>(lParam);
            LRESULT previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = message == ProgressSetRange
                    ? MAKELONG(LOWORD(window->progressMinimum), LOWORD(window->progressMaximum))
                    : 0;
                window->progressMinimum = low;
                window->progressMaximum = high;
                if (window->progressMinimum > window->progressMaximum)
                {
                    std::swap(window->progressMinimum, window->progressMaximum);
                }
                window->progressPosition = (std::max)(window->progressMinimum,
                    (std::min)(window->progressMaximum, window->progressPosition));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == ProgressSetPosition || message == ProgressDeltaPosition ||
            message == ProgressStep)
        {
            int previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->progressPosition;
                if (message == ProgressSetPosition)
                {
                    window->progressPosition = static_cast<int>(wParam);
                }
                else
                {
                    const int delta = message == ProgressDeltaPosition
                        ? static_cast<int>(wParam)
                        : window->progressStep;
                    window->progressPosition = SaturatingAdd(window->progressPosition, delta);
                }
                if (message == ProgressStep && window->progressMaximum > window->progressMinimum &&
                    window->progressPosition > window->progressMaximum)
                {
                    const int span = window->progressMaximum - window->progressMinimum;
                    window->progressPosition = window->progressMinimum +
                        (window->progressPosition - window->progressMinimum) % span;
                }
                window->progressPosition = (std::max)(window->progressMinimum,
                    (std::min)(window->progressMaximum, window->progressPosition));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == ProgressSetStep)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            const int previous = window->progressStep;
            window->progressStep = static_cast<int>(wParam);
            return previous;
        }
        if (message == ProgressGetStep)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->progressStep;
        }
        if (message == ProgressGetPosition)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->progressPosition;
        }
        if (message == ProgressGetRange)
        {
            GuestProgressRange range = {};
            {
                std::lock_guard<std::mutex> guard(window->lock);
                range.low = window->progressMinimum;
                range.high = window->progressMaximum;
            }
            if (lParam && !TryWriteGuestValue(reinterpret_cast<GuestProgressRange*>(lParam), range))
            {
                return 0;
            }
            return wParam ? range.low : range.high;
        }
        if (message == ProgressSetBarColor || message == ProgressSetBackgroundColor)
        {
            COLORREF previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                COLORREF& target = message == ProgressSetBarColor
                    ? window->progressBarColor
                    : window->progressBackgroundColor;
                previous = target;
                target = static_cast<COLORREF>(lParam);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == ProgressGetBarColor || message == ProgressGetBackgroundColor)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return message == ProgressGetBarColor
                ? window->progressBarColor
                : window->progressBackgroundColor;
        }
        if (message == ProgressSetState)
        {
            const UINT requested = static_cast<UINT>(wParam);
            if (requested < 1 || requested > 3)
            {
                return 0;
            }
            UINT previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->progressState;
                window->progressState = requested;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == ProgressGetState)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->progressState;
        }
        if (message == ProgressSetMarquee)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->progressMarquee = wParam != FALSE;
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
    }

    if (controlKind == BuiltinControlKind::Tab)
    {
        if (message == TabSetTooltips || message == TabGetTooltips)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (message == TabGetTooltips)
                return reinterpret_cast<LRESULT>(window->tabTooltips);
            window->tabTooltips = reinterpret_cast<HWND>(wParam);
            return 0;
        }
        if (message == TabSetImageList || message == TabGetImageList)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (message == TabGetImageList)
            {
                return reinterpret_cast<LRESULT>(window->tabImageList);
            }
            const HANDLE previous = window->tabImageList;
            window->tabImageList = reinterpret_cast<HANDLE>(lParam);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == TabGetItemCount)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return static_cast<LRESULT>(window->tabItems.size());
        }
        if (message == TabInsertItemW || message == TabSetItemW || message == TabGetItemW)
        {
            auto guestItem = reinterpret_cast<GuestTabItemW*>(lParam);
            GuestTabItemW item = {};
            if (!TryReadGuestValue(guestItem, &item))
            {
                return message == TabInsertItemW ? -1 : FALSE;
            }
            const int requested = static_cast<int>(wParam);
            if (message == TabGetItemW)
            {
                std::wstring text;
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (requested < 0 || static_cast<size_t>(requested) >= window->tabItems.size())
                    {
                        return FALSE;
                    }
                    const size_t index = static_cast<size_t>(requested);
                    text = window->tabItems[index];
                    if ((item.mask & TabItemImage) != 0) item.image = window->tabItemImages[index];
                    if ((item.mask & TabItemParam) != 0) item.itemData = window->tabItemData[index];
                    if ((item.mask & TabItemState) != 0)
                        item.state = window->tabItemStates[index] & item.stateMask;
                }
                if ((item.mask & TabItemText) != 0 &&
                    !TryWriteGuestWideString(item.text,
                        static_cast<size_t>((std::max)(0, item.textCapacity)), text, nullptr))
                {
                    return FALSE;
                }
                return TryWriteGuestValue(guestItem, item) ? TRUE : FALSE;
            }

            std::wstring text;
            if ((item.mask & TabItemText) != 0 && !TryReadGuestWideString(item.text, &text))
            {
                return message == TabInsertItemW ? -1 : FALSE;
            }
            int result = FALSE;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (message == TabInsertItemW)
                {
                    const size_t position = requested < 0
                        ? window->tabItems.size()
                        : (std::min)(static_cast<size_t>(requested), window->tabItems.size());
                    window->tabItems.insert(window->tabItems.begin() + position, std::move(text));
                    window->tabItemData.insert(window->tabItemData.begin() + position,
                        (item.mask & TabItemParam) != 0 ? item.itemData : 0);
                    window->tabItemImages.insert(window->tabItemImages.begin() + position,
                        (item.mask & TabItemImage) != 0 ? item.image : -1);
                    window->tabItemStates.insert(window->tabItemStates.begin() + position,
                        (item.mask & TabItemState) != 0 ? item.state & item.stateMask : 0);
                    if (window->tabSelectedItem < 0)
                    {
                        window->tabSelectedItem = 0;
                        window->tabFocusedItem = 0;
                    }
                    else
                    {
                        if (window->tabSelectedItem >= static_cast<int>(position)) ++window->tabSelectedItem;
                        if (window->tabFocusedItem >= static_cast<int>(position)) ++window->tabFocusedItem;
                    }
                    result = static_cast<int>(position);
                }
                else
                {
                    if (requested < 0 || static_cast<size_t>(requested) >= window->tabItems.size())
                    {
                        return FALSE;
                    }
                    const size_t index = static_cast<size_t>(requested);
                    if ((item.mask & TabItemText) != 0) window->tabItems[index] = std::move(text);
                    if ((item.mask & TabItemParam) != 0) window->tabItemData[index] = item.itemData;
                    if ((item.mask & TabItemImage) != 0) window->tabItemImages[index] = item.image;
                    if ((item.mask & TabItemState) != 0)
                        window->tabItemStates[index] =
                            (window->tabItemStates[index] & ~item.stateMask) | (item.state & item.stateMask);
                    result = TRUE;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return result;
        }
        if (message == TabDeleteItem || message == TabDeleteAllItems)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (message == TabDeleteAllItems)
                {
                    window->tabItems.clear();
                    window->tabItemData.clear();
                    window->tabItemImages.clear();
                    window->tabItemStates.clear();
                    window->tabSelectedItem = -1;
                    window->tabFocusedItem = -1;
                }
                else
                {
                    const size_t index = static_cast<size_t>(wParam);
                    if (index >= window->tabItems.size()) return FALSE;
                    window->tabItems.erase(window->tabItems.begin() + index);
                    window->tabItemData.erase(window->tabItemData.begin() + index);
                    window->tabItemImages.erase(window->tabItemImages.begin() + index);
                    window->tabItemStates.erase(window->tabItemStates.begin() + index);
                    if (window->tabItems.empty())
                    {
                        window->tabSelectedItem = -1;
                        window->tabFocusedItem = -1;
                    }
                    else
                    {
                        if (window->tabSelectedItem >= static_cast<int>(window->tabItems.size()))
                            window->tabSelectedItem = static_cast<int>(window->tabItems.size()) - 1;
                        if (window->tabFocusedItem >= static_cast<int>(window->tabItems.size()))
                            window->tabFocusedItem = window->tabSelectedItem;
                    }
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return TRUE;
        }
        if (message == TabGetCurrentSelection || message == TabGetCurrentFocus)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return message == TabGetCurrentSelection
                ? window->tabSelectedItem
                : window->tabFocusedItem;
        }
        if (message == TabSetCurrentSelection || message == TabSetCurrentFocus)
        {
            const int requested = static_cast<int>(wParam);
            int previous = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (requested < 0 || static_cast<size_t>(requested) >= window->tabItems.size())
                {
                    return -1;
                }
                if (message == TabSetCurrentSelection)
                {
                    previous = window->tabSelectedItem;
                    window->tabSelectedItem = requested;
                }
                else
                {
                    previous = window->tabFocusedItem;
                    window->tabFocusedItem = requested;
                }
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == TabSetItemSize)
        {
            DWORD previous = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = MAKELONG(window->tabItemWidth, window->tabItemHeight);
                window->tabItemWidth = (std::max)(1, static_cast<int>(LOWORD(lParam)));
                window->tabItemHeight = (std::max)(1, static_cast<int>(HIWORD(lParam)));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return previous;
        }
        if (message == TabSetPadding)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            window->tabHorizontalPadding = static_cast<int>(LOWORD(lParam));
            window->tabVerticalPadding = static_cast<int>(HIWORD(lParam));
            return 0;
        }
        if (message == TabGetRowCount)
        {
            return 1;
        }
        if (message == TabGetItemRect || message == TabHitTest)
        {
            std::vector<std::wstring> items;
            int fixedWidth = 0;
            int itemHeight = GuestMetrics::TabItemHeight;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                items = window->tabItems;
                fixedWidth = window->tabItemWidth;
                itemHeight = window->tabItemHeight;
            }
            const auto widthFor = [fixedWidth](const std::wstring& text)
            {
                return fixedWidth > 0 ? fixedWidth : (std::max)(32,
                    static_cast<int>((std::min)(text.size(), static_cast<size_t>(128))) *
                        MiniGdi::DefaultTextGlyphWidth + 16);
            };
            if (message == TabGetItemRect)
            {
                const int requested = static_cast<int>(wParam);
                if (requested < 0 || static_cast<size_t>(requested) >= items.size()) return FALSE;
                RECT result{ 1, 1, 1, 1 + itemHeight };
                for (int index = 0; index < requested; ++index)
                    result.left += widthFor(items[static_cast<size_t>(index)]);
                result.right = result.left + widthFor(items[static_cast<size_t>(requested)]);
                return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
            }
            auto destination = reinterpret_cast<GuestTabHitTestInfo*>(lParam);
            GuestTabHitTestInfo hit = {};
            if (!TryReadGuestValue(destination, &hit)) return -1;
            int left = 1;
            int found = -1;
            for (size_t index = 0; index < items.size(); ++index)
            {
                const int right = left + widthFor(items[index]);
                if (hit.point.x >= left && hit.point.x < right &&
                    hit.point.y >= 1 && hit.point.y < 1 + itemHeight)
                {
                    found = static_cast<int>(index);
                    hit.flags = 0;
                    break;
                }
                left = right;
            }
            if (found < 0) hit.flags = 1;
            TryWriteGuestValue(destination, hit);
            return found;
        }
        if (message == TabAdjustRect)
        {
            RECT result = {};
            if (!TryReadGuestValue(reinterpret_cast<const RECT*>(lParam), &result)) return FALSE;
            int itemHeight = GuestMetrics::TabItemHeight;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                itemHeight = window->tabItemHeight;
            }
            if (wParam)
            {
                result.left -= 2; result.right += 2; result.top -= itemHeight + 2; result.bottom += 2;
            }
            else
            {
                result.left += 2; result.right -= 2; result.top += itemHeight + 2; result.bottom -= 2;
            }
            return TryWriteGuestValue(reinterpret_cast<RECT*>(lParam), result) ? TRUE : FALSE;
        }
    }

    if (controlKind == BuiltinControlKind::UpDown)
    {
        if (message == UpDownSetRange || message == UpDownSetRange32)
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (message == UpDownSetRange)
                {
                    window->upDownMaximum = static_cast<short>(LOWORD(lParam));
                    window->upDownMinimum = static_cast<short>(HIWORD(lParam));
                }
                else
                {
                    window->upDownMinimum = static_cast<int>(wParam);
                    window->upDownMaximum = static_cast<int>(lParam);
                }
                const int low = (std::min)(window->upDownMinimum, window->upDownMaximum);
                const int high = (std::max)(window->upDownMinimum, window->upDownMaximum);
                window->upDownPosition = (std::max)(low, (std::min)(high, window->upDownPosition));
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return 0;
        }
        if (message == UpDownGetRange)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return MAKELONG(static_cast<short>(window->upDownMaximum),
                static_cast<short>(window->upDownMinimum));
        }
        if (message == UpDownGetRange32)
        {
            int minimum = 0;
            int maximum = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                minimum = window->upDownMinimum;
                maximum = window->upDownMaximum;
            }
            if (wParam && !TryWriteGuestValue(reinterpret_cast<int*>(wParam), minimum)) return 0;
            if (lParam && !TryWriteGuestValue(reinterpret_cast<int*>(lParam), maximum)) return 0;
            return 0;
        }
        if (message == UpDownSetPosition || message == UpDownSetPosition32)
        {
            int previous = 0;
            HWND buddy = nullptr;
            int current = 0;
            UINT numberBase = 10;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                previous = window->upDownPosition;
                const int requested = message == UpDownSetPosition
                    ? static_cast<short>(LOWORD(lParam)) : static_cast<int>(lParam);
                const int low = (std::min)(window->upDownMinimum, window->upDownMaximum);
                const int high = (std::max)(window->upDownMinimum, window->upDownMaximum);
                window->upDownPosition = (std::max)(low, (std::min)(high, requested));
                current = window->upDownPosition;
                buddy = window->upDownBuddy;
                numberBase = window->upDownBase;
            }
            if (buddy)
            {
                wchar_t buffer[40] = {};
                if (numberBase == 16) swprintf_s(buffer, L"%X", static_cast<unsigned int>(current));
                else swprintf_s(buffer, L"%d", current);
                SendGuestMessage(buddy, GuestAbi::WmSetText, 0,
                    reinterpret_cast<LPARAM>(buffer), nullptr);
            }
            InvalidateGuestRect(window->handle, nullptr, TRUE, nullptr);
            return message == UpDownSetPosition ? MAKELONG(static_cast<short>(previous), 0) : previous;
        }
        if (message == UpDownGetPosition || message == UpDownGetPosition32)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (message == UpDownGetPosition32 && lParam)
            {
                const BOOL success = TRUE;
                TryWriteGuestValue(reinterpret_cast<BOOL*>(lParam), success);
            }
            return message == UpDownGetPosition
                ? MAKELONG(static_cast<short>(window->upDownPosition), 0)
                : window->upDownPosition;
        }
        if (message == UpDownSetBuddy || message == UpDownGetBuddy)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (message == UpDownGetBuddy) return reinterpret_cast<LRESULT>(window->upDownBuddy);
            const HWND previous = window->upDownBuddy;
            window->upDownBuddy = reinterpret_cast<HWND>(wParam);
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == UpDownSetBase || message == UpDownGetBase)
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (message == UpDownGetBase) return window->upDownBase;
            if (wParam != 10 && wParam != 16) return 0;
            const UINT previous = window->upDownBase;
            window->upDownBase = static_cast<UINT>(wParam);
            return previous;
        }
    }

    if ((controlKind == BuiltinControlKind::Toolbar ||
        controlKind == BuiltinControlKind::Rebar ||
        controlKind == BuiltinControlKind::ListView ||
        controlKind == BuiltinControlKind::Header ||
        controlKind == BuiltinControlKind::Tab ||
        controlKind == BuiltinControlKind::Progress ||
        controlKind == BuiltinControlKind::TreeView ||
        controlKind == BuiltinControlKind::UpDown) && message >= 0x0400)
    {
        RuntimeDiagnostics::Record(
            L"COMMON CONTROL MESSAGE: handle " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(window->handle)) + L", code " +
            std::to_wstring(message) + L".");
    }

    switch (message)
    {
    case GuestAbi::WmNcCreate:
        return TRUE;
    case GuestAbi::WmNcCalcSize:
    case GuestAbi::WmNcPaint:
    case GuestAbi::WmNcActivate:
    case GuestAbi::WmNcHitTest:
    case GuestAbi::WmNcMouseMove:
    case GuestAbi::WmNcLButtonDown:
    case GuestAbi::WmNcLButtonUp:
    case WM_NCLBUTTONDBLCLK:
    case GuestAbi::WmNcRButtonDown:
    case GuestAbi::WmNcRButtonUp:
    case GuestAbi::WmNcMButtonDown:
    case GuestAbi::WmNcMButtonUp:
        return DefaultNonClientProcedure(window, message, wParam, lParam);
    case GuestAbi::WmWindowPosChanged:
    {
        GuestWindowPosition position{};
        if (!TryReadGuestValue(
            reinterpret_cast<const GuestWindowPosition*>(lParam), &position))
        {
            return 0;
        }
        if ((position.flags & GuestSwpNoMove) == 0)
        {
            CallWindowProcedure(window, GuestAbi::WmMove, 0,
                GuestAbi::MakeMouseLParam(
                    SignedCoordinateWord(position.x),
                    SignedCoordinateWord(position.y)));
        }
        if ((position.flags & GuestSwpNoSize) == 0)
        {
            RECT client{};
            if (!GetGuestClientRect(window->handle, &client, nullptr)) return 0;
            const UINT state = WindowSizeState(static_cast<DWORD>(
                GetGuestWindowLongPtr(window->handle, GuestAbi::GwlStyle, nullptr)));
            CallWindowProcedure(window, GuestAbi::WmSize, state,
                GuestAbi::MakeMouseLParam(
                    static_cast<WORD>((std::min)(client.right, 0xffffL)),
                    static_cast<WORD>((std::min)(client.bottom, 0xffffL))));
        }
        return 0;
    }
    case GuestAbi::WmEraseBkgnd:
        // BeginPaint owns the class-brush fallback. Returning zero gives it
        // the same negotiation as DefWindowProc without double-erasing.
        return 0;
    case GuestAbi::WmQueryEndSession:
        // Win32 DefWindowProc permits the session transition unless the
        // application explicitly handles WM_QUERYENDSESSION and vetoes it.
        return TRUE;
    case GuestAbi::WmEndSession:
        return 0;
    case GuestAbi::WmSysCommand:
        if ((wParam & GuestAbi::ScMask) == GuestAbi::ScClose)
            return CallWindowProcedure(window, GuestAbi::WmClose, 0, 0);
        if (const int command = SystemCommandShowMode(wParam); command >= 0)
            ShowGuestWindow(window->handle, command, nullptr);
        return 0;
    case GuestAbi::WmClose:
    {
        HWND handle = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            handle = window->handle;
        }
        DestroyGuestWindow(handle, nullptr);
        return 0;
    }
    case GuestAbi::WmGetTextLength:
    {
        if (controlKind == BuiltinControlKind::Edit) syncEditTitleFromHandle();
        std::lock_guard<std::mutex> guard(window->lock);
        return static_cast<LRESULT>((std::min)(
            window->title.size(),
            static_cast<size_t>((std::numeric_limits<LRESULT>::max)())));
    }
    case GuestAbi::WmGetText:
    {
        if (controlKind == BuiltinControlKind::Edit) syncEditTitleFromHandle();
        LPWSTR destination = reinterpret_cast<LPWSTR>(lParam);
        const size_t capacity = static_cast<size_t>((std::min)(
            wParam,
            static_cast<WPARAM>(MaximumBuiltinControlTextLength + 1)));
        if (!destination || capacity == 0)
        {
            return 0;
        }

        std::wstring text;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            text = window->title;
        }
        const size_t copied = (std::min)(text.size(), capacity - 1);
        if (copied != 0)
        {
            memcpy(destination, text.data(), copied * sizeof(wchar_t));
        }
        destination[copied] = L'\0';
        return static_cast<LRESULT>(copied);
    }
    case GuestAbi::WmSetText:
    {
        const LPCWSTR source = reinterpret_cast<LPCWSTR>(lParam);
        size_t length = 0;
        if (source)
        {
            while (length < MaximumBuiltinControlTextLength && source[length] != L'\0')
            {
                ++length;
            }
        }
        std::wstring text = source ? std::wstring(source, length) : std::wstring();
        HWND compositeOwner = nullptr;
        HWND comboChild = nullptr;
        HWND editChild = nullptr;
        std::wstring appliedText;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed)
            {
                return FALSE;
            }
            if ((controlKind == BuiltinControlKind::Edit ||
                controlKind == BuiltinControlKind::ComboBox) &&
                text.size() > window->editTextLimit)
            {
                text.resize(window->editTextLimit);
            }
            window->title = std::move(text);
            appliedText = window->title;
            compositeOwner = window->comboBoxExOwner;
            comboChild = window->comboBoxExCombo;
            editChild = window->comboBoxExEdit;
            window->editCaret = controlKind == BuiltinControlKind::Edit &&
                (window->style & GuestAbi::EsMultiline) != 0
                    ? 0 : window->title.size();
            window->editSelectionAnchor = window->editCaret;
            window->editSelectionEnd = window->editCaret;
            window->editFirstVisibleCharacter = 0;
            window->editFirstVisibleLine = 0;
            window->editHorizontalOffset = 0;
            if (controlKind == BuiltinControlKind::StatusBar && !window->statusBarTexts.empty())
            {
                window->statusBarTexts[0] = window->title;
            }
        }
        // Keep the three native ComboBoxEx identities text-compatible.  The
        // Edit is the visual/text endpoint for CBS_DROPDOWN, while callers may
        // still use WM_SETTEXT on the outer or inner combo HWND.
        if (compositeOwner)
        {
            if (const auto ownerRecord = FindWindow(compositeOwner))
            {
                std::lock_guard<std::mutex> guard(ownerRecord->lock);
                if (!ownerRecord->destroyed)
                {
                    ownerRecord->title = appliedText;
                    comboChild = ownerRecord->comboBoxExCombo;
                    editChild = ownerRecord->comboBoxExEdit;
                }
            }
        }
        const HWND currentHandle = window->handle;
        for (const HWND target : { comboChild, editChild })
        {
            if (!target || target == currentHandle) continue;
            if (const auto targetRecord = FindWindow(target))
            {
                std::lock_guard<std::mutex> guard(targetRecord->lock);
                if (!targetRecord->destroyed)
                {
                    targetRecord->title = appliedText;
                    targetRecord->editCaret = appliedText.size();
                    targetRecord->editSelectionAnchor = targetRecord->editCaret;
                    targetRecord->editSelectionEnd = targetRecord->editCaret;
                }
            }
            InvalidateGuestRect(target, nullptr, TRUE, nullptr);
        }
        if (controlKind == BuiltinControlKind::Edit) syncEditHandleFromTitle();
        invalidate();
        return TRUE;
    }
    case GuestAbi::WmSetFont:
    {
        MiniGdi::ObjectHandle requested = MiniGdi::InvalidObject;
        if (wParam != 0)
        {
            MiniGdi::ObjectKind objectKind;
            if (!ToMiniGdiObject(reinterpret_cast<HGDIOBJ>(wParam), &requested) ||
                !m_gdi.ObjectType(requested, &objectKind) ||
                objectKind != MiniGdi::ObjectKind::Font)
            {
                return 0;
            }
        }
        MiniGdi::FontMetrics fontMetrics{};
        if (!m_gdi.GetFontMetrics(requested, &fontMetrics))
        {
            fontMetrics.height = GuestMetrics::TextHeight;
            fontMetrics.averageWidth = GuestMetrics::TextWidth;
        }
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed)
            {
                return 0;
            }
            window->controlFont = requested;
            window->controlTextWidth = (std::max)(1, fontMetrics.averageWidth);
            window->controlTextHeight = (std::max)(1, fontMetrics.height);
            window->listViewHeaderHeight = controlKind == BuiltinControlKind::ListView &&
                (window->style & ListViewStyleNoColumnHeader) ? 0 : GuestMetrics::ControlHeightForText(window->controlTextHeight);
            window->listViewRowHeight = (std::max)(GuestMetrics::TextHeight,
                window->controlTextHeight);
        }
        if (controlKind == BuiltinControlKind::ListView) SyncListViewHeader(window, true);
        if (lParam != 0)
        {
            invalidate();
        }
        return 0;
    }
    case GuestAbi::WmGetFont:
    {
        std::lock_guard<std::mutex> guard(window->lock);
        return static_cast<LRESULT>(window->controlFont);
    }
    case GuestAbi::WmPaint:
    {
        if (controlKind == BuiltinControlKind::Edit) syncEditTitleFromHandle();
        std::wstring text;
        DWORD style = 0;
        bool enabled = false;
        bool visualStyles = false;
        bool pressed = false;
        UINT buttonCheck = 0;
        size_t caret = 0;
        size_t selectionAnchor = 0;
        size_t selectionEnd = 0;
        wchar_t passwordCharacter = L'\0';
        MiniGdi::ObjectHandle font = MiniGdi::InvalidObject;
        MiniGdi::Surface staticImage;
        std::vector<std::wstring> choiceItems;
        int selectedChoice = -1;
        bool comboDropped = false;
        std::vector<std::wstring> listColumns;
        std::vector<int> listColumnWidths;
        std::vector<int> listColumnOrders;
        ListViewRows listItems;
        std::vector<LPARAM> listViewItemData;
        std::vector<UINT> listViewItemStates;
        std::vector<int> listViewItemImages;
        HANDLE listViewImageList = nullptr;
        COLORREF listViewBackgroundColor = 0x00ffffff;
        COLORREF listViewTextColor = 0x00000000;
        COLORREF listViewTextBackgroundColor = 0x00ffffff;
        UINT listViewExtendedStyle = 0;
        int listViewSelectedItem = -1;
        int listViewTopItem = 0;
        int listViewEditItem = -1;
        UINT disabledScrollArrows = 0;
        bool listViewNotifyUnicode = true;
        bool listViewHasHeaderChild = false;
        std::wstring listViewEditText;
        size_t listViewEditCaret = 0;
        int controlTextWidth = GuestMetrics::TextWidth;
        int controlTextHeight = GuestMetrics::TextHeight;
        size_t editFirstVisibleLine = 0;
        int editHorizontalOffset = 0;
        int listViewHeaderHeight = GuestMetrics::ListViewHeaderHeight;
        int listViewRowHeight = GuestMetrics::TextHeight;
        std::vector<int> toolbarCommands;
        std::vector<int> toolbarBitmaps;
        std::vector<BYTE> toolbarButtonStates;
        std::vector<BYTE> toolbarButtonStyles;
        std::vector<std::wstring> toolbarButtonTexts;
        HANDLE toolbarImageList = nullptr;
        int toolbarButtonWidth = GuestMetrics::ToolbarButtonExtent;
        int toolbarButtonHeight = GuestMetrics::ToolbarButtonExtent;
        int toolbarBitmapWidth = GuestMetrics::DefaultBitmapExtent;
        int toolbarBitmapHeight = GuestMetrics::DefaultBitmapExtent;
        int toolbarPressedIndex = -1;
        std::vector<int> statusBarParts;
        std::vector<std::wstring> statusBarTexts;
        std::vector<UINT> statusBarTextStyles;
        UINT statusBarSimpleStyle = 0;
        std::wstring statusBarSimpleText;
        bool statusBarSimple = false;
        int progressMinimum = 0;
        int progressMaximum = 100;
        int progressPosition = 0;
        UINT progressState = 1;
        COLORREF progressBarColor = 0xffffffffu;
        COLORREF progressBackgroundColor = 0xffffffffu;
        bool progressMarquee = false;
        std::vector<std::wstring> tabItems;
        std::vector<LPARAM> tabItemData;
        std::vector<int> tabItemImages;
        HANDLE tabImageList = nullptr;
        int tabSelectedItem = -1;
        int tabFocusedItem = -1;
        int tabItemWidth = 0;
        int tabItemHeight = GuestMetrics::TabItemHeight;
        std::vector<std::wstring> headerItems;
        std::vector<int> headerItemWidths;
        std::vector<int> headerItemOrders;
        std::vector<int> headerItemFormats;
        std::vector<int> headerItemImages;
        HANDLE headerImageList = nullptr;
        int headerPressedItem = -1;
        std::vector<TreeNode> treeNodes;
        ULONG_PTR treeSelectedItem = 0;
        ULONG_PTR treeTopItem = 0;
        HANDLE treeImageList = nullptr;
        int treeIndent = 16;
        int treeItemHeight = 18;
        COLORREF treeBackgroundColor = 0x00ffffff;
        COLORREF treeTextColor = 0x00000000;
        HWND handle = nullptr;
        HWND parent = nullptr;
        UINT_PTR controlId = 0;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed)
            {
                return 0;
            }
            text = window->title;
            style = window->style;
            enabled = window->enabled;
            disabledScrollArrows = window->disabledScrollArrows[2];
            visualStyles = window->visualStyles && !GuestWindowThemeDisabled(window->handle);
            pressed = window->buttonPressed || window->buttonKeyboardPressed;
            buttonCheck = window->buttonCheck;
            caret = window->editCaret;
            selectionAnchor = window->editSelectionAnchor;
            selectionEnd = window->editSelectionEnd;
            passwordCharacter = window->editPasswordCharacter;
            font = window->controlFont;
            staticImage = window->staticImage;
            choiceItems = window->choiceItems;
            selectedChoice = window->selectedChoice;
            comboDropped = window->comboDropped ||
                ((window->style & 0x0003u) == ComboBoxStyleSimple);
            listColumns = window->listViewColumns;
            listColumnWidths = window->listViewColumnWidths;
            listColumnOrders = window->listViewColumnOrders;
            listItems = window->listViewItems;
            listViewItemData = window->listViewItemData;
            listViewItemStates = window->listViewItemStates;
            listViewItemImages = window->listViewItemImages;
            listViewImageList = window->listViewImageLists[1]
                ? window->listViewImageLists[1]
                : window->listViewImageLists[0];
            listViewBackgroundColor = window->listViewBackgroundColor;
            listViewTextColor = window->listViewTextColor;
            listViewTextBackgroundColor = window->listViewTextBackgroundColor;
            listViewExtendedStyle = window->listViewExtendedStyle;
            listViewSelectedItem = window->listViewSelectedItem;
            listViewTopItem = window->listViewTopItem;
            listViewEditItem = window->listViewEditItem;
            listViewEditText = window->listViewEditText;
            listViewNotifyUnicode = window->commonControlUnicode;
            listViewHasHeaderChild = window->listViewHeader != nullptr;
            listViewEditCaret = window->listViewEditCaret;
            controlTextWidth = window->controlTextWidth;
            controlTextHeight = window->controlTextHeight;
            editFirstVisibleLine = window->editFirstVisibleLine;
            editHorizontalOffset = window->editHorizontalOffset;
            listViewHeaderHeight = window->listViewHeaderHeight;
            listViewRowHeight = window->listViewRowHeight;
            toolbarCommands = window->toolbarCommands;
            toolbarBitmaps = window->toolbarBitmaps;
            toolbarButtonStates = window->toolbarButtonStates;
            toolbarButtonStyles = window->toolbarButtonStyles;
            toolbarButtonTexts = window->toolbarButtonTexts;
            toolbarImageList = window->toolbarImageList;
            toolbarButtonWidth = window->toolbarButtonWidth;
            toolbarButtonHeight = window->toolbarButtonHeight;
            toolbarBitmapWidth = window->toolbarBitmapWidth;
            toolbarBitmapHeight = window->toolbarBitmapHeight;
            toolbarPressedIndex = window->toolbarPressedIndex;
            statusBarParts = window->statusBarParts;
            statusBarTexts = window->statusBarTexts;
            statusBarTextStyles = window->statusBarTextStyles;
            statusBarSimpleStyle = window->statusBarSimpleStyle;
            statusBarSimpleText = window->statusBarSimpleText;
            statusBarSimple = window->statusBarSimple;
            progressMinimum = window->progressMinimum;
            progressMaximum = window->progressMaximum;
            progressPosition = window->progressPosition;
            progressState = window->progressState;
            progressBarColor = window->progressBarColor;
            progressBackgroundColor = window->progressBackgroundColor;
            progressMarquee = window->progressMarquee;
            tabItems = window->tabItems;
            tabItemData = window->tabItemData;
            tabItemImages = window->tabItemImages;
            tabImageList = window->tabImageList;
            tabSelectedItem = window->tabSelectedItem;
            tabFocusedItem = window->tabFocusedItem;
            tabItemWidth = window->tabItemWidth;
            tabItemHeight = window->tabItemHeight;
            headerItems = window->headerItems;
            headerItemWidths = window->headerItemWidths;
            headerItemOrders = window->headerItemOrders;
            headerItemFormats = window->headerItemFormats;
            headerItemImages = window->headerItemImages;
            headerImageList = window->headerImageList;
            headerPressedItem = window->headerPressedItem;
            treeNodes = window->treeNodes;
            treeSelectedItem = window->treeSelectedItem;
            treeTopItem = window->treeTopItem;
            treeImageList = window->treeImageLists[0];
            treeIndent = window->treeIndent;
            treeItemHeight = window->treeItemHeight;
            treeBackgroundColor = window->treeBackgroundColor;
            treeTextColor = window->treeTextColor;
            handle = window->handle;
            parent = controlKind == BuiltinControlKind::Toolbar
                ? window->toolbarNotificationWindow : window->parent;
            controlId = window->controlId;
        }

        if (controlKind == BuiltinControlKind::Edit && passwordCharacter != L'\0')
            text.assign(text.size(), passwordCharacter);

        std::vector<size_t> listDisplayColumns(listColumns.size());
        std::iota(listDisplayColumns.begin(), listDisplayColumns.end(), static_cast<size_t>(0));
        if (listColumnOrders.size() == listDisplayColumns.size())
        {
            std::stable_sort(listDisplayColumns.begin(), listDisplayColumns.end(),
                [&listColumnOrders](size_t left, size_t right)
            {
                return listColumnOrders[left] < listColumnOrders[right];
            });
        }

        GuestAbi::PaintStruct paint = {};
        const HDC dc = BeginGuestPaint(handle, &paint, nullptr);
        if (!dc)
        {
            return 0;
        }

        const MiniGdi::DcHandle guestDc = FromGuestDc(dc);
        MiniGdi::Surface* surface = m_gdi.GetSurface(guestDc);
        const bool staticControl = controlKind == BuiltinControlKind::Static;
        const DWORD buttonType = style & GuestAbi::BsTypeMask;
        const bool groupBox = controlKind == BuiltinControlKind::Button &&
            buttonType == GroupBoxButtonStyle;
        const bool radioButton = buttonType == 4 || buttonType == 9;
        const bool checkBox = controlKind == BuiltinControlKind::Button &&
            (style & 0x1000u) == 0 && // BS_PUSHLIKE
            (radioButton || buttonType == 2 || buttonType == 3 || buttonType == 5 || buttonType == 6);
        const bool ownerDrawStatic = staticControl &&
            (style & StaticTypeMask) == OwnerDrawStaticStyle;
        HBRUSH controlBrush = nullptr;
        MiniGdi::Color controlTextColor = enabled
            ? MiniGdi::OpaqueBlack : MiniGdi::MakeColor(128, 128, 128);
        MiniGdi::Color previousControlBackground{};
        const bool wantsControlColors = surface && parent && (staticControl ||
            groupBox || checkBox || controlKind == BuiltinControlKind::Edit);
        const auto clearPaintClip = [this, guestDc](MiniGdi::Surface& target)
        {
            MiniGdi::Region clip;
            if (!m_gdi.GetClipRegion(guestDc, &clip)) return;
            for (const auto& dirty : MiniGdi::IntersectRegion(
                MiniGdi::RectRegion(target.Bounds()), clip).rectangles)
            {
                for (int row = dirty.top; row < dirty.bottom; ++row)
                    std::fill_n(target.PixelAt(dirty.left, row),
                        dirty.right - dirty.left, MiniGdi::Transparent);
            }
        };
        if (wantsControlColors)
        {
            const bool editable = controlKind == BuiltinControlKind::Edit &&
                enabled && (style & GuestAbi::EsReadOnly) == 0;
            MiniGdi::ObjectHandle previousFont = MiniGdi::InvalidObject;
            const bool fontSelected = font != MiniGdi::InvalidObject &&
                m_gdi.SelectFont(guestDc, font, &previousFont);
            MiniGdi::Color previousColor{};
            MiniGdi::BackgroundMode previousMode{};
            m_gdi.SetTextColor(guestDc, controlTextColor, &previousColor);
            m_gdi.GetBackgroundColor(guestDc, &previousControlBackground);
            m_gdi.SetBackgroundMode(guestDc, MiniGdi::BackgroundMode::Transparent,
                &previousMode);
            controlBrush = reinterpret_cast<HBRUSH>(SendGuestMessage(parent,
                editable ? 0x0133u : 0x0138u, // WM_CTLCOLOREDIT / WM_CTLCOLORSTATIC
                reinterpret_cast<WPARAM>(dc), reinterpret_cast<LPARAM>(handle), nullptr));
            surface = m_gdi.GetSurface(guestDc);
            if (surface && ownerDrawStatic)
            {
                clearPaintClip(*surface);
                GuestDrawItem item{};
                item.controlType = 5; // ODT_STATIC
                item.controlId = static_cast<UINT>(controlId);
                item.itemAction = 1; // ODA_DRAWENTIRE
                item.itemState = enabled ? 0u : 0x0004u; // ODS_DISABLED
                item.itemWindow = handle;
                item.dc = dc;
                GetGuestClientRect(handle, &item.itemRect, nullptr);
                SendGuestMessage(parent, 0x002bu, item.controlId,
                    reinterpret_cast<LPARAM>(&item), nullptr); // WM_DRAWITEM
            }
            m_gdi.GetTextColor(guestDc, &controlTextColor);
            m_gdi.SetTextColor(guestDc, previousColor, nullptr);
            m_gdi.SetBackgroundColor(guestDc, previousControlBackground, nullptr);
            m_gdi.SetBackgroundMode(guestDc, previousMode, nullptr);
            if (fontSelected) m_gdi.SelectFont(guestDc, previousFont, nullptr);
            if (ownerDrawStatic)
            {
                EndGuestPaint(handle, &paint, nullptr);
                return 0;
            }
        }
        if (surface && parent && controlKind == BuiltinControlKind::Button &&
            (style & GuestAbi::BsTypeMask) == 0x0000000bu) // BS_OWNERDRAW
        {
            GuestDrawItem item{};
            item.controlType = 4; // ODT_BUTTON
            item.controlId = static_cast<UINT>(controlId);
            item.itemId = static_cast<UINT>(-1);
            item.itemAction = 0x0001; // ODA_DRAWENTIRE
            item.itemState = (pressed ? 0x0001u : 0u) |
                (m_focusWindow.load() == reinterpret_cast<ULONG_PTR>(handle) ? 0x0010u : 0u) |
                (!enabled ? 0x0004u : 0u);
            item.itemWindow = handle;
            item.dc = dc;
            item.itemRect = { 0, 0, surface->Width(), surface->Height() };
            SendGuestMessage(parent, 0x002b, static_cast<WPARAM>(controlId),
                reinterpret_cast<LPARAM>(&item), nullptr); // WM_DRAWITEM
            EndGuestPaint(handle, &paint, nullptr);
            return 0;
        }
        const bool ownerDrawChoice = surface && parent &&
            (controlKind == BuiltinControlKind::ListBox || controlKind == BuiltinControlKind::ComboBox) &&
            (style & 0x0030u) != 0;
        if (ownerDrawChoice)
        {
            const int width = surface->Width();
            const int height = surface->Height();
            const UINT controlType = controlKind == BuiltinControlKind::ListBox ? 2u : 3u;
            int rowTop = controlKind == BuiltinControlKind::ComboBox
                ? (comboDropped ? (std::min)(height, GuestMetrics::ControlHeightForText(controlTextHeight)) : 0) : 0;
            const size_t first = controlKind == BuiltinControlKind::ComboBox && !comboDropped && selectedChoice >= 0
                ? static_cast<size_t>(selectedChoice) : 0;
            const size_t end = controlKind == BuiltinControlKind::ComboBox && !comboDropped
                ? (selectedChoice >= 0 ? first + 1 : 0) : choiceItems.size();
            for (size_t index = first; index < end && rowTop < height; ++index)
            {
                GuestMeasureItem measure{ controlType, static_cast<UINT>(controlId), static_cast<UINT>(index),
                    static_cast<UINT>(width), static_cast<UINT>(GuestMetrics::ControlHeightForText(controlTextHeight)), 0 };
                SendGuestMessage(parent, 0x002c, static_cast<WPARAM>(controlId), reinterpret_cast<LPARAM>(&measure), nullptr);
                const int rowHeight = (std::max)(1, static_cast<int>(measure.itemHeight));
                GuestDrawItem item{}; item.controlType = controlType; item.controlId = static_cast<UINT>(controlId);
                item.itemId = static_cast<UINT>(index); item.itemAction = 0x0001; item.itemWindow = handle; item.dc = dc;
                item.itemState = static_cast<int>(index) == selectedChoice ? (0x0001u | 0x0010u) : 0u;
                item.itemRect = { 0, rowTop, width, (std::min)(height, SaturatingAdd(rowTop, rowHeight)) };
                SendGuestMessage(parent, 0x002b, static_cast<WPARAM>(controlId), reinterpret_cast<LPARAM>(&item), nullptr);
                rowTop = item.itemRect.bottom;
            }
            EndGuestPaint(handle, &paint, nullptr); return 0;
        }
        const bool supportsCustomDraw =
            controlKind == BuiltinControlKind::ListView ||
            controlKind == BuiltinControlKind::TreeView ||
            controlKind == BuiltinControlKind::Tab ||
            controlKind == BuiltinControlKind::Toolbar ||
            controlKind == BuiltinControlKind::Header;
        const auto sendCustomDraw = [this, parent, handle, controlId, dc,
            controlKind, listViewTextColor, listViewTextBackgroundColor,
            treeTextColor, treeBackgroundColor](
            DWORD stage, const RECT& bounds, DWORD_PTR itemSpec = 0,
            UINT itemState = 0, LPARAM itemData = 0, int subItem = 0,
            COLORREF* customText = nullptr, COLORREF* customBackground = nullptr) -> DWORD
        {
            if (!parent) return CustomDrawDoDefault;
            GuestCustomDrawNotification notification{};
            notification.header = GuestNotifyHeader{ handle, controlId, NotifyCustomDraw };
            notification.drawStage = stage;
            notification.dc = dc;
            notification.bounds = bounds;
            notification.itemSpec = itemSpec;
            notification.itemState = itemState;
            notification.itemData = itemData;
            if (controlKind == BuiltinControlKind::ListView)
            {
                // NMLVCUSTOMDRAW appends clrText, clrTextBk and iSubItem to
                // NMCUSTOMDRAW. These fields are writable by the owner.
                const COLORREF initialText = customText ? *customText : listViewTextColor;
                const COLORREF initialBackground = customBackground
                    ? *customBackground : listViewTextBackgroundColor;
                memcpy(notification.controlSpecific, &initialText,
                    sizeof(initialText));
                memcpy(notification.controlSpecific + sizeof(COLORREF),
                    &initialBackground, sizeof(initialBackground));
                memcpy(notification.controlSpecific + 2 * sizeof(COLORREF),
                    &subItem, sizeof(subItem));
            }
            else if (controlKind == BuiltinControlKind::TreeView)
            {
                const COLORREF initialText = customText ? *customText : treeTextColor;
                const COLORREF initialBackground = customBackground
                    ? *customBackground : treeBackgroundColor;
                memcpy(notification.controlSpecific, &initialText,
                    sizeof(initialText));
                memcpy(notification.controlSpecific + sizeof(COLORREF),
                    &initialBackground, sizeof(initialBackground));
                memcpy(notification.controlSpecific + 2 * sizeof(COLORREF),
                    &subItem, sizeof(subItem)); // NMTVCUSTOMDRAW::iLevel
            }
            else if (controlKind == BuiltinControlKind::Toolbar)
            {
                // NMTBCUSTOMDRAW: three pointer-sized GDI handles precede the
                // color fields. clrText and clrBtnFace are the values consumed
                // by this software renderer.
                const COLORREF initialText = customText ? *customText : RGB(0, 0, 0);
                const COLORREF initialFace = customBackground
                    ? *customBackground : RGB(240, 240, 240);
                memcpy(notification.controlSpecific + 3 * sizeof(void*),
                    &initialText, sizeof(initialText));
                memcpy(notification.controlSpecific + 3 * sizeof(void*) +
                    3 * sizeof(COLORREF), &initialFace, sizeof(initialFace));
            }
            const DWORD result = static_cast<DWORD>(SendGuestMessage(parent, GuestAbi::WmNotify,
                static_cast<WPARAM>(controlId),
                reinterpret_cast<LPARAM>(&notification), nullptr));
            if ((controlKind == BuiltinControlKind::ListView ||
                controlKind == BuiltinControlKind::TreeView) && customText)
            {
                memcpy(customText, notification.controlSpecific, sizeof(*customText));
            }
            if ((controlKind == BuiltinControlKind::ListView ||
                controlKind == BuiltinControlKind::TreeView) && customBackground)
            {
                memcpy(customBackground,
                    notification.controlSpecific + sizeof(COLORREF),
                    sizeof(*customBackground));
            }
            if (controlKind == BuiltinControlKind::Toolbar && customText)
            {
                memcpy(customText,
                    notification.controlSpecific + 3 * sizeof(void*),
                    sizeof(*customText));
            }
            if (controlKind == BuiltinControlKind::Toolbar && customBackground)
            {
                memcpy(customBackground,
                    notification.controlSpecific + 3 * sizeof(void*) +
                        3 * sizeof(COLORREF),
                    sizeof(*customBackground));
            }
            return result;
        };
        DWORD customDrawMode = CustomDrawDoDefault;
        RECT customDrawBounds{};
        COLORREF customDrawTextColor = controlKind == BuiltinControlKind::TreeView
            ? treeTextColor : (controlKind == BuiltinControlKind::Toolbar
                ? RGB(0, 0, 0) : listViewTextColor);
        COLORREF customDrawBackgroundColor = controlKind == BuiltinControlKind::TreeView
            ? treeBackgroundColor : (controlKind == BuiltinControlKind::Toolbar
                ? RGB(240, 240, 240) : listViewTextBackgroundColor);
        if (surface && supportsCustomDraw)
        {
            customDrawBounds = { 0, 0, surface->Width(), surface->Height() };
            customDrawMode = sendCustomDraw(CustomDrawPrePaint, customDrawBounds,
                0, 0, 0, 0, &customDrawTextColor,
                &customDrawBackgroundColor);
            // WM_NOTIFY is guest code and may destroy or resize the control.
            // Re-resolve the surface instead of retaining a stale pointer.
            surface = m_gdi.GetSurface(guestDc);
        }
        if (surface && (customDrawMode & CustomDrawSkipDefault) == 0)
        {
            const int width = surface->Width();
            const int height = surface->Height();
            const MiniGdi::Rect fullRect{ 0, 0, width, height };
            const bool focused = m_focusWindow.load() == reinterpret_cast<ULONG_PTR>(handle);
            const MiniGdi::Color textColor = enabled
                ? (controlKind == BuiltinControlKind::ListView
                    ? ColorFromGuestColorRef(listViewTextColor)
                    : controlTextColor)
                : MiniGdi::MakeColor(128, 128, 128);

            const int checkSize = (std::min)({ controlTextHeight, width - 4, height - 2 });
            const bool defaultButton = controlKind == BuiltinControlKind::Button && buttonType == 1;
            if (groupBox)
            {
                clearPaintClip(*surface);
                MiniGdi::Region clip;
                m_gdi.GetClipRegion(guestDc, &clip);
                const MiniGdi::Rect frame{ 0, controlTextHeight / 2, width, height };
                for (const auto& dirty : MiniGdi::IntersectRegion(
                    MiniGdi::RectRegion(fullRect), clip).rectangles)
                {
                    MiniGdi::DrawRectangle(*surface, frame, MiniGdi::Transparent,
                        MiniGdi::MakeColor(160, 160, 160), 1, &dirty);
                }
            }
            else if (checkBox)
            {
                const RECT bounds{ 0, 0, width, height };
                BridgeFillRect(dc, &bounds, controlBrush ? controlBrush :
                    BridgeGetSysColorBrush(COLOR_BTNFACE));
                if (checkSize >= 4)
                {
                    const int top = (height - checkSize) / 2;
                    RECT glyph{ 2, top, 2 + checkSize, top + checkSize };
                    const UINT shape = radioButton ? DFCS_BUTTONRADIO :
                        (buttonCheck == 2 ? DFCS_BUTTON3STATE : DFCS_BUTTONCHECK);
                    BridgeDrawFrameControl(dc, &glyph, DFC_BUTTON, shape |
                        (pressed ? DFCS_PUSHED : 0) | (!enabled ? DFCS_INACTIVE : 0) |
                        (buttonCheck ? DFCS_CHECKED : 0));
                }
            }
            else if (controlKind == BuiltinControlKind::Button)
            {
                if (visualStyles)
                {
                    const BYTE shade = !enabled ? 235 : (pressed ? 214 : 250);
                    const auto fill = MiniGdi::MakeColor(shade, shade, shade);
                    MiniGdi::DrawRectangle(*surface, fullRect, fill,
                        focused || defaultButton ? MiniGdi::MakeColor(0, 120, 215) :
                        MiniGdi::MakeColor(96, 96, 96));
                }
                else
                {
                    RECT face{ 0, 0, width, height };
                    if (defaultButton)
                    {
                        BridgeFrameRect(dc, &face, BridgeGetSysColorBrush(COLOR_WINDOWFRAME));
                        face = { 1, 1, width - 1, height - 1 };
                    }
                    BridgeDrawFrameControl(dc, &face, DFC_BUTTON, DFCS_BUTTONPUSH |
                        (pressed ? DFCS_PUSHED : 0) | (!enabled ? DFCS_INACTIVE : 0) |
                        (buttonCheck ? DFCS_CHECKED : 0) | ((style & 0x8000u) ? DFCS_MONO : 0)); // BS_FLAT
                }
            }
            else if (controlKind == BuiltinControlKind::Edit ||
                controlKind == BuiltinControlKind::IpAddress ||
                controlKind == BuiltinControlKind::HotKey ||
                controlKind == BuiltinControlKind::DateTime)
            {
                MiniGdi::DrawRectangle(
                    *surface,
                    fullRect,
                    MiniGdi::OpaqueWhite,
                    focused && visualStyles ? MiniGdi::MakeColor(0, 120, 215) : MiniGdi::MakeColor(128, 128, 128));
                if (controlBrush && width > 2 && height > 2)
                {
                    const RECT interior{ 1, 1, width - 1, height - 1 };
                    BridgeFillRect(dc, &interior, controlBrush);
                }
            }
            else if (staticControl)
            {
                const RECT bounds{ 0, 0, width, height };
                const HBRUSH background = controlBrush ? controlBrush :
                    BridgeGetSysColorBrush(COLOR_BTNFACE);
                BridgeFillRect(dc, &bounds, background);
            }
            else if (controlKind == BuiltinControlKind::ListView)
            {
                // A list-view starts empty, but it must still establish a
                // visible client area and edge before its owner inserts the
                // first column/item. This also prevents an unpainted child
                // surface from being mistaken for a failed presentation.
                MiniGdi::DrawRectangle(
                    *surface,
                    fullRect,
                    ColorFromGuestColorRef(listViewBackgroundColor),
                    MiniGdi::MakeColor(128, 128, 128));
                if (!listColumns.empty() && listViewHeaderHeight > 0)
                {
                    MiniGdi::FillRect(
                        *surface,
                        MiniGdi::Rect{ 1, 1, (std::max)(1, width - 1),
                            (std::min)(listViewHeaderHeight,
                                (std::max)(1, height - 1)) },
                        MiniGdi::MakeColor(240, 240, 240));
                }
            }
            else if (controlKind == BuiltinControlKind::Toolbar ||
                controlKind == BuiltinControlKind::Rebar ||
                controlKind == BuiltinControlKind::StatusBar ||
                controlKind == BuiltinControlKind::Tab ||
                controlKind == BuiltinControlKind::Pager ||
                controlKind == BuiltinControlKind::Animate ||
                controlKind == BuiltinControlKind::MonthCalendar)
            {
                MiniGdi::DrawRectangle(
                    *surface,
                    fullRect,
                    MiniGdi::MakeColor(240, 240, 240),
                    MiniGdi::MakeColor(160, 160, 160));
                if (height > 2)
                {
                    MiniGdi::DrawLine(
                        *surface,
                        MiniGdi::Point{ 1, height - 1 },
                        MiniGdi::Point{ (std::max)(1, width - 2), height - 1 },
                        MiniGdi::MakeColor(208, 208, 208));
                }
            }
            else if (controlKind == BuiltinControlKind::Progress)
            {
                const MiniGdi::Color background = progressBackgroundColor == 0xffffffffu
                    ? MiniGdi::MakeColor(232, 232, 232)
                    : ColorFromGuestColorRef(progressBackgroundColor);
                MiniGdi::DrawRectangle(*surface, fullRect, background,
                    MiniGdi::MakeColor(128, 128, 128));
                int fillLeft = 2;
                int fillRight = 2;
                if (progressMarquee)
                {
                    fillRight = (std::max)(fillLeft, 2 + (std::max)(0, width - 4) / 3);
                }
                else if (progressMaximum > progressMinimum)
                {
                    const std::int64_t range = static_cast<std::int64_t>(progressMaximum) - progressMinimum;
                    const std::int64_t value = (std::max)(progressMinimum,
                        (std::min)(progressMaximum, progressPosition)) - progressMinimum;
                    fillRight = 2 + static_cast<int>(value * (std::max)(0, width - 4) / range);
                }
                MiniGdi::Color bar = progressState == 2
                    ? MiniGdi::MakeColor(210, 45, 45)
                    : (progressState == 3
                        ? MiniGdi::MakeColor(225, 170, 25)
                        : MiniGdi::MakeColor(35, 165, 70));
                if (progressBarColor != 0xffffffffu)
                {
                    bar = ColorFromGuestColorRef(progressBarColor);
                }
                if (fillRight > fillLeft && height > 4)
                {
                    MiniGdi::FillRect(*surface,
                        MiniGdi::Rect{ fillLeft, 2, (std::min)(width - 2, fillRight), height - 2 }, bar);
                }
            }
            else if (controlKind == BuiltinControlKind::ScrollBar)
            {
                const bool vertical = (style & 1u) != 0;
                const int length = vertical ? height : width;
                const int breadth = vertical ? width : height;
                const int extent = (std::min)(length / 2, GuestMetrics::ScrollBarExtent);
                MiniGdi::FillRect(*surface, fullRect, MiniGdi::MakeColor(240, 240, 240));
                for (int end = 0; end < 2; ++end)
                {
                    const int start = end ? length - extent : 0;
                    const auto face = vertical ? MiniGdi::Rect{0, start, breadth, start + extent}
                        : MiniGdi::Rect{start, 0, start + extent, breadth};
                    MiniGdi::DrawRectangle(*surface, face, MiniGdi::MakeColor(228, 228, 228),
                        MiniGdi::MakeColor(160, 160, 160));
                    const auto color = !enabled || (disabledScrollArrows & (1u << end))
                        ? MiniGdi::MakeColor(165, 165, 165) : MiniGdi::MakeColor(50, 50, 50);
                    const int radius = (std::min)(extent, breadth) / 4;
                    for (int j = 0; j < radius; ++j)
                    {
                        const int axis = start + extent / 2 + (end ? 1 : -1) * (radius / 2 - j);
                        const int low = breadth / 2 - j, high = breadth / 2 + j + 1;
                        MiniGdi::FillRect(*surface, vertical ? MiniGdi::Rect{low, axis, high, axis + 1}
                            : MiniGdi::Rect{axis, low, axis + 1, high}, color);
                    }
                }
            }
            else if (controlKind == BuiltinControlKind::ComboBox)
            {
                // For CBS_DROPDOWN/CBS_DROPDOWNLIST the CreateWindow height
                // includes the future drop-list.  Only the selection field is
                // visible while the list is closed.  Centering the caption in
                // the complete requested height can put it underneath later
                // dialog controls (a common resource-dialog layout).
                const int fieldHeight = controlKind == BuiltinControlKind::ComboBox
                    ? (std::min)(height,
                        GuestMetrics::ControlHeightForText(controlTextHeight))
                    : height;
                MiniGdi::DrawRectangle(
                    *surface,
                    MiniGdi::Rect{ 0, 0, width, fieldHeight },
                    MiniGdi::OpaqueWhite,
                    MiniGdi::MakeColor(128, 128, 128));
                const int buttonWidth = (std::min)(GuestMetrics::ScrollBarExtent,
                    (std::max)(1, width / 3));
                MiniGdi::FillRect(
                    *surface,
                    MiniGdi::Rect{ (std::max)(0, width - buttonWidth), 1,
                        (std::max)(0, width - 1), (std::max)(1, fieldHeight - 1) },
                    MiniGdi::MakeColor(240, 240, 240));
                if (controlKind == BuiltinControlKind::ComboBox && comboDropped &&
                    fieldHeight < height)
                {
                    MiniGdi::DrawRectangle(*surface,
                        MiniGdi::Rect{ 0, fieldHeight, width, height },
                        MiniGdi::OpaqueWhite, MiniGdi::MakeColor(128, 128, 128));
                }
            }
            else if (controlKind == BuiltinControlKind::UpDown)
            {
                MiniGdi::DrawRectangle(*surface, fullRect,
                    MiniGdi::MakeColor(240, 240, 240), MiniGdi::MakeColor(128, 128, 128));
                const bool horizontal = (style & 0x0040u) != 0;
                if (horizontal)
                {
                    const int middle = width / 2;
                    MiniGdi::DrawLine(*surface, MiniGdi::Point{ middle, 1 },
                        MiniGdi::Point{ middle, (std::max)(1, height - 2) }, MiniGdi::MakeColor(160, 160, 160));
                    DrawToolbarGlyph(*surface, MiniGdi::Rect{ 1, 1, (std::max)(2, middle - 1), height - 1 }, 0);
                    DrawToolbarGlyph(*surface, MiniGdi::Rect{ middle + 1, 1, width - 1, height - 1 }, 4);
                }
                else
                {
                    const int middle = height / 2;
                    MiniGdi::DrawLine(*surface, MiniGdi::Point{ 1, middle },
                        MiniGdi::Point{ (std::max)(1, width - 2), middle }, MiniGdi::MakeColor(160, 160, 160));
                    const MiniGdi::Color ink = MiniGdi::MakeColor(48, 48, 48);
                    const int centerX = width / 2;
                    const int upperY = (std::max)(2, middle / 2);
                    const int lowerY = middle + (std::max)(2, (height - middle) / 2);
                    MiniGdi::DrawLine(*surface, MiniGdi::Point{ centerX - 3, upperY + 2 },
                        MiniGdi::Point{ centerX, upperY - 1 }, ink);
                    MiniGdi::DrawLine(*surface, MiniGdi::Point{ centerX, upperY - 1 },
                        MiniGdi::Point{ centerX + 3, upperY + 2 }, ink);
                    MiniGdi::DrawLine(*surface, MiniGdi::Point{ centerX - 3, lowerY - 2 },
                        MiniGdi::Point{ centerX, lowerY + 1 }, ink);
                    MiniGdi::DrawLine(*surface, MiniGdi::Point{ centerX, lowerY + 1 },
                        MiniGdi::Point{ centerX + 3, lowerY - 2 }, ink);
                }
            }
            else if (controlKind == BuiltinControlKind::Header)
            {
                MiniGdi::DrawRectangle(
                    *surface,
                    fullRect,
                    MiniGdi::MakeColor(240, 240, 240),
                    MiniGdi::MakeColor(160, 160, 160));
            }
            else if (controlKind == BuiltinControlKind::ToolTip)
            {
                MiniGdi::DrawRectangle(
                    *surface,
                    fullRect,
                    MiniGdi::MakeColor(255, 255, 225),
                    MiniGdi::MakeColor(96, 96, 96));
            }

            MiniGdi::Color previousText = MiniGdi::OpaqueBlack;
            MiniGdi::BackgroundMode previousBackground = MiniGdi::BackgroundMode::Opaque;
            MiniGdi::ObjectHandle previousFont = MiniGdi::InvalidObject;
            const bool textColorSelected = m_gdi.SetTextColor(guestDc, textColor, &previousText);
            const bool backgroundModeSelected = m_gdi.SetBackgroundMode(
                guestDc,
                MiniGdi::BackgroundMode::Transparent,
                &previousBackground);
            const bool fontSelected = font != MiniGdi::InvalidObject &&
                m_gdi.SelectFont(guestDc, font, &previousFont);

            const auto measuredTextWidth = [this, guestDc, controlTextWidth](
                const wchar_t* characters, size_t count)
            {
                MiniGdi::Size measured{};
                if (m_gdi.GetTextExtentW(guestDc, characters, count, &measured))
                    return measured.width;
                const size_t bounded = (std::min)(count, static_cast<size_t>(
                    (std::numeric_limits<int>::max)() / controlTextWidth));
                return static_cast<int>(bounded * static_cast<size_t>(controlTextWidth));
            };

            const bool multilineEdit = controlKind == BuiltinControlKind::Edit &&
                (style & GuestAbi::EsMultiline) != 0;
            if (multilineEdit)
            {
                const int lineHeight = (std::max)(1, controlTextHeight);
                const bool hasVerticalScroll = (style & 0x00200000u /* WS_VSCROLL */) != 0;
                const bool hasHorizontalScroll = (style & 0x00100000u /* WS_HSCROLL */) != 0;
                const int verticalScrollWidth = hasVerticalScroll
                    ? (std::min)(GuestMetrics::ScrollBarExtent, (std::max)(0, width - 2)) : 0;
                const int horizontalScrollHeight = hasHorizontalScroll
                    ? (std::min)(GuestMetrics::ScrollBarExtent, (std::max)(0, height - 2)) : 0;
                const int contentRight = (std::max)(2, width - 1 - verticalScrollWidth);
                const int contentBottom = (std::max)(2, height - 1 - horizontalScrollHeight);
                const int availableWidth = (std::max)(1, contentRight - 3);
                const bool wrap = (style & GuestAbi::EsAutoHScroll) == 0 &&
                    !hasHorizontalScroll;
                const auto lines = BuildEditVisualLines(
                    text, wrap, availableWidth, measuredTextWidth);
                const size_t clampedCaret = (std::min)(caret, text.size());
                const size_t caretLine = EditLineForPosition(lines, clampedCaret);
                const size_t visibleRows = static_cast<size_t>((std::max)(1,
                    (std::max)(1, contentBottom - 2) / lineHeight));
                size_t firstLine = (std::min)(editFirstVisibleLine, lines.size() - 1);
                if (focused)
                {
                    if (caretLine < firstLine) firstLine = caretLine;
                    else if (caretLine >= firstLine + visibleRows)
                        firstLine = caretLine - visibleRows + 1;
                }

                int horizontalOffset = wrap ? 0 : (std::max)(0, editHorizontalOffset);
                const EditVisualLine& caretVisualLine = lines[caretLine];
                const size_t caretInLine = (std::min)(clampedCaret, caretVisualLine.end);
                const int caretNaturalX = measuredTextWidth(
                    text.data() + caretVisualLine.start,
                    caretInLine - caretVisualLine.start);
                if (!wrap && focused)
                {
                    if (caretNaturalX < horizontalOffset)
                        horizontalOffset = caretNaturalX;
                    else if (caretNaturalX - horizontalOffset > availableWidth)
                        horizontalOffset = (std::max)(0,
                            caretNaturalX - availableWidth + controlTextWidth);
                }
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (!window->destroyed)
                    {
                        window->editFirstVisibleLine = firstLine;
                        window->editHorizontalOffset = horizontalOffset;
                    }
                }

                const bool showSelection = focused ||
                    (style & GuestAbi::EsNoHideSelection) != 0;
                const size_t selectionStart = showSelection ? (std::min)(
                    (std::min)(selectionAnchor, selectionEnd), text.size()) : 0;
                const size_t selectionFinish = showSelection ? (std::min)(
                    (std::max)(selectionAnchor, selectionEnd), text.size()) : 0;
                for (size_t row = 0; row < visibleRows && firstLine + row < lines.size(); ++row)
                {
                    const EditVisualLine& line = lines[firstLine + row];
                    const int lineY = 2 + static_cast<int>(row) * lineHeight;
                    if (lineY >= contentBottom) break;
                    const int lineX = 2 - horizontalOffset;
                    const size_t lineLength = line.end - line.start;
                    m_gdi.TextOutW(guestDc, MiniGdi::Point{ lineX, lineY },
                        text.data() + line.start, lineLength, nullptr);

                    const size_t selectedStart = (std::max)(selectionStart, line.start);
                    const size_t selectedEnd = (std::min)(selectionFinish, line.end);
                    if (selectedEnd > selectedStart)
                    {
                        const int selectedLeft = lineX + measuredTextWidth(
                            text.data() + line.start, selectedStart - line.start);
                        const int selectedRight = lineX + measuredTextWidth(
                            text.data() + line.start, selectedEnd - line.start);
                        const int clippedLeft = (std::max)(1, selectedLeft);
                        const int clippedRight = (std::min)(contentRight, selectedRight);
                        if (clippedRight > clippedLeft)
                        {
                            MiniGdi::FillRect(*surface,
                                MiniGdi::Rect{ clippedLeft, lineY, clippedRight,
                                    (std::min)(contentBottom, lineY + lineHeight) },
                                MiniGdi::MakeColor(0, 120, 215));
                            m_gdi.SetTextColor(guestDc, MiniGdi::OpaqueWhite, nullptr);
                            m_gdi.TextOutW(guestDc,
                                MiniGdi::Point{ selectedLeft, lineY },
                                text.data() + selectedStart,
                                selectedEnd - selectedStart, nullptr);
                            m_gdi.SetTextColor(guestDc, textColor, nullptr);
                        }
                    }
                }

                if (focused && enabled && caretLine >= firstLine &&
                    caretLine < firstLine + visibleRows)
                {
                    const int caretX = (std::max)(1, (std::min)(contentRight - 1,
                        2 - horizontalOffset + caretNaturalX));
                    const int caretY = 2 + static_cast<int>(caretLine - firstLine) * lineHeight;
                    MiniGdi::FillRect(*surface,
                        MiniGdi::Rect{ caretX, caretY, caretX + 1,
                            (std::min)(contentBottom, caretY + lineHeight) },
                        MiniGdi::MakeColor(0, 120, 215));
                }

                if (hasVerticalScroll && verticalScrollWidth > 0)
                {
                    const int left = width - verticalScrollWidth;
                    MiniGdi::DrawRectangle(*surface,
                        MiniGdi::Rect{ left, 0, width, contentBottom + 1 },
                        MiniGdi::MakeColor(240, 240, 240), MiniGdi::MakeColor(160, 160, 160));
                    const int button = (std::min)(verticalScrollWidth,
                        (std::max)(1, contentBottom / 2));
                    const int trackTop = button;
                    const int trackBottom = (std::max)(trackTop, contentBottom - button);
                    if (trackBottom > trackTop)
                    {
                        const int trackHeight = trackBottom - trackTop;
                        const int proportionalThumbHeight = static_cast<int>(
                            static_cast<unsigned long long>(trackHeight) * visibleRows /
                            lines.size());
                        const int thumbHeight = lines.size() <= visibleRows
                            ? trackHeight
                            : (std::min)(trackHeight,
                                (std::max)(8, proportionalThumbHeight));
                        const size_t maximumFirst = lines.size() > visibleRows
                            ? lines.size() - visibleRows : 0;
                        const int thumbTop = maximumFirst == 0 ? trackTop :
                            trackTop + static_cast<int>(
                                static_cast<unsigned long long>(trackHeight - thumbHeight) *
                                (std::min)(firstLine, maximumFirst) / maximumFirst);
                        MiniGdi::DrawRectangle(*surface,
                            MiniGdi::Rect{ left + 2, thumbTop, width - 2,
                                thumbTop + thumbHeight },
                            MiniGdi::MakeColor(205, 205, 205), MiniGdi::MakeColor(128, 128, 128));
                    }
                }
                if (hasHorizontalScroll && horizontalScrollHeight > 0)
                {
                    const int top = height - horizontalScrollHeight;
                    MiniGdi::DrawRectangle(*surface,
                        MiniGdi::Rect{ 0, top, contentRight + 1, height },
                        MiniGdi::MakeColor(240, 240, 240), MiniGdi::MakeColor(160, 160, 160));
                    int maximumLineWidth = 0;
                    for (const auto& line : lines)
                        maximumLineWidth = (std::max)(maximumLineWidth,
                            measuredTextWidth(text.data() + line.start,
                                line.end - line.start));
                    const int trackLeft = horizontalScrollHeight;
                    const int trackRight = (std::max)(trackLeft,
                        contentRight - horizontalScrollHeight);
                    if (trackRight > trackLeft)
                    {
                        const int trackWidth = trackRight - trackLeft;
                        const int proportionalThumbWidth = static_cast<int>(
                            static_cast<long long>(trackWidth) * availableWidth /
                            (std::max)(1, maximumLineWidth));
                        const int thumbWidth = maximumLineWidth <= availableWidth
                            ? trackWidth
                            : (std::min)(trackWidth,
                                (std::max)(8, proportionalThumbWidth));
                        const int maximumOffset = (std::max)(0,
                            maximumLineWidth - availableWidth);
                        const int thumbLeft = maximumOffset == 0 ? trackLeft :
                            trackLeft + static_cast<int>(
                                static_cast<long long>(trackWidth - thumbWidth) *
                                (std::min)(horizontalOffset, maximumOffset) / maximumOffset);
                        MiniGdi::DrawRectangle(*surface,
                            MiniGdi::Rect{ thumbLeft, top + 2,
                                thumbLeft + thumbWidth, height - 2 },
                            MiniGdi::MakeColor(205, 205, 205), MiniGdi::MakeColor(128, 128, 128));
                    }
                }
            }

            size_t displayTextStart = 0;
            if ((controlKind == BuiltinControlKind::Edit ||
                controlKind == BuiltinControlKind::ComboBox) && focused && !multilineEdit)
            {
                const size_t clampedCaret = (std::min)(caret, text.size());
                const int reservedRight = controlKind == BuiltinControlKind::ComboBox
                    ? GuestMetrics::ScrollBarExtent : 2;
                const int availableWidth = (std::max)(0, width - 2 - reservedRight);
                if (measuredTextWidth(text.data(), clampedCaret) > availableWidth)
                {
                    size_t low = 0;
                    size_t high = clampedCaret;
                    while (low < high)
                    {
                        const size_t middle = low + (high - low) / 2;
                        if (measuredTextWidth(text.data() + middle,
                            clampedCaret - middle) <= availableWidth)
                            high = middle;
                        else
                            low = middle + 1;
                    }
                    displayTextStart = low;
                }
            }
            if (controlKind == BuiltinControlKind::Edit ||
                controlKind == BuiltinControlKind::ComboBox)
            {
                if (!multilineEdit)
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (!window->destroyed)
                        window->editFirstVisibleCharacter = displayTextStart;
                }
            }

            const size_t visibleCharacters = static_cast<size_t>((std::max)(0, width / controlTextWidth));
            const size_t displayTextLength = text.size() - displayTextStart;
            const size_t visibleTextCharacters = (std::min)(displayTextLength, visibleCharacters);
            const int visibleTextWidth = measuredTextWidth(
                text.data() + displayTextStart, visibleTextCharacters);
            int textX = 2;
            int textY = (std::max)(0,
                (height - controlTextHeight) / 2);
            if (controlKind == BuiltinControlKind::Static ||
                controlKind == BuiltinControlKind::SysLink ||
                controlKind == BuiltinControlKind::NativeFont)
            {
                if (!staticImage.Empty())
                {
                    const int imageWidth = (std::min)(width, staticImage.Width());
                    const int imageHeight = (std::min)(height, staticImage.Height());
                    DrawToolbarImage(*surface,
                        MiniGdi::Rect{
                            (width - imageWidth) / 2,
                            (height - imageHeight) / 2,
                            (width - imageWidth) / 2 + imageWidth,
                            (height - imageHeight) / 2 + imageHeight },
                        staticImage);
                }
                const DWORD alignment = style & 0x00000003u;
                if (alignment == GuestAbi::SsCenter)
                {
                    textX = (std::max)(0, (width - visibleTextWidth) / 2);
                }
                else if (alignment == GuestAbi::SsRight)
                {
                    textX = (std::max)(0, width - visibleTextWidth - 2);
                }
            }
            else if (groupBox)
            {
                const DWORD alignment = style & ButtonHorizontalAlignmentMask;
                textX = alignment == 0x0300u ? (std::max)(7, (width - visibleTextWidth) / 2) :
                    (alignment == 0x0200u ? (std::max)(7, width - visibleTextWidth - 7) : 7);
                textY = 0;
                if (!text.empty())
                {
                    const RECT label{ textX - 1, 0,
                        (std::min)(width, textX + visibleTextWidth + 1),
                        (std::min)(height, controlTextHeight + 1) };
                    const HBRUSH background = controlBrush ? controlBrush :
                        BridgeGetSysColorBrush(COLOR_BTNFACE);
                    BridgeFillRect(dc, &label, background);
                }
            }
            else if (checkBox)
            {
                textX = (std::max)(2, checkSize + 6);
            }
            else if (controlKind == BuiltinControlKind::Button)
            {
                const DWORD horizontal = style & ButtonHorizontalAlignmentMask;
                textX = horizontal == 0x0100u ? 3 :
                    (horizontal == 0x0200u ? (std::max)(3, width - visibleTextWidth - 3) :
                        (std::max)(2, (width - visibleTextWidth) / 2));
                if (pressed)
                {
                    ++textX;
                    ++textY;
                }
            }
            else if (controlKind == BuiltinControlKind::Edit)
            {
                const DWORD alignment = style & 0x00000003u;
                if (displayTextStart != 0)
                {
                    textX = 2;
                }
                else if (alignment == GuestAbi::EsCenter)
                {
                    textX = (std::max)(2, (width - visibleTextWidth) / 2);
                }
                else if (alignment == GuestAbi::EsRight)
                {
                    textX = (std::max)(2, width - visibleTextWidth - 2);
                }
            }
            else if (controlKind == BuiltinControlKind::ComboBox)
            {
                const int fieldHeight = (std::min)(height,
                    GuestMetrics::ControlHeightForText(controlTextHeight));
                textY = (std::max)(0,
                    (fieldHeight - GuestMetrics::TextHeight) / 2);
            }

            if ((controlKind != BuiltinControlKind::StatusBar ||
                (!statusBarSimple && statusBarParts.empty())) &&
                !multilineEdit &&
                controlKind != BuiltinControlKind::Tab &&
                controlKind != BuiltinControlKind::Header &&
                controlKind != BuiltinControlKind::Progress &&
                controlKind != BuiltinControlKind::TreeView &&
                controlKind != BuiltinControlKind::UpDown &&
                staticImage.Empty())
            {
                m_gdi.TextOutW(guestDc, MiniGdi::Point{ textX, textY },
                    text.data() + displayTextStart, displayTextLength, nullptr);
            }

            if ((controlKind == BuiltinControlKind::Edit ||
                controlKind == BuiltinControlKind::ComboBox) && focused && enabled &&
                !multilineEdit)
            {
                const size_t start = (std::max)(displayTextStart,
                    (std::min)((std::min)(selectionAnchor, selectionEnd), text.size()));
                const size_t end = (std::min)((std::max)(selectionAnchor, selectionEnd), text.size());
                if (end > start)
                {
                    const int selectionLeft = (std::min)(width - 1,
                        textX + measuredTextWidth(text.data() + displayTextStart,
                            start - displayTextStart));
                    int selectionRight = (std::min)(width - 1,
                        textX + measuredTextWidth(text.data() + displayTextStart,
                            end - displayTextStart));
                    if (controlKind == BuiltinControlKind::ComboBox)
                    {
                        selectionRight = (std::min)(selectionRight,
                            (std::max)(selectionLeft, width - GuestMetrics::ScrollBarExtent));
                    }
                    if (selectionRight > selectionLeft)
                    {
                        MiniGdi::FillRect(*surface,
                            MiniGdi::Rect{ selectionLeft, 2, selectionRight,
                                (std::max)(2, textY + controlTextHeight) },
                            MiniGdi::MakeColor(0, 120, 215));
                        m_gdi.SetTextColor(guestDc, MiniGdi::OpaqueWhite, nullptr);
                        m_gdi.TextOutW(guestDc,
                            MiniGdi::Point{ selectionLeft, textY },
                            text.data() + start, end - start, nullptr);
                        m_gdi.SetTextColor(guestDc, textColor, nullptr);
                    }
                }
            }

            if (controlKind == BuiltinControlKind::ComboBox && comboDropped)
            {
                const int fieldHeight = (std::min)(height,
                    GuestMetrics::ControlHeightForText(controlTextHeight));
                const int rowHeight = (std::max)(GuestMetrics::TextHeight + 4,
                    GuestMetrics::ControlHeightForText(controlTextHeight));
                int rowTop = fieldHeight;
                for (size_t index = 0; index < choiceItems.size() && rowTop < height; ++index)
                {
                    const int rowBottom = (std::min)(height, SaturatingAdd(rowTop, rowHeight));
                    const bool selected = static_cast<int>(index) == selectedChoice;
                    if (selected)
                    {
                        MiniGdi::FillRect(*surface,
                            MiniGdi::Rect{ 1, rowTop, (std::max)(1, width - 1), rowBottom },
                            MiniGdi::MakeColor(0, 120, 215));
                    }
                    m_gdi.SetTextColor(guestDc,
                        selected ? MiniGdi::OpaqueWhite : MiniGdi::OpaqueBlack, nullptr);
                    const size_t visible = (std::min)(choiceItems[index].size(),
                        static_cast<size_t>((std::max)(0, width - 6) /
                            controlTextWidth));
                    m_gdi.TextOutW(guestDc, MiniGdi::Point{ 3, rowTop + 2 },
                        choiceItems[index].data(), visible, nullptr);
                    rowTop = rowBottom;
                }
            }

            const auto drawControlLabel = [dc](const std::wstring& label, RECT bounds, UINT alignment)
            {
                if (!label.empty() && bounds.left < bounds.right && bounds.top < bounds.bottom)
                    BridgeDrawTextW(dc, const_cast<LPWSTR>(label.c_str()), static_cast<int>(label.size()),
                        &bounds, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS | alignment);
            };
            if (controlKind == BuiltinControlKind::StatusBar)
            {
                const auto drawPart = [&](const std::wstring& label, UINT partStyle, int left, int right)
                {
                    RECT part{ left, 1, right, height - 1 };
                    constexpr UINT noBorders = 0x0100u; // SBT_NOBORDERS
                    constexpr UINT popOut = 0x0200u; // SBT_POPOUT
                    if (!(partStyle & noBorders) && part.left < part.right)
                        BridgeDrawEdge(dc, &part, (partStyle & popOut) ? EDGE_RAISED : EDGE_SUNKEN,
                            BF_RECT | BF_ADJUST);
                    part.left += 3;
                    part.right -= 3;
                    drawControlLabel(label, part, DT_LEFT);
                };
                if (statusBarSimple)
                {
                    drawPart(statusBarSimpleText, statusBarSimpleStyle, 0, width);
                }
                else
                {
                    int left = 0;
                    for (size_t part = 0; part < statusBarParts.size(); ++part)
                    {
                        const int right = statusBarParts[part] < 0
                            ? width
                            : (std::min)(width, (std::max)(left, statusBarParts[part]));
                        if (part < statusBarTexts.size())
                        {
                            const UINT partStyle = part < statusBarTextStyles.size() ? statusBarTextStyles[part] : 0;
                            drawPart(statusBarTexts[part], partStyle, left, right);
                        }
                        left = right;
                        if (left >= width)
                        {
                            break;
                        }
                    }
                }
            }

            if (controlKind == BuiltinControlKind::Tab)
            {
                int left = 1;
                const int itemHeight = (std::min)((std::max)(1, height - 2),
                    (std::max)(18, tabItemHeight));
                for (size_t index = 0; index < tabItems.size(); ++index)
                {
                    const int itemWidth = tabItemWidth > 0
                        ? tabItemWidth
                        : (std::max)(32, static_cast<int>((std::min)(
                            tabItems[index].size(), static_cast<size_t>(128))) *
                            controlTextWidth + 16);
                    const int right = (std::min)(width - 1, left + itemWidth);
                    if (right <= left) break;
                    const bool selected = static_cast<int>(index) == tabSelectedItem;
                    const RECT itemBounds{ left, selected ? 1 : 3, right, itemHeight + 1 };
                    constexpr UINT ItemSelected = 0x0001u;
                    constexpr UINT ItemFocused = 0x0010u;
                    const UINT itemState = (selected ? ItemSelected : 0u) |
                        (static_cast<int>(index) == tabFocusedItem && focused ? ItemFocused : 0u);
                    constexpr DWORD OwnerDrawFixedTab = 0x2000u; // TCS_OWNERDRAWFIXED
                    if (parent && (style & OwnerDrawFixedTab))
                    {
                        MiniGdi::Region effectiveClip;
                        MiniGdi::GdiContext::ClipSelection previousClip;
                        const MiniGdi::Rect itemRect{ itemBounds.left, itemBounds.top,
                            itemBounds.right, itemBounds.bottom };
                        if (m_gdi.GetClipRegion(guestDc, &effectiveClip) &&
                            m_gdi.GetApplicationClip(guestDc, &previousClip))
                        {
                            const auto itemClip = MiniGdi::IntersectRegion(
                                effectiveClip, MiniGdi::RectRegion(itemRect));
                            if (!itemClip.Empty() && m_gdi.SetClipRegion(guestDc, itemClip))
                            {
                                GuestDrawItem item{};
                                item.controlType = 101; // ODT_TAB
                                item.controlId = static_cast<UINT>(controlId);
                                item.itemId = static_cast<UINT>(index);
                                item.itemAction = 0x0001u; // ODA_DRAWENTIRE
                                item.itemState = itemState;
                                item.itemWindow = handle;
                                item.dc = dc;
                                item.itemRect = itemBounds;
                                if (index < tabItemData.size())
                                    item.itemData = static_cast<ULONG_PTR>(tabItemData[index]);
                                SendGuestMessage(parent, 0x002bu, controlId, // WM_DRAWITEM
                                    reinterpret_cast<LPARAM>(&item), nullptr);
                                if (previousClip.selected) m_gdi.SetClipRegion(guestDc, previousClip.region);
                                else m_gdi.ResetClip(guestDc);
                                surface = m_gdi.GetSurface(guestDc);
                                if (!surface) break;
                            }
                        }
                        left = right;
                        continue;
                    }
                    DWORD itemDrawMode = CustomDrawDoDefault;
                    if ((customDrawMode & CustomDrawNotifyItemDraw) != 0)
                    {
                        itemDrawMode = sendCustomDraw(CustomDrawItemPrePaint,
                            itemBounds, index, itemState);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                        if ((itemDrawMode & CustomDrawSkipDefault) != 0)
                        {
                            if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                                sendCustomDraw(CustomDrawItemPostPaint,
                                    itemBounds, index, itemState);
                            left = right;
                            continue;
                        }
                    }
                    MiniGdi::DrawRectangle(*surface,
                        MiniGdi::Rect{ itemBounds.left, itemBounds.top,
                            itemBounds.right, itemBounds.bottom },
                        selected ? MiniGdi::OpaqueWhite : MiniGdi::MakeColor(232, 232, 232),
                        MiniGdi::MakeColor(144, 144, 144));
                    int textLeft = left + 6;
                    if (tabImageList && index < tabItemImages.size() && tabItemImages[index] >= 0)
                    {
                        MiniGdi::Surface image;
                        if (CopyGuestImageListImage(tabImageList, tabItemImages[index], &image) && !image.Empty())
                        {
                            const int iconSize = (std::min)(14, itemHeight - 4);
                            DrawToolbarImage(*surface,
                                MiniGdi::Rect{ textLeft, 4, textLeft + iconSize, 4 + iconSize }, image);
                            textLeft += iconSize + 3;
                        }
                    }
                    const size_t visible = (std::min)(tabItems[index].size(),
                        static_cast<size_t>((std::max)(0, right - textLeft - 4) /
                            controlTextWidth));
                    m_gdi.TextOutW(guestDc,
                        MiniGdi::Point{ textLeft, (std::max)(2,
                            (itemHeight - controlTextHeight) / 2) },
                        tabItems[index].data(), visible, nullptr);
                    if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                    {
                        sendCustomDraw(CustomDrawItemPostPaint,
                            itemBounds, index, itemState);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                    }
                    left = right;
                    if (left >= width - 1) break;
                }
            }

            if (controlKind == BuiltinControlKind::Header)
            {
                std::vector<size_t> display(headerItems.size());
                std::iota(display.begin(), display.end(), static_cast<size_t>(0));
                if (headerItemOrders.size() == display.size())
                    std::stable_sort(display.begin(), display.end(), [&headerItemOrders](size_t left, size_t right)
                    { return headerItemOrders[left] < headerItemOrders[right]; });
                int left = 0;
                for (const size_t item : display)
                {
                    const int itemWidth = item < headerItemWidths.size()
                        ? (std::max)(0, headerItemWidths[item]) : 120;
                    const int right = (std::min)(width, left + itemWidth);
                    if (right <= left) continue;
                    const RECT itemBounds{ left, 0, right, height };
                    const UINT itemState = static_cast<int>(item) == headerPressedItem
                        ? 0x0001u : 0u;
                    DWORD itemDrawMode = CustomDrawDoDefault;
                    if ((customDrawMode & CustomDrawNotifyItemDraw) != 0)
                    {
                        itemDrawMode = sendCustomDraw(CustomDrawItemPrePaint,
                            itemBounds, item, itemState);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                        if ((itemDrawMode & CustomDrawSkipDefault) != 0)
                        {
                            if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                                sendCustomDraw(CustomDrawItemPostPaint,
                                    itemBounds, item, itemState);
                            left = right;
                            continue;
                        }
                    }
                    RECT edge = itemBounds;
                    BridgeDrawEdge(dc, &edge, itemState ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT | BF_MIDDLE);
                    int textLeft = left + 4;
                    if (headerImageList && item < headerItemImages.size() && headerItemImages[item] >= 0)
                    {
                        MiniGdi::Surface image;
                        if (CopyGuestImageListImage(headerImageList, headerItemImages[item], &image) && !image.Empty())
                        {
                            const int iconSize = (std::min)(14, (std::max)(1, height - 4));
                            DrawToolbarImage(*surface,
                                MiniGdi::Rect{ textLeft, 2, textLeft + iconSize, 2 + iconSize }, image);
                            textLeft += iconSize + 3;
                        }
                    }
                    const int format = item < headerItemFormats.size() ? headerItemFormats[item] : 0;
                    const int justify = format & 3;
                    constexpr int SortDown = 0x0200, SortUp = 0x0400;
                    const bool drawArrow = (format & (SortDown | SortUp)) && right - textLeft >= 12;
                    drawControlLabel(headerItems[item], { textLeft, 0, right - (drawArrow ? 13 : 3), height },
                        justify == 1 ? DT_RIGHT : (justify == 2 ? DT_CENTER : DT_LEFT));
                    if (drawArrow)
                    {
                        const int x = right - 8, y = height / 2;
                        const int sign = (format & SortUp) ? 1 : -1;
                        const auto color = MiniGdi::MakeColor(80, 80, 80);
                        const MiniGdi::Rect border{left, 0, right, height};
                        MiniGdi::DrawLine(*surface, {x - 3, y + sign * 2}, {x, y - sign}, color, 1, &border);
                        MiniGdi::DrawLine(*surface, {x, y - sign}, {x + 3, y + sign * 2}, color, 1, &border);
                    }
                    if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                    {
                        sendCustomDraw(CustomDrawItemPostPaint,
                            itemBounds, item, itemState);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                    }
                    left = right;
                    if (left >= width) break;
                }
            }

            if (controlKind == BuiltinControlKind::TreeView)
            {
                const MiniGdi::Color background = treeBackgroundColor == 0xffffffffu
                    ? MiniGdi::OpaqueWhite : ColorFromGuestColorRef(treeBackgroundColor);
                MiniGdi::DrawRectangle(*surface, MiniGdi::Rect{ 0, 0, width, height },
                    background, background);
                const auto visible = VisibleTreeNodes(treeNodes);
                size_t first = 0;
                if (treeTopItem)
                {
                    const auto found = std::find_if(visible.begin(), visible.end(), [treeTopItem](const VisibleTreeNode& item)
                    { return item.token == treeTopItem; });
                    if (found != visible.end()) first = static_cast<size_t>(found - visible.begin());
                }
                const int rowHeight = (std::max)(1, treeItemHeight);
                for (size_t position = first; position < visible.size(); ++position)
                {
                    const int row = static_cast<int>(position - first);
                    const int top = row * rowHeight;
                    if (top >= height) break;
                    const TreeNode* node = FindTreeNode(treeNodes, visible[position].token);
                    if (!node) continue;
                    const bool selected = node->token == treeSelectedItem ||
                        (node->state & TreeStateSelected) != 0;
                    const RECT itemBounds{ 0, top, width,
                        (std::min)(height, top + rowHeight) };
                    const UINT itemState = (selected ? 0x0001u : 0u) |
                        (node->token == treeSelectedItem ? 0x0010u : 0u);
                    DWORD itemDrawMode = CustomDrawDoDefault;
                    COLORREF customItemText = selected
                        ? RGB(255, 255, 255) : customDrawTextColor;
                    COLORREF customItemBackground = selected
                        ? RGB(0, 120, 215) : customDrawBackgroundColor;
                    if ((customDrawMode & CustomDrawNotifyItemDraw) != 0)
                    {
                        itemDrawMode = sendCustomDraw(CustomDrawItemPrePaint,
                            itemBounds, node->token, itemState, node->itemData,
                            visible[position].depth, &customItemText,
                            &customItemBackground);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                        if ((itemDrawMode & CustomDrawSkipDefault) != 0)
                        {
                            if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                                sendCustomDraw(CustomDrawItemPostPaint, itemBounds,
                                    node->token, itemState, node->itemData,
                                    visible[position].depth);
                            continue;
                        }
                    }
                    MiniGdi::DrawRectangle(*surface,
                        MiniGdi::Rect{ 0, top, width, (std::min)(height, top + rowHeight) },
                        ColorFromGuestColorRef(customItemBackground),
                        ColorFromGuestColorRef(customItemBackground));
                    const int branchLeft = visible[position].depth * treeIndent + 2;
                    const bool hasChildren = node->declaredChildren != 0 ||
                        std::any_of(treeNodes.begin(), treeNodes.end(), [node](const TreeNode& candidate)
                        { return candidate.parent == node->token; });
                    if (hasChildren)
                    {
                        const int boxSize = (std::max)(7, (std::min)(11, rowHeight - 4));
                        const int boxTop = top + (rowHeight - boxSize) / 2;
                        MiniGdi::DrawRectangle(*surface,
                            MiniGdi::Rect{ branchLeft, boxTop, branchLeft + boxSize, boxTop + boxSize },
                            MiniGdi::OpaqueWhite, MiniGdi::MakeColor(96, 96, 96));
                        MiniGdi::DrawLine(*surface,
                            MiniGdi::Point{ branchLeft + 2, boxTop + boxSize / 2 },
                            MiniGdi::Point{ branchLeft + boxSize - 2, boxTop + boxSize / 2 },
                            MiniGdi::MakeColor(64, 64, 64));
                        if ((node->state & TreeStateExpanded) == 0)
                        {
                            MiniGdi::DrawLine(*surface,
                                MiniGdi::Point{ branchLeft + boxSize / 2, boxTop + 2 },
                                MiniGdi::Point{ branchLeft + boxSize / 2, boxTop + boxSize - 2 },
                                MiniGdi::MakeColor(64, 64, 64));
                        }
                    }
                    int textLeft = branchLeft + treeIndent;
                    const int image = selected && node->selectedImage >= 0
                        ? node->selectedImage : node->image;
                    if (treeImageList && image >= 0)
                    {
                        MiniGdi::Surface icon;
                        if (CopyGuestImageListImage(treeImageList, image, &icon) && !icon.Empty())
                        {
                            const int iconSize = (std::max)(1, (std::min)(16, rowHeight - 2));
                            DrawToolbarImage(*surface,
                                MiniGdi::Rect{ textLeft, top + (rowHeight - iconSize) / 2,
                                    textLeft + iconSize, top + (rowHeight + iconSize) / 2 }, icon);
                            textLeft += iconSize + 3;
                        }
                    }
                    const size_t characters = (std::min)(node->text.size(),
                        static_cast<size_t>((std::max)(0, width - textLeft - 2) /
                            controlTextWidth));
                    const MiniGdi::Color ink = ColorFromGuestColorRef(customItemText);
                    m_gdi.SetTextColor(guestDc, ink, nullptr);
                    m_gdi.TextOutW(guestDc, MiniGdi::Point{ textLeft,
                        top + (std::max)(0, (rowHeight - controlTextHeight) / 2) },
                        node->text.data(), characters, nullptr);
                    if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                    {
                        sendCustomDraw(CustomDrawItemPostPaint, itemBounds,
                            node->token, itemState, node->itemData,
                            visible[position].depth, &customItemText,
                            &customItemBackground);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                    }
                }
            }

            if (controlKind == BuiltinControlKind::Toolbar && !toolbarCommands.empty())
            {
                const int buttonWidth = (std::max)(
                    GuestMetrics::DefaultBitmapExtent, toolbarButtonWidth);
                const int buttonHeight = (std::max)(0, (std::min)(height - 2 * GuestMetrics::Border,
                    (std::max)(GuestMetrics::DefaultBitmapExtent, toolbarButtonHeight)));
                for (size_t index = 0; index < toolbarCommands.size(); ++index)
                {
                    const BYTE buttonStyle = index < toolbarButtonStyles.size() ? toolbarButtonStyles[index] : 0;
                    const BYTE buttonState = index < toolbarButtonStates.size() ? toolbarButtonStates[index] : ToolbarStateEnabled;
                    const int itemWidth = ToolbarItemWidth(
                        toolbarButtonStyles, toolbarBitmaps, toolbarButtonStates, index,
                        buttonWidth, &toolbarButtonTexts);
                    const int left = ToolbarItemLeft(
                        toolbarButtonStyles, toolbarBitmaps, toolbarButtonStates, index,
                        buttonWidth, &toolbarButtonTexts);
                    if ((buttonState & ToolbarStateHidden) != 0)
                    {
                        continue;
                    }
                    if (left >= width - 2)
                    {
                        break;
                    }
                    if ((buttonStyle & ToolbarStyleSeparator) != 0)
                    {
                        MiniGdi::DrawLine(
                            *surface,
                            MiniGdi::Point{ left + itemWidth / 2, 3 },
                            MiniGdi::Point{ left + itemWidth / 2, (std::max)(3, height - 4) },
                            MiniGdi::MakeColor(184, 184, 184));
                        continue;
                    }
                    const bool buttonEnabled = (buttonState & ToolbarStateEnabled) != 0;
                    const bool buttonPressed = static_cast<int>(index) == toolbarPressedIndex ||
                        (buttonState & (ToolbarStatePressed | ToolbarStateChecked)) != 0;
                    const RECT itemBounds{ left, 1,
                        (std::min)(width - 2, left + itemWidth), 1 + buttonHeight };
                    const UINT itemState = (!buttonEnabled ? 0x0004u : 0u) |
                        (buttonPressed ? 0x0001u : 0u) |
                        ((buttonState & ToolbarStateChecked) != 0 ? 0x0008u : 0u) |
                        ((buttonState & ToolbarStateIndeterminate) != 0 ? 0x0100u : 0u);
                    DWORD itemDrawMode = CustomDrawDoDefault;
                    COLORREF customItemText = buttonEnabled
                        ? customDrawTextColor : RGB(144, 144, 144);
                    COLORREF customItemBackground = buttonPressed
                        ? RGB(214, 214, 214)
                        : (buttonEnabled ? customDrawBackgroundColor : RGB(232, 232, 232));
                    if ((customDrawMode & CustomDrawNotifyItemDraw) != 0)
                    {
                        // comctl32 identifies toolbar items by command id, not
                        // by their current visual index.
                        itemDrawMode = sendCustomDraw(CustomDrawItemPrePaint,
                            itemBounds, static_cast<DWORD_PTR>(toolbarCommands[index]), itemState,
                            0, 0, &customItemText, &customItemBackground);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                        if ((itemDrawMode & CustomDrawSkipDefault) != 0)
                        {
                            if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                                sendCustomDraw(CustomDrawItemPostPaint, itemBounds,
                                    static_cast<DWORD_PTR>(toolbarCommands[index]), itemState);
                            continue;
                        }
                    }
                    MiniGdi::FillRect(*surface, { itemBounds.left, itemBounds.top,
                        itemBounds.right, itemBounds.bottom }, ColorFromGuestColorRef(customItemBackground));
                    if ((style & ToolbarFlat) == 0 || buttonPressed)
                    {
                        RECT edge = itemBounds;
                        BridgeDrawEdge(dc, &edge, buttonPressed ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT);
                    }
                    MiniGdi::Surface image;
                    const int bitmapIndex = index < toolbarBitmaps.size()
                        ? toolbarBitmaps[index] : static_cast<int>(index);
                    const bool hasText = index < toolbarButtonTexts.size() &&
                        !toolbarButtonTexts[index].empty();
                    const bool list = (style & ToolbarList) != 0;
                    const bool dropdown = (buttonStyle & ToolbarStyleDropDown) != 0 && itemWidth >= 14;
                    RECT labelBounds{ itemBounds.left + 3, itemBounds.top + 1,
                        itemBounds.right - (dropdown ? 12 : 3), itemBounds.bottom - 1 };
                    if (bitmapIndex >= 0)
                    {
                        const int iconWidth = (std::min)(toolbarBitmapWidth,
                            static_cast<int>(labelBounds.right - labelBounds.left));
                        const int iconHeight = (std::min)(toolbarBitmapHeight,
                            static_cast<int>(labelBounds.bottom - labelBounds.top) -
                                (hasText && !list ? controlTextHeight + 1 : 0));
                        if (iconWidth > 0 && iconHeight > 0)
                        {
                            const int iconLeft = static_cast<int>(labelBounds.left) +
                                (hasText && list ? 0 : (labelBounds.right - labelBounds.left - iconWidth) / 2);
                            const int iconTop = static_cast<int>(labelBounds.top) +
                                (hasText && !list ? 0 : (labelBounds.bottom - labelBounds.top - iconHeight) / 2);
                            const MiniGdi::Rect iconRect{ iconLeft, iconTop, iconLeft + iconWidth, iconTop + iconHeight };
                            if (toolbarImageList && CopyGuestImageListImage(toolbarImageList, bitmapIndex, &image) && !image.Empty())
                                DrawToolbarImage(*surface, iconRect, image);
                            else
                                DrawToolbarGlyph(*surface, iconRect, bitmapIndex);
                            if (list) labelBounds.left = iconRect.right + 3;
                            else labelBounds.top = iconRect.bottom + 1;
                        }
                    }
                    if (hasText)
                    {
                        m_gdi.SetTextColor(guestDc, ColorFromGuestColorRef(customItemText), nullptr);
                        drawControlLabel(toolbarButtonTexts[index], labelBounds,
                            list && bitmapIndex >= 0 ? DT_LEFT : DT_CENTER);
                    }
                    if (dropdown)
                    {
                        const MiniGdi::Color arrow = buttonEnabled
                            ? MiniGdi::MakeColor(48, 48, 48)
                            : MiniGdi::MakeColor(144, 144, 144);
                        const int arrowX = left + itemWidth - 7;
                        const int arrowY = 1 + buttonHeight / 2;
                        MiniGdi::DrawLine(*surface, MiniGdi::Point{ arrowX - 2, arrowY - 1 },
                            MiniGdi::Point{ arrowX, arrowY + 1 }, arrow);
                        MiniGdi::DrawLine(*surface, MiniGdi::Point{ arrowX, arrowY + 1 },
                            MiniGdi::Point{ arrowX + 2, arrowY - 1 }, arrow);
                    }
                    if ((itemDrawMode & CustomDrawNotifyPostPaint) != 0)
                    {
                        sendCustomDraw(CustomDrawItemPostPaint, itemBounds,
                            static_cast<DWORD_PTR>(toolbarCommands[index]), itemState);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                    }
                }
            }
            else if (controlKind == BuiltinControlKind::ListView)
            {
                int columnLeft = 2;
                for (size_t displayIndex = 0; displayIndex < listDisplayColumns.size(); ++displayIndex)
                {
                    const size_t index = listDisplayColumns[displayIndex];
                    const int columnWidth = index < listColumnWidths.size() ? listColumnWidths[index] : 120;
                    const size_t visibleColumnCharacters = static_cast<size_t>((std::max)(0,
                        (columnWidth - 4) / controlTextWidth));
                    const size_t columnCharacters = (std::min)(
                        listColumns[index].size(), visibleColumnCharacters);
                    if (!listViewHasHeaderChild && listViewHeaderHeight > 0)
                        m_gdi.TextOutW(guestDc, MiniGdi::Point{ columnLeft + 2, 3 }, listColumns[index].data(), columnCharacters, nullptr);
                    MiniGdi::DrawLine(
                        *surface,
                        MiniGdi::Point{ (std::min)(width - 1, columnLeft + columnWidth), 1 },
                        MiniGdi::Point{ (std::min)(width - 1, columnLeft + columnWidth), (std::max)(1, height - 2) },
                        MiniGdi::MakeColor(208, 208, 208));
                    columnLeft += columnWidth;
                    if (columnLeft >= width - 2)
                    {
                        break;
                    }
                }
                const size_t visibleRows = static_cast<size_t>((std::max)(0,
                    (height - listViewHeaderHeight) / listViewRowHeight));
                const size_t firstVisible = static_cast<size_t>((std::max)(0, listViewTopItem));
                for (size_t displayIndex = 0;
                    firstVisible + displayIndex < listItems.size() && displayIndex < visibleRows;
                    ++displayIndex)
                {
                    const size_t index = firstVisible + displayIndex;
                    const int rowTop = listViewHeaderHeight +
                        static_cast<int>(displayIndex) * listViewRowHeight;
                    const bool selected = index < listViewItemStates.size() &&
                        (listViewItemStates[index] & ListViewStateSelected) != 0;
                    const bool editingLabel = static_cast<int>(index) == listViewEditItem;
                    ScopedGuestGdiState itemPaintState(dc);
                    const RECT itemBounds{ 1, rowTop, (std::max)(1, width - 1),
                        rowTop + listViewRowHeight };
                    const UINT customItemState = (selected ? 0x0001u : 0u) |
                        (static_cast<int>(index) == listViewSelectedItem ? 0x0010u : 0u);
                    DWORD customItemMode = CustomDrawDoDefault;
                    COLORREF customItemText = selected ? RGB(255, 255, 255) : customDrawTextColor;
                    COLORREF customItemBackground = selected
                        ? RGB(0, 120, 215) : customDrawBackgroundColor;
                    if ((customDrawMode & CustomDrawNotifyItemDraw) != 0)
                    {
                        customItemMode = sendCustomDraw(CustomDrawItemPrePaint,
                            itemBounds, index, customItemState,
                            index < listViewItemData.size() ? listViewItemData[index] : 0,
                            0, &customItemText, &customItemBackground);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                        if ((customItemMode & CustomDrawSkipDefault) != 0)
                        {
                            if ((customItemMode & CustomDrawNotifyPostPaint) != 0)
                                sendCustomDraw(CustomDrawItemPostPaint, itemBounds,
                                    index, customItemState,
                                    index < listViewItemData.size() ? listViewItemData[index] : 0);
                            continue;
                        }
                    }
                    MiniGdi::Region rowClip;
                    m_gdi.GetClipRegion(guestDc, &rowClip);
                    if (customItemBackground != 0xffffffffu)
                        for (const auto& dirty : MiniGdi::IntersectRegion(rowClip, MiniGdi::RectRegion(
                            { itemBounds.left, itemBounds.top, itemBounds.right, itemBounds.bottom })).rectangles)
                            MiniGdi::FillRect(*surface, dirty, ColorFromGuestColorRef(customItemBackground));
                    m_gdi.SetTextColor(guestDc, ColorFromGuestColorRef(customItemText), nullptr);
                    if (editingLabel)
                    {
                        const int firstColumnWidth = !listDisplayColumns.empty() &&
                            listDisplayColumns[0] < listColumnWidths.size()
                            ? listColumnWidths[listDisplayColumns[0]] : 120;
                        MiniGdi::DrawRectangle(*surface,
                            MiniGdi::Rect{ 2, rowTop, (std::min)(width - 1, firstColumnWidth + 2),
                                rowTop + listViewRowHeight },
                            MiniGdi::OpaqueWhite, MiniGdi::MakeColor(0, 120, 215));
                        m_gdi.SetTextColor(guestDc, MiniGdi::OpaqueBlack, nullptr);
                    }
                    int cellLeft = 2;
                    const size_t cellCount = (std::max)(
                        static_cast<size_t>(1),
                        (std::max)(listItems[index].size(), listColumns.size()));
                    for (size_t displayIndex = 0; displayIndex < cellCount; ++displayIndex)
                    {
                        const size_t subItem = displayIndex < listDisplayColumns.size()
                            ? listDisplayColumns[displayIndex]
                            : displayIndex;
                        if (cellLeft >= width - 2)
                        {
                            break;
                        }
                        std::wstring callbackText;
                        const ListViewCell emptyCell;
                        const auto& cell = subItem < listItems[index].size() ? listItems[index][subItem] : emptyCell;
                        const auto* cellText = &cell.text;
                        if (editingLabel && displayIndex == 0)
                            cellText = &listViewEditText;
                        const bool needsText = (style & ListViewStyleOwnerData) != 0 || cell.callbackId != 0;
                        const bool needsImage = subItem == 0 && listViewImageList &&
                            (index >= listViewItemImages.size() || listViewItemImages[index] < 0);
                        if ((!editingLabel || displayIndex != 0) &&
                            (needsText || needsImage) && parent)
                        {
                            GuestListViewDisplayInfoW notification = {};
                            notification.header.from = handle;
                            notification.header.identifier = controlId;
                            notification.header.code = ListViewNotifyGetDisplayInfoW;
                            notification.item.mask = (needsText ? ListViewItemText : 0) |
                                (needsImage ? ListViewItemImage : 0);
                            notification.item.item = static_cast<int>(index);
                            notification.item.subItem = static_cast<int>(subItem);
                            notification.item.itemData = index < listViewItemData.size()
                                ? listViewItemData[index]
                                : 0;
                            notification.item.image = index < listViewItemImages.size()
                                ? listViewItemImages[index]
                                : -1;
                            NotifyListViewDisplayInfo(listViewNotifyUnicode, notification, &callbackText, [&](LPARAM info)
                            {
                                return SendGuestMessage(parent, GuestAbi::WmNotify, static_cast<WPARAM>(controlId), info, nullptr);
                            });
                            const bool suppliedText = !callbackText.empty();
                            const bool store = (notification.item.mask & ListViewStoreDisplayInfo) != 0;
                            if (needsText && (notification.item.mask & ListViewItemText))
                            {
                                cellText = &callbackText;
                                if (store)
                                    StoreListViewText(window, index, subItem, cell.callbackId, callbackText);
                            }
                            if (subItem == 0 && notification.item.image >= 0)
                            {
                                if (index >= listViewItemImages.size())
                                {
                                    listViewItemImages.resize(index + 1, -1);
                                }
                                listViewItemImages[index] = notification.item.image;
                                if (store)
                                {
                                    std::lock_guard<std::mutex> guard(window->lock);
                                    if (!window->destroyed && !(window->style & ListViewStyleOwnerData) &&
                                        index < window->listViewItemImages.size())
                                        window->listViewItemImages[index] = notification.item.image;
                                }
                            }
                            if (g_ownerDataDisplayInfoDiagnostics < 32)
                            {
                                ++g_ownerDataDisplayInfoDiagnostics;
                                RuntimeDiagnostics::Record(
                                    std::wstring(L"LISTVIEW: display callback for row ") +
                                    std::to_wstring(index) + L", column " + std::to_wstring(subItem) +
                                    L", item-data " + std::to_wstring(static_cast<unsigned long long>(notification.item.itemData)) +
                                    (suppliedText ? L" returned text." : L" returned no usable text."));
                            }
                        }
                        const int cellWidth = subItem < listColumnWidths.size()
                            ? listColumnWidths[subItem]
                            : 120;
                        if (cellWidth <= 0) continue;
                        const RECT subItemBounds{ cellLeft, rowTop,
                            (std::min)(width, cellLeft + cellWidth),
                            rowTop + listViewRowHeight };
                        ScopedGuestGdiState cellPaintState(dc);
                        MiniGdi::Region cellClip;
                        if (m_gdi.GetClipRegion(guestDc, &cellClip))
                            m_gdi.SetClipRegion(guestDc, MiniGdi::IntersectRegion(cellClip, MiniGdi::RectRegion(
                                { subItemBounds.left, subItemBounds.top, subItemBounds.right, subItemBounds.bottom })));
                        DWORD customSubItemMode = CustomDrawDoDefault;
                        COLORREF customSubItemText = customItemText;
                        COLORREF customSubItemBackground = customItemBackground;
                        const bool customSubItemNotified =
                            (customItemMode & CustomDrawNotifySubItemDraw) != 0;
                        if (customSubItemNotified)
                        {
                            customSubItemMode = sendCustomDraw(
                                CustomDrawItemPrePaint | CustomDrawSubItem,
                                subItemBounds, index, customItemState,
                                index < listViewItemData.size() ? listViewItemData[index] : 0,
                                static_cast<int>(subItem), &customSubItemText,
                                &customSubItemBackground);
                            surface = m_gdi.GetSurface(guestDc);
                            if (!surface) break;
                        }
                        if ((customSubItemMode & CustomDrawSkipDefault) == 0)
                        {
                            m_gdi.GetClipRegion(guestDc, &cellClip);
                            if (customSubItemBackground != 0xffffffffu)
                                for (const auto& dirty : MiniGdi::IntersectRegion(cellClip, MiniGdi::RectRegion(
                                    { subItemBounds.left, subItemBounds.top, subItemBounds.right, subItemBounds.bottom })).rectangles)
                                    MiniGdi::FillRect(*surface, dirty, ColorFromGuestColorRef(customSubItemBackground));
                            m_gdi.SetTextColor(guestDc,
                                ColorFromGuestColorRef(customSubItemText), nullptr);
                        }
                        int textInset = 2;
                        if ((customSubItemMode & CustomDrawSkipDefault) == 0 &&
                            subItem == 0 &&
                            (listViewExtendedStyle & ListViewExtendedCheckBoxes) != 0)
                        {
                            const UINT stateImage = index < listViewItemStates.size()
                                ? (listViewItemStates[index] & ListViewStateImageMask) >> 12 : 1;
                            const int boxSize = ListViewCheckBoxSize(listViewRowHeight);
                            const int boxTop = rowTop + (listViewRowHeight - boxSize) / 2;
                            MiniGdi::DrawRectangle(*surface,
                                MiniGdi::Rect{ cellLeft + 2, boxTop,
                                    cellLeft + 2 + boxSize, boxTop + boxSize },
                                MiniGdi::OpaqueWhite, MiniGdi::MakeColor(96, 96, 96));
                            if (stateImage == 2)
                            {
                                MiniGdi::DrawLine(*surface,
                                    MiniGdi::Point{ cellLeft + 4, boxTop + boxSize / 2 },
                                    MiniGdi::Point{ cellLeft + 2 + boxSize / 2, boxTop + boxSize - 3 },
                                    MiniGdi::MakeColor(0, 96, 0));
                                MiniGdi::DrawLine(*surface,
                                    MiniGdi::Point{ cellLeft + 2 + boxSize / 2, boxTop + boxSize - 3 },
                                    MiniGdi::Point{ cellLeft + boxSize, boxTop + 3 },
                                    MiniGdi::MakeColor(0, 96, 0));
                            }
                            textInset += boxSize + 4;
                        }
                        if ((customSubItemMode & CustomDrawSkipDefault) == 0 &&
                            subItem == 0 && listViewImageList && index < listViewItemImages.size() &&
                            listViewItemImages[index] >= 0)
                        {
                            MiniGdi::Surface image;
                            if (CopyGuestImageListImage(
                                listViewImageList, listViewItemImages[index], &image) && !image.Empty())
                            {
                                const int iconSize = (std::min)(14, listViewRowHeight - 2);
                                DrawToolbarImage(*surface,
                                    MiniGdi::Rect{ cellLeft + 2, rowTop + 1,
                                        cellLeft + 2 + iconSize, rowTop + 1 + iconSize }, image);
                                textInset += iconSize + 2;
                            }
                        }
                        if ((customSubItemMode & CustomDrawSkipDefault) == 0)
                        {
                            RECT label{ cellLeft + textInset, rowTop,
                                (std::max<LONG>)(static_cast<LONG>(cellLeft + textInset), subItemBounds.right - 2), subItemBounds.bottom };
                            // DrawText uses the selected font's actual metrics and
                            // clips/ellipsizes proportional text inside the column.
                            BridgeDrawTextW(dc, const_cast<LPWSTR>(cellText->data()),
                                static_cast<int>(cellText->size()), &label,
                                0x0020u | 0x0004u | 0x0800u | 0x8000u);
                        }
                        if ((customSubItemMode & CustomDrawNotifyPostPaint) != 0)
                        {
                            sendCustomDraw(CustomDrawItemPostPaint | CustomDrawSubItem,
                                subItemBounds, index, customItemState,
                                index < listViewItemData.size() ? listViewItemData[index] : 0,
                                static_cast<int>(subItem));
                            surface = m_gdi.GetSurface(guestDc);
                            if (!surface) break;
                        }
                        cellLeft += cellWidth;
                    }
                    if (selected)
                    {
                        m_gdi.SetTextColor(guestDc, textColor, nullptr);
                    }
                    if (editingLabel)
                    {
                        const int caretX = 4 + static_cast<int>((std::min)(
                            listViewEditCaret, listViewEditText.size())) * controlTextWidth;
                        MiniGdi::FillRect(*surface,
                            MiniGdi::Rect{ (std::min)(width - 2, caretX), rowTop + 1,
                                (std::min)(width - 1, caretX + 1), rowTop + listViewRowHeight - 1 },
                            MiniGdi::MakeColor(0, 120, 215));
                    }
                    if ((listViewExtendedStyle & ListViewExtendedGridLines) != 0)
                    {
                        MiniGdi::DrawLine(
                            *surface,
                            MiniGdi::Point{ 1, rowTop + listViewRowHeight - 1 },
                            MiniGdi::Point{ (std::max)(1, width - 2), rowTop + listViewRowHeight - 1 },
                            MiniGdi::MakeColor(208, 208, 208));
                    }
                    if ((customItemMode & CustomDrawNotifyPostPaint) != 0)
                    {
                        sendCustomDraw(CustomDrawItemPostPaint, itemBounds,
                            index, customItemState,
                            index < listViewItemData.size() ? listViewItemData[index] : 0);
                        surface = m_gdi.GetSurface(guestDc);
                        if (!surface) break;
                    }
                }
            }

            if ((controlKind == BuiltinControlKind::Edit ||
                controlKind == BuiltinControlKind::ComboBox) && focused && enabled &&
                !multilineEdit)
            {
                const size_t clampedCaret = (std::min)(caret, text.size());
                const int caretX = (std::min)(
                    (std::max)(1, width - 2),
                    textX + measuredTextWidth(text.data() + displayTextStart,
                        clampedCaret - displayTextStart));
                MiniGdi::FillRect(
                    *surface,
                    MiniGdi::Rect{ caretX, 2, caretX + 1, (std::max)(2, height - 2) },
                    MiniGdi::MakeColor(0, 120, 215));
            }

            if (focused && enabled && !groupBox && controlKind == BuiltinControlKind::Button)
            {
                const int inset = defaultButton ? 4 : 3;
                const RECT focus = checkBox
                    ? RECT{ textX - 1, textY - 1, (std::min)(width, textX + visibleTextWidth + 1),
                        (std::min)(height, textY + controlTextHeight + 1) }
                    : RECT{ inset, inset, width - inset, height - inset };
                BridgeDrawFocusRect(dc, &focus);
            }

            if (fontSelected)
            {
                m_gdi.SelectFont(guestDc, previousFont, nullptr);
            }
            if (backgroundModeSelected)
            {
                m_gdi.SetBackgroundMode(guestDc, previousBackground, nullptr);
            }
            if (textColorSelected)
            {
                m_gdi.SetTextColor(guestDc, previousText, nullptr);
            }
        }
        if (surface && supportsCustomDraw &&
            (customDrawMode & CustomDrawNotifyPostPaint) != 0)
        {
            sendCustomDraw(CustomDrawPostPaint, customDrawBounds);
        }
        EndGuestPaint(handle, &paint, nullptr);
        return 0;
    }
    default:
        break;
    }

    switch (controlKind)
    {
    case BuiltinControlKind::Button:
        switch (message)
        {
        case 0x00f0: // BM_GETCHECK
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return window->buttonCheck;
        }
        case 0x00f1: // BM_SETCHECK
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const DWORD type = window->style & GuestAbi::BsTypeMask;
                const WPARAM maximum = (type == 5 || type == 6) ? 2 :
                    (type == 2 || type == 3 || type == 4 || type == 9) ? 1 : 0;
                window->buttonCheck = static_cast<UINT>((std::min)(wParam, maximum));
                if (type == 4 || type == 9)
                {
                    if (window->buttonCheck) window->style |= 0x00010000u; // WS_TABSTOP
                    else window->style &= ~0x00010000u;
                }
            }
            invalidate();
            return 0;
        }
        case 0x00f2: // BM_GETSTATE
        {
            std::lock_guard<std::mutex> guard(window->lock);
            UINT state = window->buttonCheck;
            if (window->buttonPressed || window->buttonKeyboardPressed) state |= 0x0004u;
            if (m_focusWindow.load() == reinterpret_cast<ULONG_PTR>(window->handle)) state |= 0x0008u;
            return state;
        }
        case 0x00f3: // BM_SETSTATE
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->buttonPressed = wParam != FALSE;
            }
            invalidate();
            return 0;
        }
        case 0x00f4: // BM_SETSTYLE
        {
            {
                std::lock_guard<std::mutex> guard(window->lock);
                window->style = (window->style & ~GuestAbi::BsTypeMask) |
                    (static_cast<DWORD>(wParam) & GuestAbi::BsTypeMask);
            }
            if (lParam) invalidate();
            return 0;
        }
        case 0x00f5: // BM_CLICK simulates the ordinary button input path.
            SendGuestMessage(window->handle, GuestAbi::WmLButtonDown, 1, 0, nullptr);
            if (IsGuestWindow(window->handle)) SendGuestMessage(window->handle, GuestAbi::WmLButtonUp, 0, 0, nullptr);
            return 0;
        case GuestAbi::WmLButtonDown:
        {
            HWND handle = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed)
                {
                    return 0;
                }
                handle = window->handle;
            }
            // Physical input is filtered by the input router. Explicit
            // SendMessage/BM_CLICK follows the native control procedure even
            // for a disabled button (SetFocus may independently fail).
            SetGuestFocus(handle, nullptr);
            SetGuestCapture(handle, nullptr);
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (!window->destroyed && !window->buttonPressed)
                {
                    window->buttonPressed = true;
                    changed = true;
                }
            }
            if (changed)
            {
                invalidate();
            }
            return 0;
        }
        case GuestAbi::WmLButtonUp:
        {
            HWND handle = nullptr;
            bool clicked = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed)
                {
                    return 0;
                }
                handle = window->handle;
                clicked = window->buttonPressed;
                window->buttonPressed = false;
            }
            DWORD ignored = ERROR_SUCCESS;
            if (GetGuestCapture(&ignored) == handle)
            {
                ReleaseGuestCapture(&ignored);
            }
            invalidate();
            if (clicked)
            {
                activateButton();
                notifyParent(GuestAbi::BnClicked);
            }
            return 0;
        }
        case GuestAbi::WmKeyDown:
            if (wParam == GuestAbi::VkSpace)
            {
                bool changed = false;
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (!window->destroyed && window->enabled && !window->buttonKeyboardPressed)
                    {
                        window->buttonKeyboardPressed = true;
                        changed = true;
                    }
                }
                if (changed)
                {
                    invalidate();
                }
            }
            return 0;
        case GuestAbi::WmKeyUp:
            if (wParam == GuestAbi::VkSpace)
            {
                bool clicked = false;
                {
                    std::lock_guard<std::mutex> guard(window->lock);
                    if (!window->destroyed)
                    {
                        clicked = window->buttonKeyboardPressed;
                        window->buttonKeyboardPressed = false;
                    }
                }
                invalidate();
                if (clicked)
                {
                    activateButton();
                    notifyParent(GuestAbi::BnClicked);
                }
            }
            return 0;
        case GuestAbi::WmCaptureChanged:
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (!window->destroyed && window->buttonPressed)
                {
                    window->buttonPressed = false;
                    changed = true;
                }
            }
            if (changed)
            {
                invalidate();
            }
            return 0;
        }
        case GuestAbi::WmKillFocus:
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (!window->destroyed && window->buttonKeyboardPressed)
                {
                    window->buttonKeyboardPressed = false;
                    changed = true;
                }
            }
            if (changed)
            {
                invalidate();
            }
            return 0;
        }
        case GuestAbi::WmSetFocus:
        case GuestAbi::WmEnable:
            invalidate();
            return 0;
        default:
            return 0;
        }

    case BuiltinControlKind::Toolbar:
        switch (message)
        {
        case GuestAbi::WmLButtonDown:
        {
            const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
            HWND handle = nullptr;
            int button = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                for (size_t index = 0; index < window->toolbarCommands.size(); ++index)
                {
                    const int left = ToolbarItemLeft(window->toolbarButtonStyles, window->toolbarBitmaps,
                        window->toolbarButtonStates, index, window->toolbarButtonWidth,
                        &window->toolbarButtonTexts);
                    const int right = left + ToolbarItemWidth(window->toolbarButtonStyles, window->toolbarBitmaps,
                        window->toolbarButtonStates, index, window->toolbarButtonWidth,
                        &window->toolbarButtonTexts);
                    const BYTE style = index < window->toolbarButtonStyles.size() ? window->toolbarButtonStyles[index] : 0;
                    const BYTE state = index < window->toolbarButtonStates.size() ? window->toolbarButtonStates[index] : ToolbarStateEnabled;
                    if (x >= left && x < right && (style & ToolbarStyleSeparator) == 0 &&
                        (state & ToolbarStateEnabled) != 0)
                    {
                        window->toolbarPressedIndex = static_cast<int>(index);
                        button = static_cast<int>(index);
                        handle = window->handle;
                        break;
                    }
                }
            }
            if (button >= 0)
            {
                SetGuestFocus(handle, nullptr);
                SetGuestCapture(handle, nullptr);
                invalidate();
            }
            return 0;
        }
        case GuestAbi::WmLButtonUp:
        {
            HWND handle = nullptr;
            HWND parent = nullptr;
            int command = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed)
                {
                    return 0;
                }
                const int index = window->toolbarPressedIndex;
                window->toolbarPressedIndex = -1;
                if (index >= 0 && static_cast<size_t>(index) < window->toolbarCommands.size())
                {
                    handle = window->handle;
                    parent = window->toolbarNotificationWindow;
                    const size_t item = static_cast<size_t>(index);
                    const int width = (std::max)(GuestMetrics::DefaultBitmapExtent, window->toolbarButtonWidth);
                    const int left = ToolbarItemLeft(window->toolbarButtonStyles, window->toolbarBitmaps,
                        window->toolbarButtonStates, item, width, &window->toolbarButtonTexts);
                    const int right = left + ToolbarItemWidth(window->toolbarButtonStyles, window->toolbarBitmaps,
                        window->toolbarButtonStates, item, width, &window->toolbarButtonTexts);
                    const int x = static_cast<SHORT>(LOWORD(lParam));
                    const int y = static_cast<SHORT>(HIWORD(lParam));
                    auto& states = window->toolbarButtonStates;
                    const auto& styles = window->toolbarButtonStyles;
                    if (x >= left && x < right && y >= 0 && y < window->surface.Height() &&
                        (states[item] & ToolbarStateEnabled))
                    {
                        command = window->toolbarCommands[item];
                        if (styles[item] & ToolbarStyleCheck)
                        {
                            if (styles[item] & ToolbarStyleGroup)
                            {
                                size_t first = item;
                                while (first > 0 && (styles[first - 1] & ToolbarStyleGroup)) --first;
                                for (size_t member = first; member < styles.size() &&
                                    (styles[member] & ToolbarStyleGroup); ++member)
                                    states[member] &= ~ToolbarStateChecked;
                                states[item] |= ToolbarStateChecked;
                            }
                            else
                            {
                                states[item] ^= ToolbarStateChecked;
                            }
                        }
                    }
                }
            }
            DWORD ignored = ERROR_SUCCESS;
            if (handle && GetGuestCapture(&ignored) == handle)
            {
                ReleaseGuestCapture(&ignored);
            }
            invalidate();
            if (command >= 0 && parent)
            {
                // Toolbar buttons notify their owner with the button command,
                // not the toolbar's child identifier, so owners can map each
                // button to its corresponding command.
                SendGuestMessage(
                    parent,
                    GuestAbi::WmCommand,
                    GuestAbi::MakeCommandWParam(static_cast<WORD>(command), 0),
                    reinterpret_cast<LPARAM>(handle),
                    nullptr);
            }
            return 0;
        }
        case GuestAbi::WmCaptureChanged:
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                changed = !window->destroyed && window->toolbarPressedIndex != -1;
                window->toolbarPressedIndex = -1;
            }
            if (changed)
            {
                invalidate();
            }
            return 0;
        }
        default:
            return 0;
        }

    case BuiltinControlKind::Header:
        switch (message)
        {
        case GuestAbi::WmLButtonDown:
        {
            const int x = static_cast<int>(static_cast<SHORT>(LOWORD(lParam)));
            HWND handle = nullptr;
            int pressed = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled) return 0;
                std::vector<size_t> display(window->headerItems.size());
                std::iota(display.begin(), display.end(), static_cast<size_t>(0));
                if (window->headerItemOrders.size() == display.size())
                    std::stable_sort(display.begin(), display.end(), [window](size_t left, size_t right)
                    { return window->headerItemOrders[left] < window->headerItemOrders[right]; });
                int left = 0;
                for (const size_t item : display)
                {
                    const int right = left + (item < window->headerItemWidths.size()
                        ? (std::max)(0, window->headerItemWidths[item]) : 120);
                    if (x >= left && x < right)
                    {
                        pressed = static_cast<int>(item);
                        break;
                    }
                    left = right;
                }
                window->headerPressedItem = pressed;
                handle = window->handle;
            }
            if (pressed >= 0)
            {
                SetGuestFocus(handle, nullptr);
                SetGuestCapture(handle, nullptr);
                invalidate();
            }
            return 0;
        }
        case GuestAbi::WmLButtonUp:
        {
            const int x = static_cast<int>(static_cast<SHORT>(LOWORD(lParam)));
            HWND handle = nullptr;
            HWND parent = nullptr;
            UINT_PTR controlId = 0;
            int clicked = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed) return 0;
                const int pressed = window->headerPressedItem;
                window->headerPressedItem = -1;
                std::vector<size_t> display(window->headerItems.size());
                std::iota(display.begin(), display.end(), static_cast<size_t>(0));
                if (window->headerItemOrders.size() == display.size())
                    std::stable_sort(display.begin(), display.end(), [window](size_t left, size_t right)
                    { return window->headerItemOrders[left] < window->headerItemOrders[right]; });
                int left = 0;
                for (const size_t item : display)
                {
                    const int right = left + (item < window->headerItemWidths.size()
                        ? (std::max)(0, window->headerItemWidths[item]) : 120);
                    if (x >= left && x < right)
                    {
                        if (pressed == static_cast<int>(item)) clicked = pressed;
                        break;
                    }
                    left = right;
                }
                handle = window->handle;
                parent = window->parent;
                controlId = window->controlId;
            }
            DWORD ignored = ERROR_SUCCESS;
            if (handle && GetGuestCapture(&ignored) == handle) ReleaseGuestCapture(&ignored);
            invalidate();
            if (clicked >= 0 && parent)
            {
                GuestHeaderNotification notification = {};
                notification.header = GuestNotifyHeader{ handle, controlId, HeaderNotifyItemClickW };
                notification.item = clicked;
                notification.button = 0;
                SendGuestMessage(parent, GuestAbi::WmNotify, static_cast<WPARAM>(controlId),
                    reinterpret_cast<LPARAM>(&notification), nullptr);
            }
            return 0;
        }
        case GuestAbi::WmCaptureChanged:
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                changed = window->headerPressedItem >= 0;
                window->headerPressedItem = -1;
            }
            if (changed) invalidate();
            return 0;
        }
        default:
            return 0;
        }

    case BuiltinControlKind::TreeView:
    {
        const auto notifyTreeSelection = [this, window](UINT code, ULONG_PTR oldToken, ULONG_PTR newToken, UINT action)
        {
            HWND parent = nullptr;
            HWND handle = nullptr;
            UINT_PTR controlId = 0;
            TreeNode oldNode;
            TreeNode newNode;
            bool hasOld = false;
            bool hasNew = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed) return static_cast<LRESULT>(0);
                parent = window->parent;
                handle = window->handle;
                controlId = window->controlId;
                const TreeNode* oldValue = FindTreeNode(window->treeNodes, oldToken);
                const TreeNode* newValue = FindTreeNode(window->treeNodes, newToken);
                if (oldValue) { oldNode = *oldValue; hasOld = true; }
                if (newValue) { newNode = *newValue; hasNew = true; }
            }
            if (!parent) return static_cast<LRESULT>(0);
            GuestTreeNotification notification = {};
            notification.header = GuestNotifyHeader{ handle, controlId, code };
            notification.action = action;
            if (hasOld)
            {
                notification.oldItem.mask = TreeItemHandle | TreeItemState | TreeItemParam;
                notification.oldItem.item = reinterpret_cast<HANDLE>(oldNode.token);
                notification.oldItem.state = oldNode.state;
                notification.oldItem.stateMask = 0xffffffffu;
                notification.oldItem.itemData = oldNode.itemData;
            }
            if (hasNew)
            {
                notification.newItem.mask = TreeItemHandle | TreeItemState | TreeItemParam;
                notification.newItem.item = reinterpret_cast<HANDLE>(newNode.token);
                notification.newItem.state = newNode.state;
                notification.newItem.stateMask = 0xffffffffu;
                notification.newItem.itemData = newNode.itemData;
            }
            return SendGuestMessage(parent, GuestAbi::WmNotify, static_cast<WPARAM>(controlId),
                reinterpret_cast<LPARAM>(&notification), nullptr);
        };

        if (message == GuestAbi::WmMouseWheel)
        {
            const short wheelDelta = static_cast<short>(HIWORD(wParam));
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const auto visible = VisibleTreeNodes(window->treeNodes);
                if (visible.empty()) return 0;
                size_t current = 0;
                if (window->treeTopItem)
                {
                    const auto found = std::find_if(visible.begin(), visible.end(), [window](const VisibleTreeNode& item)
                    { return item.token == window->treeTopItem; });
                    if (found != visible.end()) current = static_cast<size_t>(found - visible.begin());
                }
                const int requested = static_cast<int>(current) +
                    (wheelDelta > 0 ? -3 : wheelDelta < 0 ? 3 : 0);
                const size_t next = static_cast<size_t>((std::max)(0,
                    (std::min)(static_cast<int>(visible.size()) - 1, requested)));
                changed = visible[next].token != window->treeTopItem;
                window->treeTopItem = visible[next].token;
            }
            if (changed) invalidate();
            return 0;
        }

        if (message == GuestAbi::WmLButtonDown || message == GuestAbi::WmKeyDown)
        {
            ULONG_PTR requested = 0;
            ULONG_PTR previous = 0;
            UINT action = message == GuestAbi::WmLButtonDown ? 1u : 2u;
            bool toggled = false;
            HWND handle = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled) return 0;
                auto visible = VisibleTreeNodes(window->treeNodes);
                size_t first = 0;
                if (window->treeTopItem)
                {
                    const auto topFound = std::find_if(visible.begin(), visible.end(), [window](const VisibleTreeNode& item)
                    { return item.token == window->treeTopItem; });
                    if (topFound != visible.end()) first = static_cast<size_t>(topFound - visible.begin());
                }
                previous = window->treeSelectedItem;
                if (message == GuestAbi::WmLButtonDown)
                {
                    const int x = static_cast<int>(static_cast<SHORT>(LOWORD(lParam)));
                    const int y = static_cast<int>(static_cast<SHORT>(HIWORD(lParam)));
                    const int row = y >= 0 && window->treeItemHeight > 0
                        ? y / window->treeItemHeight : -1;
                    const size_t index = row < 0 ? visible.size() : first + static_cast<size_t>(row);
                    if (index >= visible.size()) return 0;
                    requested = visible[index].token;
                    TreeNode* node = FindTreeNode(window->treeNodes, requested);
                    if (!node) return 0;
                    const int branchLeft = visible[index].depth * window->treeIndent + 2;
                    const bool hasChildren = node->declaredChildren != 0 ||
                        std::any_of(window->treeNodes.begin(), window->treeNodes.end(), [requested](const TreeNode& candidate)
                        { return candidate.parent == requested; });
                    if (hasChildren && x >= branchLeft && x < branchLeft + window->treeIndent)
                    {
                        node->state ^= TreeStateExpanded;
                        toggled = true;
                    }
                }
                else
                {
                    const auto selected = std::find_if(visible.begin(), visible.end(), [previous](const VisibleTreeNode& item)
                    { return item.token == previous; });
                    size_t index = selected == visible.end() ? 0 : static_cast<size_t>(selected - visible.begin());
                    if (visible.empty()) return 0;
                    TreeNode* node = selected == visible.end() ? nullptr : FindTreeNode(window->treeNodes, previous);
                    if (wParam == GuestAbi::VkUp)
                        requested = visible[index == 0 ? 0 : index - 1].token;
                    else if (wParam == GuestAbi::VkDown)
                        requested = visible[(std::min)(visible.size() - 1, index + 1)].token;
                    else if (wParam == GuestAbi::VkRight && node)
                    {
                        const auto child = std::find_if(window->treeNodes.begin(), window->treeNodes.end(),
                            [previous](const TreeNode& candidate) { return candidate.parent == previous; });
                        if (child != window->treeNodes.end())
                        {
                            if ((node->state & TreeStateExpanded) == 0)
                            {
                                node->state |= TreeStateExpanded;
                                toggled = true;
                            }
                            else requested = child->token;
                        }
                    }
                    else if (wParam == GuestAbi::VkLeft && node)
                    {
                        if ((node->state & TreeStateExpanded) != 0)
                        {
                            node->state &= ~TreeStateExpanded;
                            toggled = true;
                        }
                        else requested = node->parent;
                    }
                    else if (wParam != GuestAbi::VkUp && wParam != GuestAbi::VkDown)
                    {
                        return 0;
                    }
                }
                handle = window->handle;
            }
            if (toggled)
            {
                invalidate();
                return 0;
            }
            if (!requested || requested == previous) return 0;
            if (notifyTreeSelection(TreeNotifySelectionChangingW, previous, requested, action) != 0) return 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !FindTreeNode(window->treeNodes, requested)) return 0;
                for (auto& node : window->treeNodes) node.state &= ~TreeStateSelected;
                TreeNode* node = FindTreeNode(window->treeNodes, requested);
                node->state |= TreeStateSelected;
                window->treeSelectedItem = requested;
            }
            SetGuestFocus(handle, nullptr);
            invalidate();
            notifyTreeSelection(TreeNotifySelectionChangedW, previous, requested, action);
            return 0;
        }
        return 0;
    }

    case BuiltinControlKind::Tab:
        if (message == GuestAbi::WmLButtonUp ||
            (message == GuestAbi::WmKeyDown &&
                (wParam == GuestAbi::VkLeft || wParam == GuestAbi::VkRight)))
        {
            HWND parent = nullptr;
            HWND handle = nullptr;
            UINT_PTR controlId = 0;
            int requested = -1;
            int previous = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled || window->tabItems.empty()) return 0;
                previous = window->tabSelectedItem;
                if (message == GuestAbi::WmKeyDown)
                {
                    requested = previous < 0 ? 0 : previous +
                        (wParam == GuestAbi::VkLeft ? -1 : 1);
                    requested = (std::max)(0,
                        (std::min)(static_cast<int>(window->tabItems.size()) - 1, requested));
                }
                else
                {
                    const int x = static_cast<int>(static_cast<WORD>(lParam & 0xffff));
                    const int y = static_cast<int>(static_cast<WORD>(
                        (static_cast<ULONG_PTR>(lParam) >> 16) & 0xffff));
                    if (y < 1 || y >= 1 + window->tabItemHeight) return 0;
                    int left = 1;
                    for (size_t index = 0; index < window->tabItems.size(); ++index)
                    {
                        const int itemWidth = window->tabItemWidth > 0
                            ? window->tabItemWidth
                            : (std::max)(32, static_cast<int>((std::min)(
                                window->tabItems[index].size(), static_cast<size_t>(128))) *
                                window->controlTextWidth + 16);
                        if (x >= left && x < left + itemWidth)
                        {
                            requested = static_cast<int>(index);
                            break;
                        }
                        left += itemWidth;
                    }
                }
                parent = window->parent;
                handle = window->handle;
                controlId = window->controlId;
            }
            if (requested < 0 || requested == previous) return 0;
            GuestNotifyHeader notification{ handle, controlId, TabNotifySelectionChanging };
            if (parent && SendGuestMessage(parent, GuestAbi::WmNotify,
                static_cast<WPARAM>(controlId), reinterpret_cast<LPARAM>(&notification), nullptr) != 0)
            {
                return 0;
            }
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || static_cast<size_t>(requested) >= window->tabItems.size()) return 0;
                window->tabSelectedItem = requested;
                window->tabFocusedItem = requested;
            }
            SetGuestFocus(handle, nullptr);
            invalidate();
            if (parent)
            {
                notification.code = TabNotifySelectionChange;
                SendGuestMessage(parent, GuestAbi::WmNotify,
                    static_cast<WPARAM>(controlId), reinterpret_cast<LPARAM>(&notification), nullptr);
            }
            return 0;
        }
        return 0;

    case BuiltinControlKind::ComboBox:
        if (message == GuestAbi::WmKillFocus)
        {
            bool closed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                closed = !window->destroyed && window->comboDropped;
                window->comboDropped = false;
            }
            invalidate();
            if (closed) notifyParent(ComboNotificationCloseUp);
            return 0;
        }
        if (message == GuestAbi::WmSetFocus || message == GuestAbi::WmEnable)
        {
            invalidate();
            return 0;
        }
        if (message == GuestAbi::WmLButtonDown)
        {
            const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
            HWND handle = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                const size_t requested = x <= 3
                    ? window->editFirstVisibleCharacter
                    : window->editFirstVisibleCharacter +
                        static_cast<size_t>((x - 2 + window->controlTextWidth / 2) /
                            window->controlTextWidth);
                window->editCaret = (std::min)(requested, window->title.size());
                window->editSelectionAnchor = window->editCaret;
                window->editSelectionEnd = window->editCaret;
                handle = window->handle;
            }
            SetGuestFocus(handle, nullptr);
            invalidate();
            return 0;
        }
        if (message == GuestAbi::WmLButtonUp)
        {
            const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
            const int y = static_cast<int>(static_cast<SHORT>((lParam >> 16) & 0xffff));
            bool changed = false;
            bool dropChanged = false;
            bool dropped = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled) return 0;
                const int fieldHeight = (std::min)(window->surface.Height(),
                    GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight));
                if (window->comboDropped && y >= fieldHeight)
                {
                    const int rowHeight = GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight);
                    const int requested = (y - fieldHeight) / (std::max)(1, rowHeight);
                    if (requested >= 0 && static_cast<size_t>(requested) < window->choiceItems.size())
                    {
                        changed = requested != window->selectedChoice;
                        window->selectedChoice = requested;
                        window->title = window->choiceItems[static_cast<size_t>(requested)];
                        window->editCaret = window->title.size();
                        window->editSelectionAnchor = window->editCaret;
                        window->editSelectionEnd = window->editCaret;
                    }
                    window->comboDropped = false;
                    dropChanged = true;
                }
                else if (x >= (std::max)(0,
                    window->surface.Width() - GuestMetrics::ScrollBarExtent))
                {
                    window->comboDropped = !window->comboDropped;
                    dropChanged = true;
                }
                dropped = window->comboDropped;
            }
            if (changed || dropChanged) invalidate();
            if (changed) notifyParent(ComboNotificationSelectionChange);
            if (dropChanged) notifyParent(dropped
                ? ComboNotificationDropDown : ComboNotificationCloseUp);
            return 0;
        }
        if (message == GuestAbi::WmKeyDown && wParam == 0x73)
        {
            bool dropped = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled) return 0;
                window->comboDropped = !window->comboDropped;
                dropped = window->comboDropped;
            }
            invalidate();
            notifyParent(dropped ? ComboNotificationDropDown : ComboNotificationCloseUp);
            return 0;
        }
        if (message == GuestAbi::WmKeyDown &&
            (wParam == GuestAbi::VkUp || wParam == GuestAbi::VkDown))
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled || window->choiceItems.empty())
                {
                    return 0;
                }
                int next = window->selectedChoice;
                if (message == GuestAbi::WmKeyDown && wParam == GuestAbi::VkUp)
                {
                    next = next <= 0 ? static_cast<int>(window->choiceItems.size()) - 1 : next - 1;
                }
                else
                {
                    next = next + 1;
                    if (next < 0 || static_cast<size_t>(next) >= window->choiceItems.size())
                    {
                        next = 0;
                    }
                }
                changed = next != window->selectedChoice;
                window->selectedChoice = next;
                window->title = window->choiceItems[static_cast<size_t>(next)];
                window->editCaret = window->title.size();
                window->editSelectionAnchor = window->editCaret;
                window->editSelectionEnd = window->editCaret;
            }
            if (changed)
            {
                invalidate();
                // CBN_SELCHANGE. Returning the ComboBoxEx itself from
                // CBEM_GETCOMBOCONTROL makes this equally useful to clients
                // that wire the address bar through the inner combo handle.
                notifyParent(ComboNotificationSelectionChange);
            }
            return 0;
        }
        if (message == GuestAbi::WmChar)
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                window->editCaret = (std::min)(window->editCaret, window->title.size());
                size_t selectionStart = (std::min)(window->editSelectionAnchor,
                    window->editSelectionEnd);
                size_t selectionEnd = (std::max)(window->editSelectionAnchor,
                    window->editSelectionEnd);
                selectionStart = (std::min)(selectionStart, window->title.size());
                selectionEnd = (std::min)(selectionEnd, window->title.size());
                if (wParam == GuestAbi::VkBack)
                {
                    if (selectionEnd > selectionStart)
                    {
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                        window->editCaret = selectionStart;
                        changed = true;
                    }
                    else if (window->editCaret != 0)
                    {
                        window->title.erase(window->editCaret - 1, 1);
                        --window->editCaret;
                        changed = true;
                    }
                }
                else if (wParam >= 0x20 && wParam <= 0xfffd && wParam != 0x7f &&
                    window->title.size() - (selectionEnd - selectionStart) < window->editTextLimit)
                {
                    if (selectionEnd > selectionStart)
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                    window->editCaret = selectionStart;
                    window->title.insert(window->editCaret++, 1, static_cast<wchar_t>(wParam));
                    changed = true;
                }
                if (changed)
                {
                    window->editSelectionAnchor = window->editCaret;
                    window->editSelectionEnd = window->editCaret;
                }
            }
            if (changed)
            {
                invalidate();
                notifyParent(5); // CBN_EDITCHANGE
            }
            return 0;
        }
        if (message == GuestAbi::WmKeyDown)
        {
            bool redraw = false;
            bool changed = false;
            bool accept = wParam == GuestAbi::VkReturn;
            const bool shift = (MouseInput().GetKeyState(
                static_cast<int>(GuestAbi::VkShift)) & 0x8000) != 0;
            const bool control = (MouseInput().GetKeyState(
                static_cast<int>(GuestAbi::VkControl)) & 0x8000) != 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                window->editCaret = (std::min)(window->editCaret, window->title.size());
                window->editSelectionAnchor = (std::min)(
                    window->editSelectionAnchor, window->title.size());
                window->editSelectionEnd = (std::min)(
                    window->editSelectionEnd, window->title.size());
                const size_t selectionStart = (std::min)(
                    window->editSelectionAnchor, window->editSelectionEnd);
                const size_t selectionEnd = (std::max)(
                    window->editSelectionAnchor, window->editSelectionEnd);
                const auto moveCaret = [window, shift, &redraw](size_t requested)
                {
                    requested = (std::min)(requested, window->title.size());
                    if (!shift)
                        window->editSelectionAnchor = requested;
                    window->editCaret = requested;
                    window->editSelectionEnd = requested;
                    redraw = true;
                };
                switch (wParam)
                {
                case GuestAbi::VkLeft:
                    if (!shift && selectionEnd > selectionStart)
                        moveCaret(selectionStart);
                    else if (window->editCaret != 0)
                        moveCaret(window->editCaret >= 2 &&
                            window->title[window->editCaret - 2] == L'\r' &&
                            window->title[window->editCaret - 1] == L'\n'
                                ? window->editCaret - 2 : window->editCaret - 1);
                    break;
                case GuestAbi::VkRight:
                    if (!shift && selectionEnd > selectionStart)
                        moveCaret(selectionEnd);
                    else if (window->editCaret < window->title.size())
                        moveCaret(window->editCaret + 1 < window->title.size() &&
                            window->title[window->editCaret] == L'\r' &&
                            window->title[window->editCaret + 1] == L'\n'
                                ? window->editCaret + 2 : window->editCaret + 1);
                    break;
                case GuestAbi::VkHome:
                    moveCaret(0);
                    break;
                case GuestAbi::VkEnd:
                    moveCaret(window->title.size());
                    break;
                case GuestAbi::VkDelete:
                    if (selectionEnd > selectionStart)
                    {
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                        window->editCaret = selectionStart;
                        window->editSelectionAnchor = selectionStart;
                        window->editSelectionEnd = selectionStart;
                        redraw = changed = true;
                    }
                    else if (window->editCaret < window->title.size())
                    {
                        window->title.erase(window->editCaret, 1);
                        redraw = changed = true;
                    }
                    break;
                default:
                    if (control && (wParam == 'A' || wParam == 'a'))
                    {
                        window->editSelectionAnchor = 0;
                        window->editSelectionEnd = window->title.size();
                        window->editCaret = window->title.size();
                        redraw = true;
                    }
                    break;
                }
            }
            if (redraw)
            {
                invalidate();
            }
            if (changed)
            {
                notifyParent(5); // CBN_EDITCHANGE
            }
            if (accept)
            {
                notifyParent(9); // CBN_SELENDOK
            }
            return 0;
        }
        return 0;

    case BuiltinControlKind::ListView:
    {
        const auto notifyOwner = [this, window](UINT code, int item, UINT oldState, UINT newState,
            UINT changed, POINT point, int subItem = 0, UINT keyFlags = 0)
        {
            HWND parent = nullptr;
            HWND handle = nullptr;
            UINT_PTR controlId = 0;
            LPARAM itemData = 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed)
                {
                    return;
                }
                parent = window->parent;
                handle = window->handle;
                controlId = window->controlId;
                if (item >= 0 && static_cast<size_t>(item) < window->listViewItemData.size())
                {
                    itemData = window->listViewItemData[static_cast<size_t>(item)];
                }
            }
            if (!parent)
            {
                return;
            }
            GuestListViewNotification notification = {};
            notification.header.from = handle;
            notification.header.identifier = controlId;
            notification.header.code = code;
            notification.item = item;
            notification.subItem = subItem;
            notification.newState = newState;
            notification.oldState = oldState;
            notification.changed = changed;
            notification.action = point;
            notification.itemData = itemData;
            notification.keyFlags = keyFlags;
            SendGuestMessage(
                parent,
                GuestAbi::WmNotify,
                static_cast<WPARAM>(controlId),
                reinterpret_cast<LPARAM>(&notification),
                nullptr);
        };
        const auto finishLabelEdit = [this, window, &invalidate](bool accept)
        {
            HWND parent = nullptr;
            HWND handle = nullptr;
            UINT_PTR controlId = 0;
            int item = -1;
            LPARAM itemData = 0;
            std::wstring text;
            bool notifyUnicode = true;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || window->listViewEditItem < 0) return false;
                parent = window->parent;
                handle = window->handle;
                controlId = window->controlId;
                item = window->listViewEditItem;
                notifyUnicode = window->commonControlUnicode;
                text = window->listViewEditText;
                if (static_cast<size_t>(item) < window->listViewItemData.size())
                    itemData = window->listViewItemData[static_cast<size_t>(item)];
                window->listViewEditItem = -1;
                window->listViewEditText.clear();
                window->listViewEditCaret = 0;
            }
            GuestListViewDisplayInfoW notification = {};
            notification.header.from = handle;
            notification.header.identifier = controlId;
            notification.header.code = ListViewNotifyEndLabelEditW;
            notification.item.mask = ListViewItemText | ListViewItemParam;
            notification.item.item = item;
            notification.item.text = accept ? const_cast<LPWSTR>(text.c_str()) : nullptr;
            notification.item.textCapacity = accept ? static_cast<int>(text.size() + 1) : 0;
            notification.item.itemData = itemData;
            const auto response = parent ? NotifyListViewDisplayInfo(notifyUnicode, notification, nullptr, [&](LPARAM info)
                { return SendGuestMessage(parent, GuestAbi::WmNotify, static_cast<WPARAM>(controlId), info, nullptr); }) : 0;
            const bool accepted = accept && response != FALSE;
            if (accepted)
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (!window->destroyed && !(window->style & ListViewStyleOwnerData) && item >= 0 &&
                    static_cast<size_t>(item) < window->listViewItems.size())
                {
                    auto& row = window->listViewItems[static_cast<size_t>(item)];
                    if (row.empty()) row.resize(1);
                    row[0] = {text, 0};
                }
            }
            invalidate();
            RuntimeDiagnostics::Record(std::wstring(L"LISTVIEW: label edit ") +
                (accepted ? L"accepted." : accept ? L"rejected by owner." : L"cancelled."));
            return accepted;
        };
        switch (message)
        {
        case ListViewCancelEditLabel:
            finishLabelEdit(false);
            return 0;
        case GuestAbi::WmChar:
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->listViewEditItem < 0) return 0;
                window->listViewEditCaret = (std::min)(window->listViewEditCaret,
                    window->listViewEditText.size());
                if (wParam == GuestAbi::VkBack)
                {
                    if (window->listViewEditCaret > 0)
                    {
                        window->listViewEditText.erase(window->listViewEditCaret - 1, 1);
                        --window->listViewEditCaret;
                        changed = true;
                    }
                }
                else if (wParam >= 0x20 && wParam <= 0xfffd && wParam != 0x7f &&
                    window->listViewEditText.size() < MaximumBuiltinControlTextLength)
                {
                    window->listViewEditText.insert(window->listViewEditCaret, 1,
                        static_cast<wchar_t>(wParam));
                    ++window->listViewEditCaret;
                    changed = true;
                }
            }
            if (changed) invalidate();
            return 0;
        }
        case GuestAbi::WmLButtonDoubleClick:
        case WM_RBUTTONDBLCLK:
        {
            notifyOwner(NotifyReleasedCapture, -1, 0, 0, 0, POINT{});
            GuestListViewHitTestInfo hit{};
            hit.item = -1;
            hit.point = { static_cast<SHORT>(LOWORD(lParam)), static_cast<SHORT>(HIWORD(lParam)) };
            BuiltinControlProcedure(window, ListViewHitTest, 0, reinterpret_cast<LPARAM>(&hit));
            const UINT keys = ((wParam & GuestAbi::MkControl) ? 0x0002u : 0) |
                ((wParam & GuestAbi::MkShift) ? 0x0004u : 0); // LVKF_CONTROL / LVKF_SHIFT
            const bool left = message == GuestAbi::WmLButtonDoubleClick;
            notifyOwner(left ? NotifyDoubleClick : NotifyRightDoubleClick,
                hit.item, 0, 0, 0, hit.point, hit.subItem, keys);
            if (left && hit.item >= 0)
                notifyOwner(ListViewNotifyItemActivate, hit.item, 0, ListViewStateSelected,
                    ListViewStateSelected, hit.point, hit.subItem, keys);
            return 0;
        }
        case GuestAbi::WmLButtonDown:
        {
            bool wasEditing = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                wasEditing = window->listViewEditItem >= 0;
            }
            if (wasEditing) finishLabelEdit(true);
            const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
            const int y = static_cast<int>(static_cast<WORD>((static_cast<ULONG_PTR>(lParam) >> 16) & 0xffff));
            HWND handle = nullptr;
            bool changed = false;
            bool checkChanged = false;
            bool selected = false;
            std::vector<int> deselected;
            std::vector<int> rangeSelected;
            UINT oldCheckState = 0;
            UINT newCheckState = 0;
            int item = -1;
            int previousItem = -1;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                item = y < window->listViewHeaderHeight ? -1 :
                    window->listViewTopItem +
                    (y - window->listViewHeaderHeight) / window->listViewRowHeight;
                if (item >= 0 && static_cast<size_t>(item) < window->listViewItems.size())
                {
                    previousItem = window->listViewSelectedItem;
                    auto& states = window->listViewItemStates;
                    const bool multiSelect = (window->style & 0x0004u) == 0; // LVS_SINGLESEL
                    const bool range = multiSelect && previousItem >= 0 &&
                        (wParam & GuestAbi::MkShift) != 0;
                    const bool toggle = multiSelect && !range && (wParam & GuestAbi::MkControl) != 0;
                    const int anchor = range && window->listViewSelectionMark >= 0
                        ? window->listViewSelectionMark : previousItem;
                    const int firstSelected = range ? (std::min)(anchor, item) : item;
                    const int lastSelected = range ? (std::max)(anchor, item) : item;
                    const bool wasSelected = (states[item] & ListViewStateSelected) != 0;
                    selected = !toggle || !wasSelected;
                    for (size_t index = 0; index < states.size(); ++index)
                    {
                        states[index] &= ~ListViewStateFocused;
                        if (toggle || index == static_cast<size_t>(item)) continue;
                        const int row = static_cast<int>(index);
                        const bool inRange = row >= firstSelected && row <= lastSelected;
                        const bool rowWasSelected = (states[index] & ListViewStateSelected) != 0;
                        if (inRange && !rowWasSelected)
                        {
                            states[index] |= ListViewStateSelected;
                            rangeSelected.push_back(row);
                        }
                        else if (!inRange && rowWasSelected)
                        {
                            states[index] &= ~ListViewStateSelected;
                            deselected.push_back(row);
                        }
                    }
                    states[item] = (states[item] & ~ListViewStateSelected) |
                        (selected ? ListViewStateSelected : 0u) | ListViewStateFocused;
                    changed = wasSelected != selected || !deselected.empty() ||
                        !rangeSelected.empty() || previousItem != item;
                    window->listViewSelectedItem = item;
                    if (!range) window->listViewSelectionMark = item;
                    window->listViewPressedItem = item;
                    if ((window->listViewExtendedStyle & ListViewExtendedCheckBoxes) != 0 &&
                        x >= 0 && x < 20)
                    {
                        oldCheckState = window->listViewItemStates[static_cast<size_t>(item)] &
                            ListViewStateImageMask;
                        if (oldCheckState == 0) oldCheckState = 0x1000;
                        newCheckState = oldCheckState == 0x2000 ? 0x1000 : 0x2000;
                        window->listViewItemStates[static_cast<size_t>(item)] =
                            (window->listViewItemStates[static_cast<size_t>(item)] &
                                ~ListViewStateImageMask) | newCheckState;
                        checkChanged = true;
                        changed = true;
                    }
                    handle = window->handle;
                }
            }
            if (handle)
            {
                SetGuestFocus(handle, nullptr);
                if (changed)
                {
                    invalidate();
                }
            }
            if (changed)
            {
                for (int oldItem : deselected)
                {
                    notifyOwner(ListViewNotifyItemChanged, oldItem,
                        ListViewStateSelected, 0, ListViewStateSelected, POINT{ x, y });
                }
                for (int newItem : rangeSelected)
                {
                    notifyOwner(ListViewNotifyItemChanged, newItem,
                        0, ListViewStateSelected, ListViewStateSelected, POINT{ x, y });
                }
                notifyOwner(
                    ListViewNotifyItemChanged,
                    item,
                    selected ? 0u : ListViewStateSelected,
                    selected ? ListViewStateSelected : 0u,
                    ListViewStateSelected,
                    POINT{ x, y });
            }
            if (checkChanged)
                notifyOwner(ListViewNotifyItemChanged, item, oldCheckState,
                    newCheckState, ListViewStateImageMask, POINT{ x, y });
            return 0;
        }
        case GuestAbi::WmLButtonUp:
        {
            const int x = static_cast<int>(static_cast<WORD>(lParam & 0xffff));
            const int y = static_cast<int>(static_cast<WORD>((static_cast<ULONG_PTR>(lParam) >> 16) & 0xffff));
            int item = -1;
            bool clicked = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                item = y < window->listViewHeaderHeight ? -1 :
                    window->listViewTopItem +
                    (y - window->listViewHeaderHeight) / window->listViewRowHeight;
                clicked = item >= 0 && static_cast<size_t>(item) < window->listViewItems.size() &&
                    item == window->listViewPressedItem;
                window->listViewPressedItem = -1;
            }
            if (clicked)
            {
                notifyOwner(NotifyClick, item, 0, 0, 0, POINT{ x, y });
            }
            return 0;
        }
        case GuestAbi::WmRButtonUp:
        {
            // Native list-view forwards a context-menu request to its owner.
            // Owners commonly build their item menu from WM_CONTEXTMENU;
            // merely forwarding WM_RBUTTONUP leaves that path dormant.
            HWND parent = nullptr;
            HWND handle = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                parent = window->parent;
                handle = window->handle;
            }
            if (parent)
            {
                LPARAM contextPosition = lParam;
                HWND rootWindow = nullptr;
                int rootWidth = 0;
                int rootHeight = 0;
                int targetWidth = 0;
                int targetHeight = 0;
                int targetLeft = 0;
                int targetTop = 0;
                if (GetGuestSurfaceGeometry(handle, &rootWindow, &rootWidth, &rootHeight,
                    &targetWidth, &targetHeight, &targetLeft, &targetTop))
                {
                    const int clientX = static_cast<int>(static_cast<short>(lParam & 0xffff));
                    const int clientY = static_cast<int>(static_cast<short>((lParam >> 16) & 0xffff));
                    const int screenX = SaturatingAdd(targetLeft, clientX);
                    const int screenY = SaturatingAdd(targetTop, clientY);
                    contextPosition = GuestAbi::MakeMouseLParam(
                        SignedCoordinateWord(screenX), SignedCoordinateWord(screenY));
                }
                RuntimeDiagnostics::Record(L"LISTVIEW: forwarding WM_CONTEXTMENU to its owner.");
                SendGuestMessage(parent, GuestAbi::WmContextMenu,
                    reinterpret_cast<WPARAM>(handle), contextPosition, nullptr);
            }
            return 0;
        }
        case GuestAbi::WmMouseWheel:
        {
            const short wheelDelta = static_cast<short>((static_cast<ULONG_PTR>(wParam) >> 16) & 0xffff);
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const int maximumTop = (std::max)(0, static_cast<int>(window->listViewItems.size()) - 1);
                const int next = (std::max)(0, (std::min)(maximumTop,
                    window->listViewTopItem + (wheelDelta > 0 ? -3 : wheelDelta < 0 ? 3 : 0)));
                changed = next != window->listViewTopItem;
                window->listViewTopItem = next;
            }
            if (changed)
            {
                invalidate();
            }
            return 0;
        }
        case GuestAbi::WmKeyDown:
        {
            const WPARAM key = wParam;
            bool editing = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                editing = window->listViewEditItem >= 0;
                if (editing && key == GuestAbi::VkLeft && window->listViewEditCaret > 0)
                    --window->listViewEditCaret;
                else if (editing && key == GuestAbi::VkRight &&
                    window->listViewEditCaret < window->listViewEditText.size())
                    ++window->listViewEditCaret;
                else if (editing && key == GuestAbi::VkHome) window->listViewEditCaret = 0;
                else if (editing && key == GuestAbi::VkEnd)
                    window->listViewEditCaret = window->listViewEditText.size();
                else if (editing && key == GuestAbi::VkDelete &&
                    window->listViewEditCaret < window->listViewEditText.size())
                    window->listViewEditText.erase(window->listViewEditCaret, 1);
            }
            if (editing)
            {
                if (key == GuestAbi::VkReturn) finishLabelEdit(true);
                else if (key == GuestAbi::VkEscape) finishLabelEdit(false);
                else invalidate();
                return 0;
            }
            int item = -1;
            int previousItem = -1;
            bool changed = false;
            bool activate = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                const int count = static_cast<int>(window->listViewItems.size());
                if (count == 0)
                {
                    return 0;
                }
                previousItem = window->listViewSelectedItem;
                item = previousItem < 0 ? 0 : previousItem;
                if (key == GuestAbi::VkUp) item = (std::max)(0, item - 1);
                else if (key == GuestAbi::VkDown) item = (std::min)(count - 1, item + 1);
                else if (key == GuestAbi::VkHome) item = 0;
                else if (key == GuestAbi::VkEnd) item = count - 1;
                else if (key == GuestAbi::VkReturn) activate = previousItem >= 0;
                else return 0;

                if (!activate)
                {
                    changed = previousItem != item;
                    if (previousItem >= 0 &&
                        static_cast<size_t>(previousItem) < window->listViewItemStates.size())
                    {
                        window->listViewItemStates[static_cast<size_t>(previousItem)] &=
                            ~(ListViewStateSelected | ListViewStateFocused);
                    }
                    window->listViewItemStates[static_cast<size_t>(item)] |=
                        ListViewStateSelected | ListViewStateFocused;
                    window->listViewSelectedItem = item;
                    window->listViewSelectionMark = item;
                    const int height = (std::max)(0, static_cast<int>(window->bounds.bottom - window->bounds.top));
                    const int rowsPerPage = (std::max)(1,
                        (height - window->listViewHeaderHeight) /
                            window->listViewRowHeight);
                    if (item < window->listViewTopItem)
                        window->listViewTopItem = item;
                    else if (item >= window->listViewTopItem + rowsPerPage)
                        window->listViewTopItem = item - rowsPerPage + 1;
                }
            }
            if (changed)
            {
                SetGuestFocus(window->handle, nullptr);
                invalidate();
                if (previousItem >= 0)
                {
                    notifyOwner(ListViewNotifyItemChanged, previousItem,
                        ListViewStateSelected, 0, ListViewStateSelected, POINT{});
                }
                notifyOwner(ListViewNotifyItemChanged, item,
                    0,
                    ListViewStateSelected, ListViewStateSelected, POINT{});
            }
            if (activate)
            {
                notifyOwner(ListViewNotifyItemActivate, item, 0,
                    ListViewStateSelected, ListViewStateSelected, POINT{});
            }
            return 0;
        }
        case GuestAbi::WmSetFocus:
            invalidate();
            return 0;
        case GuestAbi::WmKillFocus:
            finishLabelEdit(true);
            invalidate();
            return 0;
        default:
            return 0;
        }
    }

    case BuiltinControlKind::Edit:
        switch (message)
        {
        case GuestAbi::WmLButtonDown:
        {
            const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
            const int y = static_cast<int>(static_cast<SHORT>(
                (static_cast<ULONG_PTR>(lParam) >> 16) & 0xffff));
            HWND handle = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                size_t requested = 0;
                if ((window->style & GuestAbi::EsMultiline) != 0)
                {
                    const int characterWidth = (std::max)(1, window->controlTextWidth);
                    const int lineHeight = (std::max)(1, window->controlTextHeight);
                    const int availableWidth = (std::max)(1, window->surface.Width() - 4 -
                        ((window->style & 0x00200000u /* WS_VSCROLL */) != 0
                            ? GuestMetrics::ScrollBarExtent : 0));
                    const bool wrap = (window->style & GuestAbi::EsAutoHScroll) == 0 &&
                        (window->style & 0x00100000u /* WS_HSCROLL */) == 0;
                    const auto lines = BuildEditVisualLines(window->title, wrap,
                        availableWidth, [characterWidth](const wchar_t*, size_t count)
                    {
                        return static_cast<int>((std::min)(count, static_cast<size_t>(
                            (std::numeric_limits<int>::max)() / characterWidth))) * characterWidth;
                    });
                    const size_t row = window->editFirstVisibleLine +
                        static_cast<size_t>((std::max)(0, y - 2) / lineHeight);
                    const EditVisualLine& line = lines[(std::min)(row, lines.size() - 1)];
                    const int contentX = (std::max)(0,
                        x - 2 + window->editHorizontalOffset);
                    const size_t column = static_cast<size_t>((contentX + characterWidth / 2) /
                        characterWidth);
                    requested = line.start + (std::min)(column, line.end - line.start);
                }
                else
                {
                    const int firstCharacterCenter = 2 + window->controlTextWidth / 2;
                    requested = x <= firstCharacterCenter
                        ? window->editFirstVisibleCharacter
                        : window->editFirstVisibleCharacter +
                            static_cast<size_t>((x - 2 + window->controlTextWidth / 2) /
                                window->controlTextWidth);
                }
                window->editCaret = (std::min)(requested, window->title.size());
                window->editSelectionAnchor = window->editCaret;
                window->editSelectionEnd = window->editCaret;
                handle = window->handle;
            }
            SetGuestFocus(handle, nullptr);
            SetGuestCapture(handle, nullptr);
            invalidate();
            return 0;
        }
        case GuestAbi::WmMouseMove:
        case GuestAbi::WmLButtonUp:
        {
            if (message == GuestAbi::WmMouseMove && (wParam & 0x0001u) == 0)
                return 0;
            const int x = static_cast<int>(static_cast<SHORT>(lParam & 0xffff));
            const int y = static_cast<int>(static_cast<SHORT>(
                (static_cast<ULONG_PTR>(lParam) >> 16) & 0xffff));
            bool redraw = false;
            HWND handle = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled) return 0;
                size_t requested = 0;
                if ((window->style & GuestAbi::EsMultiline) != 0)
                {
                    const int characterWidth = (std::max)(1, window->controlTextWidth);
                    const int lineHeight = (std::max)(1, window->controlTextHeight);
                    const int availableWidth = (std::max)(1, window->surface.Width() - 4 -
                        ((window->style & 0x00200000u /* WS_VSCROLL */) != 0
                            ? GuestMetrics::ScrollBarExtent : 0));
                    const bool wrap = (window->style & GuestAbi::EsAutoHScroll) == 0 &&
                        (window->style & 0x00100000u /* WS_HSCROLL */) == 0;
                    const auto lines = BuildEditVisualLines(window->title, wrap,
                        availableWidth, [characterWidth](const wchar_t*, size_t count)
                    {
                        return static_cast<int>((std::min)(count, static_cast<size_t>(
                            (std::numeric_limits<int>::max)() / characterWidth))) * characterWidth;
                    });
                    const size_t row = window->editFirstVisibleLine +
                        static_cast<size_t>((std::max)(0, y - 2) / lineHeight);
                    const EditVisualLine& line = lines[(std::min)(row, lines.size() - 1)];
                    const int contentX = (std::max)(0,
                        x - 2 + window->editHorizontalOffset);
                    const size_t column = static_cast<size_t>((contentX + characterWidth / 2) /
                        characterWidth);
                    requested = line.start + (std::min)(column, line.end - line.start);
                }
                else
                {
                    requested = x <= 2
                        ? window->editFirstVisibleCharacter
                        : window->editFirstVisibleCharacter +
                            static_cast<size_t>((x - 2 + window->controlTextWidth / 2) /
                                window->controlTextWidth);
                }
                const size_t clamped = (std::min)(requested, window->title.size());
                redraw = clamped != window->editSelectionEnd;
                window->editCaret = clamped;
                window->editSelectionEnd = clamped;
                handle = window->handle;
            }
            if (message == GuestAbi::WmLButtonUp)
            {
                DWORD ignored = ERROR_SUCCESS;
                if (GetGuestCapture(&ignored) == handle) ReleaseGuestCapture(&ignored);
            }
            if (redraw) invalidate();
            return 0;
        }
        case GuestAbi::WmMouseWheel:
        {
            const short delta = static_cast<short>(
                (static_cast<ULONG_PTR>(wParam) >> 16) & 0xffff);
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if ((window->style & GuestAbi::EsMultiline) == 0) return 0;
                const size_t previous = window->editFirstVisibleLine;
                if (delta > 0)
                    window->editFirstVisibleLine = previous > 3 ? previous - 3 : 0;
                else if (delta < 0)
                    window->editFirstVisibleLine = previous >
                        (std::numeric_limits<size_t>::max)() - 3
                            ? (std::numeric_limits<size_t>::max)() : previous + 3;
                changed = previous != window->editFirstVisibleLine;
            }
            if (changed) invalidate();
            return 0;
        }
        case GuestAbi::WmChar:
        {
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled || (window->style & GuestAbi::EsReadOnly) != 0)
                {
                    return 0;
                }
                window->editCaret = (std::min)(window->editCaret, window->title.size());
                size_t selectionStart = (std::min)(window->editSelectionAnchor,
                    window->editSelectionEnd);
                size_t selectionEnd = (std::max)(window->editSelectionAnchor,
                    window->editSelectionEnd);
                selectionStart = (std::min)(selectionStart, window->title.size());
                selectionEnd = (std::min)(selectionEnd, window->title.size());
                if (wParam == GuestAbi::VkBack)
                {
                    if (selectionEnd > selectionStart)
                    {
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                        window->editCaret = selectionStart;
                        changed = true;
                    }
                    else if (window->editCaret != 0)
                    {
                        if (window->editCaret >= 2 &&
                            window->title[window->editCaret - 2] == L'\r' &&
                            window->title[window->editCaret - 1] == L'\n')
                        {
                            window->title.erase(window->editCaret - 2, 2);
                            window->editCaret -= 2;
                        }
                        else
                        {
                            window->title.erase(window->editCaret - 1, 1);
                            --window->editCaret;
                        }
                        changed = true;
                    }
                }
                else if (wParam == L'\r' &&
                    (window->style & GuestAbi::EsMultiline) != 0 &&
                    window->title.size() - (selectionEnd - selectionStart) + 2 <=
                        window->editTextLimit)
                {
                    if (selectionEnd > selectionStart)
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                    window->editCaret = selectionStart;
                    window->title.insert(window->editCaret, L"\r\n");
                    window->editCaret += 2;
                    changed = true;
                }
                else if (wParam == L'\t' &&
                    (window->style & GuestAbi::EsMultiline) != 0 &&
                    window->title.size() - (selectionEnd - selectionStart) <
                        window->editTextLimit)
                {
                    if (selectionEnd > selectionStart)
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                    window->editCaret = selectionStart;
                    window->title.insert(window->editCaret++, 1, L'\t');
                    changed = true;
                }
                else if (wParam >= 0x20 && wParam <= 0xfffd && wParam != 0x7f &&
                    window->title.size() - (selectionEnd - selectionStart) < window->editTextLimit)
                {
                    if (selectionEnd > selectionStart)
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                    window->editCaret = selectionStart;
                    window->title.insert(window->editCaret++, 1, static_cast<wchar_t>(wParam));
                    changed = true;
                }
                if (changed)
                {
                    window->editSelectionAnchor = window->editCaret;
                    window->editSelectionEnd = window->editCaret;
                }
            }
            if (changed)
            {
                syncEditHandleFromTitle();
                invalidate();
                notifyParent(GuestAbi::EnChange);
            }
            return 0;
        }
        case GuestAbi::WmKeyDown:
        {
            bool redraw = false;
            bool changed = false;
            const bool shift = (MouseInput().GetKeyState(
                static_cast<int>(GuestAbi::VkShift)) & 0x8000) != 0;
            const bool control = (MouseInput().GetKeyState(
                static_cast<int>(GuestAbi::VkControl)) & 0x8000) != 0;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled)
                {
                    return 0;
                }
                window->editCaret = (std::min)(window->editCaret, window->title.size());
                window->editSelectionAnchor = (std::min)(
                    window->editSelectionAnchor, window->title.size());
                window->editSelectionEnd = (std::min)(
                    window->editSelectionEnd, window->title.size());
                const size_t selectionStart = (std::min)(
                    window->editSelectionAnchor, window->editSelectionEnd);
                const size_t selectionEnd = (std::max)(
                    window->editSelectionAnchor, window->editSelectionEnd);
                const auto moveCaret = [window, shift, &redraw](size_t requested)
                {
                    requested = (std::min)(requested, window->title.size());
                    if (!shift)
                        window->editSelectionAnchor = requested;
                    window->editCaret = requested;
                    window->editSelectionEnd = requested;
                    redraw = true;
                };
                const bool multiline = (window->style & GuestAbi::EsMultiline) != 0;
                std::vector<EditVisualLine> editLines;
                size_t currentLine = 0;
                if (multiline)
                {
                    const int characterWidth = (std::max)(1, window->controlTextWidth);
                    const int availableWidth = (std::max)(1, window->surface.Width() - 4 -
                        ((window->style & 0x00200000u /* WS_VSCROLL */) != 0
                            ? GuestMetrics::ScrollBarExtent : 0));
                    const bool wrap = (window->style & GuestAbi::EsAutoHScroll) == 0 &&
                        (window->style & 0x00100000u /* WS_HSCROLL */) == 0;
                    editLines = BuildEditVisualLines(window->title, wrap,
                        availableWidth, [characterWidth](const wchar_t*, size_t count)
                    {
                        return static_cast<int>((std::min)(count, static_cast<size_t>(
                            (std::numeric_limits<int>::max)() / characterWidth))) * characterWidth;
                    });
                    currentLine = EditLineForPosition(editLines, window->editCaret);
                }
                switch (wParam)
                {
                case GuestAbi::VkLeft:
                    if (!shift && selectionEnd > selectionStart)
                        moveCaret(selectionStart);
                    else if (window->editCaret != 0)
                        moveCaret(window->editCaret - 1);
                    break;
                case GuestAbi::VkRight:
                    if (!shift && selectionEnd > selectionStart)
                        moveCaret(selectionEnd);
                    else if (window->editCaret < window->title.size())
                        moveCaret(window->editCaret + 1);
                    break;
                case GuestAbi::VkHome:
                    moveCaret(multiline && !control ? editLines[currentLine].start : 0);
                    break;
                case GuestAbi::VkEnd:
                    moveCaret(multiline && !control
                        ? editLines[currentLine].end : window->title.size());
                    break;
                case GuestAbi::VkUp:
                    if (multiline && currentLine > 0)
                    {
                        const size_t column = (std::min)(window->editCaret,
                            editLines[currentLine].end) - editLines[currentLine].start;
                        const EditVisualLine& target = editLines[currentLine - 1];
                        moveCaret(target.start + (std::min)(column,
                            target.end - target.start));
                    }
                    break;
                case GuestAbi::VkDown:
                    if (multiline && currentLine + 1 < editLines.size())
                    {
                        const size_t column = (std::min)(window->editCaret,
                            editLines[currentLine].end) - editLines[currentLine].start;
                        const EditVisualLine& target = editLines[currentLine + 1];
                        moveCaret(target.start + (std::min)(column,
                            target.end - target.start));
                    }
                    break;
                case GuestAbi::VkDelete:
                    if ((window->style & GuestAbi::EsReadOnly) == 0 &&
                        selectionEnd > selectionStart)
                    {
                        window->title.erase(selectionStart, selectionEnd - selectionStart);
                        window->editCaret = selectionStart;
                        window->editSelectionAnchor = selectionStart;
                        window->editSelectionEnd = selectionStart;
                        redraw = true;
                        changed = true;
                    }
                    else if ((window->style & GuestAbi::EsReadOnly) == 0 &&
                        window->editCaret < window->title.size())
                    {
                        const size_t eraseCount = window->editCaret + 1 < window->title.size() &&
                            window->title[window->editCaret] == L'\r' &&
                            window->title[window->editCaret + 1] == L'\n' ? 2 : 1;
                        window->title.erase(window->editCaret, eraseCount);
                        redraw = true;
                        changed = true;
                    }
                    break;
                default:
                    if (control && (wParam == 'A' || wParam == 'a'))
                    {
                        window->editSelectionAnchor = 0;
                        window->editSelectionEnd = window->title.size();
                        window->editCaret = window->title.size();
                        redraw = true;
                    }
                    break;
                }
            }
            if (redraw)
            {
                invalidate();
            }
            if (changed)
            {
                syncEditHandleFromTitle();
                notifyParent(GuestAbi::EnChange);
            }
            return 0;
        }
        case GuestAbi::WmSetFocus:
        case GuestAbi::WmKillFocus:
        case GuestAbi::WmEnable:
            invalidate();
            return 0;
        default:
            return 0;
        }

    case BuiltinControlKind::Static:
        if (message == GuestAbi::StmSetIcon ||
            (message == GuestAbi::StmSetImage && wParam == GuestAbi::ImageIcon))
        {
            HICON requested = message == GuestAbi::StmSetIcon
                ? reinterpret_cast<HICON>(wParam)
                : reinterpret_cast<HICON>(lParam);
            MiniGdi::Surface decoded;
            if (requested && !CopyGuestIconPixels(requested, &decoded))
            {
                return 0;
            }
            HICON previous = nullptr;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed) return 0;
                previous = window->staticIcon;
                window->staticIcon = requested;
                window->staticImage = std::move(decoded);
            }
            invalidate();
            return reinterpret_cast<LRESULT>(previous);
        }
        if (message == GuestAbi::StmGetIcon ||
            (message == GuestAbi::StmGetImage && wParam == GuestAbi::ImageIcon))
        {
            std::lock_guard<std::mutex> guard(window->lock);
            return reinterpret_cast<LRESULT>(window->staticIcon);
        }
        if (message == GuestAbi::WmSetFocus || message == GuestAbi::WmKillFocus || message == GuestAbi::WmEnable)
        {
            invalidate();
        }
        return 0;

    case BuiltinControlKind::UpDown:
        if (message == GuestAbi::WmLButtonUp ||
            (message == GuestAbi::WmKeyDown &&
                (wParam == GuestAbi::VkUp || wParam == GuestAbi::VkDown ||
                    wParam == GuestAbi::VkLeft || wParam == GuestAbi::VkRight)))
        {
            HWND parent = nullptr;
            HWND handle = nullptr;
            HWND buddy = nullptr;
            UINT_PTR controlId = 0;
            int position = 0;
            int delta = 0;
            UINT numberBase = 10;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed || !window->enabled) return 0;
                const bool horizontal = (window->style & 0x0040u) != 0;
                if (message == GuestAbi::WmKeyDown)
                {
                    delta = wParam == GuestAbi::VkUp || wParam == GuestAbi::VkRight ? 1 : -1;
                }
                else if (horizontal)
                {
                    const int x = static_cast<int>(static_cast<SHORT>(LOWORD(lParam)));
                    delta = x >= window->surface.Width() / 2 ? 1 : -1;
                }
                else
                {
                    const int y = static_cast<int>(static_cast<SHORT>(HIWORD(lParam)));
                    delta = y < window->surface.Height() / 2 ? 1 : -1;
                }
                parent = window->parent;
                handle = window->handle;
                buddy = window->upDownBuddy;
                controlId = window->controlId;
                position = window->upDownPosition;
                numberBase = window->upDownBase;
            }
            GuestUpDownNotification notification = {};
            notification.header = GuestNotifyHeader{ handle, controlId, UpDownNotifyDeltaPosition };
            notification.position = position;
            notification.delta = delta;
            if (parent && SendGuestMessage(parent, GuestAbi::WmNotify,
                static_cast<WPARAM>(controlId), reinterpret_cast<LPARAM>(&notification), nullptr) != 0)
                return 0;
            int current = position;
            {
                std::lock_guard<std::mutex> guard(window->lock);
                if (window->destroyed) return 0;
                const int low = (std::min)(window->upDownMinimum, window->upDownMaximum);
                const int high = (std::max)(window->upDownMinimum, window->upDownMaximum);
                const std::int64_t requested = static_cast<std::int64_t>(window->upDownPosition) + delta;
                current = static_cast<int>((std::max)(static_cast<std::int64_t>(low),
                    (std::min)(static_cast<std::int64_t>(high), requested)));
                window->upDownPosition = current;
            }
            if (buddy)
            {
                wchar_t buffer[40] = {};
                if (numberBase == 16) swprintf_s(buffer, L"%X", static_cast<unsigned int>(current));
                else swprintf_s(buffer, L"%d", current);
                SendGuestMessage(buddy, GuestAbi::WmSetText, 0,
                    reinterpret_cast<LPARAM>(buffer), nullptr);
            }
            SetGuestFocus(handle, nullptr);
            invalidate();
            return 0;
        }
        return 0;

    case BuiltinControlKind::None:
    default:
        return 0;
    }
}

LRESULT GuestWindowManager::DefaultGuestWindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    const auto record = FindWindow(window);
    if (record)
    {
        BuiltinControlKind builtinKind = BuiltinControlKind::None;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->windowClass)
            {
                builtinKind = record->windowClass->builtinKind;
            }
        }
        if (builtinKind != BuiltinControlKind::None)
        {
            // This path matters when a PE subclasses a stock control through
            // GWLP_WNDPROC and then calls DefWindowProcW for the behavior it
            // did not override.
            return BuiltinControlProcedure(record, message, wParam, lParam);
        }
    }

    switch (message)
    {
    case GuestAbi::WmShowWindow:
        ApplyOwnedPopupVisibility(record, wParam, lParam);
        return 0;
    case WM_QUERYOPEN:
        return TRUE;
    case GuestAbi::WmWindowPosChanging:
    {
        GuestWindowPosition request{};
        auto* destination = reinterpret_cast<GuestWindowPosition*>(lParam);
        if (!TryReadGuestValue(destination, &request) || (request.flags & GuestSwpNoSize)) return 0;
        const auto style = static_cast<DWORD>(GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, nullptr));
        if ((style & GuestMetrics::WindowStyleCaption) != GuestMetrics::WindowStyleCaption &&
            !(style & GuestMetrics::WindowStyleThickFrame)) return 0;
        GuestAbi::MinMaxInfo limits{};
        if (!QueryGuestMinMaxInfo(record, limits)) return 0;
        request.cx = ConstrainWindowExtent(request.cx, limits.minTrackSize.x, limits.maxTrackSize.x);
        request.cy = ConstrainWindowExtent(request.cy, limits.minTrackSize.y, limits.maxTrackSize.y);
        TryWriteGuestValue(destination, request);
        return 0;
    }
    case CommonControlNotifyFormat:
        return lParam == NotifyFormatQuery && record ?
            (IsGuestWindowUnicode(window) ? NotifyFormatUnicode : NotifyFormatAnsi) : 0;
    case GuestAbi::WmGetTextLength:
        return GetGuestWindowTextLength(window, nullptr);
    case GuestAbi::WmGetText:
        return GetGuestWindowText(window, reinterpret_cast<LPWSTR>(lParam),
            static_cast<int>((std::min)(wParam, static_cast<WPARAM>((std::numeric_limits<int>::max)()))), nullptr);
    case GuestAbi::WmSetText:
        return SetGuestWindowCaption(window, reinterpret_cast<LPCWSTR>(lParam), nullptr);
    case GuestAbi::WmNcCreate:
        return TRUE;
    case GuestAbi::WmNcCalcSize:
    case GuestAbi::WmNcPaint:
    case GuestAbi::WmNcActivate:
    case GuestAbi::WmNcHitTest:
    case GuestAbi::WmNcMouseMove:
    case GuestAbi::WmNcLButtonDown:
    case GuestAbi::WmNcLButtonUp:
    case WM_NCLBUTTONDBLCLK:
    case GuestAbi::WmNcRButtonDown:
    case GuestAbi::WmNcRButtonUp:
    case GuestAbi::WmNcMButtonDown:
    case GuestAbi::WmNcMButtonUp:
        return DefaultNonClientProcedure(record, message, wParam, lParam);
    case GuestAbi::WmWindowPosChanged:
    {
        GuestWindowPosition position{};
        if (!TryReadGuestValue(
            reinterpret_cast<const GuestWindowPosition*>(lParam), &position))
        {
            return 0;
        }
        if ((position.flags & GuestSwpNoMove) == 0)
        {
            CallWindowProcedure(record, GuestAbi::WmMove, 0,
                GuestAbi::MakeMouseLParam(
                    SignedCoordinateWord(position.x),
                    SignedCoordinateWord(position.y)));
        }
        if ((position.flags & GuestSwpNoSize) == 0)
        {
            RECT client{};
            if (!GetGuestClientRect(window, &client, nullptr)) return 0;
            const UINT state = WindowSizeState(static_cast<DWORD>(
                GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, nullptr)));
            CallWindowProcedure(record, GuestAbi::WmSize, state,
                GuestAbi::MakeMouseLParam(
                    static_cast<WORD>((std::min)(client.right, 0xffffL)),
                    static_cast<WORD>((std::min)(client.bottom, 0xffffL))));
        }
        return 0;
    }
    case GuestAbi::WmPaint:
    {
        // DefWindowProc validates an otherwise unhandled update region. This
        // also performs the class-brush erase negotiated by BeginPaint.
        GuestAbi::PaintStruct paint{};
        const HDC dc = BeginGuestPaint(window, &paint, nullptr);
        if (dc) EndGuestPaint(window, &paint, nullptr);
        return 0;
    }
    case GuestAbi::WmEraseBkgnd:
        // BeginPaint performs the class-brush fallback after the guest gets a
        // chance to handle WM_ERASEBKGND. Returning zero here preserves that
        // normal DefWindowProc negotiation without pretending a background
        // was painted when it was not.
        return 0;
    case GuestAbi::WmQueryEndSession:
        // DefWindowProc permits the transition unless the application
        // explicitly handles WM_QUERYENDSESSION and returns FALSE.
        return TRUE;
    case GuestAbi::WmEndSession:
        return 0;
    case GuestAbi::WmSysCommand:
        if ((wParam & GuestAbi::ScMask) == GuestAbi::ScClose)
            return CallWindowProcedure(record, GuestAbi::WmClose, 0, 0);
        if (const int command = SystemCommandShowMode(wParam); command >= 0)
            ShowGuestWindow(window, command, nullptr);
        return 0;
    case GuestAbi::WmClose:
        DestroyGuestWindow(window, nullptr);
        return 0;
    default:
        return 0;
    }
}

std::shared_ptr<GuestMessageQueue> GuestWindowManager::MessageQueueForThread(
    DWORD threadId, bool create)
{
    if (!threadId) return nullptr;
    std::lock_guard<std::mutex> guard(m_messageQueuesLock);
    const auto found = m_messageQueues.find(threadId);
    if (found != m_messageQueues.end()) return found->second;
    if (!create || !m_active.load()) return nullptr;
    auto queue = std::make_shared<GuestMessageQueue>();
    m_messageQueues.emplace(threadId, queue);
    return queue;
}

namespace
{
    HRESULT CallSentThreadProcedure(HRESULT(CALLBACK* procedure)(void*), void* argument)
    {
        __try { return procedure(argument); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return RPC_E_SERVERFAULT; }
    }
}

void GuestWindowManager::DispatchSentMessageToken(ULONG_PTR token)
{
    std::shared_ptr<SentMessageRecord> sent;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        const auto found = m_sentMessages.find(token);
        if (found == m_sentMessages.end()) return;
        sent = found->second;
    }
    {
        std::lock_guard<std::mutex> guard(sent->lock);
        if (sent->completed || sent->cancelled) return;
        sent->dispatching = true;
    }
    if (sent->threadProcedure)
    {
        HRESULT result = RPC_E_SERVERFAULT;
        try { result = CallSentThreadProcedure(sent->threadProcedure, sent->threadArgument); }
        catch (...) { /* The sender still needs a completion result. */ }
        {
            std::lock_guard<std::mutex> guard(sent->lock);
            sent->result = result;
            sent->completed = true;
        }
        sent->completedChanged.notify_all();
        return;
    }
    {
        std::lock_guard<std::mutex> guard(m_inSendStateLock);
        m_inSendState[BridgeGetCurrentThreadId()].push_back(sent->sendState);
    }
    LRESULT result = 0;
    const auto target = FindWindow(sent->window);
    if (target)
    {
        if (sent->hostResize)
        {
            try
            {
                ResizeGuestWindowToViewport(sent->window);
            }
            catch (...)
            {
                std::lock_guard<std::mutex> guard(target->lock);
                target->clientLayoutFromHost = false;
                RuntimeDiagnostics::Record(L"VIEWPORT: guest resize failed.");
            }
        }
        else if (sent->placement)
        {
            try
            {
                SetGuestWindowPlacement(sent->window, *sent->placement, nullptr);
            }
            catch (...)
            {
                RuntimeDiagnostics::Record(L"WINDOW PLACEMENT: queued placement failed.");
            }
        }
        else if (sent->showCommand)
        {
            try
            {
                ShowGuestWindow(sent->window, *sent->showCommand, nullptr);
            }
            catch (...)
            {
                RuntimeDiagnostics::Record(L"WINDOW VISIBILITY: queued show command failed.");
            }
        }
        else
            result = CallWindowProcedure(target, sent->message, sent->wParam, sent->lParam);
    }
    {
        std::lock_guard<std::mutex> guard(m_inSendStateLock);
        auto found = m_inSendState.find(BridgeGetCurrentThreadId());
        if (found != m_inSendState.end())
        {
            if (!found->second.empty()) found->second.pop_back();
            if (found->second.empty()) m_inSendState.erase(found);
        }
    }
    {
        std::lock_guard<std::mutex> guard(sent->lock);
        if (!sent->cancelled) sent->result = result;
        sent->completed = true;
    }
    sent->completedChanged.notify_all();
    if (sent->callback)
    {
        const auto callbackQueue = MessageQueueForThread(sent->senderThread, false);
        if (callbackQueue && callbackQueue->EnqueueSend({token, true})) return;
    }
    if (sent->autoRelease)
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
    }
}

void GuestWindowManager::DispatchSentCallbackToken(ULONG_PTR token)
{
    std::shared_ptr<SentMessageRecord> sent;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        const auto found = m_sentMessages.find(token);
        if (found == m_sentMessages.end()) return;
        sent = found->second;
    }
    InvokeGuestSendAsyncProcedure(sent->callback, sent->window, sent->message,
        sent->callbackData, sent->result);
    std::lock_guard<std::mutex> guard(m_sentMessagesLock);
    m_sentMessages.erase(token);
}

bool GuestWindowManager::DispatchOneSentMessage(DWORD threadId)
{
    const auto queue = MessageQueueForThread(threadId, false);
    GuestSentMessage work{};
    if (!queue || !queue->TakeSend(work)) return false;
    DispatchSentWork(work);
    return true;
}

void GuestWindowManager::DispatchSentWork(const GuestSentMessage& work)
{
    if (work.callback) DispatchSentCallbackToken(work.token);
    else DispatchSentMessageToken(work.token);
}

POINT GuestWindowManager::GuestPointerPosition() const
{
    const auto packed = m_guestPointerPosition.load(std::memory_order_relaxed);
    return {static_cast<LONG>(packed), static_cast<LONG>(packed >> 32)};
}

UINT GuestWindowManager::GuestDoubleClickTime() const
{
    return m_doubleClickTime.load(std::memory_order_relaxed);
}

void GuestWindowManager::SetGuestDoubleClickTime(UINT milliseconds)
{
    m_doubleClickTime.store(milliseconds
        ? (std::min)(milliseconds, GuestAbi::MaximumDoubleClickTime)
        : GuestAbi::DefaultDoubleClickTime, std::memory_order_relaxed);
}

void GuestWindowManager::RecordGuestPointerPosition(POINT position)
{
    const auto packed = static_cast<std::uint64_t>(static_cast<DWORD>(position.x)) |
        (static_cast<std::uint64_t>(static_cast<DWORD>(position.y)) << 32);
    m_guestPointerPosition.store(packed, std::memory_order_relaxed);
}

POINT GuestWindowManager::UpdateGuestPointerPosition(Point hostPosition)
{
    const POINT position = MapHostPointerToGuestScreen(
        (std::max)(1, m_viewportWidth.load()), (std::max)(1, m_viewportHeight.load()),
        ViewportOrigin(), hostPosition, m_surfaceImage.Get());
    RecordGuestPointerPosition(position);
    return position;
}

void GuestWindowManager::SetInputEnabled(bool enabled)
{
    m_inputEnabled.store(enabled);
    if (!enabled)
    {
        m_suppressedHotKeyScan.store(NoHotKeyScan);
        ClearTrackedPointer();
    }
}

BOOL GuestWindowManager::RegisterGuestHotKey(
    HWND window, int id, UINT modifiers, UINT key, DWORD* win32Error)
{
    if (!key || key > 0xffu || key == VK_PACKET || (modifiers & ~(HotKeyModifiers | HotKeyNoRepeat)))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const DWORD thread = BridgeGetCurrentThreadId();
    const auto record = window ? FindWindow(window) : nullptr;
    std::unique_lock<std::mutex> windowGuard;
    if (window)
    {
        if (record) windowGuard = std::unique_lock<std::mutex>(record->lock);
        if (!record || record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        if (record->threadId != thread)
        {
            SetWin32Error(win32Error, ERROR_WINDOW_OF_OTHER_THREAD);
            return FALSE;
        }
    }

    const auto queue = MessageQueueForThread(thread, true);
    if (!queue)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(m_hotKeyLock);
    if (!m_active.load())
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return FALSE;
    }
    const auto duplicate = std::find_if(m_hotKeys.begin(), m_hotKeys.end(),
        [key, modifiers](const GuestHotKey& entry)
        {
            return entry.key == key && ((entry.modifiers ^ modifiers) & HotKeyModifiers) == 0;
        });
    if (duplicate != m_hotKeys.end())
    {
        SetWin32Error(win32Error, ERROR_HOTKEY_ALREADY_REGISTERED);
        return FALSE;
    }
    try
    {
        m_hotKeys.push_back({window, thread, id, modifiers, key, queue});
    }
    catch (const std::bad_alloc&)
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    return TRUE;
}

BOOL GuestWindowManager::UnregisterGuestHotKey(HWND window, int id, DWORD* win32Error)
{
    const DWORD thread = BridgeGetCurrentThreadId();
    if (window)
    {
        const DWORD owner = GetGuestWindowThreadId(window, win32Error);
        if (!owner) return FALSE;
        if (owner != thread)
        {
            SetWin32Error(win32Error, ERROR_WINDOW_OF_OTHER_THREAD);
            return FALSE;
        }
    }
    std::lock_guard<std::mutex> guard(m_hotKeyLock);
    const auto removed = std::remove_if(m_hotKeys.begin(), m_hotKeys.end(),
        [window, thread, id](const GuestHotKey& entry)
        {
            return entry.window == window && entry.thread == thread && entry.id == id;
        });
    if (removed == m_hotKeys.end())
    {
        SetWin32Error(win32Error, ERROR_HOTKEY_NOT_REGISTERED);
        return FALSE;
    }
    m_hotKeys.erase(removed, m_hotKeys.end());
    return TRUE;
}

void GuestWindowManager::RemoveGuestHotKeys(HWND window, DWORD thread)
{
    std::lock_guard<std::mutex> guard(m_hotKeyLock);
    m_hotKeys.erase(std::remove_if(m_hotKeys.begin(), m_hotKeys.end(),
        [window, thread](const GuestHotKey& entry)
        {
            return window ? entry.window == window : entry.thread == thread;
        }), m_hotKeys.end());
}

bool GuestWindowManager::PostMatchingHotKey(UINT key, bool repeated, bool altDown)
{
    const auto down = [](int virtualKey) { return (MouseInput().GetKeyState(virtualKey) & 0x8000) != 0; };
    UINT modifiers = 0;
    if (altDown || down(VK_MENU)) modifiers |= MOD_ALT;
    if (down(VK_CONTROL)) modifiers |= MOD_CONTROL;
    if (down(VK_SHIFT)) modifiers |= MOD_SHIFT;
    if (down(VK_LWIN) || down(VK_RWIN)) modifiers |= MOD_WIN;

    std::lock_guard<std::mutex> guard(m_hotKeyLock);
    const auto entry = std::find_if(m_hotKeys.begin(), m_hotKeys.end(),
        [key, modifiers](const GuestHotKey& candidate)
        {
            return candidate.key == key && (candidate.modifiers & HotKeyModifiers) == modifiers;
        });
    if (entry == m_hotKeys.end()) return false;
    const auto queue = entry->queue.lock();
    if (!queue) return false;
    if (repeated && (entry->modifiers & HotKeyNoRepeat)) return true;
    return queue->Post(entry->window, GuestHotKeyMessage, static_cast<WPARAM>(entry->id),
        MAKELONG(modifiers, key), QS_HOTKEY, GuestPointerPosition());
}

void GuestWindowManager::ClearTrackedPointer(HWND window)
{
    ThreadPoolTimer^ timer = nullptr;
    {
        std::lock_guard<std::mutex> guard(m_mouseTracking->lock);
        if (window && window != m_mouseTracking->window) return;
        timer = m_mouseTracking->StopHoverLocked();
        m_mouseTracking->window = nullptr;
        m_mouseTracking->flags = 0;
        m_mouseTracking->queue.reset();
    }
    CancelThreadPoolTimer(timer);
}

void GuestWindowManager::UpdateTrackedPointer(
    HWND window, LRESULT hit, WPARAM keys, POINT screen, POINT client)
{
    ThreadPoolTimer^ timer = nullptr;
    {
        auto& state = *m_mouseTracking;
        std::lock_guard<std::mutex> guard(state.lock);
        if (!m_active.load() || !m_inputEnabled.load()) return;
        const bool wasClient = state.hit == GuestAbi::HtClient;
        if (state.window != window || wasClient != (hit == GuestAbi::HtClient))
        {
            if (state.flags & GuestAbi::TrackLeave)
            {
                if (const auto queue = state.queue.lock())
                    queue->Post(state.window, wasClient ? GuestAbi::WmMouseLeave : GuestAbi::WmNcMouseLeave,
                        0, 0, QS_POSTMESSAGE, screen);
            }
            timer = state.StopHoverLocked();
            state.flags = 0;
            state.queue.reset();
        }

        state.window = window;
        state.hit = hit;
        state.screen = screen;
        state.client = client;
        state.keys = keys;
        constexpr auto halfExtent = GuestMetrics::MouseHoverExtent / 2;
        const auto deltaX = static_cast<std::int64_t>(screen.x) - state.hoverAnchor.x;
        const auto deltaY = static_cast<std::int64_t>(screen.y) - state.hoverAnchor.y;
        if ((state.flags & GuestAbi::TrackHover) &&
            (deltaX < -halfExtent || deltaX >= halfExtent ||
             deltaY < -halfExtent || deltaY >= halfExtent))
        {
            state.hoverAnchor = screen;
            state.deadline = GetTickCount64() + state.hoverTime;
        }
    }
    CancelThreadPoolTimer(timer);
}

BOOL GuestWindowManager::TrackGuestMouseEvent(GuestAbi::TrackMouseEvent& event, DWORD* win32Error)
{
    using namespace GuestAbi;
    auto& state = *m_mouseTracking;
    if (event.dwFlags & TrackQuery)
    {
        const DWORD caller = BridgeGetCurrentThreadId();
        std::lock_guard<std::mutex> guard(state.lock);
        event = {sizeof(event), 0, nullptr, 0};
        if (state.flags && state.thread == caller)
        {
            event.dwFlags = state.flags | (state.hit != HtClient ? TrackNonClient : 0);
            event.hwndTrack = state.window;
            if (state.flags & TrackHover) event.dwHoverTime = state.hoverTime;
        }
        return TRUE;
    }

    const auto record = FindWindow(event.hwndTrack);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    ThreadPoolTimer^ timer = nullptr;
    {
        std::lock_guard<std::mutex> windowGuard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        const bool nonClient = (event.dwFlags & TrackNonClient) != 0;
        const DWORD requested = event.dwFlags & (TrackHover | TrackLeave);
        const auto queue = MessageQueueForThread(record->threadId, false);
        std::lock_guard<std::mutex> guard(state.lock);
        const bool overWindow = state.window == event.hwndTrack &&
            nonClient == (state.hit != HtClient);
        if (event.dwFlags & TrackCancel)
        {
            if (overWindow)
            {
                if (requested & TrackHover) timer = state.StopHoverLocked();
                state.flags &= ~requested;
            }
        }
        else if (!overWindow)
        {
            if ((requested & TrackLeave) && queue)
                queue->Post(event.hwndTrack, nonClient ? WmNcMouseLeave : WmMouseLeave,
                    0, 0, QS_POSTMESSAGE, GuestPointerPosition());
        }
        else
        {
            if (requested & TrackHover)
            {
                const DWORD hoverTime = event.dwHoverTime && event.dwHoverTime != HoverDefault
                    ? event.dwHoverTime : GuestMetrics::MouseHoverTime;
                if (!state.timer && !state.ArmHoverLocked(hoverTime))
                {
                    SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
                    return FALSE;
                }
                state.hoverTime = hoverTime;
                state.hoverAnchor = state.screen;
                state.deadline = GetTickCount64() + hoverTime;
            }
            state.queue = queue;
            state.thread = record->threadId;
            state.flags |= requested;
        }
    }
    CancelThreadPoolTimer(timer);
    return TRUE;
}

BOOL GuestWindowManager::PostGuestMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    DWORD* win32Error, UINT queueBits, const POINT* position)
{
    DWORD targetThread = BridgeGetCurrentThreadId();
    bool allowDoubleClick = false;
    std::shared_ptr<WindowClass> windowClass;
    if (window)
    {
        const auto record = FindWindow(window);
        if (!record)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        targetThread = record->threadId;
        if (queueBits & QS_MOUSEBUTTON) windowClass = record->windowClass;
    }
    if (queueBits & QS_MOUSEBUTTON)
    {
        allowDoubleClick = message >= GuestAbi::WmNcLButtonDown &&
            message <= GuestAbi::WmNcXButtonUp;
        if (!allowDoubleClick && windowClass)
        {
            std::lock_guard<std::mutex> guard(m_classesLock);
            allowDoubleClick = (windowClass->style & GuestAbi::ClassDoubleClicks) != 0;
        }
    }
    const auto queue = MessageQueueForThread(targetThread, true);
    if (!queue || !queue->Post(window, message, wParam, lParam, queueBits,
        position ? *position : GuestPointerPosition(), allowDoubleClick))
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_QUOTA);
        return FALSE;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::PostGuestThreadMessage(
    DWORD threadId, UINT message, WPARAM wParam, LPARAM lParam, DWORD* win32Error)
{
    // As in USER32/ReactOS, posting does not create the destination queue. The
    // target thread must already have called a USER function which creates it.
    const auto queue = MessageQueueForThread(threadId, false);
    if (!queue)
    {
        // ERROR_INVALID_THREAD_ID is omitted by some UWP SDK partitions.
        constexpr DWORD InvalidThreadIdError = 1444;
        SetWin32Error(win32Error, InvalidThreadIdError);
        return FALSE;
    }
    if (!queue->Post(nullptr, message, wParam, lParam, QS_POSTMESSAGE, GuestPointerPosition()))
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_QUOTA);
        return FALSE;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

bool GuestWindowManager::PostGuestTimerMessage(HWND window, UINT_PTR timerId)
{
    if (!m_active.load())
    {
        return false;
    }

    DWORD targetThread = BridgeGetCurrentThreadId();
    if (window)
    {
        const auto record = FindWindow(window);
        if (!record) return false;
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed) return false;
        targetThread = record->threadId;
    }
    const auto queue = MessageQueueForThread(targetThread, true);
    return queue && queue->PostTimer(window, timerId, GuestPointerPosition());
}

LRESULT GuestWindowManager::SendGuestMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    DWORD targetThread = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
        targetThread = record->threadId;
    }
    const DWORD currentThread = BridgeGetCurrentThreadId();
    if (targetThread == currentThread)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return CallWindowProcedure(record, message, wParam, lParam);
    }

    const auto targetQueue = MessageQueueForThread(targetThread, false);
    if (!targetQueue)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    auto sent = std::make_shared<SentMessageRecord>();
    sent->window = window;
    sent->message = message;
    sent->wParam = wParam;
    sent->lParam = lParam;
    sent->targetThread = targetThread;
    ULONG_PTR token = 0;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        token = ++m_nextSentMessage;
        if (!token) token = ++m_nextSentMessage;
        m_sentMessages[token] = sent;
    }
    if (!targetQueue->EnqueueSend({token, false}))
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }

    // Sent messages are reentrant. While A waits for B, A must remain able to
    // dispatch a synchronous callback sent back by B, otherwise ordinary UI
    // ownership and notification chains deadlock.
    std::unique_lock<std::mutex> sentLock(sent->lock);
    while (!sent->completed)
    {
        sent->completedChanged.wait_for(sentLock, std::chrono::milliseconds(5));
        if (sent->completed) break;
        sentLock.unlock();
        while (DispatchOneSentMessage(currentThread)) {}
        sentLock.lock();
    }
    const LRESULT result = sent->result;
    const bool cancelled = sent->cancelled;
    sentLock.unlock();
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
    }
    SetWin32Error(win32Error, cancelled ? ERROR_INVALID_WINDOW_HANDLE : ERROR_SUCCESS);
    return result;
}

HRESULT GuestWindowManager::InvokeGuestThreadCallback(DWORD targetThread,
    HRESULT(CALLBACK* procedure)(void*), void* argument) try
{
    const DWORD currentThread = BridgeGetCurrentThreadId();
    if (targetThread == currentThread) return CallSentThreadProcedure(procedure, argument);
    const auto queue = MessageQueueForThread(targetThread, false);
    if (!queue) return RPC_E_DISCONNECTED;

    auto sent = std::make_shared<SentMessageRecord>();
    sent->targetThread = targetThread;
    sent->senderThread = currentThread;
    sent->threadProcedure = procedure;
    sent->threadArgument = argument;
    ULONG_PTR token = 0;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        do { ++m_nextSentMessage; }
        while (!m_nextSentMessage || m_sentMessages.count(m_nextSentMessage));
        token = m_nextSentMessage;
        m_sentMessages.emplace(token, sent);
    }
    bool enqueued = false;
    try { enqueued = queue->EnqueueSend({token, false}); }
    catch (const std::bad_alloc&)
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
        return E_OUTOFMEMORY;
    }
    if (!enqueued)
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
        return RPC_E_DISCONNECTED;
    }

    std::unique_lock<std::mutex> wait(sent->lock);
    while (!sent->completed)
    {
        sent->completedChanged.wait_for(wait, std::chrono::milliseconds(5));
        if (sent->completed) break;
        wait.unlock();
        // The target STA can make a synchronous call back into this thread.
        try { while (DispatchOneSentMessage(currentThread)) {} }
        catch (...) { /* Keep the sender's data alive until the call completes. */ }
        wait.lock();
    }
    const HRESULT result = sent->cancelled ? RPC_E_DISCONNECTED : static_cast<HRESULT>(sent->result);
    wait.unlock();
    std::lock_guard<std::mutex> guard(m_sentMessagesLock);
    m_sentMessages.erase(token);
    return result;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

BOOL GuestWindowManager::SendGuestMessageTimeout(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, UINT flags, UINT timeoutMilliseconds,
    DWORD_PTR* result, DWORD* win32Error)
{
    constexpr UINT SupportedFlags = 0x0001u | 0x0002u | 0x0008u;
    constexpr UINT BlockFlag = 0x0001u;
    constexpr DWORD TimeoutError = 1460;
    if (result) *result = 0;
    if ((flags & ~SupportedFlags) != 0)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    DWORD targetThread = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        targetThread = record->threadId;
    }
    const DWORD currentThread = BridgeGetCurrentThreadId();
    if (targetThread == currentThread)
    {
        const LRESULT value = CallWindowProcedure(record, message, wParam, lParam);
        if (result) *result = static_cast<DWORD_PTR>(value);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return TRUE;
    }
    const auto targetQueue = MessageQueueForThread(targetThread, false);
    if (!targetQueue)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    auto sent = std::make_shared<SentMessageRecord>();
    sent->window = window;
    sent->message = message;
    sent->wParam = wParam;
    sent->lParam = lParam;
    sent->targetThread = targetThread;
    sent->senderThread = currentThread;
    ULONG_PTR token = 0;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        token = ++m_nextSentMessage;
        if (!token) token = ++m_nextSentMessage;
        m_sentMessages[token] = sent;
    }
    if (!targetQueue->EnqueueSend({token, false}))
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeoutMilliseconds);
    std::unique_lock<std::mutex> sentLock(sent->lock);
    while (!sent->completed)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
            sent->cancelled = true;
            break;
        }
        const auto shortDeadline = now + std::chrono::milliseconds(5);
        const auto wake = deadline < shortDeadline ? deadline : shortDeadline;
        sent->completedChanged.wait_until(sentLock, wake);
        if (!sent->completed && (flags & BlockFlag) == 0)
        {
            sentLock.unlock();
            while (DispatchOneSentMessage(currentThread)) {}
            sentLock.lock();
        }
    }
    const bool completed = sent->completed && !sent->cancelled;
    const LRESULT value = sent->result;
    sentLock.unlock();
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
    }
    if (!completed) targetQueue->CancelSend(token);
    if (completed && result) *result = static_cast<DWORD_PTR>(value);
    SetWin32Error(win32Error, completed ? ERROR_SUCCESS : TimeoutError);
    return completed ? TRUE : FALSE;
}

BOOL GuestWindowManager::QueueAsynchronousSentMessage(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam,
    void (CALLBACK* callback)(HWND, UINT, ULONG_PTR, LRESULT),
    ULONG_PTR callbackData, DWORD sendState, DWORD* win32Error, bool hostResize,
    const GuestAbi::WindowPlacement* placement, std::optional<int> showCommand)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    DWORD targetThread = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        targetThread = record->threadId;
    }
    const DWORD senderThread = BridgeGetCurrentThreadId();
    // ShowWindowAsync posts to the queue even when the caller owns the window.
    if (targetThread == senderThread && !showCommand)
    {
        LRESULT value = 0;
        if (hostResize)
            ResizeGuestWindowToViewport(window);
        else if (placement)
            return SetGuestWindowPlacement(window, *placement, win32Error);
        else
            value = CallWindowProcedure(record, message, wParam, lParam);
        InvokeGuestSendAsyncProcedure(callback, window, message, callbackData, value);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return TRUE;
    }
    const auto targetQueue = MessageQueueForThread(targetThread, false);
    if (!targetQueue)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    MessageQueueForThread(senderThread, true);
    auto sent = std::make_shared<SentMessageRecord>();
    sent->window = window;
    sent->message = message;
    sent->wParam = wParam;
    sent->lParam = lParam;
    sent->targetThread = targetThread;
    sent->senderThread = senderThread;
    sent->sendState = sendState;
    sent->callback = callback;
    sent->callbackData = callbackData;
    sent->autoRelease = true;
    sent->hostResize = hostResize;
    if (placement) sent->placement = *placement;
    sent->showCommand = showCommand;
    ULONG_PTR token = 0;
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        token = ++m_nextSentMessage;
        if (!token) token = ++m_nextSentMessage;
        m_sentMessages[token] = sent;
    }
    DWORD enqueueError = ERROR_INVALID_WINDOW_HANDLE;
    try
    {
        if (targetQueue->EnqueueSend({token, false}))
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return TRUE;
        }
    }
    catch (const std::bad_alloc&)
    {
        enqueueError = ERROR_NOT_ENOUGH_MEMORY;
    }
    {
        std::lock_guard<std::mutex> guard(m_sentMessagesLock);
        m_sentMessages.erase(token);
    }
    SetWin32Error(win32Error, enqueueError);
    return FALSE;
}

BOOL GuestWindowManager::SendGuestNotifyMessage(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, DWORD* win32Error)
{
    return QueueAsynchronousSentMessage(window, message, wParam, lParam,
        nullptr, 0, GuestIsmexNotify, win32Error);
}

BOOL GuestWindowManager::SendGuestMessageCallback(HWND window, UINT message,
    WPARAM wParam, LPARAM lParam,
    void (CALLBACK* callback)(HWND, UINT, ULONG_PTR, LRESULT),
    ULONG_PTR callbackData, DWORD* win32Error)
{
    if (!callback)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return QueueAsynchronousSentMessage(window, message, wParam, lParam,
        callback, callbackData, GuestIsmexCallback, win32Error);
}

DWORD GuestWindowManager::GuestInSendMessageState() const
{
    std::lock_guard<std::mutex> guard(m_inSendStateLock);
    const auto found = m_inSendState.find(BridgeGetCurrentThreadId());
    return found == m_inSendState.end() || found->second.empty()
        ? 0 : found->second.back();
}

void GuestWindowManager::PostGuestQuitMessage(int exitCode)
{
    if (const auto queue = MessageQueueForThread(BridgeGetCurrentThreadId(), true))
        queue->PostQuit(exitCode);
}

void GuestWindowManager::InterruptGuestThreadMessages(DWORD threadId, bool threadExited)
{
    if (const auto queue = MessageQueueForThread(threadId, false))
    {
        queue->Close();
        queue->Clear();
    }
    RemoveGuestHotKeys(nullptr, threadId);
    ClearGuestClipboardAssociations(nullptr, threadId);
    ClearGuestCaret(nullptr, threadId);
    std::lock_guard<std::mutex> guard(m_sentMessagesLock);
    for (auto item = m_sentMessages.begin(); item != m_sentMessages.end();)
    {
        const auto sent = item->second;
        if (sent->targetThread == threadId)
        {
            std::lock_guard<std::mutex> sentGuard(sent->lock);
            // An active WNDPROC can still be using the sender's stack data.
            // Leave that send intact until dispatch finishes or its thread exits.
            if (!sent->completed && (!sent->dispatching || threadExited))
            {
                sent->cancelled = true;
                sent->completed = true;
                item = m_sentMessages.erase(item);
                sent->completedChanged.notify_all();
                continue;
            }
        }
        ++item;
    }
}

void GuestWindowManager::InvalidateGuestMessageWindowFilters()
{
    std::lock_guard<std::mutex> guard(m_messageQueuesLock);
    for (const auto& entry : m_messageQueues)
        entry.second->InvalidateWindowFilters();
}

GuestMessageQueue::ReadResult GuestWindowManager::ReadGuestMessage(GuestAbi::Message& message,
    HWND filter, UINT minimum, UINT maximum, bool wait, UINT flags, DWORD* win32Error)
{
    using ReadResult = GuestMessageQueue::ReadResult;
    const auto queue = MessageQueueForThread(BridgeGetCurrentThreadId(), true);
    const auto kernel = CurrentGuestKernelContext();
    if (!queue || (kernel && kernel->IsStopping())) return ReadResult::Closed;

    const bool remove = (flags & GuestAbi::PeekRemove) != 0;
    const UINT requestedMask = HIWORD(flags);
    constexpr UINT PostedCategories = QS_POSTMESSAGE | QS_TIMER | QS_HOTKEY;
    const bool implicitSendPass = requestedMask && !(requestedMask & QS_SENDMESSAGE) &&
        (filter != nullptr || (requestedMask & PostedCategories));
    UINT queueMask = requestedMask ? requestedMask : 0xffffu;
    if (implicitSendPass) queueMask |= QS_SENDMESSAGE;
    if (requestedMask & PostedCategories)
    {
        queueMask |= PostedCategories;
        if (!minimum && !maximum) queueMask |= QS_ALLPOSTMESSAGE;
    }

    constexpr ULONG_PTR BroadcastWindow = 0xffff;
    const HWND threadOnly = reinterpret_cast<HWND>(static_cast<LONG_PTR>(-1));
    const auto filterHandle = reinterpret_cast<ULONG_PTR>(filter);
    GuestMessageWindowFilter windowFilter{};
    windowFilter.window = filterHandle == 1 || filterHandle == BroadcastWindow
        ? threadOnly : filter;

    // Resolve the hierarchy outside the queue lock. Its revision makes a
    // blocked reader take a fresh snapshot when a window is reparented.
    bool refresh = windowFilter.window && windowFilter.window != threadOnly;
    for (;;)
    {
        if (refresh)
        {
            windowFilter.revision = queue->WindowFilterRevision();
            if (!GetGuestWindowThreadId(windowFilter.window, nullptr))
            {
                SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
                return ReadResult::Closed;
            }
            windowFilter.descendants = SnapshotGuestWindows(windowFilter.window, true);
            std::sort(windowFilter.descendants.begin(), windowFilter.descendants.end(),
                std::less<HWND>{});
            refresh = false;
        }
        GuestSentMessage work{};
        const auto result = queue->Read(message, work, windowFilter, minimum, maximum,
            wait, remove, queueMask, m_doubleClickTime);
        if (result == ReadResult::Synthesized)
        {
            message.pt = GuestPointerPosition();
            return ReadResult::Posted;
        }
        if (result == ReadResult::Sent)
        {
            DispatchSentWork(work);
            // A filtered HWND or posted-message peek may implicitly pump sends.
            // If it did so, this pass ends after draining the sent work.
            if (implicitSendPass) queueMask = QS_SENDMESSAGE;
        }
        else if (result == ReadResult::FilterChanged)
            refresh = true;
        else
            return result;
    }
}

GuestGetMessageResult GuestWindowManager::GetGuestMessage(GuestAbi::Message* message,
    HWND filter, UINT minimum, UINT maximum, DWORD* win32Error)
{
    if (!message || ReadGuestMessage(*message, filter, minimum, maximum,
        true, GuestAbi::PeekRemove, win32Error) != GuestMessageQueue::ReadResult::Posted)
        return GuestGetMessageResult::Error;
    return message->message == GuestAbi::WmQuit
        ? GuestGetMessageResult::Quit : GuestGetMessageResult::Message;
}

std::shared_ptr<GuestMessageQueue> GuestWindowManager::CurrentGuestMessageQueue()
{
    return MessageQueueForThread(BridgeGetCurrentThreadId(), true);
}

DWORD GuestWindowManager::GetGuestQueueStatus(UINT mask, bool clearChanges)
{
    const auto queue = CurrentGuestMessageQueue();
    return queue ? queue->GetStatus(mask, clearChanges) : 0;
}

bool GuestWindowManager::WaitForGuestMessage(DWORD milliseconds)
{
    const auto queue = MessageQueueForThread(BridgeGetCurrentThreadId(), true);
    const auto kernel = CurrentGuestKernelContext();
    return queue && (!kernel || !kernel->IsStopping()) && queue->WaitForMessage(milliseconds);
}

BOOL GuestWindowManager::PeekGuestMessage(GuestAbi::Message* message, HWND filter,
    UINT minimum, UINT maximum, UINT removeFlags, DWORD* win32Error)
{
    if (!message || (removeFlags & ~GuestAbi::PeekValidFlags) != 0)
        return FALSE;
    return ReadGuestMessage(*message, filter, minimum, maximum,
        false, removeFlags, win32Error) == GuestMessageQueue::ReadResult::Posted;
}

bool GuestWindowManager::WindowContextHelpId(HWND window, DWORD& id, bool set, DWORD* error)
{
    const auto record = FindWindow(window);
    if (!record) { SetWin32Error(error, ERROR_INVALID_WINDOW_HANDLE); return false; }
    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed) { SetWin32Error(error, ERROR_INVALID_WINDOW_HANDLE); return false; }
    if (set) record->contextHelpId = id;
    else id = record->contextHelpId;
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

bool GuestWindowManager::GetGuestGuiThreadInfo(DWORD thread, GuiThreadInfo& info, DWORD* error)
{
    static_assert(sizeof(GuiThreadInfo) == 72, "GUITHREADINFO x64 ABI");
    constexpr DWORD CaretVisible = 0x00000001;
    constexpr DWORD InMenuMode = 0x00000004;
    constexpr DWORD InPopupMenuMode = 0x00000010;
    const HWND foreground = GetGuestForegroundWindow();
    if (!thread && foreground) thread = GetGuestWindowThreadId(foreground, nullptr);
    const auto queue = MessageQueueForThread(thread, false);
    if (!queue || queue->IsClosed())
    { SetWin32Error(error, ERROR_ACCESS_DENIED); return false; }

    const auto onThread = [this, thread](HWND window)
    {
        return window && GetGuestWindowThreadId(window, nullptr) == thread ? window : nullptr;
    };
    GuiThreadInfo result{};
    result.cbSize = sizeof(result);
    result.hwndActive = onThread(foreground);
    result.hwndFocus = onThread(reinterpret_cast<HWND>(m_focusWindow.load()));
    result.hwndCapture = onThread(reinterpret_cast<HWND>(m_captureWindow.load()));
    HWND menuOwner = nullptr;
    bool menuBar = false;
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        if (m_popupMenu.open)
        {
            menuOwner = m_popupMenu.owner;
            menuBar = m_popupMenu.menuBar;
        }
    }
    result.hwndMenuOwner = onThread(menuOwner);
    if (result.hwndMenuOwner) result.flags |= InMenuMode | (menuBar ? 0 : InPopupMenuMode);

    GuestCaret caret{};
    {
        std::lock_guard<std::mutex> guard(m_caretLock);
        const auto found = m_carets.find(thread);
        if (found != m_carets.end()) caret = found->second;
    }
    result.hwndCaret = onThread(caret.window);
    if (result.hwndCaret)
    {
        result.rcCaret = {caret.position.x, caret.position.y,
            SaturatingAdd(caret.position.x, caret.size.cx), SaturatingAdd(caret.position.y, caret.size.cy)};
        if (caret.visibility >= 0) result.flags |= CaretVisible;
    }
    info = result;
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

bool GuestWindowManager::CreateGuestCaret(HWND window, HBITMAP bitmap, int width, int height, DWORD* error)
{
    const DWORD thread = BridgeGetCurrentThreadId();
    const DWORD owner = GetGuestWindowThreadId(window, error);
    if (!owner) return false;
    if (owner != thread) { SetWin32Error(error, ERROR_ACCESS_DENIED); return false; }
    HWND previous = nullptr;
    try
    {
        GuestCaret caret{};
        caret.window = window;
        const auto shape = reinterpret_cast<ULONG_PTR>(bitmap);
        caret.gray = shape == 1;
        if (shape > 1)
        {
            const auto* surface = shape <= (std::numeric_limits<MiniGdi::BitmapHandle>::max)()
                ? m_gdi.GetBitmapSurface(static_cast<MiniGdi::BitmapHandle>(shape)) : nullptr;
            if (!surface || surface->Empty()) { SetWin32Error(error, ERROR_INVALID_HANDLE); return false; }
            caret.bitmap = std::make_shared<MiniGdi::Surface>(*surface);
            caret.size = {surface->Width(), surface->Height()};
        }
        else
        {
            if (width < 0 || height < 0) { SetWin32Error(error, ERROR_INVALID_PARAMETER); return false; }
            caret.size = {width ? width : 1, height ? height : 1};
        }
        {
            std::lock_guard<std::mutex> guard(m_caretLock);
            auto& state = m_carets[thread];
            previous = state.window;
            state = std::move(caret);
        }
    }
    catch (const std::bad_alloc&)
    {
        SetWin32Error(error, ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    if (previous) Present(FindWindow(previous));
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

void GuestWindowManager::ClearGuestCaret(HWND window, DWORD thread)
{
    std::lock_guard<std::mutex> guard(m_caretLock);
    const auto found = m_carets.find(thread);
    if (found != m_carets.end() && (!window || found->second.window == window)) m_carets.erase(found);
}

bool GuestWindowManager::DestroyGuestCaret(DWORD* error)
{
    HWND window = nullptr;
    {
        std::lock_guard<std::mutex> guard(m_caretLock);
        const auto found = m_carets.find(BridgeGetCurrentThreadId());
        if (found == m_carets.end()) { SetWin32Error(error, ERROR_INVALID_FUNCTION); return false; }
        window = found->second.window;
        m_carets.erase(found);
    }
    Present(FindWindow(window));
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

bool GuestWindowManager::GuestCaretPosition(POINT& position, bool set, DWORD* error)
{
    HWND redraw = nullptr;
    {
        std::lock_guard<std::mutex> guard(m_caretLock);
        const auto found = m_carets.find(BridgeGetCurrentThreadId());
        if (found == m_carets.end()) { SetWin32Error(error, ERROR_INVALID_FUNCTION); return false; }
        auto& caret = found->second;
        if (set)
        {
            caret.position = position;
            if (caret.visibility >= 0) redraw = caret.window;
        }
        else position = caret.position;
    }
    if (redraw) Present(FindWindow(redraw));
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

bool GuestWindowManager::ChangeGuestCaretVisibility(HWND window, bool show, DWORD* error)
{
    HWND redraw = nullptr;
    {
        std::lock_guard<std::mutex> guard(m_caretLock);
        const auto found = m_carets.find(BridgeGetCurrentThreadId());
        if (found == m_carets.end() || (window && found->second.window != window))
        { SetWin32Error(error, ERROR_INVALID_WINDOW_HANDLE); return false; }
        auto& caret = found->second;
        const bool wasVisible = caret.visibility >= 0;
        if (show) caret.visibility = (std::min)(0, caret.visibility + 1);
        else if (caret.visibility > (std::numeric_limits<int>::min)()) --caret.visibility;
        if (wasVisible != (caret.visibility >= 0)) redraw = caret.window;
    }
    if (redraw) Present(FindWindow(redraw));
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

DWORD GuestWindowManager::GetGuestWindowThreadId(HWND window, DWORD* win32Error, DWORD* processId) const
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    std::lock_guard<std::mutex> guard(record->lock);
    if (record->destroyed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    if (processId) *processId = record->processId;
    return record->threadId;
}

BOOL GuestWindowManager::TranslateGuestMessage(const GuestAbi::Message* message)
{
    if (!message)
    {
        return FALSE;
    }

    // CoreWindow::CharacterReceived already applies the active keyboard
    // layout, Shift/CapsLock state, dead keys and Unicode composition. A
    // second VK-to-ASCII conversion here would lose that information and
    // enqueue duplicate WM_CHAR messages.
    return message->message == GuestAbi::WmKeyDown && message->hwnd ? TRUE : FALSE;
}

LRESULT GuestWindowManager::DispatchGuestMessage(const GuestAbi::Message* message, DWORD* win32Error)
{
    if (!message)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (message->message == GuestAbi::WmQuit || !message->hwnd)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return 0;
    }

    if (message->message == GuestAbi::WmPaint)
    {
        RuntimeDiagnostics::Record(
            L"PAINT DISPATCH: handle " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(message->hwnd)) + L".");
    }
    try
    {
        return SendGuestMessage(message->hwnd, message->message, message->wParam, message->lParam, win32Error);
    }
    catch (Exception^ error)
    {
        SetWin32Error(win32Error, ERROR_GEN_FAILURE);
        RuntimeDiagnostics::Record(
            L"WINDOW EXCEPTION: dispatch of message " + std::to_wstring(message->message) +
            L" raised HRESULT " + std::to_wstring(static_cast<unsigned long>(error->HResult)) + L".");
        return 0;
    }
    catch (...)
    {
        SetWin32Error(win32Error, ERROR_GEN_FAILURE);
        RuntimeDiagnostics::Record(
            L"WINDOW EXCEPTION: dispatch of message " + std::to_wstring(message->message) +
            L" raised an unknown exception.");
        return 0;
    }
}

bool GuestWindowManager::EraseGuestBackground(
    const std::shared_ptr<WindowRecord>& window,
    HDC dc,
    const RECT& rect)
{
    if (!window || !HasArea(rect))
    {
        return false;
    }

    HBRUSH background = nullptr;
    {
        std::lock_guard<std::mutex> guard(window->lock);
        if (window->destroyed || !window->windowClass)
        {
            return false;
        }
        background = window->windowClass->background;
    }
    if (!background)
    {
        return false;
    }

    const MiniGdi::DcHandle guestDc = FromGuestDc(dc);
    if (guestDc == MiniGdi::InvalidDc || !m_gdi.HasDc(guestDc))
    {
        return false;
    }

    const ULONG_PTR rawBackground = reinterpret_cast<ULONG_PTR>(background);
    MiniGdi::ObjectHandle brush = MiniGdi::InvalidObject;
    bool temporaryBrush = false;
    if (rawBackground <= MaximumSystemColorBrush)
    {
        brush = m_gdi.CreateSolidBrush(SystemColorBrush(rawBackground));
        temporaryBrush = true;
    }
    else
    {
        MiniGdi::ObjectHandle candidate = MiniGdi::InvalidObject;
        MiniGdi::ObjectKind kind;
        if (!ToMiniGdiObject(reinterpret_cast<HGDIOBJ>(background), &candidate) ||
            !m_gdi.ObjectType(candidate, &kind) || kind != MiniGdi::ObjectKind::Brush)
        {
            return false;
        }
        brush = candidate;
    }
    if (brush == MiniGdi::InvalidObject)
    {
        return false;
    }

    MiniGdi::ObjectHandle previous = MiniGdi::InvalidObject;
    if (!m_gdi.SelectBrush(guestDc, brush, &previous))
    {
        if (temporaryBrush)
        {
            m_gdi.DeleteObject(brush);
        }
        return false;
    }

    const bool filled = m_gdi.FillRect(
        guestDc,
        MiniGdi::Rect{ rect.left, rect.top, rect.right, rect.bottom });
    m_gdi.SelectBrush(guestDc, previous, nullptr);
    if (temporaryBrush)
    {
        m_gdi.DeleteObject(brush);
    }
    return filled;
}

void GuestWindowManager::PostPaint(const std::shared_ptr<WindowRecord>& window, const RECT* rect, BOOL erase)
{
    if (!window) return;
    const RECT clipped = ClipToSurface(rect, window->surface);
    PostPaintRegion(window, MiniGdi::RectRegion(
        { clipped.left, clipped.top, clipped.right, clipped.bottom }), erase);
}

void GuestWindowManager::PostPaintRegion(
    const std::shared_ptr<WindowRecord>& window,
    const MiniGdi::Region& region,
    BOOL erase)
{
    if (!window || region.Empty()) return;
    std::lock_guard<std::mutex> guard(window->lock);
    if (window->destroyed) return;
    const MiniGdi::Region clipped = MiniGdi::IntersectRegion(
        MiniGdi::RectRegion(window->surface.Bounds()), region);
    if (clipped.Empty()) return;
    const bool alreadyDirty = window->invalidated;
    window->updateRegion = MiniGdi::UnionRegion(window->updateRegion, clipped);
    window->invalidated = !window->updateRegion.Empty();
    window->erasePending = window->erasePending || erase != FALSE;
    if (window->invalidated && !alreadyDirty)
        ChangeQueuedPaintLocked(*window, GuestPaintDirty, 0);
}

UINT GuestWindowManager::ChangeQueuedPaintLocked(const WindowRecord& window, UINT add, UINT clear)
{
    if (const auto queue = MessageQueueForThread(window.threadId, false))
        return queue->ChangePaint(window.handle, add, clear);
    return 0;
}

BOOL GuestWindowManager::InvalidateGuestRect(HWND window, const RECT* rect, BOOL erase, DWORD* win32Error)
{
    if (window)
    {
        const auto record = FindWindow(window);
        if (!record)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        PostPaint(record, rect, erase);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return TRUE;
    }

    // InvalidateRect(nullptr, ...) means all windows owned by this guest UI
    // thread, not just whichever top-level surface last held the foreground.
    std::vector<std::shared_ptr<WindowRecord>> windows;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        windows.reserve(m_windows.size());
        for (const auto& item : m_windows)
        {
            windows.push_back(item.second);
        }
    }
    for (const auto& record : windows)
    {
        PostPaint(record, rect, erase);
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::InvalidateGuestRegion(
    HWND window, const MiniGdi::Region& region, BOOL erase, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    PostPaintRegion(record, region, erase);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::ValidateGuestRect(HWND window, const RECT* rect, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    const RECT validation = ClipToSurface(rect, record->surface);
    const MiniGdi::Region region = rect
        ? MiniGdi::RectRegion({ validation.left, validation.top, validation.right, validation.bottom })
        : MiniGdi::RectRegion(record->surface.Bounds());
    return ValidateGuestRegion(window, region, win32Error);
}

BOOL GuestWindowManager::ValidateGuestRegion(
    HWND window, const MiniGdi::Region& region, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(record->lock);
    record->updateRegion = MiniGdi::SubtractRegion(record->updateRegion, region);
    record->invalidated = !record->updateRegion.Empty();
    ++record->paintValidationSerial;
    if (!record->invalidated)
    {
        record->erasePending = false;
        ChangeQueuedPaintLocked(*record, 0, GuestPaintDirty);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::GetGuestUpdateRect(HWND window, RECT* rect, BOOL erase, DWORD* win32Error)
{
    MiniGdi::Region region;
    const BOOL dirty = GetGuestUpdateRegion(window, &region, erase, win32Error);
    if (rect)
    {
        const MiniGdi::Rect bounds = region.Bounds();
        *rect = { bounds.left, bounds.top, bounds.right, bounds.bottom };
    }
    return dirty;
}

BOOL GuestWindowManager::GetGuestUpdateRegion(
    HWND window, MiniGdi::Region* region, BOOL erase, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    MiniGdi::Region update;
    bool dirty = false;
    bool shouldErase = false;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        dirty = record->invalidated;
        if (dirty) update = record->updateRegion;
        shouldErase = erase && dirty && record->erasePending;
        if (shouldErase) record->erasePending = false;
    }
    if (region) *region = update;
    if (shouldErase)
    {
        const HDC dc = ToGuestDc(record->dc);
        const auto handle = FromGuestDc(dc);
        MiniGdi::GdiContext::ClipSelection previousClip;
        MiniGdi::GdiContext::ClipSelection previousApplicationClip;
        bool erased = false;
        if (m_gdi.GetApplicationClip(handle, &previousApplicationClip) &&
            m_gdi.SetPaintClip(handle, {update, true}, &previousClip))
        {
            const LRESULT handled = SendGuestMessage(window, GuestAbi::WmEraseBkgnd,
                reinterpret_cast<WPARAM>(dc), 0, nullptr);
            const MiniGdi::Rect bounds = update.Bounds();
            erased = handled != 0 || EraseGuestBackground(record, dc,
                { bounds.left, bounds.top, bounds.right, bounds.bottom });
            m_gdi.SetPaintClip(handle, std::move(previousClip));
            if (previousApplicationClip.selected) m_gdi.SetClipRegion(handle, previousApplicationClip.region);
            else m_gdi.ResetClip(handle);
        }
        if (!erased)
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (!record->destroyed && record->invalidated &&
                !MiniGdi::IntersectRegion(update, record->updateRegion).Empty())
                record->erasePending = true;
        }
        else if (IsGuestWindowVisibleInternal(window)) Present(record);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return dirty ? TRUE : FALSE;
}

BOOL GuestWindowManager::SetGuestErasePending(HWND window, BOOL pending, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(record->lock);
    record->erasePending = pending != FALSE && record->invalidated;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::SetGuestInternalPaint(HWND window, BOOL pending, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        ChangeQueuedPaintLocked(*record, pending ? GuestPaintInternal : 0,
            pending ? 0 : GuestPaintInternal);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

BOOL GuestWindowManager::UpdateGuestWindow(HWND window, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    bool needsPaint = false;
    UINT internalPaint = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        internalPaint = ChangeQueuedPaintLocked(*record, 0, GuestPaintInternal) & GuestPaintInternal;
        needsPaint = record->invalidated || internalPaint != 0;
    }
    if (needsPaint)
    {
        DWORD error = ERROR_SUCCESS;
        SendGuestMessage(window, GuestAbi::WmPaint, 0, 0, &error);
        if (error != ERROR_SUCCESS)
        {
            if (internalPaint)
            {
                std::lock_guard<std::mutex> guard(record->lock);
                if (!record->destroyed) ChangeQueuedPaintLocked(*record, internalPaint, 0);
            }
            SetWin32Error(win32Error, error);
            return FALSE;
        }
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

HDC GuestWindowManager::BeginGuestPaint(HWND window, GuestAbi::PaintStruct* paint, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record || !paint)
    {
        SetWin32Error(win32Error, !paint ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }

    HDC dc = nullptr;
    MiniGdi::Region updateRegion;
    RECT update = {};
    bool erase = false;
    UINT queuedPaint = 0;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        if (record->paintActive)
        {
            SetWin32Error(win32Error, ERROR_BUSY);
            return nullptr;
        }

        dc = ToGuestDc(record->dc);
        if (record->invalidated)
        {
            updateRegion = record->updateRegion;
            if (record->windowRegion)
                updateRegion = MiniGdi::IntersectRegion(updateRegion,
                    OffsetWindowShape(*record->windowRegion, -record->clientArea.left, -record->clientArea.top));
            const MiniGdi::Rect bounds = updateRegion.Bounds();
            update = { bounds.left, bounds.top, bounds.right, bounds.bottom };
            erase = record->erasePending;
        }
        record->invalidated = false;
        record->erasePending = false;
        queuedPaint = ChangeQueuedPaintLocked(*record, 0, GuestPaintDirty | GuestPaintInternal);
        record->updateRegion = MiniGdi::Region{};
        record->paintActive = true;
    }

    MiniGdi::GdiContext::ClipSelection previousClip;
    MiniGdi::GdiContext::ClipSelection previousApplicationClip;
    if (!m_gdi.GetApplicationClip(FromGuestDc(dc), &previousApplicationClip) ||
        !m_gdi.SetPaintClip(FromGuestDc(dc), {updateRegion, true}, &previousClip))
    {
        std::lock_guard<std::mutex> guard(record->lock);
        record->paintActive = false;
        if (!updateRegion.Empty())
        {
            record->updateRegion = MiniGdi::UnionRegion(record->updateRegion, updateRegion);
            record->invalidated = !record->updateRegion.Empty();
            record->erasePending = record->erasePending || erase;
        }
        if (!record->destroyed && queuedPaint)
            ChangeQueuedPaintLocked(*record, queuedPaint, 0);
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> guard(record->lock);
        record->paintPreviousClip = std::move(previousClip);
        record->paintPreviousApplicationClip = std::move(previousApplicationClip);
        ++record->paintValidationSerial;
    }

    memset(paint, 0, sizeof(*paint));
    paint->hdc = dc;
    paint->fErase = erase ? TRUE : FALSE;
    paint->rcPaint = update;

    if (erase && HasArea(update))
    {
        const LRESULT handled = CallWindowProcedure(
            record,
            GuestAbi::WmEraseBkgnd,
            reinterpret_cast<WPARAM>(dc),
            0);

        // WM_ERASEBKGND is guest code and can re-enter the bridge. It may end
        // the paint, resize the target, or destroy the HWND altogether. Never
        // return a stale HDC after such a transition.
        bool stillPainting = false;
        {
            std::lock_guard<std::mutex> guard(record->lock);
            stillPainting = !record->destroyed && record->paintActive &&
                record->dc == FromGuestDc(dc) && m_gdi.HasDc(record->dc);
        }
        if (!stillPainting)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return nullptr;
        }
        paint->fErase = handled == 0 && !EraseGuestBackground(record, dc, update);
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return dc;
}

BOOL GuestWindowManager::EndGuestPaint(HWND window, const GuestAbi::PaintStruct* paint, DWORD* win32Error)
{
    const auto record = FindWindow(window);
    if (!record || !paint)
    {
        SetWin32Error(win32Error, !paint ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }

    MiniGdi::GdiContext::ClipSelection previousClip;
    MiniGdi::GdiContext::ClipSelection previousApplicationClip;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed || FromGuestDc(paint->hdc) != record->dc || !record->paintActive)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return FALSE;
        }
        record->paintActive = false;
        previousClip = std::move(record->paintPreviousClip);
        previousApplicationClip = std::move(record->paintPreviousApplicationClip);
    }
    const auto dc = FromGuestDc(paint->hdc);
    m_gdi.SetPaintClip(dc, std::move(previousClip));
    if (previousApplicationClip.selected) m_gdi.SetClipRegion(dc, previousApplicationClip.region);
    else m_gdi.ResetClip(dc);
    if (IsGuestWindowVisibleInternal(window))
    {
        Present(record);
        RuntimeDiagnostics::Record(
            L"PAINT PRESENTED: handle " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) + L".");
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

HDC GuestWindowManager::GetGuestDC(HWND window, DWORD* win32Error)
{
    if (!window || window == DesktopHandle())
    {
        std::lock_guard<std::mutex> guard(m_screenDcLock);
        if (m_screenDc == MiniGdi::InvalidDc || !m_gdi.HasDc(m_screenDc))
        {
            const int width = (std::max)(1, m_viewportWidth.load());
            const int height = (std::max)(1, m_viewportHeight.load());
            if (!m_screenSurface.Resize(width, height, MiniGdi::OpaqueWhite))
            {
                SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
            m_screenDc = m_gdi.CreateDc(&m_screenSurface);
            if (m_screenDc == MiniGdi::InvalidDc)
            {
                SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
            RuntimeDiagnostics::Record(L"GDI: created virtual screen DC " +
                std::to_wstring(static_cast<ULONG_PTR>(m_screenDc)) + L".");
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return ToGuestDc(m_screenDc);
    }

    const auto record = FindWindow(window);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    // Each HWND owns a retained local surface. Sibling/ancestor occlusion is
    // applied when those surfaces are composed; applying it to the common DC
    // as well can permanently leave an occluded portion of the backing store
    // blank. Preserve only the caller-visible DC state here and restore it in
    // ReleaseDC.
    MiniGdi::GdiContext::ClipSelection previousClip;
    if (!m_gdi.GetApplicationClip(record->dc, &previousClip))
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->destroyed)
        {
            SetWin32Error(win32Error, ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        record->commonDcClipStack.push_back(std::move(previousClip));
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return ToGuestDc(record->dc);
}

int GuestWindowManager::ReleaseGuestDC(HWND window, HDC dc, DWORD* win32Error)
{
    if (!window || window == DesktopHandle())
    {
        std::lock_guard<std::mutex> guard(m_screenDcLock);
        if (m_screenDc == MiniGdi::InvalidDc || FromGuestDc(dc) != m_screenDc ||
            !m_gdi.HasDc(m_screenDc))
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return 0;
        }
        // Win32 ReleaseDC does not destroy the common screen DC. It merely
        // releases the caller's use of it, so keep the virtual handle stable.
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return 1;
    }

    const auto record = FindWindow(window);
    if (!record || FromGuestDc(dc) != record->dc)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return 0;
    }
    MiniGdi::GdiContext::ClipSelection previousClip;
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->commonDcClipStack.empty())
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return 0;
        }
        previousClip = std::move(record->commonDcClipStack.back());
        record->commonDcClipStack.pop_back();
    }
    if (previousClip.selected) m_gdi.SetClipRegion(record->dc, previousClip.region);
    else m_gdi.ResetClip(record->dc);
    if (IsGuestWindowVisibleInternal(window))
    {
        Present(record);
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return 1;
}

bool GuestWindowManager::IsGuestDc(HDC dc) const
{
    const MiniGdi::DcHandle handle = FromGuestDc(dc);
    return handle != MiniGdi::InvalidDc && m_gdi.HasDc(handle);
}

MiniGdi::DcHandle GuestWindowManager::GuestDcHandle(HDC dc) const
{
    const MiniGdi::DcHandle handle = FromGuestDc(dc);
    return m_gdi.HasDc(handle) ? handle : MiniGdi::InvalidDc;
}

BOOL GuestWindowManager::GetGuestDcOrigin(HDC dc, LPPOINT origin, DWORD* win32Error) const
{
    const auto handle = GuestDcHandle(dc);
    if (!origin || handle == MiniGdi::InvalidDc)
    {
        SetWin32Error(win32Error, origin ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    HWND window = nullptr;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& entry : m_windows)
        {
            const auto& record = entry.second;
            if (record->dc != handle) continue;
            window = record->handle;
            break;
        }
    }
    if (window) return GetGuestClientOrigin(window, origin, win32Error);
    *origin = {};
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return TRUE;
}

void GuestWindowManager::Present(const std::shared_ptr<WindowRecord>& window)
{
    const auto presentation = m_presentation;
    if (!window || !presentation)
    {
        return;
    }

    // Input-driven popup tracking and guest painting can both request a frame
    // at the same time.  Serializing the complete snapshot/composition keeps
    // temporary MiniGDI DCs and menu-level snapshots from racing each other.
    std::lock_guard<std::mutex> compositionGuard(m_compositionLock);
    {
        std::lock_guard<std::mutex> guard(m_layoutPresentationLock);
        if (m_layoutPresentationDepth)
        {
            m_pendingLayoutPresentation = window;
            return;
        }
    }
    HWND composingWindow = nullptr;
    std::wstring compositionStage = L"begin";

    try
    {
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->active)
            {
                return;
            }
        }

        compositionStage = L"resolve requested window";
        HWND requested = nullptr;
        {
            std::lock_guard<std::mutex> guard(window->lock);
            if (window->destroyed)
            {
                return;
            }
            requested = window->handle;
        }
        if (!requested)
        {
            return;
        }
        composingWindow = requested;

        // One XAML Image represents the visible desktop of this guest. Build
        // that frame from the requested top-level window and its visible child
        // tree instead of replacing the whole image with a child HDC's surface.
        // This is intentionally software composition: all source pixels remain
        // bridge-owned and the UWP host only receives the final bitmap.
        struct WindowSnapshot final
        {
            HWND handle = nullptr;
            HWND parent = nullptr;
            HWND owner = nullptr;
            RECT bounds = {};
            bool visible = false;
            int compositionHeight = 0;
            bool topMost = false;
            std::int64_t zOrder = 0;
            bool zTopMost = false;
            bool nonClientActive = false;
            bool transparentControl = false;
            std::wstring title;
            std::wstring className;
            DWORD style = 0;
            DWORD extendedStyle = 0;
            GuestMetrics::NonClientMetrics nonClient;
            int clientLeft = 0;
            int clientTop = 0;
            std::shared_ptr<WindowRecord> record;
        };

        compositionStage = L"snapshot guest windows";
        std::vector<std::shared_ptr<WindowRecord>> records;
        {
            std::lock_guard<std::mutex> guard(m_windowsLock);
            records.reserve(m_windows.size());
            for (const auto& item : m_windows)
            {
                records.push_back(item.second);
            }
        }

        std::vector<WindowSnapshot> snapshots;
        snapshots.reserve(records.size());
        for (const auto& candidate : records)
        {
            WindowSnapshot snapshot = {};
            {
                std::lock_guard<std::mutex> guard(candidate->lock);
                if (candidate->destroyed)
                {
                    continue;
                }
                snapshot.handle = candidate->handle;
                snapshot.parent = candidate->parent;
                snapshot.owner = candidate->owner;
                snapshot.bounds = candidate->bounds;
                snapshot.visible = candidate->visible && !(candidate->style & GuestAbi::WindowStyleMinimized);
                snapshot.compositionHeight = candidate->surface.Height();
                snapshot.title = candidate->title;
                if (candidate->windowClass) snapshot.className = candidate->windowClass->name;
                if (candidate->windowClass)
                {
                    const auto kind = candidate->windowClass->builtinKind;
                    snapshot.transparentControl = (kind == BuiltinControlKind::Button &&
                        (candidate->style & GuestAbi::BsTypeMask) == GroupBoxButtonStyle) ||
                        (kind == BuiltinControlKind::Static &&
                            (candidate->style & StaticTypeMask) == OwnerDrawStaticStyle);
                }
                snapshot.style = candidate->style;
                snapshot.extendedStyle = candidate->extendedStyle;
                snapshot.nonClient = GuestMetrics::NonClientForEmbeddedWindow(
                    candidate->style, candidate->extendedStyle,
                    candidate->parent != nullptr || candidate->owner != nullptr);
                snapshot.clientLeft = candidate->clientArea.left;
                snapshot.clientTop = candidate->clientArea.top;
                snapshot.topMost = candidate->windowClass &&
                    candidate->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                    candidate->comboDropped;
                snapshot.zOrder = candidate->zOrder;
                snapshot.zTopMost = candidate->zTopMost;
                snapshot.nonClientActive = candidate->nonClientActive;
                if (candidate->windowClass &&
                    candidate->windowClass->builtinKind == BuiltinControlKind::ComboBox &&
                    !candidate->comboDropped &&
                    (candidate->style & 0x0003u) != ComboBoxStyleSimple)
                {
                    snapshot.compositionHeight = (std::min)(snapshot.compositionHeight,
                        GuestMetrics::ControlHeightForText(GuestMetrics::TextHeight));
                }
                snapshot.record = candidate;
            }
            snapshots.push_back(std::move(snapshot));
        }
        if (snapshots.empty())
        {
            return;
        }

        // Paint and hit-test consume the same explicit bottom-to-top z-order.
        // SetWindowPos updates this order relative to insertAfter.
        std::sort(
            snapshots.begin(),
            snapshots.end(),
            [](const WindowSnapshot& left, const WindowSnapshot& right)
            {
                if (left.topMost != right.topMost) return !left.topMost;
                if (left.zTopMost != right.zTopMost) return !left.zTopMost;
                return left.zOrder < right.zOrder;
            });

        std::unordered_map<ULONG_PTR, size_t> indexByHandle;
        indexByHandle.reserve(snapshots.size());
        for (size_t index = 0; index < snapshots.size(); ++index)
        {
            indexByHandle.emplace(reinterpret_cast<ULONG_PTR>(snapshots[index].handle), index);
        }

        const size_t noWindow = (std::numeric_limits<size_t>::max)();
        const auto rootFor = [&snapshots, &indexByHandle, noWindow](HWND start) -> size_t
        {
            const auto initial = indexByHandle.find(reinterpret_cast<ULONG_PTR>(start));
            if (initial == indexByHandle.end())
            {
                return noWindow;
            }

            std::unordered_set<ULONG_PTR> visited;
            size_t current = initial->second;
            for (;;)
            {
                const HWND handle = snapshots[current].handle;
                if (!visited.emplace(reinterpret_cast<ULONG_PTR>(handle)).second)
                {
                    return noWindow;
                }

                const HWND parent = snapshots[current].parent;
                if (!parent)
                {
                    return current;
                }
                const auto next = indexByHandle.find(reinterpret_cast<ULONG_PTR>(parent));
                if (next == indexByHandle.end())
                {
                    return noWindow;
                }
                current = next->second;
            }
        };

        const size_t root = rootFor(requested);
        if (root == noWindow || !snapshots[root].visible)
        {
            return;
        }

        size_t foregroundPopup = noWindow;
        const HWND foreground = reinterpret_cast<HWND>(m_foregroundWindow.load());
        if (foreground)
        {
            const size_t foregroundRoot = rootFor(foreground);
            if (foregroundRoot != noWindow && foregroundRoot != root)
            {
                HWND foregroundOwner = nullptr;
                {
                    std::lock_guard<std::mutex> guard(snapshots[foregroundRoot].record->lock);
                    foregroundOwner = snapshots[foregroundRoot].record->owner;
                }
                // Keep the active popup intact while a retained owner repaints.
                if (foregroundOwner != snapshots[root].handle) return;
                if (snapshots[foregroundRoot].visible) foregroundPopup = foregroundRoot;
            }
        }

        compositionStage = L"compose window surfaces";
        MiniGdi::Surface composite;
        std::shared_ptr<const MiniGdi::Region> rootShape;
        {
            const auto rootRecord = snapshots[root].record;
            std::lock_guard<std::mutex> guard(rootRecord->lock);
            if (rootRecord->destroyed || !rootRecord->visible ||
                (rootRecord->style & GuestAbi::WindowStyleMinimized) ||
                !composite.Resize(rootRecord->surface.Width(), rootRecord->surface.Height(), MiniGdi::Transparent))
            {
                return;
            }
            composite.Pixels() = rootRecord->surface.Pixels();
            rootShape = rootRecord->windowRegion;
        }
        if (composite.Empty() || composite.Pixels().empty())
        {
            return;
        }

        // USER32 owns the virtual HMENU hierarchy.  Render a compact
        // non-client menu strip here, after the guest's own top-level surface
        // and before any child controls. This keeps menu pixels and hit input
        // in the guest compositor rather than introducing a host XAML menu.
        const std::vector<GuestMenuVisualItem> menuItems =
            GetGuestMenuBarItems(snapshots[root].handle);
        const int menuHeight = menuItems.empty() ? 0 :
            (std::min)(GuestMetrics::MenuHeight, composite.Height());
        int openMenuIndex = -1;
        if (menuHeight > 0)
        {
            std::lock_guard<std::mutex> guard(snapshots[root].record->lock);
            openMenuIndex = snapshots[root].record->openMenuIndex;
        }
        if (menuHeight > 0)
        {
            MiniGdi::FillRect(
                composite,
                MiniGdi::Rect{ 0, 0, composite.Width(), menuHeight },
                MiniGdi::MakeColor(240, 240, 240));
            MiniGdi::DrawLine(
                composite,
                MiniGdi::Point{ 0, menuHeight - 1 },
                MiniGdi::Point{ (std::max)(0, composite.Width() - 1), menuHeight - 1 },
                MiniGdi::MakeColor(160, 160, 160));

            const MiniGdi::DcHandle menuDc = m_gdi.CreateDc(&composite);
            if (menuDc != MiniGdi::InvalidDc)
            {
                MiniGdi::Color ignored = MiniGdi::OpaqueBlack;
                m_gdi.SetTextColor(menuDc, MiniGdi::OpaqueBlack, &ignored);
                MiniGdi::BackgroundMode ignoredMode = MiniGdi::BackgroundMode::Opaque;
                m_gdi.SetBackgroundMode(menuDc, MiniGdi::BackgroundMode::Transparent, &ignoredMode);
                int left = 8;
                for (const auto& item : menuItems)
                {
                    const std::wstring caption = MenuCaptionForDisplay(item.text);
                    const int itemWidth = MenuBarItemWidth(item);
                    if (left >= composite.Width())
                    {
                        break;
                    }
                    if (static_cast<int>(&item - menuItems.data()) == openMenuIndex ||
                        (item.state & MenuFlagHighlighted) != 0)
                    {
                        MiniGdi::FillRect(composite,
                            MiniGdi::Rect{ left, 1, (std::min)(composite.Width(), SaturatingAdd(left, itemWidth)), menuHeight - 1 },
                            MiniGdi::MakeColor(214, 226, 242));
                    }
                    m_gdi.SetTextColor(menuDc, IsMenuItemDisabled(item)
                        ? MiniGdi::MakeColor(144, 144, 144) : MiniGdi::OpaqueBlack, nullptr);
                    m_gdi.TextOutW(menuDc,
                        MiniGdi::Point{ left + 6, GuestMetrics::MenuTextTop },
                        caption.data(), caption.size(), nullptr);
                    const int mnemonic = MenuMnemonicDisplayIndex(item.text);
                    if (mnemonic >= 0)
                    {
                        const int underlineLeft = left + 6 + mnemonic * MiniGdi::DefaultTextGlyphWidth;
                        MiniGdi::DrawLine(composite,
                            MiniGdi::Point{ underlineLeft,
                                GuestMetrics::MenuTextTop + MiniGdi::DefaultTextGlyphHeight - 2 },
                            MiniGdi::Point{ underlineLeft + MiniGdi::DefaultTextGlyphWidth - 2,
                                GuestMetrics::MenuTextTop + MiniGdi::DefaultTextGlyphHeight - 2 },
                            IsMenuItemDisabled(item) ? MiniGdi::MakeColor(144, 144, 144) : MiniGdi::OpaqueBlack);
                    }
                    left = SaturatingAdd(left, itemWidth);
                }
                m_gdi.DestroyDc(menuDc);
            }
        }

        std::unordered_set<ULONG_PTR> composed;
        composed.emplace(reinterpret_cast<ULONG_PTR>(snapshots[root].handle));
        std::function<void(size_t, int, int)> composeChildren;
        composeChildren = [
            &snapshots,
            &composite,
            &composed,
            &composeChildren,
            this](size_t parentIndex, int parentX, int parentY)
        {
            const HWND parent = snapshots[parentIndex].handle;
            for (size_t childIndex = 0; childIndex < snapshots.size(); ++childIndex)
            {
                const WindowSnapshot& child = snapshots[childIndex];
                if (!child.visible || child.parent != parent ||
                    !composed.emplace(reinterpret_cast<ULONG_PTR>(child.handle)).second)
                {
                    continue;
                }

                const WindowSnapshot& parentSnapshot = snapshots[parentIndex];
                const int childX = SaturatingAdd(
                    SaturatingAdd(parentX, parentSnapshot.clientLeft),
                    child.bounds.left);
                const int childY = SaturatingAdd(
                    SaturatingAdd(parentY, parentSnapshot.clientTop),
                    child.bounds.top);
                bool copied = false;
                MiniGdi::Color sourceCenter = MiniGdi::Transparent;
                unsigned long long visiblePixels = 0;
                const MiniGdi::Region visibleRegion =
                    VisibleRegionForWindow(child.handle, true);
                {
                    std::lock_guard<std::mutex> guard(child.record->lock);
                    // Parentage and visibility can change re-entrantly between
                    // the snapshot and this copy. Skip that stale layer rather
                    // than compositing it into an unrelated root.
                    if (!child.record->destroyed && child.record->visible &&
                        child.record->parent == parent)
                    {
                        const auto centerPixel = child.record->surface.PixelAt(
                            child.record->surface.Width() / 2, child.record->surface.Height() / 2);
                        if (centerPixel) sourceCenter = *centerPixel;
                        for (const MiniGdi::Rect& visible : visibleRegion.rectangles)
                        {
                            const MiniGdi::Rect source = MiniGdi::IntersectRect(visible,
                                MiniGdi::Rect{ 0, 0, child.record->surface.Width(),
                                    (std::min)(child.compositionHeight,
                                        child.record->surface.Height()) });
                            if (source.Empty()) continue;
                            visiblePixels += static_cast<unsigned long long>(source.right - source.left) *
                                static_cast<unsigned long long>(source.bottom - source.top);
                            if (child.transparentControl)
                            {
                                const auto clipped = MiniGdi::IntersectRect(source, {
                                    -childX, -childY, composite.Width() - childX,
                                    composite.Height() - childY });
                                if (clipped.Empty()) continue;
                                for (int y = clipped.top; y < clipped.bottom; ++y)
                                {
                                    const auto* input = child.record->surface.PixelAt(clipped.left, y);
                                    auto* output = composite.PixelAt(childX + clipped.left, childY + y);
                                    for (int x = 0; x < clipped.right - clipped.left; ++x)
                                    {
                                        if (MiniGdi::Alpha(input[x]) != 0)
                                            output[x] = MiniGdi::BlendSourceOver(input[x], output[x]);
                                    }
                                }
                                copied = true;
                            }
                            else
                            {
                                copied = MiniGdi::CopyRect(composite,
                                    MiniGdi::Point{ SaturatingAdd(childX, source.left),
                                        SaturatingAdd(childY, source.top) },
                                    child.record->surface, source) || copied;
                            }
                        }
                    }
                }
                RuntimeDiagnostics::RecordChanged(
                    L"layer:" + std::to_wstring(reinterpret_cast<ULONG_PTR>(child.handle)),
                    L"COMPOSITION LAYER: hwnd=" + std::to_wstring(reinterpret_cast<ULONG_PTR>(child.handle)) +
                    L" class='" + child.className + L"' parent=" +
                    std::to_wstring(reinterpret_cast<ULONG_PTR>(parent)) +
                    L" z=" + std::to_wstring(child.zOrder) +
                    L" desktop=" + std::to_wstring(childX) + L"," + std::to_wstring(childY) +
                    L" size=" + std::to_wstring(child.bounds.right - child.bounds.left) + L"x" +
                    std::to_wstring(child.bounds.bottom - child.bounds.top) +
                    L" region_rects=" + std::to_wstring(visibleRegion.rectangles.size()) +
                    L" visible_pixels=" + std::to_wstring(visiblePixels) +
                    L" center_argb=" + std::to_wstring(static_cast<unsigned long>(sourceCenter)) +
                    L" copied=" + (copied ? L"yes" : L"no"));
                if (copied)
                {
                    if (child.nonClient.left > 0 || child.nonClient.top > 0)
                    {
                        const int childWidth = child.bounds.right - child.bounds.left;
                        const int childHeight = child.bounds.bottom - child.bounds.top;
                        const MiniGdi::Rect frameRect{ childX, childY,
                            SaturatingAdd(childX, childWidth),
                            SaturatingAdd(childY, childHeight) };
                        MiniGdi::DrawRectangle(composite, frameRect,
                            MiniGdi::Transparent, MiniGdi::MakeColor(92, 92, 92));
                        if (child.nonClient.caption)
                        {
                            const int captionLeft = SaturatingAdd(childX, child.nonClient.left);
                            const int captionTop = SaturatingAdd(childY,
                                child.nonClient.top - GuestMetrics::CaptionHeight);
                            const int captionRight = SaturatingAdd(childX,
                                childWidth - child.nonClient.right);
                            const int captionBottom = SaturatingAdd(captionTop,
                                GuestMetrics::CaptionHeight);
                            MiniGdi::FillRect(composite,
                                MiniGdi::Rect{ captionLeft, captionTop,
                                    captionRight, captionBottom },
                                child.nonClientActive
                                    ? MiniGdi::MakeColor(48, 96, 160)
                                    : MiniGdi::MakeColor(112, 112, 112));
                            const MiniGdi::DcHandle captionDc = m_gdi.CreateDc(&composite);
                            if (captionDc != MiniGdi::InvalidDc)
                            {
                                m_gdi.SetTextColor(captionDc, MiniGdi::OpaqueWhite, nullptr);
                                m_gdi.SetBackgroundMode(captionDc,
                                    MiniGdi::BackgroundMode::Transparent, nullptr);
                                const int closeExtent = child.nonClient.closeButton
                                    ? GuestMetrics::CaptionHeight : 0;
                                const size_t availableCharacters = static_cast<size_t>((std::max)(
                                    0, captionRight - captionLeft - closeExtent - 10) /
                                    MiniGdi::DefaultTextGlyphWidth);
                                const size_t titleLength = (std::min)(
                                    child.title.size(), availableCharacters);
                                m_gdi.TextOutW(captionDc,
                                    MiniGdi::Point{ captionLeft + 6,
                                        captionTop + (GuestMetrics::CaptionHeight -
                                            MiniGdi::DefaultTextGlyphHeight) / 2 },
                                    child.title.data(), titleLength, nullptr);
                                m_gdi.DestroyDc(captionDc);
                            }
                            if (child.nonClient.closeButton)
                            {
                                const int buttonLeft = captionRight -
                                    GuestMetrics::CaptionHeight;
                                MiniGdi::DrawLine(composite,
                                    MiniGdi::Point{ buttonLeft + 7, captionTop + 7 },
                                    MiniGdi::Point{ captionRight - 7, captionBottom - 7 },
                                    MiniGdi::OpaqueWhite);
                                MiniGdi::DrawLine(composite,
                                    MiniGdi::Point{ captionRight - 7, captionTop + 7 },
                                    MiniGdi::Point{ buttonLeft + 7, captionBottom - 7 },
                                    MiniGdi::OpaqueWhite);
                            }
                        }
                    }
                }
                // WS_CLIPCHILDREN can remove every pixel of a container's
                // own surface. Its descendants still have visible surfaces:
                // traversal must not depend on copying a pixel of the parent.
                composeChildren(childIndex, childX, childY);
            }
        };
        composeChildren(root, 0, 0);

        const HWND focus = reinterpret_cast<HWND>(m_focusWindow.load());
        GuestCaret caret{};
        if (focus && composed.count(reinterpret_cast<ULONG_PTR>(focus)))
        {
            const DWORD thread = GetGuestWindowThreadId(focus, nullptr);
            std::lock_guard<std::mutex> guard(m_caretLock);
            const auto found = m_carets.find(thread);
            if (found != m_carets.end() && found->second.window == focus &&
                found->second.visibility >= 0) caret = found->second;
        }
        if (caret.window)
        {
            RECT client{};
            HWND caretRoot = nullptr;
            int rootWidth = 0, rootHeight = 0, width = 0, height = 0, left = 0, top = 0;
            if (GetGuestClientRect(caret.window, &client, nullptr) &&
                GetGuestSurfaceGeometry(caret.window, &caretRoot, &rootWidth, &rootHeight,
                    &width, &height, &left, &top) && caretRoot == snapshots[root].handle)
            {
                const auto& target = snapshots[indexByHandle.at(reinterpret_cast<ULONG_PTR>(caret.window))];
                const int x = SaturatingAdd(target.clientLeft, caret.position.x);
                const int y = SaturatingAdd(target.clientTop, caret.position.y);
                const MiniGdi::Rect localCaret{x, y,
                    SaturatingAdd(x, caret.size.cx), SaturatingAdd(y, caret.size.cy)};
                const MiniGdi::Rect localClient{target.clientLeft, target.clientTop,
                    SaturatingAdd(target.clientLeft, client.right),
                    SaturatingAdd(target.clientTop, client.bottom)};
                const auto offsetX = static_cast<std::int64_t>(left) - snapshots[root].bounds.left;
                const auto offsetY = static_cast<std::int64_t>(top) - snapshots[root].bounds.top;
                const auto visible = VisibleRegionForWindow(caret.window, true);
                for (const auto& rect : visible.rectangles)
                {
                    const auto clipped = MiniGdi::IntersectRect(
                        MiniGdi::IntersectRect(localCaret, localClient), rect);
                    for (int row = clipped.top; row < clipped.bottom; ++row)
                    {
                        for (int column = clipped.left; column < clipped.right; ++column)
                        {
                            if (caret.gray && ((row ^ column) & 1)) continue;
                            const auto frameX = offsetX + column, frameY = offsetY + row;
                            if (frameX < 0 || frameY < 0 || frameX >= composite.Width() || frameY >= composite.Height())
                                continue;
                            const auto* mask = caret.bitmap ? caret.bitmap->PixelAt(column - x, row - y) : nullptr;
                            if (auto* pixel = composite.PixelAt(static_cast<int>(frameX), static_cast<int>(frameY)))
                                *pixel ^= mask ? *mask & 0x00ffffffu : 0x00ffffffu;
                        }
                    }
                }
            }
        }

        if (rootShape)
        {
            const auto outside = MiniGdi::SubtractRegion(MiniGdi::RectRegion(
                {0, 0, composite.Width(), composite.Height()}), *rootShape);
            for (const auto& rect : outside.rectangles)
                MiniGdi::FillRect(composite, rect, MiniGdi::Transparent);
        }

        PopupMenuSession activePopup;
        {
            std::lock_guard<std::mutex> guard(m_popupMenuLock);
            activePopup = m_popupMenu;
        }
        if (activePopup.open && activePopup.root == snapshots[root].handle)
        {
            for (const PopupMenuLevel& level : activePopup.levels)
            {
                const std::vector<GuestMenuVisualItem> popupItems = GetGuestMenuItems(level.menu);
                const int popupWidth = PopupMenuWidth(popupItems);
                const int popupHeight = (std::min)(PopupMenuHeight(popupItems),
                    (std::max)(0, composite.Height() - level.top));
                const int popupRight = (std::min)(composite.Width(), SaturatingAdd(level.left, popupWidth));
                if (popupHeight <= 0 || popupRight <= level.left) continue;
                MiniGdi::DrawRectangle(composite,
                    MiniGdi::Rect{ level.left, level.top, popupRight,
                        SaturatingAdd(level.top, popupHeight) },
                    MiniGdi::MakeColor(250, 250, 250), MiniGdi::MakeColor(72, 72, 72));
                const MiniGdi::DcHandle popupDc = m_gdi.CreateDc(&composite);
                if (popupDc != MiniGdi::InvalidDc)
                {
                    MiniGdi::Color ignored = MiniGdi::OpaqueBlack;
                    m_gdi.SetTextColor(popupDc, MiniGdi::OpaqueBlack, &ignored);
                    MiniGdi::BackgroundMode ignoredMode = MiniGdi::BackgroundMode::Opaque;
                    m_gdi.SetBackgroundMode(popupDc, MiniGdi::BackgroundMode::Transparent, &ignoredMode);
                    int itemOffset = 0;
                    for (size_t index = 0; index < popupItems.size() && itemOffset < popupHeight; ++index)
                    {
                        const GuestMenuVisualItem& item = popupItems[index];
                        const int rowHeight = PopupMenuItemHeight(item);
                        const int top = SaturatingAdd(level.top, itemOffset);
                        if ((static_cast<int>(index) == level.hotItem ||
                            (item.state & MenuFlagHighlighted) != 0) &&
                            !IsMenuItemSeparator(item) && !IsMenuItemDisabled(item))
                        {
                            MiniGdi::FillRect(composite,
                                MiniGdi::Rect{ level.left + 1, top + 1, popupRight - 1, top + rowHeight - 1 },
                                MiniGdi::MakeColor(214, 226, 242));
                        }
                        if (IsMenuItemSeparator(item))
                        {
                            MiniGdi::DrawLine(composite, MiniGdi::Point{ level.left + 4, top + rowHeight / 2 },
                                MiniGdi::Point{ popupRight - 4, top + rowHeight / 2 }, MiniGdi::MakeColor(192, 192, 192));
                        }
                        else
                        {
                            m_gdi.SetTextColor(popupDc, IsMenuItemDisabled(item)
                                ? MiniGdi::MakeColor(144, 144, 144) : MiniGdi::OpaqueBlack, nullptr);
                            HBITMAP displayedBitmap = item.itemBitmap;
                            if (!displayedBitmap)
                                displayedBitmap = (item.state & MenuFlagChecked) != 0
                                    ? item.checkedBitmap : item.uncheckedBitmap;
                            const MiniGdi::Surface* bitmap = displayedBitmap
                                ? m_gdi.GetBitmapSurface(static_cast<MiniGdi::BitmapHandle>(
                                    reinterpret_cast<ULONG_PTR>(displayedBitmap))) : nullptr;
                            if (bitmap)
                            {
                                const int copyWidth = (std::min)(bitmap->Width(),
                                    GuestMetrics::MenuCheckColumnWidth - 4);
                                const int copyHeight = (std::min)(bitmap->Height(), rowHeight - 4);
                                MiniGdi::CopyRect(composite,
                                    MiniGdi::Point{ level.left + 2,
                                        top + (rowHeight - copyHeight) / 2 }, *bitmap,
                                    MiniGdi::Rect{ 0, 0, copyWidth, copyHeight });
                            }
                            else if ((item.state & MenuFlagChecked) != 0)
                            {
                                const MiniGdi::Color mark = IsMenuItemDisabled(item)
                                    ? MiniGdi::MakeColor(144, 144, 144) : MiniGdi::MakeColor(32, 32, 32);
                                if (item.type & MenuFlagRadioCheck)
                                {
                                    MiniGdi::FillRect(composite,
                                        MiniGdi::Rect{ level.left + 8, top + rowHeight / 2 - 2,
                                            level.left + 13, top + rowHeight / 2 + 3 }, mark);
                                }
                                else
                                {
                                    MiniGdi::DrawLine(composite,
                                        MiniGdi::Point{ level.left + 7, top + rowHeight / 2 },
                                        MiniGdi::Point{ level.left + 10, top + rowHeight / 2 + 3 }, mark);
                                    MiniGdi::DrawLine(composite,
                                        MiniGdi::Point{ level.left + 10, top + rowHeight / 2 + 3 },
                                        MiniGdi::Point{ level.left + 15, top + rowHeight / 2 - 4 }, mark);
                                }
                            }
                            std::wstring caption = MenuCaptionForDisplay(item.text);
                            std::wstring accelerator;
                            const size_t tab = caption.find(L'\t');
                            if (tab != std::wstring::npos)
                            {
                                accelerator = caption.substr(tab + 1);
                                caption.erase(tab);
                            }
                            m_gdi.TextOutW(popupDc,
                                MiniGdi::Point{ level.left + GuestMetrics::MenuCheckColumnWidth,
                                    top + GuestMetrics::MenuTextTop },
                                caption.data(), caption.size(), nullptr);
                            if (item.state & MenuFlagDefault)
                            {
                                m_gdi.TextOutW(popupDc,
                                    MiniGdi::Point{ level.left + GuestMetrics::MenuCheckColumnWidth + 1,
                                        top + GuestMetrics::MenuTextTop },
                                    caption.data(), caption.size(), nullptr);
                            }
                            const int mnemonic = MenuMnemonicDisplayIndex(item.text);
                            if (mnemonic >= 0)
                            {
                                const int underlineLeft = level.left + GuestMetrics::MenuCheckColumnWidth +
                                    mnemonic * MiniGdi::DefaultTextGlyphWidth;
                                const MiniGdi::Color underline = IsMenuItemDisabled(item)
                                    ? MiniGdi::MakeColor(144, 144, 144) : MiniGdi::OpaqueBlack;
                                MiniGdi::DrawLine(composite,
                                    MiniGdi::Point{ underlineLeft,
                                        top + GuestMetrics::MenuTextTop + MiniGdi::DefaultTextGlyphHeight - 2 },
                                    MiniGdi::Point{ underlineLeft + MiniGdi::DefaultTextGlyphWidth - 2,
                                        top + GuestMetrics::MenuTextTop + MiniGdi::DefaultTextGlyphHeight - 2 },
                                    underline);
                            }
                            if (!accelerator.empty())
                            {
                                const int acceleratorWidth = static_cast<int>((std::min)(
                                    accelerator.size(), static_cast<size_t>(40))) * MiniGdi::DefaultTextGlyphWidth;
                                m_gdi.TextOutW(popupDc,
                                    MiniGdi::Point{ (std::max)(
                                        level.left + GuestMetrics::MenuCheckColumnWidth,
                                        popupRight - acceleratorWidth -
                                            (item.subMenu ? GuestMetrics::MenuHeight : 8)),
                                        top + GuestMetrics::MenuTextTop },
                                    accelerator.data(), accelerator.size(), nullptr);
                            }
                            if (item.subMenu)
                            {
                                const MiniGdi::Color arrow = IsMenuItemDisabled(item)
                                    ? MiniGdi::MakeColor(144, 144, 144) : MiniGdi::MakeColor(48, 48, 48);
                                const int arrowX = popupRight - 10;
                                MiniGdi::DrawLine(composite, MiniGdi::Point{ arrowX - 2, top + 6 },
                                    MiniGdi::Point{ arrowX + 2, top + 10 }, arrow);
                                MiniGdi::DrawLine(composite, MiniGdi::Point{ arrowX + 2, top + 10 },
                                    MiniGdi::Point{ arrowX - 2, top + 14 }, arrow);
                            }
                        }
                        itemOffset = SaturatingAdd(itemOffset, rowHeight);
                    }
                    m_gdi.DestroyDc(popupDc);
                }
            }
        }

        // The host Image is the virtual desktop, not the currently active
        // top-level HWND. Keep it viewport-sized and place a smaller root at
        // its real desktop coordinates. Otherwise XAML stretches modal and
        // process-owned progress windows to fill the entire application.
        POINT origin = ViewportOrigin();
        SIZE initialSize{};
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            const auto& top = snapshots[root];
            constexpr DWORD ToolOrNoActivate = 0x08000080u; // WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW
            if (presentation->initialSizeHandler && !presentation->initialWindowSize.cx &&
                !top.owner && foregroundPopup == noWindow &&
                (top.extendedStyle & ToolOrNoActivate) == 0 &&
                (!foreground || foreground == top.handle))
            {
                initialSize = { composite.Width(), composite.Height() };
                origin = { top.bounds.left, top.bounds.top };
            }
        }
        const int viewportWidth = initialSize.cx ? initialSize.cx : (std::max)(1, m_viewportWidth.load());
        const int viewportHeight = initialSize.cy ? initialSize.cy : (std::max)(1, m_viewportHeight.load());
        const int rootLeft = snapshots[root].bounds.left - origin.x;
        const int rootTop = snapshots[root].bounds.top - origin.y;
        if (composite.Width() != viewportWidth || composite.Height() != viewportHeight ||
            rootLeft != 0 || rootTop != 0 ||
            foregroundPopup != noWindow)
        {
            MiniGdi::Surface desktop;
            if (!desktop.Resize(viewportWidth, viewportHeight, MiniGdi::OpaqueWhite))
            {
                return;
            }
            bool preservedFrame = false;
            {
                std::lock_guard<std::mutex> guard(presentation->lock);
                if (presentation->pixels && presentation->width == viewportWidth &&
                    presentation->height == viewportHeight &&
                    presentation->pixels->size() == desktop.Pixels().size())
                {
                    desktop.Pixels() = *presentation->pixels;
                    preservedFrame = true;
                }
            }

            // Keep virtual-screen coordinates intact, including partially
            // off-screen windows. CopyRect clips pixels at the viewport edge;
            // input uses the same origin and therefore remains aligned.
            auto redraw = MiniGdi::RectRegion(desktop.Bounds());
            if (preservedFrame && foregroundPopup != noWindow)
            {
                const RECT& popup = snapshots[foregroundPopup].bounds;
                auto protectedArea = MiniGdi::RectRegion({ popup.left - origin.x, popup.top - origin.y,
                    popup.right - origin.x, popup.bottom - origin.y });
                const auto popupRecord = snapshots[foregroundPopup].record;
                std::lock_guard<std::mutex> guard(popupRecord->lock);
                if (popupRecord->windowRegion)
                    protectedArea = MiniGdi::IntersectRegion(protectedArea,
                        OffsetWindowShape(*popupRecord->windowRegion, popup.left - origin.x, popup.top - origin.y));
                redraw = MiniGdi::SubtractRegion(redraw, protectedArea);
            }
            if (rootShape && !activePopup.open)
                redraw = MiniGdi::IntersectRegion(redraw, OffsetWindowShape(*rootShape, rootLeft, rootTop));
            for (const auto& clip : redraw.rectangles)
                MiniGdi::CopyRect(desktop, MiniGdi::Point{ rootLeft, rootTop },
                    composite, composite.Bounds(), nullptr, &clip);

            const GuestMetrics::NonClientMetrics& nonClient = snapshots[root].nonClient;
            if (nonClient.left > 0 || nonClient.top > 0 || nonClient.right > 0 ||
                nonClient.bottom > 0)
            {
                const int rootRight = SaturatingAdd(rootLeft, composite.Width());
                const int rootBottom = SaturatingAdd(rootTop, composite.Height());
                MiniGdi::DrawRectangle(desktop,
                    MiniGdi::Rect{ rootLeft, rootTop, rootRight, rootBottom },
                    MiniGdi::Transparent, MiniGdi::MakeColor(92, 92, 92));
                if (nonClient.caption)
                {
                    const int captionLeft = SaturatingAdd(rootLeft, nonClient.left);
                    const int captionTop = SaturatingAdd(rootTop,
                        nonClient.top - GuestMetrics::CaptionHeight);
                    const int captionRight = rootRight - nonClient.right;
                    const int captionBottom = SaturatingAdd(captionTop,
                        GuestMetrics::CaptionHeight);
                    MiniGdi::FillRect(desktop,
                        MiniGdi::Rect{ captionLeft, captionTop, captionRight, captionBottom },
                        snapshots[root].nonClientActive
                            ? MiniGdi::MakeColor(48, 96, 160)
                            : MiniGdi::MakeColor(112, 112, 112));
                    const MiniGdi::DcHandle captionDc = m_gdi.CreateDc(&desktop);
                    if (captionDc != MiniGdi::InvalidDc)
                    {
                        m_gdi.SetTextColor(captionDc, MiniGdi::OpaqueWhite, nullptr);
                        m_gdi.SetBackgroundMode(captionDc,
                            MiniGdi::BackgroundMode::Transparent, nullptr);
                        const int closeExtent = nonClient.closeButton
                            ? GuestMetrics::CaptionHeight : 0;
                        const size_t availableCharacters = static_cast<size_t>((std::max)(
                            0, captionRight - captionLeft - closeExtent - 10) /
                            MiniGdi::DefaultTextGlyphWidth);
                        const size_t titleLength = (std::min)(
                            snapshots[root].title.size(), availableCharacters);
                        m_gdi.TextOutW(captionDc,
                            MiniGdi::Point{ captionLeft + 6,
                                captionTop + (GuestMetrics::CaptionHeight -
                                    MiniGdi::DefaultTextGlyphHeight) / 2 },
                            snapshots[root].title.data(), titleLength, nullptr);
                        m_gdi.DestroyDc(captionDc);
                    }
                    if (nonClient.closeButton)
                    {
                        const int buttonLeft = captionRight - GuestMetrics::CaptionHeight;
                        MiniGdi::DrawLine(desktop,
                            MiniGdi::Point{ buttonLeft + 7, captionTop + 7 },
                            MiniGdi::Point{ captionRight - 7, captionBottom - 7 },
                            MiniGdi::OpaqueWhite);
                        MiniGdi::DrawLine(desktop,
                            MiniGdi::Point{ captionRight - 7, captionTop + 7 },
                            MiniGdi::Point{ buttonLeft + 7, captionBottom - 7 },
                            MiniGdi::OpaqueWhite);
                    }
                }
            }
            composite = std::move(desktop);
        }

        compositionStage = L"publish composed frame";
        const size_t changedPixels = static_cast<size_t>(std::count_if(
            composite.Pixels().cbegin(),
            composite.Pixels().cend(),
            [](MiniGdi::Color color)
            {
                return color != MiniGdi::OpaqueWhite;
            }));
        RuntimeDiagnostics::Record(
            L"FRAME COMPOSED: root " + std::to_wstring(reinterpret_cast<ULONG_PTR>(snapshots[root].handle)) +
            L", " + std::to_wstring(composite.Width()) + L"x" + std::to_wstring(composite.Height()) +
            L", non-white pixels " + std::to_wstring(changedPixels) + L".");

        auto pixels = std::make_shared<std::vector<MiniGdi::Color>>(composite.Pixels());
        const int width = composite.Width();
        const int height = composite.Height();

        bool queue = false;
        std::uint64_t ticket = 0;
        {
            std::lock_guard<std::mutex> guard(presentation->lock);
            if (!presentation->active)
            {
                return;
            }
            presentation->pixels = std::move(pixels);
            if (initialSize.cx)
            {
                presentation->initialWindowSize = initialSize;
                presentation->viewportOrigin = origin;
            }
            presentation->width = width;
            presentation->height = height;
            ++presentation->frameSerial;
            if (!presentation->presentQueued)
            {
                presentation->presentQueued = true;
                ticket = ++presentation->nextTicket;
                presentation->queuedTicket = ticket;
                queue = true;
            }
        }
        if (queue)
        {
            QueuePresentation(presentation, ticket);
        }
    }
    catch (Exception^ error)
    {
        // Snapshot allocation and dispatcher work are both fallible. Neither
        // may be allowed to unwind into guest code.
        RuntimeDiagnostics::Record(
            L"FRAME EXCEPTION: composition failed; HRESULT " +
            std::to_wstring(static_cast<unsigned long>(error->HResult)) +
            L", stage '" + compositionStage + L"', window " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(composingWindow)) + L".");
    }
    catch (const std::exception& error)
    {
        const char* what = error.what();
        const std::string narrow = what ? what : "unknown std::exception";
        RuntimeDiagnostics::Record(
            L"FRAME EXCEPTION: std::exception '" +
            std::wstring(narrow.begin(), narrow.end()) + L"', stage '" +
            compositionStage + L"', window " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(composingWindow)) + L".");
    }
    catch (...)
    {
        RuntimeDiagnostics::Record(
            L"FRAME EXCEPTION: unknown exception, stage '" + compositionStage +
            L"', window " + std::to_wstring(reinterpret_cast<ULONG_PTR>(composingWindow)) + L".");
    }
}

DWORD GuestWindowManager::InvokePointerInput(GuestWindowManager* manager, PointerEventArgs^ args, UINT message)
{
    PointerInputCall call{ manager, args, message };
    return InvokeSehProtected(&GuestWindowManager::InvokePointerInputThunk, &call);
}

DWORD GuestWindowManager::InvokeWheelInput(GuestWindowManager* manager, PointerEventArgs^ args)
{
    WheelInputCall call{ manager, args };
    return InvokeSehProtected(&GuestWindowManager::InvokeWheelInputThunk, &call);
}

DWORD GuestWindowManager::InvokeKeyInput(GuestWindowManager* manager, KeyEventArgs^ args, UINT message)
{
    KeyInputCall call{ manager, args, message };
    return InvokeSehProtected(&GuestWindowManager::InvokeKeyInputThunk, &call);
}

DWORD GuestWindowManager::InvokeCharacterInput(
    GuestWindowManager* manager,
    CharacterReceivedEventArgs^ args)
{
    CharacterInputCall call{ manager, args };
    return InvokeSehProtected(&GuestWindowManager::InvokeCharacterInputThunk, &call);
}

void GuestWindowManager::InvokePointerInputThunk(void* context)
{
    const auto* call = static_cast<PointerInputCall*>(context);
    call->manager->HandlePointer(call->args, call->message);
}

void GuestWindowManager::InvokeWheelInputThunk(void* context)
{
    const auto* call = static_cast<WheelInputCall*>(context);
    call->manager->HandleWheel(call->args);
}

void GuestWindowManager::InvokeKeyInputThunk(void* context)
{
    const auto* call = static_cast<KeyInputCall*>(context);
    call->manager->HandleKey(call->args, call->message);
}

void GuestWindowManager::InvokeCharacterInputThunk(void* context)
{
    const auto* call = static_cast<CharacterInputCall*>(context);
    call->manager->HandleCharacter(call->args);
}

void GuestWindowManager::HandlePointer(PointerEventArgs^ args, UINT requestedMessage)
{
    try
    {
    if (!m_active.load() || !m_inputEnabled.load() || !args || !args->CurrentPoint || !args->CurrentPoint->PointerDevice ||
        args->CurrentPoint->PointerDevice->PointerDeviceType != PointerDeviceType::Mouse)
    {
        return;
    }

    const auto point = args->CurrentPoint;
    const POINT messagePosition = UpdateGuestPointerPosition(point->Position);
    // A tracked popup is modal: it owns input even if a guest control still
    // has capture from the right-click that opened it. Route pointer input to
    // the menu before consulting capture/hit-testing, otherwise its only way
    // to disappear is an unrelated ListView click.
    const auto menuProperties = point->Properties;
    UINT menuMessage = requestedMessage;
    if (menuMessage == 0 && menuProperties)
    {
        switch (menuProperties->PointerUpdateKind)
        {
        case PointerUpdateKind::LeftButtonPressed: menuMessage = GuestAbi::WmLButtonDown; break;
        case PointerUpdateKind::LeftButtonReleased: menuMessage = GuestAbi::WmLButtonUp; break;
        case PointerUpdateKind::RightButtonPressed: menuMessage = GuestAbi::WmRButtonDown; break;
        case PointerUpdateKind::RightButtonReleased: menuMessage = GuestAbi::WmRButtonUp; break;
        case PointerUpdateKind::MiddleButtonPressed: menuMessage = GuestAbi::WmMButtonDown; break;
        case PointerUpdateKind::MiddleButtonReleased: menuMessage = GuestAbi::WmMButtonUp; break;
        default: menuMessage = GuestAbi::WmMouseMove; break;
        }
    }
    HWND menuForeground = reinterpret_cast<HWND>(m_foregroundWindow.load());
    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        if (m_popupMenu.open && m_popupMenu.root)
            menuForeground = m_popupMenu.root;
    }
    HWND menuRoot = nullptr;
    int menuRootWidth = 0;
    int menuRootHeight = 0;
    int ignoredWidth = 0;
    int ignoredHeight = 0;
    int menuRootLeft = 0;
    int menuRootTop = 0;
    if (GetGuestSurfaceGeometry(menuForeground, &menuRoot, &menuRootWidth, &menuRootHeight,
        &ignoredWidth, &ignoredHeight, &menuRootLeft, &menuRootTop))
    {
        const int menuX = PointerOffset(messagePosition.x, menuRootLeft);
        const int menuY = PointerOffset(messagePosition.y, menuRootTop);
        if (HandleGuestMenuPointer(menuRoot, menuX, menuY, menuMessage))
        {
            UpdateTrackedPointer(nullptr, GuestAbi::HtNowhere, 0, messagePosition, {});
            return;
        }
    }
    HWND target = reinterpret_cast<HWND>(m_captureWindow.load());
    if (target && (!IsGuestWindowVisibleInternal(target) || !IsGuestWindowEnabledInternal(target)))
    {
        // CoreWindow input arrives on the host UI thread. Do not invoke a
        // guest WNDPROC from here merely to announce a stale capture; normal
        // guest-side destroy/hide/disable paths already send the notification.
        ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(target);
        m_captureWindow.compare_exchange_strong(expected, 0);
        target = nullptr;
    }
    if (!target)
    {
        const HWND foreground = reinterpret_cast<HWND>(m_foregroundWindow.load());
        HWND root = nullptr;
        int rootWidth = 0;
        int rootHeight = 0;
        int ignoredWidth = 0;
        int ignoredHeight = 0;
        int rootLeft = 0;
        int rootTop = 0;
        if (!GetGuestSurfaceGeometry(
            foreground,
            &root,
            &rootWidth,
            &rootHeight,
            &ignoredWidth,
            &ignoredHeight,
            &rootLeft,
            &rootTop))
        {
            UpdateTrackedPointer(nullptr, GuestAbi::HtNowhere, 0, messagePosition, {});
            return;
        }

        const int rootX = PointerOffset(messagePosition.x, rootLeft);
        const int rootY = PointerOffset(messagePosition.y, rootTop);
        if (HandleGuestMenuPointer(root, rootX, rootY, menuMessage))
        {
            UpdateTrackedPointer(nullptr, GuestAbi::HtNowhere, 0, messagePosition, {});
            return;
        }
        target = HitTestGuestWindow(root, rootX, rootY);
    }

    if (!target || !IsGuestWindowVisibleInternal(target) || !IsGuestWindowEnabledInternal(target))
    {
        UpdateTrackedPointer(nullptr, GuestAbi::HtNowhere, 0, messagePosition, {});
        return;
    }

    const auto properties = point->Properties;
    UINT message = requestedMessage;
    if (message == 0 && properties)
    {
        switch (properties->PointerUpdateKind)
        {
        case PointerUpdateKind::LeftButtonPressed: message = GuestAbi::WmLButtonDown; break;
        case PointerUpdateKind::LeftButtonReleased: message = GuestAbi::WmLButtonUp; break;
        case PointerUpdateKind::RightButtonPressed: message = GuestAbi::WmRButtonDown; break;
        case PointerUpdateKind::RightButtonReleased: message = GuestAbi::WmRButtonUp; break;
        case PointerUpdateKind::MiddleButtonPressed: message = GuestAbi::WmMButtonDown; break;
        case PointerUpdateKind::MiddleButtonReleased: message = GuestAbi::WmMButtonUp; break;
        case PointerUpdateKind::XButton1Pressed: message = GuestAbi::WmXButtonDown; break;
        case PointerUpdateKind::XButton1Released: message = GuestAbi::WmXButtonUp; break;
        case PointerUpdateKind::XButton2Pressed: message = GuestAbi::WmXButtonDown; break;
        case PointerUpdateKind::XButton2Released: message = GuestAbi::WmXButtonUp; break;
        default: message = GuestAbi::WmMouseMove; break;
        }
    }

    const LONG screenX = messagePosition.x;
    const LONG screenY = messagePosition.y;
    const LPARAM screenPosition = GuestAbi::MakeMouseLParam(
        SignedCoordinateWord(screenX), SignedCoordinateWord(screenY));
    const DWORD hookThread = GetGuestWindowThreadId(target, nullptr);
    GuestMouseLowLevelHook lowLevel{};
    lowLevel.point.x = screenX;
    lowLevel.point.y = screenY;
    lowLevel.time = BridgeGetTickCount();
    if ((message == GuestAbi::WmXButtonDown ||
        message == GuestAbi::WmXButtonUp) && properties)
        lowLevel.mouseData = static_cast<DWORD>(
            XButtonFromUpdate(properties->PointerUpdateKind)) << 16;
    if (DispatchGuestHook(WH_MOUSE_LL, HC_ACTION, message,
        reinterpret_cast<LPARAM>(&lowLevel), hookThread) != 0)
        return;
    const LRESULT hit = SendGuestMessage(target, GuestAbi::WmNcHitTest, 0,
        screenPosition, nullptr);
    POINT clientOrigin{};
    if (!GetGuestClientOrigin(target, &clientOrigin, nullptr))
    {
        UpdateTrackedPointer(nullptr, GuestAbi::HtNowhere, 0, messagePosition, {});
        return;
    }
    const POINT clientPoint{ PointerOffset(screenX, clientOrigin.x), PointerOffset(screenY, clientOrigin.y) };
    const bool overWindow = hit != GuestAbi::HtNowhere && hit != GuestAbi::HtTransparent &&
        hit != GuestAbi::HtError;
    UpdateTrackedPointer(overWindow ? target : nullptr, hit, MouseKeyState(properties),
        messagePosition, clientPoint);
    if (hit != GuestAbi::HtClient && hit != GuestAbi::HtNowhere &&
        hit != GuestAbi::HtTransparent && hit != GuestAbi::HtError)
    {
        UINT nonClientMessage = 0;
        switch (message)
        {
        case GuestAbi::WmMouseMove: nonClientMessage = GuestAbi::WmNcMouseMove; break;
        case GuestAbi::WmLButtonDown: nonClientMessage = GuestAbi::WmNcLButtonDown; break;
        case GuestAbi::WmLButtonUp: nonClientMessage = GuestAbi::WmNcLButtonUp; break;
        case GuestAbi::WmRButtonDown: nonClientMessage = GuestAbi::WmNcRButtonDown; break;
        case GuestAbi::WmRButtonUp: nonClientMessage = GuestAbi::WmNcRButtonUp; break;
        case GuestAbi::WmMButtonDown: nonClientMessage = GuestAbi::WmNcMButtonDown; break;
        case GuestAbi::WmMButtonUp: nonClientMessage = GuestAbi::WmNcMButtonUp; break;
        case GuestAbi::WmXButtonDown: nonClientMessage = GuestAbi::WmNcXButtonDown; break;
        case GuestAbi::WmXButtonUp: nonClientMessage = GuestAbi::WmNcXButtonUp; break;
        default: break;
        }
        if (nonClientMessage)
        {
            GuestMouseHook hook{};
            hook.point.x = screenX;
            hook.point.y = screenY;
            hook.window = target;
            hook.hitTestCode = static_cast<UINT>(hit);
            if (DispatchGuestHook(WH_MOUSE, HC_ACTION, nonClientMessage,
                reinterpret_cast<LPARAM>(&hook), hookThread) != 0)
                return;
            if (message == GuestAbi::WmLButtonDown)
                SetGuestForegroundWindow(target, true, nullptr);
            WPARAM nonClientParameters = static_cast<WPARAM>(hit);
            if (message == GuestAbi::WmXButtonDown || message == GuestAbi::WmXButtonUp)
                nonClientParameters = MAKEWPARAM(static_cast<WORD>(hit),
                    properties ? XButtonFromUpdate(properties->PointerUpdateKind) : GuestAbi::XButton1);
            PostGuestMessage(target, nonClientMessage,
                nonClientParameters, screenPosition, nullptr,
                nonClientMessage == GuestAbi::WmNcMouseMove ? QS_MOUSEMOVE : QS_MOUSEBUTTON,
                &messagePosition);
            return;
        }
    }
    GuestMouseHook hook{};
    hook.point.x = screenX;
    hook.point.y = screenY;
    hook.window = target;
    hook.hitTestCode = static_cast<UINT>(hit);
    if (DispatchGuestHook(WH_MOUSE, HC_ACTION, message,
        reinterpret_cast<LPARAM>(&hook), hookThread) != 0)
        return;
    if (message == GuestAbi::WmLButtonDown)
        SetGuestForegroundWindow(target, true, nullptr);
    WPARAM state = MouseKeyState(properties);
    if (message == GuestAbi::WmXButtonDown || message == GuestAbi::WmXButtonUp)
    {
        const WORD xButton = properties
            ? XButtonFromUpdate(properties->PointerUpdateKind)
            : GuestAbi::XButton1;
        state |= static_cast<WPARAM>(xButton) << 16;
    }
    const LPARAM clientPosition = GuestAbi::MakeMouseLParam(
        SignedCoordinateWord(clientPoint.x), SignedCoordinateWord(clientPoint.y));
    PostGuestMessage(target, message, state, clientPosition, nullptr,
        message == GuestAbi::WmMouseMove ? QS_MOUSEMOVE : QS_MOUSEBUTTON, &messagePosition);
    }
    catch (Exception^ error)
    {
        RuntimeDiagnostics::Record(L"INPUT: CoreWindow pointer event was rejected (HRESULT " +
            std::to_wstring(static_cast<unsigned long>(error->HResult)) + L").");
    }
    catch (...)
    {
        RuntimeDiagnostics::Record(L"INPUT: CoreWindow pointer event raised an unknown exception.");
    }
}

void GuestWindowManager::HandleWheel(PointerEventArgs^ args)
{
    try
    {
    if (!m_active.load() || !m_inputEnabled.load() || !args || !args->CurrentPoint || !args->CurrentPoint->Properties)
    {
        return;
    }

    const auto point = args->CurrentPoint;
    const POINT messagePosition = UpdateGuestPointerPosition(point->Position);
    HWND target = reinterpret_cast<HWND>(m_captureWindow.load());
    if (target && (!IsGuestWindowVisibleInternal(target) || !IsGuestWindowEnabledInternal(target)))
    {
        ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(target);
        m_captureWindow.compare_exchange_strong(expected, 0);
        target = nullptr;
    }
    if (!target)
    {
        const HWND foreground = reinterpret_cast<HWND>(m_foregroundWindow.load());
        HWND root = nullptr;
        int rootWidth = 0;
        int rootHeight = 0;
        int ignoredWidth = 0;
        int ignoredHeight = 0;
        int rootLeft = 0;
        int rootTop = 0;
        if (!GetGuestSurfaceGeometry(
            foreground,
            &root,
            &rootWidth,
            &rootHeight,
            &ignoredWidth,
            &ignoredHeight,
            &rootLeft,
            &rootTop))
        {
            return;
        }

        const int rootX = PointerOffset(messagePosition.x, rootLeft);
        const int rootY = PointerOffset(messagePosition.y, rootTop);
        target = HitTestGuestWindow(root, rootX, rootY);
    }

    if (!target || !IsGuestWindowVisibleInternal(target) || !IsGuestWindowEnabledInternal(target))
    {
        return;
    }
    const LONG screenX = messagePosition.x;
    const LONG screenY = messagePosition.y;
    const LPARAM screenPosition = GuestAbi::MakeMouseLParam(
        SignedCoordinateWord(screenX), SignedCoordinateWord(screenY));
    const DWORD hookThread = GetGuestWindowThreadId(target, nullptr);
    const DWORD wheelData = static_cast<DWORD>(
        static_cast<WORD>(point->Properties->MouseWheelDelta)) << 16;
    GuestMouseLowLevelHook lowLevel{};
    lowLevel.point.x = screenX;
    lowLevel.point.y = screenY;
    lowLevel.mouseData = wheelData;
    lowLevel.time = BridgeGetTickCount();
    if (DispatchGuestHook(WH_MOUSE_LL, HC_ACTION, GuestAbi::WmMouseWheel,
        reinterpret_cast<LPARAM>(&lowLevel), hookThread) != 0)
        return;

    struct MouseHookStructExAbi
    {
        GuestMouseHook base;
        DWORD mouseData;
    } hook{};
    hook.base.point.x = screenX;
    hook.base.point.y = screenY;
    hook.base.window = target;
    hook.base.hitTestCode = GuestAbi::HtClient;
    hook.mouseData = wheelData;
    if (DispatchGuestHook(WH_MOUSE, HC_ACTION, GuestAbi::WmMouseWheel,
        reinterpret_cast<LPARAM>(&hook), hookThread) != 0)
        return;
    const WPARAM wParam = MouseKeyState(point->Properties) |
        static_cast<WPARAM>(wheelData);
    // WM_MOUSEWHEEL is one of the mouse messages whose lParam is expressed in
    // screen coordinates, including when the target is a child window.
    PostGuestMessage(target, GuestAbi::WmMouseWheel, wParam, screenPosition, nullptr,
        QS_MOUSEBUTTON, &messagePosition);
    }
    catch (Exception^ error)
    {
        RuntimeDiagnostics::Record(L"INPUT: CoreWindow wheel event was rejected (HRESULT " +
            std::to_wstring(static_cast<unsigned long>(error->HResult)) + L").");
    }
    catch (...)
    {
        RuntimeDiagnostics::Record(L"INPUT: CoreWindow wheel event raised an unknown exception.");
    }
}

void GuestWindowManager::HandleKey(KeyEventArgs^ args, UINT message)
{
    if (!m_active.load() || !m_inputEnabled.load() || !args)
    {
        return;
    }
    const WPARAM key = static_cast<WPARAM>(args->VirtualKey);
    const auto keyStatus = args->KeyStatus;
    const UINT scan = HotKeyScan(keyStatus);
    if (message == GuestAbi::WmKeyDown || m_suppressedHotKeyScan.load() == scan)
        m_suppressedHotKeyScan.store(NoHotKeyScan);
    const UINT repeatCount = (std::max)(1u,
        (std::min)(static_cast<UINT>(keyStatus.RepeatCount), 0xffffu));
    ULONG_PTR keyData = repeatCount |
        ((static_cast<ULONG_PTR>(keyStatus.ScanCode) & 0xffu) << 16);
    if (keyStatus.IsExtendedKey) keyData |= 1ull << 24;
    if (keyStatus.IsMenuKeyDown) keyData |= 1ull << 29;
    if (keyStatus.WasKeyDown) keyData |= 1ull << 30;
    if (message == GuestAbi::WmKeyUp || keyStatus.IsKeyReleased)
        keyData |= 1ull << 31;
    MouseInput().UpdateKeyState(static_cast<int>(key),
        message == GuestAbi::WmKeyDown, keyStatus.ScanCode,
        keyStatus.IsExtendedKey);
    HWND hookTarget = reinterpret_cast<HWND>(m_focusWindow.load());
    if (!hookTarget) hookTarget = reinterpret_cast<HWND>(m_foregroundWindow.load());
    const DWORD hookThread = hookTarget
        ? GetGuestWindowThreadId(hookTarget, nullptr)
        : BridgeGetCurrentThreadId();
    GuestKeyboardLowLevelHook lowLevel{};
    lowLevel.virtualKey = static_cast<DWORD>(key);
    lowLevel.scanCode = keyStatus.ScanCode;
    if (keyStatus.IsExtendedKey) lowLevel.flags |= GuestLowLevelKeyExtended;
    if (keyStatus.IsMenuKeyDown) lowLevel.flags |= GuestLowLevelKeyAltDown;
    if (message == GuestAbi::WmKeyUp || keyStatus.IsKeyReleased)
        lowLevel.flags |= GuestLowLevelKeyUp;
    lowLevel.time = BridgeGetTickCount();
    if (DispatchGuestHook(WH_KEYBOARD_LL, HC_ACTION, message,
        reinterpret_cast<LPARAM>(&lowLevel), hookThread) != 0 ||
        DispatchGuestHook(WH_KEYBOARD, HC_ACTION, key,
            static_cast<LPARAM>(keyData), hookThread) != 0)
        return;
    if (message == GuestAbi::WmKeyDown)
    {
        if (PostMatchingHotKey(static_cast<UINT>(key), keyStatus.WasKeyDown, keyStatus.IsMenuKeyDown))
        {
            m_suppressedHotKeyScan.store(scan);
            args->Handled = true;
            return;
        }
        PopupMenuSession popup;
        {
            std::lock_guard<std::mutex> guard(m_popupMenuLock);
            popup = m_popupMenu;
        }
        if (popup.open)
        {
            if (popup.menuBar && args->KeyStatus.IsMenuKeyDown && key >= L'0' && key <= L'Z')
            {
                const wchar_t wanted = static_cast<wchar_t>(towupper(static_cast<wchar_t>(key)));
                const std::vector<GuestMenuVisualItem> bar = GetGuestMenuBarItems(popup.root);
                for (size_t index = 0; index < bar.size(); ++index)
                {
                    if (MenuMnemonic(bar[index].text) != wanted || !bar[index].subMenu ||
                        IsMenuItemDisabled(bar[index])) continue;
                    if (static_cast<int>(index) != popup.topMenuIndex)
                    {
                        int x = 8;
                        for (size_t before = 0; before < index; ++before)
                            x = SaturatingAdd(x, MenuBarItemWidth(bar[before]));
                        HandleGuestMenuPointer(popup.root, x + 1, 1, GuestAbi::WmLButtonDown);
                    }
                    return;
                }
            }
            bool repaint = false;
            bool close = false;
            bool activate = false;
            bool switchTop = false;
            int switchDirection = 0;
            UINT command = 0;
            HMENU openedChild = nullptr;
            HMENU closedChild = nullptr;
            int openedFrom = -1;
            int openedLevel = -1;
            {
                std::lock_guard<std::mutex> guard(m_popupMenuLock);
                if (!m_popupMenu.open || m_popupMenu.levels.empty()) return;
                PopupMenuLevel& level = m_popupMenu.levels.back();
                std::vector<GuestMenuVisualItem> items = GetGuestMenuItems(level.menu);
                const auto selectable = [&items](int index)
                {
                    return index >= 0 && static_cast<size_t>(index) < items.size() &&
                        !IsMenuItemSeparator(items[static_cast<size_t>(index)]) &&
                        !IsMenuItemDisabled(items[static_cast<size_t>(index)]);
                };
                const auto nextSelectable = [&items, &selectable](int current, int direction)
                {
                    if (items.empty()) return -1;
                    for (size_t count = 0; count < items.size(); ++count)
                    {
                        current = (current + direction + static_cast<int>(items.size())) %
                            static_cast<int>(items.size());
                        if (selectable(current)) return current;
                    }
                    return -1;
                };
                if (key == GuestAbi::VkEscape)
                {
                    if (m_popupMenu.levels.size() > 1)
                    {
                        closedChild = m_popupMenu.levels.back().menu;
                        m_popupMenu.levels.pop_back();
                        repaint = true;
                    }
                    else close = true;
                }
                else if (key == GuestAbi::VkDown || key == GuestAbi::VkUp)
                {
                    level.hotItem = nextSelectable(level.hotItem,
                        key == GuestAbi::VkDown ? 1 : -1);
                    if (level.hotItem >= 0)
                        m_popupMenu.levels.resize(m_popupMenu.levels.size());
                    repaint = true;
                }
                else if (key == GuestAbi::VkLeft)
                {
                    if (m_popupMenu.levels.size() > 1)
                    {
                        closedChild = m_popupMenu.levels.back().menu;
                        m_popupMenu.levels.pop_back();
                        repaint = true;
                    }
                    else if (m_popupMenu.menuBar)
                    {
                        switchTop = true;
                        switchDirection = -1;
                    }
                }
                else if (key == GuestAbi::VkRight || key == GuestAbi::VkReturn)
                {
                    if (!selectable(level.hotItem))
                        level.hotItem = nextSelectable(-1, 1);
                    if (selectable(level.hotItem))
                    {
                        const GuestMenuVisualItem& item = items[static_cast<size_t>(level.hotItem)];
                        if (item.subMenu)
                        {
                            openedChild = item.subMenu;
                            openedFrom = level.hotItem;
                            openedLevel = static_cast<int>(m_popupMenu.levels.size() - 1);
                        }
                        else if (key == GuestAbi::VkReturn && item.identifier)
                        {
                            command = item.identifier;
                            activate = true;
                        }
                        else if (key == GuestAbi::VkRight && m_popupMenu.menuBar &&
                            m_popupMenu.levels.size() == 1)
                        {
                            switchTop = true;
                            switchDirection = 1;
                        }
                    }
                    else if (key == GuestAbi::VkRight && m_popupMenu.menuBar)
                    {
                        switchTop = true;
                        switchDirection = 1;
                    }
                }
                else if (key >= L'0' && key <= L'Z')
                {
                    const wchar_t wanted = static_cast<wchar_t>(towupper(static_cast<wchar_t>(key)));
                    for (size_t index = 0; index < items.size(); ++index)
                    {
                        if (MenuMnemonic(items[index].text) != wanted || !selectable(static_cast<int>(index)))
                            continue;
                        level.hotItem = static_cast<int>(index);
                        if (items[index].subMenu)
                        {
                            openedChild = items[index].subMenu;
                            openedFrom = static_cast<int>(index);
                            openedLevel = static_cast<int>(m_popupMenu.levels.size() - 1);
                        }
                        else
                        {
                            command = items[index].identifier;
                            activate = command != 0;
                        }
                        repaint = true;
                        break;
                    }
                }
                if (close || activate)
                {
                    m_popupMenu.selectedCommand = activate ? command : 0;
                    m_popupMenu.open = false;
                    popup = m_popupMenu;
                }
            }

            if (closedChild)
                SendGuestMessage(popup.owner, GuestAbi::WmUninitMenuPopup,
                    reinterpret_cast<WPARAM>(closedChild), 0, nullptr);

            if (repaint && !close && !activate)
            {
                HMENU selectedMenu = nullptr;
                int selectedIndex = -1;
                {
                    std::lock_guard<std::mutex> guard(m_popupMenuLock);
                    if (m_popupMenu.open && !m_popupMenu.levels.empty())
                    {
                        selectedMenu = m_popupMenu.levels.back().menu;
                        selectedIndex = m_popupMenu.levels.back().hotItem;
                    }
                }
                const std::vector<GuestMenuVisualItem> selectedItems =
                    GetGuestMenuItems(selectedMenu);
                if (selectedIndex >= 0 && static_cast<size_t>(selectedIndex) < selectedItems.size())
                {
                    const GuestMenuVisualItem& selectedItem =
                        selectedItems[static_cast<size_t>(selectedIndex)];
                    const UINT selectedValue = selectedItem.subMenu
                        ? static_cast<UINT>(selectedIndex) : selectedItem.identifier;
                    SendGuestMessage(popup.owner, GuestAbi::WmMenuSelect,
                        GuestAbi::MakeCommandWParam(static_cast<WORD>(selectedValue),
                            static_cast<WORD>(MenuSelectFlags(selectedItem, false))),
                        reinterpret_cast<LPARAM>(selectedMenu), nullptr);
                }
            }

            if (switchTop)
            {
                const std::vector<GuestMenuVisualItem> bar = GetGuestMenuBarItems(popup.root);
                if (!bar.empty())
                {
                    int candidate = popup.topMenuIndex;
                    for (size_t count = 0; count < bar.size(); ++count)
                    {
                        candidate = (candidate + switchDirection + static_cast<int>(bar.size())) %
                            static_cast<int>(bar.size());
                        if (bar[static_cast<size_t>(candidate)].subMenu &&
                            !IsMenuItemDisabled(bar[static_cast<size_t>(candidate)])) break;
                    }
                    int x = 8;
                    for (int index = 0; index < candidate; ++index)
                        x = SaturatingAdd(x, MenuBarItemWidth(bar[static_cast<size_t>(index)]));
                    HandleGuestMenuPointer(popup.root, x + 1, 1, GuestAbi::WmLButtonDown);
                }
                return;
            }
            if (openedChild)
            {
                SendGuestMessage(popup.owner, GuestAbi::WmInitMenuPopup,
                    reinterpret_cast<WPARAM>(openedChild),
                    GuestAbi::MakeCommandWParam(static_cast<WORD>(openedFrom), 0), nullptr);
                const std::vector<GuestMenuVisualItem> childItems = GetGuestMenuItems(openedChild);
                std::lock_guard<std::mutex> guard(m_popupMenuLock);
                if (m_popupMenu.open && openedLevel >= 0 &&
                    static_cast<size_t>(openedLevel) < m_popupMenu.levels.size() && !childItems.empty())
                {
                    const PopupMenuLevel parent = m_popupMenu.levels[static_cast<size_t>(openedLevel)];
                    const std::vector<GuestMenuVisualItem> parentItems = GetGuestMenuItems(parent.menu);
                    const int childWidth = PopupMenuWidth(childItems);
                    int childLeft = parent.left + PopupMenuWidth(parentItems) - 2;
                    int width = 0, height = 0, ignored = 0;
                    HWND ignoredRoot = nullptr;
                    GetGuestSurfaceGeometry(popup.root, &ignoredRoot, &width, &height,
                        &ignored, &ignored, &ignored, &ignored);
                    if (childLeft + childWidth > width) childLeft = (std::max)(0, parent.left - childWidth + 2);
                    const int childTop = (std::max)(0, (std::min)(parent.top +
                        PopupMenuItemTop(parentItems, static_cast<size_t>(openedFrom)),
                        (std::max)(0, height - PopupMenuHeight(childItems))));
                    m_popupMenu.levels.resize(static_cast<size_t>(openedLevel + 1));
                    m_popupMenu.levels.push_back(PopupMenuLevel{
                        openedChild, childLeft, childTop, openedFrom, -1 });
                    repaint = true;
                }
            }
            if (close || activate)
            {
                const auto root = FindWindow(popup.root);
                if (root)
                {
                    std::lock_guard<std::mutex> guard(root->lock);
                    if (!root->destroyed) root->openMenuIndex = -1;
                }
                if (popup.owner)
                {
                    SendGuestMessage(popup.owner, GuestAbi::WmMenuSelect,
                        GuestAbi::MakeCommandWParam(0, 0xffff), 0, nullptr);
                    if (popup.menuBar)
                    {
                        for (auto iterator = popup.levels.rbegin(); iterator != popup.levels.rend(); ++iterator)
                            SendGuestMessage(popup.owner, GuestAbi::WmUninitMenuPopup,
                                reinterpret_cast<WPARAM>(iterator->menu), 0, nullptr);
                        SendGuestMessage(popup.owner, GuestAbi::WmExitMenuLoop, FALSE, 0, nullptr);
                        if (activate && popup.notifyOwner)
                            PostGuestMessage(popup.owner, GuestAbi::WmCommand,
                                GuestAbi::MakeCommandWParam(static_cast<WORD>(command), 0), 0, nullptr);
                    }
                }
                m_popupMenuChanged.notify_all();
            }
            if (repaint || close || activate)
            {
                InvalidateGuestRect(popup.root, nullptr, FALSE, nullptr);
                Present(FindWindow(popup.root));
            }
            return;
        }

        if (key == GuestAbi::VkMenu || key == GuestAbi::VkF10)
        {
            HWND target = reinterpret_cast<HWND>(m_focusWindow.load());
            if (!target) target = reinterpret_cast<HWND>(m_foregroundWindow.load());
            HWND root = nullptr;
            int ignored = 0;
            if (target && GetGuestSurfaceGeometry(target, &root, &ignored, &ignored,
                &ignored, &ignored, &ignored, &ignored))
            {
                const auto bar = GetGuestMenuBarItems(root);
                int x = 8;
                for (const auto& item : bar)
                {
                    if (item.subMenu && !IsMenuItemDisabled(item))
                    {
                        HandleGuestMenuPointer(root, x + 1, 1, GuestAbi::WmLButtonDown);
                        break;
                    }
                    x = SaturatingAdd(x, MenuBarItemWidth(item));
                }
            }
            return;
        }
    }
    HWND target = reinterpret_cast<HWND>(m_focusWindow.load());
    if (!target)
    {
        target = reinterpret_cast<HWND>(m_foregroundWindow.load());
    }
    if (target && IsGuestWindowVisibleInternal(target) && IsGuestWindowEnabledInternal(target))
    {
        PostGuestMessage(target, message, static_cast<WPARAM>(args->VirtualKey),
            static_cast<LPARAM>(keyData), nullptr, QS_KEY);
    }
}

void GuestWindowManager::HandleCharacter(CharacterReceivedEventArgs^ args)
{
    if (!m_active.load() || !m_inputEnabled.load() || !args)
        return;

    if (m_suppressedHotKeyScan.load() == HotKeyScan(args->KeyStatus))
    {
        args->Handled = true;
        return;
    }

    {
        std::lock_guard<std::mutex> guard(m_popupMenuLock);
        if (m_popupMenu.open) return;
    }

    HWND target = reinterpret_cast<HWND>(m_focusWindow.load());
    if (!target) target = reinterpret_cast<HWND>(m_foregroundWindow.load());
    if (!target || !IsGuestWindowVisibleInternal(target) ||
        !IsGuestWindowEnabledInternal(target))
        return;

    const UINT32 codePoint = args->KeyCode;
    if (codePoint == 0 || codePoint > 0x10ffff ||
        (codePoint >= 0xd800 && codePoint <= 0xdfff))
        return;

    if (codePoint <= 0xffff)
    {
        PostGuestMessage(target, GuestAbi::WmChar,
            static_cast<WPARAM>(codePoint), 0, nullptr, QS_KEY);
    }
    else
    {
        const UINT32 scalar = codePoint - 0x10000;
        const wchar_t high = static_cast<wchar_t>(0xd800 + (scalar >> 10));
        const wchar_t low = static_cast<wchar_t>(0xdc00 + (scalar & 0x3ff));
        PostGuestMessage(target, GuestAbi::WmChar, static_cast<WPARAM>(high), 0, nullptr, QS_KEY);
        PostGuestMessage(target, GuestAbi::WmChar, static_cast<WPARAM>(low), 0, nullptr, QS_KEY);
    }
    args->Handled = true;
}

void GuestWindowManager::HandleHostSizeChanged(int width, int height)
{
    width = (std::max)(0, (std::min)(width, 8192));
    height = (std::max)(0, (std::min)(height, 8192));
    if (width <= 0 || height <= 0)
    {
        return;
    }
    const int previousWidth = m_viewportWidth.exchange(width);
    const int previousHeight = m_viewportHeight.exchange(height);
    if (previousWidth == width && previousHeight == height)
    {
        return;
    }
    GuestMetrics::SetCurrentScreenSize(width, height);
    RuntimeDiagnostics::Record(L"VIEWPORT: host panel changed to " +
        std::to_wstring(width) + L"x" + std::to_wstring(height) + L".");

    {
        std::lock_guard<std::mutex> guard(m_screenDcLock);
        if (m_screenDc != MiniGdi::InvalidDc && m_gdi.HasDc(m_screenDc))
        {
            m_screenSurface.Resize(width, height, MiniGdi::OpaqueWhite);
            m_gdi.ResetClip(m_screenDc);
        }
    }

    std::vector<std::shared_ptr<WindowRecord>> roots;
    {
        std::lock_guard<std::mutex> guard(m_windowsLock);
        for (const auto& item : m_windows)
        {
            roots.push_back(item.second);
        }
    }
    for (const auto& root : roots)
    {
        HWND handle = nullptr;
        {
            std::lock_guard<std::mutex> guard(root->lock);
            if (root->destroyed || root->parent || !root->visible ||
                (root->style & GuestAbi::WindowStyleMinimized) ||
                root->owner || root->hostResizeQueued)
                continue;
            handle = root->handle;
            root->hostResizeQueued = true;
        }
        // XAML raises this event on the host UI thread. Move the entire
        // window transaction to the guest thread, including NCCALCSIZE and SIZE.
        if (!QueueAsynchronousSentMessage(handle, 0, 0, 0, nullptr, 0,
            GuestIsmexNotify, nullptr, true))
        {
            std::lock_guard<std::mutex> guard(root->lock);
            root->hostResizeQueued = false;
        }
    }
}

void GuestWindowManager::ResizeGuestWindowToViewport(HWND window)
{
    const auto root = FindWindow(window);
    if (!root) return;
    const POINT origin = ViewportOrigin();

    bool bindWidth = false;
    bool bindHeight = false;
    bool maximized = false;
    int width = 0;
    int height = 0;
    {
        std::lock_guard<std::mutex> guard(root->lock);
        root->hostResizeQueued = false;
        if (root->destroyed || root->parent || root->owner || !root->visible ||
            (root->style & GuestAbi::WindowStyleMinimized))
            return;
        width = m_viewportWidth.load();
        height = m_viewportHeight.load();

        constexpr DWORD PopupWindow = 0x80000000u; // WS_POPUP
        const bool hostedApplication = (root->style & GuestMetrics::WindowStyleThickFrame) != 0 &&
            (root->style & PopupWindow) == 0;
        maximized = (root->style & GuestAbi::WindowStyleMaximized) != 0;
        bindWidth = root->viewportWidthBound || hostedApplication || maximized;
        bindHeight = root->viewportHeightBound || hostedApplication || maximized;
        if (!bindWidth) width = root->surface.Width();
        else width = static_cast<int>((std::max)(1LL, (std::min)(8192LL,
            static_cast<long long>(width) + origin.x - root->bounds.left)));
        if (!bindHeight) height = root->surface.Height();
        else height = static_cast<int>((std::max)(1LL, (std::min)(8192LL,
            static_cast<long long>(height) + origin.y - root->bounds.top)));
        if (!maximized && width == root->surface.Width() && height == root->surface.Height())
            return;
    }

    POINT position{};
    UINT flags = GuestSwpNoZOrder | GuestSwpNoActivate | GuestSwpNoMove;
    if (maximized)
    {
        GuestAbi::MinMaxInfo limits{};
        if (!QueryGuestMinMaxInfo(root, limits)) return;
        position = limits.maxPosition;
        width = SetWindowPosExtent(limits.maxSize.x);
        height = SetWindowPosExtent(limits.maxSize.y);
        {
            std::lock_guard<std::mutex> guard(root->lock);
            if (root->destroyed || !(root->style & GuestAbi::WindowStyleMaximized)) return;
            if (position.x == root->bounds.left && position.y == root->bounds.top &&
                width == root->surface.Width() && height == root->surface.Height()) return;
        }
        flags &= ~GuestSwpNoMove;
    }
    RECT previousClient{};
    GetGuestClientRect(window, &previousClient, nullptr);
    {
        std::lock_guard<std::mutex> guard(root->lock);
        root->clientLayoutFromHost = true;
        root->clientSizeDispatched = false;
    }
    const bool resized = SetGuestWindowPos(window, nullptr, position.x, position.y,
        width, height, flags, nullptr) != FALSE;

    bool sendClientSize = false;
    {
        std::lock_guard<std::mutex> guard(root->lock);
        root->clientLayoutFromHost = false;
        if (!resized || root->destroyed) return;
        if (!(root->style & GuestAbi::WindowStyleMaximized))
        {
            root->viewportWidthBound = bindWidth;
            root->viewportHeightBound = bindHeight;
        }
        sendClientSize = !root->clientSizeDispatched;
        width = root->surface.Width();
        height = root->surface.Height();
    }
    RECT client{};
    if (sendClientSize && GetGuestClientRect(window, &client, nullptr) &&
        (client.right != previousClient.right || client.bottom != previousClient.bottom))
    {
        const UINT state = WindowSizeState(static_cast<DWORD>(
            GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, nullptr)));
        CallWindowProcedure(root, GuestAbi::WmSize, state,
            GuestAbi::MakeMouseLParam(static_cast<WORD>(client.right),
                static_cast<WORD>(client.bottom)));
    }
    RuntimeDiagnostics::Record(L"VIEWPORT: guest root " +
        std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) + L" resized to " +
        std::to_wstring(width) + L"x" + std::to_wstring(height) + L".");
}

void GuestWindowManager::DetachHostEvents()
{
    try
    {
        const auto callbacks = m_inputCallbacks;
        if (callbacks)
        {
            std::lock_guard<std::mutex> guard(callbacks->lock);
            callbacks->owner = nullptr;
        }

        if (!m_eventsAttached.exchange(false))
        {
            return;
        }

        CoreWindow^ coreWindow = m_coreWindow.Get();
        if (!coreWindow)
        {
            return;
        }

        const auto pointerMoved = m_pointerMovedToken;
        const auto pointerPressed = m_pointerPressedToken;
        const auto pointerReleased = m_pointerReleasedToken;
        const auto pointerWheel = m_pointerWheelToken;
        const auto pointerExited = m_pointerExitedToken;
        const auto keyDown = m_keyDownToken;
        const auto keyUp = m_keyUpToken;
        const auto characterReceived = m_characterReceivedToken;
        const auto sizeChanged = m_sizeChangedToken;
        const auto surfaceSizeChanged = m_surfaceSizeChangedToken;
        Panel^ surfaceHost = m_surfaceHost.Get();
        CoreDispatcher^ dispatcher = m_dispatcher.Get();
        if (dispatcher && dispatcher->HasThreadAccess)
        {
            coreWindow->PointerMoved -= pointerMoved;
            coreWindow->PointerPressed -= pointerPressed;
            coreWindow->PointerReleased -= pointerReleased;
            coreWindow->PointerWheelChanged -= pointerWheel;
            coreWindow->PointerExited -= pointerExited;
            coreWindow->KeyDown -= keyDown;
            coreWindow->KeyUp -= keyUp;
            coreWindow->CharacterReceived -= characterReceived;
            coreWindow->SizeChanged -= sizeChanged;
            if (surfaceHost) surfaceHost->SizeChanged -= surfaceSizeChanged;
            return;
        }

        if (dispatcher)
        {
            Platform::Agile<CoreWindow^> agileCoreWindow(coreWindow);
            Platform::Agile<Panel^> agileSurfaceHost(surfaceHost);
            dispatcher->RunAsync(CoreDispatcherPriority::Normal,
                ref new DispatchedHandler([
                    agileCoreWindow,
                    agileSurfaceHost,
                    pointerMoved,
                    pointerPressed,
                    pointerReleased,
                    pointerWheel,
                    pointerExited,
                    keyDown,
                    keyUp,
                    characterReceived,
                    sizeChanged,
                    surfaceSizeChanged]()
            {
                try
                {
                    CoreWindow^ target = agileCoreWindow.Get();
                    if (!target)
                    {
                        return;
                    }
                    target->PointerMoved -= pointerMoved;
                    target->PointerPressed -= pointerPressed;
                    target->PointerReleased -= pointerReleased;
                    target->PointerWheelChanged -= pointerWheel;
                    target->PointerExited -= pointerExited;
                    target->KeyDown -= keyDown;
                    target->KeyUp -= keyUp;
                    target->CharacterReceived -= characterReceived;
                    target->SizeChanged -= sizeChanged;
                    Panel^ panel = agileSurfaceHost.Get();
                    if (panel) panel->SizeChanged -= surfaceSizeChanged;
                }
                catch (...)
                {
                }
            }));
        }
    }
    catch (...)
    {
    }
}

GuestWindowManager* Win32Bridge::Bridge::CurrentGuestWindowManager()
{
    return g_currentGuestWindowManager;
}

LRESULT WINAPI Win32Bridge::Bridge::BridgeBuiltinControlWindowProc(
    HWND window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam)
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    return manager ? manager->DefaultGuestWindowProcedure(window, message, wParam, lParam) : 0;
}

GuestWindowScope::GuestWindowScope(GuestWindowManager* manager, bool manageActivation)
    : m_previous(g_currentGuestWindowManager), m_manageActivation(manageActivation)
{
    g_currentGuestWindowManager = manager;
    if (manager && m_manageActivation)
    {
        manager->Activate();
    }
}

GuestWindowScope::~GuestWindowScope()
{
    if (g_currentGuestWindowManager && m_manageActivation)
    {
        g_currentGuestWindowManager->Deactivate();
    }
    g_currentGuestWindowManager = m_previous;
    if (m_previous && m_manageActivation)
    {
        m_previous->Activate();
    }
}
