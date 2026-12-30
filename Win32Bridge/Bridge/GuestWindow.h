#pragma once

#include "Bridge\\GuestMessageQueue.h"
#include "Bridge\\GDI\\MiniGdi.h"
#include "Bridge\\GuestWin32Abi.h"

#include <agile.h>
#include <windows.h>
#include <windows.foundation.h>
#include <windows.ui.core.h>
#include <windows.ui.input.h>
#include <windows.ui.xaml.controls.h>
#include <windows.ui.xaml.media.imaging.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct IDXGISwapChain;

namespace Win32Bridge
{
namespace Bridge
{
    struct GuestPresentationState;
    struct GuestInputCallbackState;
    struct GuestTimerState;
    struct GuestMouseTrackingState;

    struct GuestSwapChainBinding
    {
        std::function<HRESULT(UINT*, UINT*)> clientSize;
        std::function<void()> framePresented;
        std::function<void()> detach;
    };

    // Per-guest USER32 environment. Windows and classes are bridge-owned
    // handles; a guest never obtains a host HWND or desktop window.
    class GuestWindowManager final
    {
    public:
        GuestWindowManager(
            Windows::UI::Core::CoreWindow^ coreWindow,
            Windows::UI::Xaml::Controls::Panel^ surfaceHost);
        ~GuestWindowManager();

        GuestWindowManager(const GuestWindowManager&) = delete;
        GuestWindowManager& operator=(const GuestWindowManager&) = delete;

        void Activate();
        void Deactivate();
        void SetInputEnabled(bool enabled);
        void SetInitialWindowSizeHandler(std::function<void(int, int)> handler);
        HRESULT BindGuestSwapChain(HWND window, IDXGISwapChain* chain, GuestSwapChainBinding* binding);

