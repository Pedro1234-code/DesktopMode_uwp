#pragma once

#include "Bridge\\GuestWin32Abi.h"

#include <condition_variable>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <vector>

namespace Win32Bridge
{
namespace Bridge
{
    // Mirrors GetMessageW's three possible return values without exposing a
    // host message queue to guest code.
    enum class GuestGetMessageResult : int
    {
        Error = -1,
        Quit = 0,
        Message = 1
    };

    struct GuestSentMessage
    {
        ULONG_PTR token;
        bool callback;
    };

    struct GuestMessageWindowFilter
    {
        HWND window = nullptr;
        std::vector<HWND> descendants;
        std::uint64_t revision = 0;
    };

    enum GuestQueuedPaint : UINT
    {
        GuestPaintDirty = 1,
        GuestPaintInternal = 2
    };

    // A queue belongs to one guest UI thread, but producers may safely be the
    // UWP UI thread, input adapters, or background bridge work.  Window
    // procedure dispatch and SendMessage re-entrancy deliberately belong to
    // GuestWindowManager rather than this data structure.
    class GuestMessageQueue final
    {
    public:
        explicit GuestMessageQueue(size_t maximumMessages = 10000);

        GuestMessageQueue(const GuestMessageQueue&) = delete;
        GuestMessageQueue& operator=(const GuestMessageQueue&) = delete;

        // Queues a posted message.  A null HWND represents a thread message.
        // Returns false when the bounded queue is full or has been closed.
        bool Post(HWND hwnd, UINT message, WPARAM wParam = 0, LPARAM lParam = 0,
            UINT queueBits = QS_POSTMESSAGE, POINT position = {}, bool allowDoubleClick = false);
        bool EnqueueSend(GuestSentMessage send);
        bool TakeSend(GuestSentMessage& send);
        void CancelSend(ULONG_PTR token);
        UINT ChangePaint(HWND window, UINT add, UINT clear);
        DWORD GetStatus(UINT mask, bool clearChanges);
        GuestAbi::Message LastRetrieved() const;
        LPARAM MessageExtraInfo() const;
        LPARAM SetMessageExtraInfo(LPARAM value);

        // Timers are low-priority queue work in USER32.  Retain at most one
        // pending WM_TIMER for a given (HWND, id) pair, so a slow guest message
        // loop cannot turn a fast periodic timer into unbounded queue growth.
        // The timer callback ABI is intentionally not surfaced in lParam.
        bool PostTimer(HWND hwnd, UINT_PTR timerId, POINT position);

        // PostQuitMessage records one pending thread-level quit outside the
        // posted-message quota. Once posted work drains, quit bypasses HWND
        // and message-range filtering.
        void PostQuit(int exitCode);

        // Closing wakes blocked Get calls.  They may drain a matching queued
        // message, but return Error once no matching message remains.  Posting
        // is refused until Reset is called.
        void Close();
        bool IsClosed() const;

        // Starts a fresh queue lifetime: discards every pending message,
        // reopens the queue, and wakes blocked waiters.
        void Reset();

        std::uint64_t WindowFilterRevision() const;
        void InvalidateWindowFilters();
        enum class ReadResult { Empty, Closed, Posted, Synthesized, Sent, FilterChanged };
        // When the mask enables sent work, it takes priority and bypasses
        // the window and message-range filters, even without PM_REMOVE.
        ReadResult Read(GuestAbi::Message& message, GuestSentMessage& send,
            const GuestMessageWindowFilter& filter, UINT firstMessage, UINT lastMessage,
            bool wait, bool remove, UINT queueMask, const std::atomic<UINT>& doubleClickTime);

        // Removes every queued message, including WM_QUIT.  Clearing a window
        // leaves thread messages and WM_QUIT intact so closing one guest window
        // cannot silently terminate the UI thread.
        void Clear();
        void ClearForWindow(HWND hwnd);

        size_t Count() const;
        bool WaitForMessage(DWORD milliseconds = INFINITE);

    private:
        struct Entry : GuestAbi::Message
        {
            Entry(const GuestAbi::Message& message, UINT bits)
                : GuestAbi::Message(message), queueBits(bits) {}
            UINT queueBits;
            UINT paintFlags = 0;
            bool timerMaterialized = false;
            bool allowDoubleClick = false;
        };
        using MessageList = std::deque<Entry>;

        static bool Matches(
            const GuestAbi::Message& message,
            const GuestMessageWindowFilter& filter,
            UINT firstMessage,
            UINT lastMessage, UINT deliveredMessage);
        bool TakeSendLocked(GuestSentMessage& send);
        UINT AvailableBitsLocked() const;
        void NotifyNewWork();

        const size_t m_maximumMessages;
        mutable std::mutex m_mutex;
        std::condition_variable m_messageAvailable;
        MessageList m_messages;
        size_t m_postedCount = 0;
        std::optional<GuestAbi::Message> m_quit;
        std::deque<GuestSentMessage> m_sends;
        GuestAbi::Message m_lastRetrieved{};
        GuestAbi::Message m_lastMousePress{};
        LPARAM m_extraInfo = 0;
        UINT m_changedBits = 0;
        std::uint64_t m_windowFilterRevision = 0;
        bool m_closed = false;
    };
}
}
