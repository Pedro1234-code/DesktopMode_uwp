#include "pch.h"
#include "Bridge\\GuestMessageQueue.h"
#include "Bridge/GuestKernel.h"
#include "Bridge/GuestMetrics.h"

#include <algorithm>
#include <functional>
#include <iterator>

using namespace Win32Bridge::Bridge;

namespace
{
    constexpr UINT QuitQueueBits = QS_POSTMESSAGE | QS_ALLPOSTMESSAGE;

    unsigned MessagePriority(UINT queueBits)
    {
        if (queueBits & (QS_POSTMESSAGE | QS_HOTKEY)) return 0;
        if (queueBits & QS_PAINT) return 2;
        if (queueBits & QS_TIMER) return 3;
        return 1; // Keyboard, mouse and other input.
    }

    bool IsMouseButtonDown(UINT message)
    {
        using namespace GuestAbi;
        switch (message)
        {
        case WmLButtonDown:
        case WmRButtonDown:
        case WmMButtonDown:
        case WmXButtonDown:
        case WmNcLButtonDown:
        case WmNcRButtonDown:
        case WmNcMButtonDown:
        case WmNcXButtonDown:
            return true;
        default:
            return false;
        }
    }

    bool IsDoubleClick(const GuestAbi::Message& press, const GuestAbi::Message& previous, UINT interval)
    {
        using namespace GuestAbi;
        if (press.hwnd != previous.hwnd || press.message != previous.message ||
            press.time - previous.time >= interval)
            return false;
        if ((press.message == WmXButtonDown || press.message == WmNcXButtonDown) &&
            HIWORD(press.wParam) != HIWORD(previous.wParam))
            return false;
        const auto x = static_cast<std::int64_t>(press.pt.x) - previous.pt.x;
        const auto y = static_cast<std::int64_t>(press.pt.y) - previous.pt.y;
        constexpr int halfExtent = GuestMetrics::DoubleClickExtent / 2;
        return x > -halfExtent && x < halfExtent && y > -halfExtent && y < halfExtent;
    }

    HWND ThreadMessagesOnlyFilter()
    {
        // GetMessage/PeekMessage use (HWND)-1 to request thread messages
        // only.  Keep that convention inside the emulated queue as well.
        return reinterpret_cast<HWND>(static_cast<LONG_PTR>(-1));
    }
}

GuestMessageQueue::GuestMessageQueue(size_t maximumMessages)
    : m_maximumMessages(maximumMessages == 0 ? 1 : maximumMessages)
{
}

bool GuestMessageQueue::Post(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
    UINT queueBits, POINT position, bool allowDoubleClick)
{
    GuestAbi::Message posted = {};
    posted.hwnd = hwnd;
    posted.message = message;
    posted.wParam = wParam;
    posted.lParam = lParam;
    posted.time = ::GetTickCount();
    posted.pt = position;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool isPostedMessage = (queueBits & QS_POSTMESSAGE) != 0;
        const size_t count = isPostedMessage ? m_postedCount : m_messages.size() - m_postedCount;
        if (m_closed || count >= m_maximumMessages)
        {
            return false;
        }

        if (isPostedMessage) queueBits |= QS_ALLPOSTMESSAGE;
        if (queueBits & QS_HOTKEY)
            m_messages.emplace_front(posted, queueBits);
        else
        {
            m_messages.emplace_back(posted, queueBits);
            m_messages.back().allowDoubleClick = allowDoubleClick;
        }
        if (isPostedMessage) ++m_postedCount;
        m_changedBits |= queueBits;
    }

    NotifyNewWork();
    return true;
}

UINT GuestMessageQueue::ChangePaint(HWND window, UINT add, UINT clear)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_closed) return 0;
    const auto found = std::find_if(m_messages.begin(), m_messages.end(),
        [window](const Entry& entry)
        {
            return entry.hwnd == window && entry.paintFlags != 0;
        });
    const UINT previous = found == m_messages.end() ? 0 : found->paintFlags;
    const UINT flags = (previous & ~clear) | add;
    if (flags == previous) return previous;

    if (found == m_messages.end())
    {
        // Synthesized paint has one entry per dirty window and consumes
        // no posted-message slots.
        GuestAbi::Message paint{};
        paint.hwnd = window;
        paint.message = GuestAbi::WmPaint;
        paint.time = ::GetTickCount();
        m_messages.emplace_back(paint, QS_PAINT);
        m_messages.back().paintFlags = flags;
    }
    else if (!flags)
        m_messages.erase(found);
    else
        found->paintFlags = flags;

    if (flags & ~previous)
    {
        m_changedBits |= QS_PAINT;
        lock.unlock();
        NotifyNewWork();
    }
    return previous;
}

bool GuestMessageQueue::EnqueueSend(GuestSentMessage send)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return false;
        m_sends.push_back(send);
        m_changedBits |= QS_SENDMESSAGE;
    }
    NotifyNewWork();
    return true;
}