        ATOM RegisterGuestClass(const GuestAbi::WndClassExW* windowClass, DWORD* win32Error,
            bool unicode = true);
        BOOL IsGuestWindowUnicode(HWND window) const;
        ATOM RegisterGuestClass(const GuestAbi::WndClassW* windowClass, DWORD* win32Error);
        BOOL GetGuestClassInfo(HINSTANCE instance, LPCWSTR className,
            GuestAbi::WndClassExW* windowClass, DWORD* win32Error) const;
        BOOL UnregisterGuestClass(LPCWSTR className, HINSTANCE instance, DWORD* win32Error);
        HWND CreateGuestWindow(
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
            DWORD* win32Error);
        BOOL DestroyGuestWindow(HWND window, DWORD* win32Error);
        HWND GetGuestForegroundWindow() const;
        BOOL SetGuestForegroundWindow(HWND window, bool mouseActivation, DWORD* win32Error);
        HWND GetGuestLastActivePopup(HWND window, DWORD* win32Error) const;
        HWND GetGuestWindowAncestor(HWND window, UINT flags, DWORD* win32Error) const;
        void DiscardFailedProviderProcedures(ULONG_PTR base, size_t size);
        void DestroyGuestWindowsForProcess(
            DWORD processId,
            HWND restoreForeground,
            HWND restoreFocus);
        BOOL ShowGuestWindow(HWND window, int command, DWORD* win32Error);
        BOOL ShowGuestWindowAsync(HWND window, int command, DWORD* win32Error);
        BOOL ShowGuestOwnedPopups(HWND owner, bool show, DWORD* win32Error);
        BOOL GetGuestWindowPlacement(HWND window, GuestAbi::WindowPlacement* placement, DWORD* win32Error) const;
        BOOL SetGuestWindowPlacement(HWND window, const GuestAbi::WindowPlacement& placement, DWORD* win32Error);
        BOOL SetGuestWindowMenuBar(HWND window, BOOL visible, DWORD* win32Error);
        UINT TrackGuestPopupMenu(HMENU menu, UINT flags, int x, int y, HWND owner,
            const RECT* excludeRect, DWORD* win32Error);
        BOOL EndGuestMenu(DWORD* win32Error);
        BOOL GetGuestClientRect(HWND window, LPRECT rect, DWORD* win32Error) const;
        BOOL GetGuestWindowRect(HWND window, LPRECT rect, DWORD* win32Error) const;
        RECT GetGuestViewportRect() const;
        // Reserved below the first allocatable window token. Never pass this
        // handle to host USER32 or create a second DesktopMode surface for it.
        static HWND DesktopHandle() { return reinterpret_cast<HWND>(static_cast<ULONG_PTR>(0x1ffff)); }
        POINT GuestPointerPosition() const;
        UINT GuestDoubleClickTime() const;
        void SetGuestDoubleClickTime(UINT milliseconds);
        BOOL TrackGuestMouseEvent(GuestAbi::TrackMouseEvent& event, DWORD* win32Error);
        BOOL RegisterGuestHotKey(HWND window, int id, UINT modifiers, UINT key, DWORD* win32Error);
        BOOL UnregisterGuestHotKey(HWND window, int id, DWORD* win32Error);
        BOOL GetGuestClientOrigin(HWND window, LPPOINT point, DWORD* win32Error) const;
        BOOL SetGuestWindowText(HWND window, LPCWSTR text, DWORD* win32Error);
        BOOL SetGuestWindowCaption(HWND window, LPCWSTR text, DWORD* win32Error);
        int GetGuestWindowText(HWND window, LPWSTR buffer, int count, DWORD* win32Error) const;
        int GetGuestWindowTextLength(HWND window, DWORD* win32Error) const;
        BOOL IsGuestWindow(HWND window) const;
        BOOL IsGuestWindowVisible(HWND window, DWORD* win32Error) const;
        BOOL IsGuestWindowEnabled(HWND window, DWORD* win32Error) const;
        BOOL EnableGuestWindow(HWND window, BOOL enable, DWORD* win32Error);
        BOOL EnableGuestScrollBar(HWND window, int bar, UINT flags, DWORD* win32Error);
        HWND SetGuestFocus(HWND window, DWORD* win32Error);
        HWND GetGuestFocus(DWORD* win32Error);
        HWND SetGuestCapture(HWND window, DWORD* win32Error);
        BOOL ReleaseGuestCapture(DWORD* win32Error);
        HWND GetGuestCapture(DWORD* win32Error);
        HWND GetGuestParent(HWND window, DWORD* win32Error) const;
        HWND SetGuestParent(HWND window, HWND parent, DWORD* win32Error);
        BOOL IsGuestChild(HWND parent, HWND window) const;
        int GetGuestClassName(HWND window, LPWSTR buffer, int count, DWORD* win32Error) const;
        HWND FindGuestWindowEx(HWND parent, HWND after, LPCWSTR className, LPCWSTR title,
            DWORD* win32Error) const;
        HWND GetGuestWindowRelationship(HWND window, UINT command, DWORD* win32Error) const;
        std::vector<HWND> SnapshotGuestWindows(HWND parent, bool descendants) const;
        HWND ChildGuestWindowFromPoint(HWND parent, POINT point, UINT flags, DWORD* win32Error) const;
        HWND GuestWindowFromPoint(POINT point, DWORD* win32Error) const;
        HWND GetGuestDlgItem(HWND parent, int identifier, DWORD* win32Error) const;
        LONG GetGuestWindowLong(HWND window, int index, DWORD* win32Error) const;
        LONG SetGuestWindowLong(HWND window, int index, LONG value, DWORD* win32Error);
        LONG_PTR GetGuestWindowLongPtr(HWND window, int index, DWORD* win32Error, bool unicode = true) const;
        LONG_PTR SetGuestWindowLongPtr(HWND window, int index, LONG_PTR value, DWORD* win32Error, bool unicode = true);
        LONG GetGuestClassLong(HWND window, int index, DWORD* win32Error) const;
        LONG SetGuestClassLong(HWND window, int index, LONG value, DWORD* win32Error);
        ULONG_PTR GetGuestClassLongPtr(HWND window, int index, DWORD* win32Error) const;
        ULONG_PTR SetGuestClassLongPtr(HWND window, int index, LONG_PTR value, DWORD* win32Error);
        BOOL SetGuestWindowPos(
            HWND window,
            HWND insertAfter,
            int x,
            int y,
            int width,
            int height,
            UINT flags,
            DWORD* win32Error,
            UINT showState = GuestAbi::SizeUnchanged);
        HANDLE BeginGuestDeferWindowPos(int count, DWORD* error);
        HANDLE DeferGuestWindowPos(HANDLE batch, HWND window, HWND after, int x, int y,
            int width, int height, UINT flags, DWORD* error);
        BOOL EndGuestDeferWindowPos(HANDLE batch, DWORD* error);

