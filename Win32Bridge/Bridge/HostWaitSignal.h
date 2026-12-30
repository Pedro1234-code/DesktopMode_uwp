#pragma once
#include <windows.h>
#include <chrono>

namespace Win32Bridge { namespace Bridge {
    // A wake source only. The guest dispatcher retains ownership of readiness,
    // access checks, cancellation and atomic consumption of mixed wait sets.
    class HostWaitSignal final
    {
        friend class HostWaitSet;
        HANDLE event = nullptr;
        HANDLE retired = nullptr;
    public:
        HostWaitSignal() = default;
        HostWaitSignal(const HostWaitSignal&) = delete;
        HostWaitSignal& operator=(const HostWaitSignal&) = delete;
        ~HostWaitSignal()
        {
            if (event) ::CloseHandle(event);
            if (retired) ::CloseHandle(retired);
        }

        // Caller serializes creation and signal transitions with the dispatcher lock.
        bool Prepare(bool closeOnly = false)
        {
            HANDLE& handle = closeOnly ? retired : event;
            if (!handle)
                handle = ::CreateEventExW(nullptr, nullptr, CREATE_EVENT_MANUAL_RESET,
                    SYNCHRONIZE | EVENT_MODIFY_STATE);
            return handle != nullptr;
        }
        void Notify() const { if (event) ::SetEvent(event); }
        void Clear() const { if (event) ::ResetEvent(event); }
        void Retire() const
        {
            Notify();
            if (retired) ::SetEvent(retired);
        }

    };

    // Borrowed handles. The dispatcher keeps all referenced records alive and
    // serializes preparation with state changes. Slot zero always means stop.
    class HostWaitSet final
    {
        HANDLE handles[MAXIMUM_WAIT_OBJECTS]{};
        DWORD original[MAXIMUM_WAIT_OBJECTS]{};
        DWORD used = 0;
    public:
        static bool Eligible(DWORD count, bool alertable, bool input)
        {
            return count && count < MAXIMUM_WAIT_OBJECTS && !alertable && !input;
        }

        bool Begin(HostWaitSignal& stop)
        {
            used = 0;
            if (!stop.Prepare()) return false;
            handles[used++] = stop.event;
            return true;
        }

        bool Add(HostWaitSignal& source, DWORD guestIndex, bool alreadyReady = false)
        {
            if (!used || source.event == handles[0] || !source.Prepare(alreadyReady)) return false;
            // For WAIT_ALL, sleeping on an already-ready member spins. Watch
            // its final close instead. When any missing member signals, the
            // dispatcher rechecks every member, including intervening resets.
            const HANDLE signal = alreadyReady ? source.retired : source.event;
            // Duplicate guest handles may refer to a single dispatcher object.
            for (DWORD i = 1; i < used; ++i)
                if (handles[i] == signal) return true;
            if (used == MAXIMUM_WAIT_OBJECTS) return false;
            original[used] = guestIndex;
            handles[used++] = signal;
            return true;
        }

        DWORD Wait(std::chrono::steady_clock::time_point deadline) const
        {
            using namespace std::chrono;
            if (used < 2) return WAIT_FAILED;
            DWORD timeout = INFINITE;
            if (deadline != (steady_clock::time_point::max)())
            {
                const auto now = steady_clock::now();
                if (deadline <= now) return WAIT_TIMEOUT;
                const auto remaining = deadline - now;
                timeout = remaining >= milliseconds(INFINITE - 1) ? INFINITE - 1 :
                    static_cast<DWORD>(duration_cast<milliseconds>(remaining).count() + 1);
            }
            const DWORD result = ::WaitForMultipleObjectsEx(used, handles, FALSE, timeout, FALSE);
            return result > WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + used
                ? WAIT_OBJECT_0 + 1 + original[result - WAIT_OBJECT_0] : result;
        }
    };
}}