bool GuestMessageQueue::TakeSend(GuestSentMessage& send)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return TakeSendLocked(send);
}

void GuestMessageQueue::CancelSend(ULONG_PTR token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = std::find_if(m_sends.begin(), m_sends.end(),
        [token](const GuestSentMessage& send) { return send.token == token; });
    if (found != m_sends.end()) m_sends.erase(found);
}

bool GuestMessageQueue::TakeSendLocked(GuestSentMessage& send)
{
    if (m_closed || m_sends.empty()) return false;
    send = m_sends.front();
    m_sends.pop_front();
    return true;
}

bool GuestMessageQueue::PostTimer(HWND hwnd, UINT_PTR timerId, POINT position)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed)
        {
            return false;
        }

        const auto existing = std::find_if(
            m_messages.begin(),
            m_messages.end(),
            [hwnd, timerId](const Entry& message)
            {
                return (message.queueBits & QS_TIMER) && message.hwnd == hwnd &&
                    message.wParam == static_cast<WPARAM>(timerId);
            });
        if (existing != m_messages.end())
        {
            // A queued timer notification already represents this timer's
            // next turn. Treat it as accepted without adding another entry.
            return true;
        }

        if (m_messages.size() - m_postedCount >= m_maximumMessages) return false;
        GuestAbi::Message timer = {};
        timer.hwnd = hwnd;
        timer.message = GuestAbi::WmTimer;
        timer.wParam = static_cast<WPARAM>(timerId);
        timer.time = ::GetTickCount();
        timer.pt = position;
        m_messages.emplace_back(timer, QS_TIMER);
        m_changedBits |= QS_TIMER;
    }

    NotifyNewWork();
    return true;
}

void GuestMessageQueue::PostQuit(int exitCode)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return;
        GuestAbi::Message quit{};
        quit.message = GuestAbi::WmQuit;
        quit.wParam = static_cast<WPARAM>(exitCode);
        m_quit = quit;
        m_changedBits |= QuitQueueBits;
    }
    NotifyNewWork();
}

void GuestMessageQueue::NotifyNewWork()
{
    // Mixed waits examine this queue with the object dispatcher locked.
    // Producers must release the queue mutex before waking that dispatcher.
    m_messageAvailable.notify_all();
    GuestKernelContext::NotifyDispatcherWaiters();
}

void GuestMessageQueue::Close()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_closed = true;
    }
    m_messageAvailable.notify_all();
}

bool GuestMessageQueue::IsClosed() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_closed;
}

void GuestMessageQueue::Reset()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_messages.clear();
        m_postedCount = 0;
        m_quit.reset();
        m_sends.clear();
        m_lastRetrieved = {};
        m_lastMousePress = {};
        m_extraInfo = 0;
        m_changedBits = 0;
        m_closed = false;
    }
    m_messageAvailable.notify_all();
}

std::uint64_t GuestMessageQueue::WindowFilterRevision() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_windowFilterRevision;
}

void GuestMessageQueue::InvalidateWindowFilters()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_windowFilterRevision;
    }
    m_messageAvailable.notify_all();
}