        // TIMERPROC is accepted for normal SetTimer ABI compatibility but is
        // intentionally never invoked on a host callback thread. Expiry posts
        // one coalesced WM_TIMER (lParam == 0) through the guest queue instead.
        UINT_PTR SetGuestTimer(
            HWND window,
            UINT_PTR timerId,
            UINT elapseMilliseconds,
            GuestAbi::TimerProc timerProcedure,
            DWORD* win32Error);
        BOOL KillGuestTimer(HWND window, UINT_PTR timerId, DWORD* win32Error);

        LRESULT DefaultGuestWindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
        BOOL PostGuestMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
            DWORD* win32Error, UINT queueBits = QS_POSTMESSAGE, const POINT* position = nullptr);
        BOOL PostGuestThreadMessage(DWORD threadId, UINT message, WPARAM wParam,
            LPARAM lParam, DWORD* win32Error);
        LRESULT SendGuestMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam, DWORD* win32Error);
        HRESULT InvokeGuestThreadCallback(DWORD threadId, HRESULT(CALLBACK* procedure)(void*), void* argument);
        BOOL SendGuestMessageTimeout(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
            UINT flags, UINT timeoutMilliseconds, DWORD_PTR* result, DWORD* win32Error);
        BOOL SendGuestNotifyMessage(HWND window, UINT message, WPARAM wParam,
            LPARAM lParam, DWORD* win32Error);
        BOOL SendGuestMessageCallback(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
            void (CALLBACK* callback)(HWND, UINT, ULONG_PTR, LRESULT),
            ULONG_PTR callbackData, DWORD* win32Error);
        DWORD GuestInSendMessageState() const;
        struct GuiThreadInfo
        {
            DWORD cbSize;
            DWORD flags;
            HWND hwndActive, hwndFocus, hwndCapture, hwndMenuOwner, hwndMoveSize, hwndCaret;
            RECT rcCaret;
        };
        bool GetGuestGuiThreadInfo(DWORD thread, GuiThreadInfo& info, DWORD* error);
        bool WindowContextHelpId(HWND window, DWORD& id, bool set, DWORD* error);
        bool CreateGuestCaret(HWND window, HBITMAP bitmap, int width, int height, DWORD* error);
        bool DestroyGuestCaret(DWORD* error);
        bool GuestCaretPosition(POINT& position, bool set, DWORD* error);
        bool ChangeGuestCaretVisibility(HWND window, bool show, DWORD* error);
        UINT GetGuestCaretBlinkTime() const { return m_caretBlinkTime.load(); }
        void SetGuestCaretBlinkTime(UINT milliseconds) { m_caretBlinkTime.store(milliseconds); }
        DWORD GetGuestWindowThreadId(HWND window, DWORD* win32Error, DWORD* processId = nullptr) const;
        void PostGuestQuitMessage(int exitCode);
        void InterruptGuestThreadMessages(DWORD threadId, bool threadExited);
        GuestGetMessageResult GetGuestMessage(GuestAbi::Message* message, HWND filter,
            UINT minimum, UINT maximum, DWORD* win32Error = nullptr);
        bool WaitForGuestMessage(DWORD milliseconds = INFINITE);
        DWORD GetGuestQueueStatus(UINT mask, bool clearChanges);
        std::shared_ptr<GuestMessageQueue> CurrentGuestMessageQueue();
        BOOL PeekGuestMessage(GuestAbi::Message* message, HWND filter,
            UINT minimum, UINT maximum, UINT removeFlags, DWORD* win32Error = nullptr);
        BOOL TranslateGuestMessage(const GuestAbi::Message* message);
        LRESULT DispatchGuestMessage(const GuestAbi::Message* message, DWORD* win32Error);

        BOOL InvalidateGuestRect(HWND window, const RECT* rect, BOOL erase, DWORD* win32Error);
        BOOL InvalidateGuestRegion(HWND window, const MiniGdi::Region& region, BOOL erase, DWORD* win32Error);
        BOOL ValidateGuestRect(HWND window, const RECT* rect, DWORD* win32Error);
        BOOL ValidateGuestRegion(HWND window, const MiniGdi::Region& region, DWORD* win32Error);
        BOOL GetGuestUpdateRect(HWND window, RECT* rect, BOOL erase, DWORD* win32Error);
        BOOL GetGuestUpdateRegion(HWND window, MiniGdi::Region* region, BOOL erase, DWORD* win32Error);
        BOOL GetGuestWindowRegion(HWND window, MiniGdi::Region& region, DWORD* win32Error) const;
        BOOL SetGuestWindowRegion(HWND window, const MiniGdi::Region* region, BOOL redraw, DWORD* win32Error);
        BOOL SetGuestErasePending(HWND window, BOOL pending, DWORD* win32Error);
        BOOL SetGuestInternalPaint(HWND window, BOOL pending, DWORD* win32Error);
        BOOL UpdateGuestWindow(HWND window, DWORD* win32Error);
        HDC BeginGuestPaint(HWND window, GuestAbi::PaintStruct* paint, DWORD* win32Error);
        BOOL EndGuestPaint(HWND window, const GuestAbi::PaintStruct* paint, DWORD* win32Error);
        HDC GetGuestDC(HWND window, DWORD* win32Error);
        int ReleaseGuestDC(HWND window, HDC dc, DWORD* win32Error);

        // The virtual HDC values belong to MiniGdi.  These helpers intentionally
        // expose only opaque integer handles, never host UI resources.
        bool IsGuestDc(HDC dc) const;
        MiniGdi::DcHandle GuestDcHandle(HDC dc) const;
        BOOL GetGuestDcOrigin(HDC dc, LPPOINT origin, DWORD* win32Error) const;

        MiniGdi::GdiContext& Gdi() { return m_gdi; }
        const MiniGdi::GdiContext& Gdi() const { return m_gdi; }

    private:
        friend struct GuestTimerState;

        struct WindowClass;
        struct WindowRecord;
        struct SentMessageRecord;
        struct PopupMenuLevel final
        {
            HMENU menu = nullptr;
            int left = 0;
            int top = 0;
            int parentItem = -1;
            int hotItem = -1;
        };

        struct PopupMenuSession final
        {
            HMENU menu = nullptr;
            HWND owner = nullptr;
            HWND root = nullptr;
            int left = 0;
            int top = 0;
            bool open = false;
            bool menuBar = false;
            bool returnCommand = false;
            bool notifyOwner = true;
            bool allowRightButton = false;
            UINT selectedCommand = 0;
            int topMenuIndex = -1;
            std::vector<PopupMenuLevel> levels;
        };