GuestMessageQueue::ReadResult GuestMessageQueue::Read(
    GuestAbi::Message& message, GuestSentMessage& send,
    const GuestMessageWindowFilter& filter, UINT firstMessage, UINT lastMessage,
    bool wait, bool remove, UINT queueMask, const std::atomic<UINT>& doubleClickTime)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;)
    {
        if ((queueMask & QS_SENDMESSAGE) && TakeSendLocked(send))
            return ReadResult::Sent;

        if (!m_closed && filter.window && filter.window != ThreadMessagesOnlyFilter() &&
            filter.revision != m_windowFilterRevision)
            return ReadResult::FilterChanged;

        // FIFO within each category. Hardware input precedes synthesized
        // paint and timer work, regardless of when that work was queued.
        auto found = m_messages.end();
        unsigned priority = 4;
        UINT deliveredMessage = 0;
        const UINT clickInterval = doubleClickTime.load(std::memory_order_relaxed);
        bool pendingPostedWork = m_postedCount != 0;
        for (auto candidate = m_messages.begin(); candidate != m_messages.end(); ++candidate)
        {
            pendingPostedWork |= candidate->timerMaterialized;
            const unsigned candidatePriority = candidate->timerMaterialized
                ? 0 : MessagePriority(candidate->queueBits);
            if (candidatePriority >= priority || !(candidate->queueBits & queueMask))
                continue;
            UINT candidateMessage = candidate->message;
            if (candidate->allowDoubleClick && IsMouseButtonDown(candidateMessage) &&
                IsDoubleClick(*candidate, m_lastMousePress, clickInterval))
                candidateMessage += GuestAbi::WmLButtonDoubleClick - GuestAbi::WmLButtonDown;
            if (!Matches(*candidate, filter, firstMessage, lastMessage, candidateMessage))
                continue;
            found = candidate;
            priority = candidatePriority;
            deliveredMessage = candidateMessage;
            if (!priority) break;
        }
        if (!wait) m_changedBits &= ~queueMask;
        if (priority != 0 && m_quit && !pendingPostedWork &&
            (queueMask & QS_POSTMESSAGE))
        {
            message = *m_quit;
            message.time = ::GetTickCount();
            if (remove)
            {
                m_quit.reset();
                m_changedBits &= ~QuitQueueBits;
            }
            return ReadResult::Synthesized;
        }
        if (found != m_messages.end())
        {
            message = *found;
            message.message = deliveredMessage;
            if (found->paintFlags)
            {
                // Dirty paint stays ready until the update region is
                // validated. An internal request is consumed on delivery,
                // including a peek with PM_NOREMOVE.
                found->paintFlags &= ~GuestPaintInternal;
                if (!found->paintFlags) m_messages.erase(found);
                message.time = ::GetTickCount();
                return ReadResult::Synthesized;
            }
            m_lastRetrieved = message;
            m_extraInfo = 0;
            if (remove)
            {
                if ((found->queueBits & QS_MOUSEBUTTON) && IsMouseButtonDown(found->message))
                {
                    if (deliveredMessage == found->message) m_lastMousePress = *found;
                    else m_lastMousePress = {};
                }
                m_changedBits &= ~found->queueBits;
                if (found->queueBits & QS_POSTMESSAGE) --m_postedCount;
                if (priority == 0 && m_quit && m_postedCount == 0)
                {
                    m_changedBits |= QuitQueueBits;
                    m_messageAvailable.notify_all();
                }
                m_messages.erase(found);
            }
            else if (priority == 3)
            {
                // A non-removing peek materializes the due timer into the
                // posted order. Future posts belong behind this WM_TIMER.
                found->timerMaterialized = true;
                std::rotate(found, std::next(found), m_messages.end());
            }
            return ReadResult::Posted;
        }

        if (m_closed) return ReadResult::Closed;
        if (!wait) return ReadResult::Empty;
        m_messageAvailable.wait(lock);
    }
}

void GuestMessageQueue::Clear()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_messages.clear();
        m_postedCount = 0;
        m_quit.reset();
        m_sends.clear();
        m_changedBits = 0;
    }
    m_messageAvailable.notify_all();
}

void GuestMessageQueue::ClearForWindow(HWND hwnd)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_messages.erase(
            std::remove_if(
                m_messages.begin(),
                m_messages.end(),
                [this, hwnd](const Entry& message)
                {
                    if (message.hwnd != hwnd) return false;
                    if (message.queueBits & QS_POSTMESSAGE) --m_postedCount;
                    return true;
                }),
            m_messages.end());
    }
    m_messageAvailable.notify_all();
}

size_t GuestMessageQueue::Count() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_messages.size() + m_sends.size() + (m_quit ? 1 : 0);
}

UINT GuestMessageQueue::AvailableBitsLocked() const
{
    UINT available = m_sends.empty() ? 0 : QS_SENDMESSAGE;
    if (m_quit) available |= QuitQueueBits;
    for (const auto& entry : m_messages) available |= entry.queueBits;
    return available;
}

DWORD GuestMessageQueue::GetStatus(UINT mask, bool clearChanges)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const UINT available = AvailableBitsLocked();
    const UINT changed = m_changedBits & available & mask;
    if (clearChanges) m_changedBits &= ~mask;
    return MAKELONG(changed, available & mask);
}

GuestAbi::Message GuestMessageQueue::LastRetrieved() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastRetrieved;
}

LPARAM GuestMessageQueue::MessageExtraInfo() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_extraInfo;
}

LPARAM GuestMessageQueue::SetMessageExtraInfo(LPARAM value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const LPARAM previous = m_extraInfo;
    m_extraInfo = value;
    return previous;
}

bool GuestMessageQueue::WaitForMessage(DWORD milliseconds)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto ready = [this]() { return m_closed || (m_changedBits & AvailableBitsLocked()) != 0; };
    if (milliseconds == INFINITE) m_messageAvailable.wait(lock, ready);
    else if (!m_messageAvailable.wait_for(lock, std::chrono::milliseconds(milliseconds), ready)) return false;
    return !m_closed;
}

bool GuestMessageQueue::Matches(
    const GuestAbi::Message& message,
    const GuestMessageWindowFilter& filter,
    UINT firstMessage,
    UINT lastMessage, UINT deliveredMessage)
{
    if (filter.window == ThreadMessagesOnlyFilter())
    {
        if (message.hwnd != nullptr)
        {
            return false;
        }
    }
    else if (filter.window && message.hwnd != filter.window &&
        !std::binary_search(filter.descendants.begin(), filter.descendants.end(),
            message.hwnd, std::less<HWND>{}))
    {
        return false;
    }

    if (firstMessage == 0 && lastMessage == 0)
    {
        return true;
    }

    return deliveredMessage >= firstMessage && deliveredMessage <= lastMessage;
}