        std::shared_ptr<WindowRecord> FindWindow(HWND window) const;
        std::shared_ptr<WindowClass> FindClass(LPCWSTR className,
            HINSTANCE instance = nullptr) const;
        void LayoutGuestRebar(HWND rebar);
        bool IsGuestWindowVisibleInternal(HWND window, bool includeMinimized = false) const;
        bool IsGuestWindowEnabledInternal(HWND window) const;
        bool IsGuestWindowDescendantOrSelf(HWND candidate, HWND ancestor) const;
        bool InvalidGuestRelationshipLocked(HWND window, HWND target) const;
        HWND SetGuestOwner(HWND window, HWND owner, DWORD* win32Error);
        void CancelGuestTimersForWindow(HWND window);
        void StopGuestTimers();
        bool PostGuestTimerMessage(HWND window, UINT_PTR timerId);
        void ClearGuestForegroundForSubtree(HWND window);
        void ClearGuestFocusForSubtree(HWND window);
        void ClearGuestCapture(HWND window, HWND replacement = nullptr);
        void ClearGuestCaptureForSubtree(HWND window, HWND replacement = nullptr);
        bool GetGuestSurfaceGeometry(
            HWND window,
            HWND* rootWindow,
            int* rootWidth,
            int* rootHeight,
            int* targetWidth,
            int* targetHeight,
            int* targetLeft,
            int* targetTop) const;
        HWND HitTestGuestWindow(HWND rootWindow, int rootX, int rootY) const;
        MiniGdi::Region VisibleRegionForWindow(HWND window, bool clipChildren) const;
        void ReorderGuestWindow(HWND window, HWND insertAfter);
        bool HandleGuestMenuPointer(HWND rootWindow, int rootX, int rootY, UINT message);
        LRESULT CallWindowProcedure(const std::shared_ptr<WindowRecord>& window, UINT message, WPARAM wParam, LPARAM lParam);
        bool NotifyGuestWindowDestruction(const std::shared_ptr<WindowRecord>& window,
            std::vector<std::shared_ptr<WindowRecord>>& finalization);
        void FinalizeGuestWindowDestruction(const std::shared_ptr<WindowRecord>& window);
        bool QueryGuestMinMaxInfo(const std::shared_ptr<WindowRecord>& window, GuestAbi::MinMaxInfo& info);
        LRESULT BuiltinControlProcedure(const std::shared_ptr<WindowRecord>& window, UINT message, WPARAM wParam, LPARAM lParam);
        void RequestListViewText(const std::shared_ptr<WindowRecord>& window, int item, int subItem,
            std::uint64_t callbackId, std::wstring& text);
        void StoreListViewText(const std::shared_ptr<WindowRecord>& window, size_t item, size_t subItem,
            std::uint64_t callbackId, const std::wstring& text);
        HWND EnsureListViewHeader(const std::shared_ptr<WindowRecord>& window);
        void SyncListViewHeader(const std::shared_ptr<WindowRecord>& window, bool layout = false);
        int MeasureControlText(const std::shared_ptr<WindowRecord>& window, const std::wstring& text);
        bool SetListViewColumnWidth(const std::shared_ptr<WindowRecord>& window, int column, int requested);
        LRESULT DefaultNonClientProcedure(const std::shared_ptr<WindowRecord>& window, UINT message, WPARAM wParam, LPARAM lParam);
        void ApplyOwnedPopupVisibility(const std::shared_ptr<WindowRecord>& window, WPARAM show, LPARAM reason);
        bool EraseGuestBackground(const std::shared_ptr<WindowRecord>& window, HDC dc, const RECT& rect);
        void PostPaint(const std::shared_ptr<WindowRecord>& window, const RECT* rect = nullptr, BOOL erase = TRUE);
        void PostPaintRegion(const std::shared_ptr<WindowRecord>& window, const MiniGdi::Region& region, BOOL erase);
        UINT ChangeQueuedPaintLocked(const WindowRecord& window, UINT add, UINT clear);
        void Present(const std::shared_ptr<WindowRecord>& window);
        // Leaf SEH gateways for CoreWindow delegates. The UI dispatcher must
        // never receive a guest/bridge structured exception directly.
        static DWORD InvokePointerInput(GuestWindowManager* manager, Windows::UI::Core::PointerEventArgs^ args, UINT message);
        static DWORD InvokeWheelInput(GuestWindowManager* manager, Windows::UI::Core::PointerEventArgs^ args);
        static DWORD InvokeKeyInput(GuestWindowManager* manager, Windows::UI::Core::KeyEventArgs^ args, UINT message);
        static DWORD InvokeCharacterInput(GuestWindowManager* manager, Windows::UI::Core::CharacterReceivedEventArgs^ args);
        static void InvokePointerInputThunk(void* context);
        static void InvokeWheelInputThunk(void* context);
        static void InvokeKeyInputThunk(void* context);
        static void InvokeCharacterInputThunk(void* context);
        void HandlePointer(Windows::UI::Core::PointerEventArgs^ args, UINT message);
        void HandleWheel(Windows::UI::Core::PointerEventArgs^ args);
        void HandleKey(Windows::UI::Core::KeyEventArgs^ args, UINT message);
        void HandleCharacter(Windows::UI::Core::CharacterReceivedEventArgs^ args);
        void HandleHostSizeChanged(int width, int height);
        POINT ViewportOrigin() const;
        void RecordGuestPointerPosition(POINT position);
        POINT UpdateGuestPointerPosition(Windows::Foundation::Point hostPosition);
        void UpdateTrackedPointer(HWND window, LRESULT hit, WPARAM keys, POINT screen, POINT client);
        void ClearTrackedPointer(HWND window = nullptr);
        bool PostMatchingHotKey(UINT key, bool repeated, bool altDown);
        void RemoveGuestHotKeys(HWND window, DWORD thread);
        void ResizeGuestWindowToViewport(HWND window);
        void DetachHostEvents();

        Platform::Agile<Windows::UI::Core::CoreWindow^> m_coreWindow;
        Platform::Agile<Windows::UI::Core::CoreDispatcher^> m_dispatcher;
        Platform::Agile<Windows::UI::Xaml::Controls::Panel^> m_surfaceHost;
        Platform::Agile<Windows::UI::Xaml::Controls::Image^> m_surfaceImage;
        std::shared_ptr<GuestPresentationState> m_presentation;
        // Present can be requested concurrently by the guest message thread
        // and the CoreWindow input thread (notably while opening submenus).
        // MiniGDI DC creation and the software frame snapshot are one atomic
        // composition operation.
        std::mutex m_compositionLock;
        struct DeferredWindowLayout
        {
            struct Entry { HWND window; HWND after; int x, y, width, height; UINT flags; };
            HWND parent = nullptr;
            std::vector<Entry> entries;
        };
        DWORD ValidateDeferredWindowPosition(const DeferredWindowLayout::Entry& entry, HWND& parent) const;
        void EndDeferredLayoutPresentation();
        std::mutex m_deferredWindowLayoutLock;
        std::unordered_map<HANDLE, DeferredWindowLayout> m_deferredWindowLayouts;
        std::mutex m_layoutPresentationLock;
        unsigned m_layoutPresentationDepth = 0;
        std::shared_ptr<WindowRecord> m_pendingLayoutPresentation;
        std::shared_ptr<GuestInputCallbackState> m_inputCallbacks;
        std::shared_ptr<GuestTimerState> m_timers;
        std::shared_ptr<GuestMouseTrackingState> m_mouseTracking;
        Windows::Foundation::EventRegistrationToken m_pointerMovedToken{};
        Windows::Foundation::EventRegistrationToken m_pointerPressedToken{};
        Windows::Foundation::EventRegistrationToken m_pointerReleasedToken{};
        Windows::Foundation::EventRegistrationToken m_pointerWheelToken{};
        Windows::Foundation::EventRegistrationToken m_pointerExitedToken{};
        Windows::Foundation::EventRegistrationToken m_keyDownToken{};
        Windows::Foundation::EventRegistrationToken m_keyUpToken{};
        Windows::Foundation::EventRegistrationToken m_characterReceivedToken{};
        Windows::Foundation::EventRegistrationToken m_sizeChangedToken{};
        Windows::Foundation::EventRegistrationToken m_surfaceSizeChangedToken{};
        std::atomic<int> m_viewportWidth{ 800 };
        std::atomic<int> m_viewportHeight{ 480 };

        mutable std::mutex m_classesLock;
        std::unordered_map<std::wstring, std::shared_ptr<WindowClass>> m_classes;
        std::unordered_map<ATOM, std::shared_ptr<WindowClass>> m_classesByAtom;
        ATOM m_nextAtom = 0xC000;

        mutable std::mutex m_windowsLock;
        std::unordered_map<ULONG_PTR, std::shared_ptr<WindowRecord>> m_windows;
        ULONG_PTR m_nextWindow = 0x20000;
        std::atomic<std::int64_t> m_nextZOrder{ 1 };
        std::int64_t m_nextChildBottomZOrder = -1;
        std::atomic<ULONG_PTR> m_foregroundWindow{ 0 };
        std::atomic<ULONG_PTR> m_focusWindow{ 0 };
        std::atomic<ULONG_PTR> m_captureWindow{ 0 };
        struct GuestCaret
        {
            HWND window = nullptr;
            POINT position{};
            SIZE size{};
            int visibility = -1;
            bool gray = false;
            std::shared_ptr<const MiniGdi::Surface> bitmap;
        };
        void ClearGuestCaret(HWND window, DWORD thread);
        std::mutex m_caretLock;
        std::unordered_map<DWORD, GuestCaret> m_carets;
        std::atomic<UINT> m_caretBlinkTime{530};
        std::atomic<std::uint64_t> m_guestPointerPosition{ 0 };
        std::atomic<UINT> m_doubleClickTime{ GuestAbi::DefaultDoubleClickTime };
        struct GuestHotKey
        {
            HWND window;
            DWORD thread;
            int id;
            UINT modifiers;
            UINT key;
            std::weak_ptr<GuestMessageQueue> queue;
        };
        std::mutex m_hotKeyLock;
        std::vector<GuestHotKey> m_hotKeys;
        static constexpr UINT NoHotKeyScan = 0xffffffffu;
        std::atomic<UINT> m_suppressedHotKeyScan{ NoHotKeyScan };
        std::mutex m_popupMenuLock;
        std::condition_variable m_popupMenuChanged;
        PopupMenuSession m_popupMenu;
        std::atomic<bool> m_active{ false };
        std::atomic<bool> m_inputEnabled{ true };
        std::atomic<bool> m_eventsAttached{ false };

        std::shared_ptr<GuestMessageQueue> MessageQueueForThread(
            DWORD threadId, bool create);
        void InvalidateGuestMessageWindowFilters();
        GuestMessageQueue::ReadResult ReadGuestMessage(GuestAbi::Message& message,
            HWND filter, UINT minimum, UINT maximum, bool wait, UINT flags, DWORD* win32Error);
        mutable std::mutex m_messageQueuesLock;
        std::unordered_map<DWORD, std::shared_ptr<GuestMessageQueue>> m_messageQueues;
        bool DispatchOneSentMessage(DWORD threadId);
        void DispatchSentWork(const GuestSentMessage& work);
        void DispatchSentMessageToken(ULONG_PTR token);
        void DispatchSentCallbackToken(ULONG_PTR token);
        BOOL QueueAsynchronousSentMessage(HWND window, UINT message, WPARAM wParam,
            LPARAM lParam, void (CALLBACK* callback)(HWND, UINT, ULONG_PTR, LRESULT),
            ULONG_PTR callbackData, DWORD sendState, DWORD* win32Error,
            bool hostResize = false, const GuestAbi::WindowPlacement* placement = nullptr,
            std::optional<int> showCommand = std::nullopt);
        mutable std::mutex m_sentMessagesLock;
        std::unordered_map<ULONG_PTR, std::shared_ptr<SentMessageRecord>> m_sentMessages;
        ULONG_PTR m_nextSentMessage = 1;
        mutable std::mutex m_inSendStateLock;
        std::unordered_map<DWORD, std::vector<DWORD>> m_inSendState;
        MiniGdi::GdiContext m_gdi;
        // GetDC(NULL) is a real screen DC in Win32 and is commonly requested
        // before the first HWND exists for font and device-capability probes.
        // Keep one bridge-owned surface/DC for that process-wide role.
        std::mutex m_screenDcLock;
        MiniGdi::Surface m_screenSurface;
        MiniGdi::DcHandle m_screenDc = MiniGdi::InvalidDc;
    };

    GuestWindowManager* CurrentGuestWindowManager();

    // Returned as the previous GWLP_WNDPROC when guest code subclasses one of
    // the bridge's stock controls. Calling it through CallWindowProcW routes
    // back to the control's default virtual behavior.
    LRESULT WINAPI BridgeBuiltinControlWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    GuestAbi::WndProc DecodeGuestWindowProcedure(GuestAbi::WndProc procedure, bool& unicode);
    LRESULT InvokeGuestAnsiWindowProcedure(GuestAbi::WndProc procedure, HWND window, UINT message,
        WPARAM wParam, LPARAM lParam, DWORD* exception);

    class GuestWindowScope final
    {
    public:
        explicit GuestWindowScope(GuestWindowManager* manager, bool manageActivation = true);
        ~GuestWindowScope();

        GuestWindowScope(const GuestWindowScope&) = delete;
        GuestWindowScope& operator=(const GuestWindowScope&) = delete;

    private:
        GuestWindowManager* m_previous;
        bool m_manageActivation;
    };
}
}
