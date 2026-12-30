#include "pch.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge/GuestCodePages.h"
#include "Bridge/GuestIoCompletionPort.h"
#include "Bridge/Advapi32Shims.h"
#include "Bridge/GuestRegistry.h"
#include "Bridge/ApiSet.h"
#include "Bridge/LibraryPolicy.h"
#include "Bridge/LiberNTProviders.h"
#include "Bridge/GuestAtoms.h"
#include "Bridge/DirectX/GraphicsShims.h"
#include "Bridge/DirectX/AudioShims.h"
#include "Bridge/GuestWindow.h"
#include <climits>
#include "Bridge\\Kernel32Shims.h"
#include "Bridge/ActivationContext.h"
#include "Bridge\\GuestKernel.h"
#include "Bridge\\GuestModule.h"
#include "Bridge\\GuestResources.h"
#include "Bridge\\GuestRuntime.h"
#include "Bridge\\GuestStorage.h"
#include "Bridge\\RuntimeDiagnostics.h"
#include "Bridge\\Win32Shims.h"

#include <algorithm>
#include <atomic>
#include <delayloadhandler.h>
#include <roapi.h>
#include <threadpoolapiset.h>
#include <winternl.h>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <map>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Win32Bridge::Bridge;

namespace
{
    thread_local DWORD g_guestLastError = ERROR_SUCCESS;
    thread_local DWORD g_guestThreadId = 0;
    thread_local std::vector<wchar_t> g_guestUiSnapshot;
    thread_local bool g_guestUiScope = false;
    thread_local GUID g_guestActivity{};
    thread_local DWORD g_guestProcessId = 1;
    thread_local std::wstring g_guestCommandLine = L"Win32BridgeGuest";
    std::atomic<DWORD> g_nextGuestThreadId{ 1 };
    std::atomic<unsigned> g_storageEnumerationDiagnostics{ 0 };
    std::atomic<ULONG_PTR> g_nextGuestResourceHandle{ 0x73000000 };
    std::mutex g_guestResourcesLock;
    std::unordered_map<ULONG_PTR, GuestResourceData> g_guestResources;

    using GuestNativeIoApc = void (NTAPI*)(void*, void*, ULONG);

    struct GuestIoCompletion final
    {
        LPOVERLAPPED_COMPLETION_ROUTINE procedure = nullptr;
        DWORD error = ERROR_SUCCESS;
        DWORD bytes = 0;
        LPOVERLAPPED overlapped = nullptr;
        GuestNativeIoApc nativeProcedure = nullptr;
        void* nativeContext = nullptr;
        void* statusBlock = nullptr;
    };

    struct GuestApc final
    {
        PAPCFUNC procedure = nullptr;
        ULONG_PTR parameter = 0;
        std::shared_ptr<GuestKernelContext::WaitableTimerApc> timer;
        FILETIME timerTime{};
        GuestIoCompletion io;
    };

    std::mutex g_guestApcLock;
    std::condition_variable g_guestApcChanged;
    std::unordered_map<DWORD, std::deque<GuestApc>> g_guestApcs;

    struct GuestDirectoryChangeWatch final
    {
        std::shared_ptr<const void> fileDescription;
        std::wstring path;
        bool subtree = false;
        DWORD filter = 0;
        BYTE* buffer = nullptr;
        DWORD bufferSize = 0;
        LPDWORD bytesReturned = nullptr;
        LPOVERLAPPED overlapped = nullptr;
        LPOVERLAPPED_COMPLETION_ROUTINE completionRoutine = nullptr;
        HANDLE overlappedEvent = nullptr;
        GuestKernelContext::IoEvent event;
        GuestKernelContext::FileSignal fileSignal;
        GuestIoCompletionBinding binding;
        std::weak_ptr<GuestKernelContext> owner;
        const GuestKernelContext* ownerIdentity = nullptr;
        DWORD threadId = 0;
        std::mutex lock;
        std::condition_variable changed;
        bool completed = false;
        DWORD completionError = ERROR_SUCCESS;
        DWORD completionBytes = 0;
    };

    struct GuestDirectoryChange final
    {
        std::wstring path;
        DWORD action = 0;
        DWORD filter = 0;
    };

    std::mutex g_directoryWatchesLock;
    std::list<std::shared_ptr<GuestDirectoryChangeWatch>> g_directoryWatches;

    struct GuestFindChangeWatch final
    {
        HANDLE eventHandle = nullptr;
        std::wstring path;
        bool subtree = false;
        DWORD filter = 0;
        bool armed = true;
    };

    std::mutex g_findChangeWatchesLock;
    std::unordered_map<ULONG_PTR, GuestFindChangeWatch> g_findChangeWatches;

    void PruneTimerApcs(std::deque<GuestApc>& pending)
    {
        pending.erase(std::remove_if(pending.begin(), pending.end(), [](const GuestApc& apc)
        {
            return apc.timer && !apc.timer->valid.load();
        }), pending.end());
    }

    bool HasGuestApcLocked(DWORD threadId)
    {
        const auto found = g_guestApcs.find(threadId);
        if (found == g_guestApcs.end()) return false;
        PruneTimerApcs(found->second);
        if (!found->second.empty()) return true;
        g_guestApcs.erase(found);
        return false;
    }

    void PruneGuestTimerApcs(DWORD threadId)
    {
        std::lock_guard<std::mutex> guard(g_guestApcLock);
        HasGuestApcLocked(threadId);
    }

    bool QueueGuestApcRecord(DWORD threadId, GuestApc record)
    {
        try
        {
            {
                std::lock_guard<std::mutex> guard(g_guestApcLock);
                g_guestApcs[threadId].push_back(std::move(record));
            }
            g_guestApcChanged.notify_all();
            GuestKernelContext::NotifyDispatcherWaiters();
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }
    }

    bool QueueGuestApcByThreadId(DWORD threadId, PAPCFUNC procedure, ULONG_PTR parameter)
    {
        return QueueGuestApcRecord(threadId, GuestApc{procedure, parameter});
    }

    bool QueueGuestIoCompletion(DWORD threadId, GuestIoCompletion completion)
    {
        GuestApc record{};
        record.io = completion;
        return QueueGuestApcRecord(threadId, std::move(record));
    }

    bool InvokeGuestApcSeh(PAPCFUNC procedure, ULONG_PTR parameter)
    {
        __try
        {
            procedure(parameter);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    void QueueGuestTimerApc(const std::shared_ptr<GuestKernelContext::WaitableTimerApc>& timer, FILETIME completed)
    {
        if (timer->queued.exchange(true)) return;
        try
        {
            {
                std::lock_guard<std::mutex> guard(g_guestApcLock);
                auto& pending = g_guestApcs[timer->threadId];
                PruneTimerApcs(pending);
                GuestApc apc;
                apc.timer = timer;
                apc.timerTime = completed;
                pending.push_back(std::move(apc));
            }
            // The timer dispatcher wakes handle waiters after registering
            // this APC. Wake SleepEx separately without reentering it.
            g_guestApcChanged.notify_all();
        }
        catch (const std::bad_alloc&) { timer->queued.store(false); }
    }

    bool ArmGuestWaitableTimer(GuestKernelContext& kernel, HANDLE handle, LONGLONG due, LONG period,
        GuestKernelContext::WaitableTimerApc::Procedure callback, void* parameter, ULONG tolerableDelay,
        DWORD& error, bool* previousState = nullptr)
    {
        std::shared_ptr<GuestKernelContext::WaitableTimerApc> apc;
        if (callback)
        {
            try { apc = std::make_shared<GuestKernelContext::WaitableTimerApc>(); }
            catch (const std::bad_alloc&)
            {
                error = ERROR_NOT_ENOUGH_MEMORY;
                return false;
            }
            apc->procedure = callback;
            apc->parameter = parameter;
            apc->threadId = BridgeGetCurrentThreadId();
            apc->pruneQueue = &PruneGuestTimerApcs;
        }
        return kernel.ArmTimerObject(handle, due, period, tolerableDelay, std::move(apc),
            &QueueGuestTimerApc, &error, previousState);
    }

    bool InvokeGuestTimerApcSeh(const GuestKernelContext::WaitableTimerApc& timer, FILETIME time)
    {
        __try
        {
            timer.procedure(timer.parameter, time.dwLowDateTime, time.dwHighDateTime);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool InvokeGuestIoCompletionLeaf(const GuestIoCompletion& invocation)
    {
        __try
        {
            if (invocation.nativeProcedure)
                invocation.nativeProcedure(invocation.nativeContext, invocation.statusBlock, 0);
            else
                invocation.procedure(invocation.error, invocation.bytes, invocation.overlapped);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool DispatchGuestApcs(DWORD threadId)
    {
        std::deque<GuestApc> pending;
        {
            std::lock_guard<std::mutex> guard(g_guestApcLock);
            const auto found = g_guestApcs.find(threadId);
            if (found == g_guestApcs.end() || found->second.empty()) return false;
            pending.swap(found->second);
            g_guestApcs.erase(found);
        }
        bool invoked = false;
        for (const GuestApc& apc : pending)
        {
            if (apc.timer)
            {
                apc.timer->queued.store(false);
                if (!apc.timer->valid.load()) continue;
                invoked = true;
                if (InvokeGuestTimerApcSeh(*apc.timer, apc.timerTime)) continue;
            }
            else if (apc.io.procedure || apc.io.nativeProcedure)
            {
                invoked = true;
                if (InvokeGuestIoCompletionLeaf(apc.io)) continue;
            }
            else
            {
                if (!apc.procedure) continue;
                invoked = true;
                if (InvokeGuestApcSeh(apc.procedure, apc.parameter)) continue;
            }
            RuntimeDiagnostics::Record(
                L"APC: guest completion routine raised a structured exception.");
        }
        return invoked;
    }

    void ResetGuestApcs()
    {
        std::lock_guard<std::mutex> guard(g_guestApcLock);
        g_guestApcs.clear();
    }

    bool RelativeDirectoryChangePath(
        const GuestDirectoryChangeWatch& watch,
        const std::wstring& path,
        std::wstring* relative)
    {
        if (!relative || path.size() <= watch.path.size() ||
            path[watch.path.size()] != L'\\' ||
            _wcsnicmp(path.c_str(), watch.path.c_str(), watch.path.size()) != 0)
            return false;
        *relative = path.substr(watch.path.size() + 1);
        return watch.subtree || relative->find(L'\\') == std::wstring::npos;
    }

    bool WriteDirectoryChangeBuffer(
        BYTE* buffer, DWORD bufferSize,
        const std::vector<std::pair<std::wstring, DWORD>>& entries,
        DWORD* bytesWritten)
    {
        if (bytesWritten) *bytesWritten = 0;
        if (!buffer || entries.empty()) return false;
        DWORD required = 0;
        for (const auto& entry : entries)
        {
            const size_t nameBytes = entry.first.size() * sizeof(wchar_t);
            if (nameBytes > (std::numeric_limits<DWORD>::max)() -
                FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName))
                return false;
            const DWORD recordBytes = static_cast<DWORD>(
                FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName) + nameBytes);
            const DWORD aligned = (recordBytes + 3u) & ~3u;
            if (required > (std::numeric_limits<DWORD>::max)() - aligned)
                return false;
            required += aligned;
        }
        if (bufferSize < required) return false;

        __try
        {
            ZeroMemory(buffer, required);
            DWORD offset = 0;
            for (size_t index = 0; index < entries.size(); ++index)
            {
                const auto& entry = entries[index];
                auto* information = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(
                    buffer + offset);
                const DWORD nameBytes = static_cast<DWORD>(
                    entry.first.size() * sizeof(wchar_t));
                const DWORD recordBytes = static_cast<DWORD>(
                    FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName) + nameBytes);
                const DWORD aligned = (recordBytes + 3u) & ~3u;
                information->NextEntryOffset =
                    index + 1 < entries.size() ? aligned : 0;
                information->Action = entry.second;
                information->FileNameLength = nameBytes;
                if (nameBytes)
                    memcpy(information->FileName, entry.first.data(), nameBytes);
                offset += aligned;
            }
            if (bytesWritten) *bytesWritten = required;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool StoreDirectoryBytesLeaf(LPDWORD destination, DWORD value)
    {
        __try
        {
            *destination = value;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    HANDLE GuestOverlappedEvent(HANDLE tagged)
    {
        return reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(tagged) & ~static_cast<ULONG_PTR>(1));
    }

    constexpr ULONG_PTR GuestIoPending = 0x103u;

    ULONG_PTR GuestNtStatusForIoError(DWORD error)
    {
        switch (error)
        {
        case ERROR_SUCCESS: return 0;
        case ERROR_IO_PENDING: return GuestIoPending;
        case ERROR_HANDLE_EOF: return 0xc0000011u;
        case ERROR_OPERATION_ABORTED: return 0xc0000120u;
        case ERROR_ACCESS_DENIED: return 0xc0000022u;
        case ERROR_INVALID_HANDLE: return 0xc0000008u;
        case ERROR_INVALID_PARAMETER: return 0xc000000du;
        case ERROR_INVALID_FUNCTION: return 0xc0000010u;
        case ERROR_NOT_ENOUGH_MEMORY: return 0xc0000017u;
        case ERROR_NOACCESS: return 0xc0000005u;
        case ERROR_LOCK_VIOLATION: return 0xc0000054u;
        case ERROR_NOT_LOCKED: return 0xc000007eu;
        default: return 0xc0070000u | (error & 0xffffu);
        }
    }

    DWORD GuestErrorForIoStatus(ULONG_PTR status)
    {
        const DWORD value = static_cast<DWORD>(status);
        if ((value & 0xffff0000u) == 0xc0070000u) return value & 0xffffu;
        switch (value)
        {
        case 0xc000000du: return ERROR_INVALID_PARAMETER;
        case 0xc0000010u: return ERROR_INVALID_FUNCTION;
        case 0xc0000017u: return ERROR_NOT_ENOUGH_MEMORY;
        case 0xc0000011u: return ERROR_HANDLE_EOF;
        case 0xc0000120u: return ERROR_OPERATION_ABORTED;
        case 0xc0000022u: return ERROR_ACCESS_DENIED;
        case 0xc0000008u: return ERROR_INVALID_HANDLE;
        case 0xc0000005u: return ERROR_NOACCESS;
        case 0xc0000054u: case 0xc0000055u: return ERROR_LOCK_VIOLATION;
        case 0xc000007eu: return ERROR_NOT_LOCKED;
        default: return value;
        }
    }

    bool InitializeDirectoryOverlappedLeaf(LPOVERLAPPED overlapped, HANDLE& eventHandle)
    {
        __try
        {
            eventHandle = overlapped->hEvent;
            overlapped->Internal = GuestIoPending;
            overlapped->InternalHigh = 0;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool WriteGuestIoStatus(void* statusBlock, ULONG_PTR status, ULONG_PTR bytes)
    {
        __try
        {
            memcpy(static_cast<BYTE*>(statusBlock) + sizeof(ULONG_PTR), &bytes, sizeof(bytes));
            // Publish readiness after the byte count, as GetOverlappedResult
            // may read both fields from another thread.
            ::InterlockedExchangePointer(static_cast<void* volatile*>(statusBlock),
                reinterpret_cast<void*>(status));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    DWORD PostGuestFileCompletion(const GuestIoCompletionBinding& binding, void* statusBlock, void* context,
        HANDLE event, DWORD error, DWORD bytes, bool pending,
        const GuestKernelContext::FileSignal& fileSignal = {})
    {
        if (!binding.port || !context ||
            (!pending && (error || (binding.modes & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS))))
            return ERROR_NOT_FOUND;

        return binding.port->Post(GuestIoPacket{bytes, binding.key, static_cast<LPOVERLAPPED>(context),
            static_cast<ULONG>(GuestNtStatusForIoError(error)), pending && !event, fileSignal, statusBlock});
    }

    void CompletePendingGuestFileIo(const GuestIoCompletionBinding& binding, void* statusBlock,
        void* context, HANDLE eventHandle, const GuestKernelContext::IoEvent& event,
        const GuestKernelContext::FileSignal& fileSignal, DWORD& error, DWORD& bytes)
    {
        if (!eventHandle && PostGuestFileCompletion(binding, statusBlock, context,
            eventHandle, error, bytes, true, fileSignal) == ERROR_SUCCESS)
            return;

        if (!WriteGuestIoStatus(statusBlock, GuestNtStatusForIoError(error), bytes))
        {
            error = ERROR_NOACCESS;
            bytes = 0;
        }
        if (eventHandle)
        {
            event.Set(true);
            PostGuestFileCompletion(binding, statusBlock, context, eventHandle, error, bytes, true);
        }
        else fileSignal.Complete();
    }

    void CompleteDirectoryWatch(
        const std::shared_ptr<GuestDirectoryChangeWatch>& watch,
        const std::vector<std::pair<std::wstring, DWORD>>& entries,
        DWORD forcedError = ERROR_SUCCESS)
    {
        if (!watch) return;
        const auto kernel = watch->owner.lock();
        const bool active = kernel && !kernel->IsStopping();
        DWORD bytes = 0;
        DWORD error = active ? forcedError : ERROR_OPERATION_ABORTED;
        if (error == ERROR_SUCCESS &&
            !WriteDirectoryChangeBuffer(
                watch->buffer, watch->bufferSize, entries, &bytes))
            error = 1022; // ERROR_NOTIFY_ENUM_DIR

        if (active && watch->bytesReturned)
        {
            if (!StoreDirectoryBytesLeaf(
                watch->bytesReturned, error == ERROR_SUCCESS ? bytes : 0))
            {
                error = ERROR_NOACCESS;
                bytes = 0;
            }
        }
        if (active && watch->overlapped)
        {
            if (error) bytes = 0;
            void* const context = reinterpret_cast<ULONG_PTR>(watch->overlappedEvent) & 1 ? nullptr : watch->overlapped;
            CompletePendingGuestFileIo(watch->binding, watch->overlapped, context, GuestOverlappedEvent(watch->overlappedEvent),
                watch->event, watch->fileSignal, error, bytes);
        }
        else if (active) watch->fileSignal.Complete();
        if (active && watch->completionRoutine && watch->overlapped)
        {
            QueueGuestIoCompletion(watch->threadId,
                {watch->completionRoutine, error, error == ERROR_SUCCESS ? bytes : 0, watch->overlapped});
        }
        {
            std::lock_guard<std::mutex> guard(watch->lock);
            watch->completionError = error;
            watch->completionBytes = error == ERROR_SUCCESS ? bytes : 0;
            watch->completed = true;
        }
        watch->changed.notify_all();
    }

    void DeliverGuestDirectoryChanges(
        const std::vector<GuestDirectoryChange>& changes)
    {
        std::vector<std::pair<std::shared_ptr<GuestDirectoryChangeWatch>,
            std::vector<std::pair<std::wstring, DWORD>>>> deliveries;
        {
            std::lock_guard<std::mutex> guard(g_directoryWatchesLock);
            for (auto iterator = g_directoryWatches.begin();
                iterator != g_directoryWatches.end();)
            {
                std::vector<std::pair<std::wstring, DWORD>> matching;
                for (const GuestDirectoryChange& change : changes)
                {
                    if (((*iterator)->filter & change.filter) == 0) continue;
                    std::wstring relative;
                    if (RelativeDirectoryChangePath(
                        *(*iterator), change.path, &relative))
                        matching.emplace_back(std::move(relative), change.action);
                }
                if (matching.empty())
                {
                    ++iterator;
                    continue;
                }
                deliveries.emplace_back(*iterator, std::move(matching));
                iterator = g_directoryWatches.erase(iterator);
            }
        }
        for (const auto& delivery : deliveries)
            CompleteDirectoryWatch(delivery.first, delivery.second);

        std::vector<HANDLE> signalled;
        {
            std::lock_guard<std::mutex> guard(g_findChangeWatchesLock);
            for (auto& entry : g_findChangeWatches)
            {
                GuestFindChangeWatch& watch = entry.second;
                if (!watch.armed) continue;
                for (const GuestDirectoryChange& change : changes)
                {
                    if ((watch.filter & change.filter) == 0) continue;
                    if (change.path.size() <= watch.path.size() ||
                        change.path[watch.path.size()] != L'\\' ||
                        _wcsnicmp(change.path.c_str(), watch.path.c_str(),
                            watch.path.size()) != 0)
                        continue;
                    const std::wstring relative = change.path.substr(
                        watch.path.size() + 1);
                    if (!watch.subtree && relative.find(L'\\') != std::wstring::npos)
                        continue;
                    watch.armed = false;
                    signalled.push_back(watch.eventHandle);
                    break;
                }
            }
        }
        for (HANDLE eventHandle : signalled) BridgeSetEvent(eventHandle);
    }

    bool CancelGuestDirectoryWatches(const void* description, const GuestKernelContext* owner,
        DWORD threadId, LPOVERLAPPED overlapped = nullptr)
    {
        std::list<std::shared_ptr<GuestDirectoryChangeWatch>> cancelled;
        {
            std::lock_guard<std::mutex> guard(g_directoryWatchesLock);
            for (auto iterator = g_directoryWatches.begin();
                iterator != g_directoryWatches.end();)
            {
                if ((!description || (*iterator)->fileDescription.get() == description) &&
                    (!owner || (*iterator)->ownerIdentity == owner) &&
                    (threadId == 0 || (*iterator)->threadId == threadId) &&
                    (!overlapped || (*iterator)->overlapped == overlapped))
                {
                    auto matching = iterator++;
                    cancelled.splice(cancelled.end(), g_directoryWatches, matching);
                }
                else ++iterator;
            }
        }
        for (const auto& watch : cancelled)
            CompleteDirectoryWatch(watch, {}, ERROR_OPERATION_ABORTED);
        return !cancelled.empty();
    }

    bool CancelGuestDiskRequests(const void* description, const GuestKernelContext* owner,
        DWORD threadId, LPOVERLAPPED overlapped = nullptr);

    bool CancelGuestFileRequests(const void* description, const GuestKernelContext* owner,
        DWORD threadId, LPOVERLAPPED overlapped = nullptr)
    {
        const bool disk = CancelGuestDiskRequests(description, owner, threadId, overlapped);
        const bool directory = CancelGuestDirectoryWatches(description, owner, threadId, overlapped);
        return disk || directory;
    }

    void ResetGuestDirectoryWatches()
    {
        std::list<std::shared_ptr<GuestDirectoryChangeWatch>> cancelled;
        {
            std::lock_guard<std::mutex> guard(g_directoryWatchesLock);
            cancelled.swap(g_directoryWatches);
        }
        for (const auto& watch : cancelled)
            CompleteDirectoryWatch(watch, {}, ERROR_OPERATION_ABORTED);
        std::lock_guard<std::mutex> findGuard(g_findChangeWatchesLock);
        g_findChangeWatches.clear();
    }
    bool IsWritableMappingProtection(DWORD protection)
    {
        const DWORD page = protection & 0xffu;
        return page == PAGE_READWRITE || page == PAGE_EXECUTE_READWRITE;
    }

    struct GuestFileMapping final
    {
        BYTE* memory = nullptr;
        SIZE_T size = 0;
        DWORD protection = PAGE_READONLY;
        GuestStorageContext::MappedFile backing;
        HANDLE nativeSection = nullptr;

        ~GuestFileMapping()
        {
            if (memory) ::UnmapViewOfFile(memory);
            if (nativeSection) ::CloseHandle(nativeSection);
        }
    };

    struct GuestMappingView final
    {
        const GuestKernelContext* owner;
        std::shared_ptr<GuestFileMapping> mapping;
        std::shared_ptr<void> allocation;
        ULONGLONG offset = 0;
        SIZE_T size = 0;
        bool copyOnWrite = false;
    };

    constexpr DWORD FullMappingAccess = FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE;
    std::mutex g_namedMappingCreationLock;
    std::mutex g_fileMappingsLock;
    std::unordered_map<std::wstring, std::weak_ptr<GuestFileMapping>> g_namedFileMappings;
    std::unordered_map<const void*, GuestMappingView> g_fileMappingViews;
    struct GuestVirtualReservation
    {
        const GuestKernelContext* owner;
        SIZE_T size;
    };
    std::mutex g_guestVirtualMemoryLock;
    std::map<ULONG_PTR, GuestVirtualReservation> g_guestVirtualMemory;

    auto FindGuestVirtualReservation(const GuestKernelContext* owner, ULONG_PTR address, SIZE_T size)
    {
        auto found = g_guestVirtualMemory.upper_bound(address);
        if (found == g_guestVirtualMemory.begin()) return g_guestVirtualMemory.end();
        --found;
        const auto offset = address - found->first;
        if (found->second.owner != owner || offset >= found->second.size || size > found->second.size - offset)
            return g_guestVirtualMemory.end();
        return found;
    }

    bool RoundGuestMemoryRange(void* address, SIZE_T size, SIZE_T baseAlignment, SIZE_T pageSize,
        void*& base, SIZE_T& rounded)
    {
        const auto value = reinterpret_cast<ULONG_PTR>(address);
        const auto offset = value % baseAlignment;
        const auto maximum = (std::numeric_limits<SIZE_T>::max)();
        if (!size || size > maximum - offset) return false;
        const SIZE_T span = size + offset;
        const SIZE_T padding = (pageSize - span % pageSize) % pageSize;
        if (padding > maximum - span || span + padding - 1 > maximum - (value - offset)) return false;
        base = reinterpret_cast<void*>(value - offset);
        rounded = span + padding;
        return true;
    }

    std::wstring FileMappingNameKey(LPCWSTR name)
    {
        std::wstring key = name ? name : L"";
        std::transform(key.begin(), key.end(), key.begin(), [](wchar_t value)
        {
            return static_cast<wchar_t>(std::towlower(value));
        });
        return key;
    }

    void ResetGuestFileMappings()
    {
        std::lock_guard<std::mutex> guard(g_fileMappingsLock);
        g_fileMappingViews.clear();
        g_namedFileMappings.clear();
    }

    void RecordStorageEnumeration(const wchar_t* message)
    {
        // Enumeration can legitimately probe several times while the file
        // manager constructs its view. Keep the persisted runtime report
        // useful without turning it into an unbounded trace.
        if (g_storageEnumerationDiagnostics.fetch_add(1) < 32)
        {
            RuntimeDiagnostics::Record(message);
        }
    }

    // Resource handles retain a stable internal identity for the primary PE.
    // Public module APIs, however, must expose the mapped PE base because an
    // HMODULE is also the image base on Win32 and applications legitimately
    // inspect its DOS/NT headers.
    constexpr ULONG_PTR GuestMainModuleToken = 0x10000;
    constexpr ULONG_PTR GuestProcessHeapToken = 0x10001;
    constexpr ULONG_PTR BridgeSystemModuleBaseToken = 0x20000;

    // These are deliberately opaque guest-side HMODULE values. They identify
    // a bridge implementation, never a module in the UWP host process.
    struct BridgeSystemModule final
    {
        const wchar_t* library;
        ULONG_PTR token;
    };

    constexpr BridgeSystemModule BridgeSystemModules[] =
    {
        { L"kernel32.dll", BridgeSystemModuleBaseToken + 1 },
        { L"kernelbase.dll", BridgeSystemModuleBaseToken + 2 },
        { L"user32.dll", BridgeSystemModuleBaseToken + 3 },
        { L"gdi32.dll", BridgeSystemModuleBaseToken + 4 },
        { L"comctl32.dll", BridgeSystemModuleBaseToken + 5 },
        { L"shell32.dll", BridgeSystemModuleBaseToken + 6 },
        { L"ole32.dll", BridgeSystemModuleBaseToken + 7 },
        { L"oleaut32.dll", BridgeSystemModuleBaseToken + 8 },
        { L"advapi32.dll", BridgeSystemModuleBaseToken + 9 },
        { L"comdlg32.dll", BridgeSystemModuleBaseToken + 10 },
        { L"msvcrt.dll", BridgeSystemModuleBaseToken + 11 },
        { L"version.dll", BridgeSystemModuleBaseToken + 12 },
        { L"shcore.dll", BridgeSystemModuleBaseToken + 13 },
        { L"msimg32.dll", BridgeSystemModuleBaseToken + 14 },
        { L"gdi32full.dll", BridgeSystemModuleBaseToken + 15 },
        { L"windowscodecs.dll", BridgeSystemModuleBaseToken + 16 },
        { L"ucrtbase.dll", BridgeSystemModuleBaseToken + 17 },
        { L"vcruntime140.dll", BridgeSystemModuleBaseToken + 18 },
        { L"vcruntime140_1.dll", BridgeSystemModuleBaseToken + 19 },
        { L"vcruntime140_app.dll", BridgeSystemModuleBaseToken + 20 },
        { L"vcruntime140_1_app.dll", BridgeSystemModuleBaseToken + 21 },
        { L"ntdll.dll", BridgeSystemModuleBaseToken + 22 },
        { L"combase.dll", BridgeSystemModuleBaseToken + 23 },
        { L"mpr.dll", BridgeSystemModuleBaseToken + 24 },
        { L"cmdext.dll", BridgeSystemModuleBaseToken + 25 },
        { L"winbrand.dll", BridgeSystemModuleBaseToken + 26 },
        { L"wldp.dll", BridgeSystemModuleBaseToken + 27 },
        { L"msvcp140.dll", BridgeSystemModuleBaseToken + 28 },
        { L"msvcp140_app.dll", BridgeSystemModuleBaseToken + 29 },
        { L"dxgi.dll", BridgeSystemModuleBaseToken + 30 },
        { L"d3d11.dll", BridgeSystemModuleBaseToken + 31 },
        { L"d3d12.dll", BridgeSystemModuleBaseToken + 32 },
        { L"d3dcompiler_47.dll", BridgeSystemModuleBaseToken + 33 },
        { L"psapi.dll", BridgeSystemModuleBaseToken + 34 },
        { L"dwmapi.dll", BridgeSystemModuleBaseToken + 35 },
        { L"uxtheme.dll", BridgeSystemModuleBaseToken + 36 },
        { L"wer.dll", BridgeSystemModuleBaseToken + 37 },
        { L"powrprof.dll", BridgeSystemModuleBaseToken + 38 },
        { L"normaliz.dll", BridgeSystemModuleBaseToken + 39 },
        { L"winmm.dll", BridgeSystemModuleBaseToken + 40 },
        { L"propsys.dll", BridgeSystemModuleBaseToken + 41 },
        { L"dwrite.dll", BridgeSystemModuleBaseToken + 42 },
        { L"d2d1.dll", BridgeSystemModuleBaseToken + 43 },
        { L"xaudio2_8.dll", BridgeSystemModuleBaseToken + 44 },
        { L"xaudio2_9.dll", BridgeSystemModuleBaseToken + 45 },
        { L"xmllite.dll", BridgeSystemModuleBaseToken + 46 },
    };

    HMODULE GuestMainModule()
    {
        return reinterpret_cast<HMODULE>(GuestMainModuleToken);
    }

    HMODULE GuestMainModuleHandle()
    {
        const BYTE* imageBase = CurrentGuestImageBase();
        return imageBase
            ? reinterpret_cast<HMODULE>(const_cast<BYTE*>(imageBase))
            : GuestMainModule();
    }

    bool IsGuestMainModule(HMODULE module)
    {
        const BYTE* imageBase = CurrentGuestImageBase();
        return module == nullptr ||
            module == GuestMainModule() ||
            (imageBase && reinterpret_cast<const BYTE*>(module) == imageBase);
    }

    DWORD ResourceStatusError(GuestResourceStatus status)
    {
        switch (status)
        {
        case GuestResourceStatus::Success: return ERROR_SUCCESS;
        case GuestResourceStatus::InvalidParameter: return ERROR_INVALID_PARAMETER;
        case GuestResourceStatus::ModuleNotFound: return ERROR_MOD_NOT_FOUND;
        case GuestResourceStatus::TypeNotFound: return ERROR_RESOURCE_TYPE_NOT_FOUND;
        case GuestResourceStatus::NameNotFound: return ERROR_RESOURCE_NAME_NOT_FOUND;
        case GuestResourceStatus::LanguageNotFound: return ERROR_RESOURCE_LANG_NOT_FOUND;
        case GuestResourceStatus::InvalidImage:
        case GuestResourceStatus::InvalidData:
        default:
            return ERROR_RESOURCE_DATA_NOT_FOUND;
        }
    }

    HRSRC RegisterGuestResource(const GuestResourceData& resource)
    {
        try
        {
            std::lock_guard<std::mutex> guard(g_guestResourcesLock);
            for (const auto& existing : g_guestResources)
            {
                if (existing.second.module == resource.module &&
                    existing.second.data == resource.data &&
                    existing.second.size == resource.size &&
                    existing.second.language == resource.language)
                {
                    return reinterpret_cast<HRSRC>(existing.first);
                }
            }
            ULONG_PTR token = g_nextGuestResourceHandle.fetch_add(1);
            if (token <= 0xffff)
            {
                token = 0x73000000;
                g_nextGuestResourceHandle.store(token + 1);
            }
            g_guestResources[token] = resource;
            return reinterpret_cast<HRSRC>(token);
        }
        catch (...)
        {
            return nullptr;
        }
    }

    bool LookupGuestResource(HANDLE handle, GuestResourceData* resource)
    {
        if (!handle)
        {
            return false;
        }
        try
        {
            std::lock_guard<std::mutex> guard(g_guestResourcesLock);
            const auto found = g_guestResources.find(reinterpret_cast<ULONG_PTR>(handle));
            if (found == g_guestResources.end())
            {
                return false;
            }
            if (resource) *resource = found->second;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ResourceModuleMatches(HMODULE requested, HMODULE actual)
    {
        if (IsGuestMainModule(requested) ||
            reinterpret_cast<const BYTE*>(requested) == CurrentGuestImageBase())
        {
            return actual == GuestMainModule();
        }
        return requested == actual;
    }

    HMODULE NormalizeResourceModule(HMODULE module)
    {
        return IsGuestMainModule(module) ||
            reinterpret_cast<const BYTE*>(module) == CurrentGuestImageBase()
            ? GuestMainModule()
            : module;
    }

    bool EnumeratesLocalResources(DWORD flags)
    {
        // MUI satellite probing is intentionally deferred. Zero is the legacy
        // API behavior; otherwise enumerate the language-neutral image only
        // when RESOURCE_ENUM_LN is explicitly requested.
        return flags == 0 || (flags & RESOURCE_ENUM_LN) != 0;
    }

    LPWSTR ResourceIdentifierPointer(const GuestResourceIdentifier& identifier)
    {
        return identifier.ordinal
            ? reinterpret_cast<LPWSTR>(static_cast<ULONG_PTR>(identifier.id))
            : const_cast<LPWSTR>(identifier.text.c_str());
    }

    bool ConvertAnsiResourceIdentifier(
        LPCSTR value,
        std::wstring* storage,
        LPCWSTR* converted)
    {
        if (!value || !storage || !converted)
        {
            return false;
        }
        storage->clear();
        const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(value);
        if (raw <= 0xffff)
        {
            *converted = reinterpret_cast<LPCWSTR>(raw);
            return true;
        }
        const int required = ::MultiByteToWideChar(CP_ACP, 0, value, -1, nullptr, 0);
        if (required <= 0)
        {
            return false;
        }
        storage->resize(static_cast<size_t>(required));
        if (::MultiByteToWideChar(CP_ACP, 0, value, -1, &(*storage)[0], required) != required)
        {
            storage->clear();
            return false;
        }
        storage->resize(static_cast<size_t>(required - 1));
        *converted = storage->c_str();
        return true;
    }

    LPSTR ConvertResourceIdentifierToAnsi(
        const GuestResourceIdentifier& identifier,
        std::string* storage)
    {
        if (identifier.ordinal)
        {
            return reinterpret_cast<LPSTR>(static_cast<ULONG_PTR>(identifier.id));
        }
        if (!storage)
        {
            return nullptr;
        }
        storage->clear();
        const int required = ::WideCharToMultiByte(
            CP_ACP, 0, identifier.text.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (required <= 0)
        {
            return nullptr;
        }
        storage->resize(static_cast<size_t>(required));
        if (::WideCharToMultiByte(
            CP_ACP, 0, identifier.text.c_str(), -1, &(*storage)[0], required,
            nullptr, nullptr) != required)
        {
            storage->clear();
            return nullptr;
        }
        return &(*storage)[0];
    }

    BOOL InvokeEnumResourceTypeA(
        ENUMRESTYPEPROCA callback,
        HMODULE module,
        LPSTR type,
        LONG_PTR parameter)
    {
        __try
        {
            return callback(module, type, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }

    BOOL InvokeEnumResourceNameA(
        ENUMRESNAMEPROCA callback,
        HMODULE module,
        LPCSTR type,
        LPSTR name,
        LONG_PTR parameter)
    {
        __try
        {
            return callback(module, type, name, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }

    BOOL InvokeEnumResourceLanguageA(
        ENUMRESLANGPROCA callback,
        HMODULE module,
        LPCSTR type,
        LPCSTR name,
        WORD language,
        LONG_PTR parameter)
    {
        __try
        {
            return callback(module, type, name, language, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }

    BOOL InvokeEnumResourceType(
        ENUMRESTYPEPROCW callback,
        HMODULE module,
        LPWSTR type,
        LONG_PTR parameter)
    {
        __try
        {
            return callback(module, type, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }

    BOOL InvokeEnumResourceName(
        ENUMRESNAMEPROCW callback,
        HMODULE module,
        LPCWSTR type,
        LPWSTR name,
        LONG_PTR parameter)
    {
        __try
        {
            return callback(module, type, name, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }

    BOOL InvokeEnumResourceLanguage(
        ENUMRESLANGPROCW callback,
        HMODULE module,
        LPCWSTR type,
        LPCWSTR name,
        WORD language,
        LONG_PTR parameter)
    {
        __try
        {
            return callback(module, type, name, language, parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return FALSE;
        }
    }

    const BridgeSystemModule* FindBridgeSystemModule(LPCWSTR requestedName)
    {
        if (!requestedName) return nullptr;
        std::wstring name = requestedName;
        if (std::wcspbrk(requestedName, L"\\/:"))
        {
            const auto storage = CurrentGuestStorageContext();
            std::wstring path;
            if (!storage || !storage->CanonicalPath(requestedName, &path, nullptr)) return nullptr;
            const auto separator = path.find_last_of(L'\\');
            if (separator == std::wstring::npos ||
                _wcsicmp(path.substr(0, separator).c_str(), L"C:\\Windows\\System32") != 0)
                return nullptr;
            name = path.substr(separator + 1);
        }
        if (name.empty()) return nullptr;
        if (name.find(L'.') == std::wstring::npos) name += L".dll";
        name = ApiSetHostLibrary(name);

        for (const auto& candidate : BridgeSystemModules)
        {
            if (_wcsicmp(name.c_str(), candidate.library) == 0)
            {
                if (candidate.token == BridgeSystemModuleBaseToken + 33 && !HasHostShaderCompiler())
                    return nullptr;
                if (candidate.token == BridgeSystemModuleBaseToken + 44 && !HasHostXAudio(8)) return nullptr;
                if (candidate.token == BridgeSystemModuleBaseToken + 45 && !HasHostXAudio(9)) return nullptr;
                return &candidate;
            }
        }

        return nullptr;
    }

    const BridgeSystemModule* FindBridgeSystemModule(HMODULE module)
    {
        for (const auto& candidate : BridgeSystemModules)
        {
            if (module == reinterpret_cast<HMODULE>(candidate.token))
            {
                return &candidate;
            }
        }
        return nullptr;
    }

    bool PreferGuestModuleImage(const BridgeSystemModule* module)
    {
        // Keep a single WINMM facade for static and dynamic MMIO consumers.
        // A full app-local override still takes precedence at both call sites.
        if (module && !_wcsicmp(module->library, L"winmm.dll"))
        {
            auto loader = CurrentGuestModuleLoader();
            if (loader && loader->HasDllProvider(LiberNTProviders::Mmio)) return false;
        }
        return module && PreferredLibraryProvider(module->library) != LibraryPreference::BridgeFirst;
    }

    bool IsUnqualifiedLibraryName(LPCWSTR name)
    {
        return name && !std::wcspbrk(name, L"\\/:");
    }

    bool CopyAsciiImportName(LPCSTR source, std::wstring* destination)
    {
        if (!source || !destination)
        {
            return false;
        }
        destination->clear();
        for (size_t index = 0; source[index] != '\0'; ++index)
        {
            const unsigned char character = static_cast<unsigned char>(source[index]);
            if (character > 0x7f || index >= 255)
            {
                return false;
            }
            destination->push_back(static_cast<wchar_t>(character));
        }
        return !destination->empty();
    }

    FARPROC ResolveBridgeSystemProcedure(
        const BridgeSystemModule& module,
        LPCSTR nameOrOrdinal,
        DWORD* error)
    {
        if (!nameOrOrdinal)
        {
            *error = ERROR_INVALID_PARAMETER;
            RuntimeDiagnostics::Record(L"DYNAMIC IMPORT FAILED: " + std::wstring(module.library) + L" has an empty symbol.");
            return nullptr;
        }

        ImportedSymbol symbol;
        symbol.library = module.library;
        const ULONG_PTR rawSymbol = reinterpret_cast<ULONG_PTR>(nameOrOrdinal);
        if (rawSymbol <= 0xffff)
        {
            symbol.importedByOrdinal = true;
            symbol.ordinal = static_cast<WORD>(rawSymbol);
        }
        else if (!CopyAsciiImportName(nameOrOrdinal, &symbol.name))
        {
            *error = ERROR_NO_UNICODE_TRANSLATION;
            RuntimeDiagnostics::Record(L"DYNAMIC IMPORT FAILED: " + std::wstring(module.library) + L" has an invalid ANSI symbol.");
            return nullptr;
        }

        GuestModuleLoader* loader = CurrentGuestModuleLoader();
        const ImportResolution resolution = loader
            ? loader->ResolveImport(symbol, 0, error)
            : ResolveRuntimeImport(symbol);
        if (resolution.targetAddress == 0)
        {
            *error = ERROR_PROC_NOT_FOUND;
            RuntimeDiagnostics::Record(
                L"DYNAMIC IMPORT MISSING: " + std::wstring(module.library) + L"!" +
                (symbol.importedByOrdinal ? (L"#" + std::to_wstring(symbol.ordinal)) : symbol.name));
            return nullptr;
        }

        *error = ERROR_SUCCESS;
        RuntimeDiagnostics::Record(
            L"DYNAMIC IMPORT OK: " + std::wstring(module.library) + L"!" +
            (symbol.importedByOrdinal ? (L"#" + std::to_wstring(symbol.ordinal)) : symbol.name) +
            L" source='" + resolution.note + L"'.");
        return reinterpret_cast<FARPROC>(static_cast<ULONG_PTR>(resolution.targetAddress));
    }

    void SetGuestLastError(DWORD error)
    {
        g_guestLastError = error;
    }

    GuestStorageContext* CurrentStorageOrFail()
    {
        GuestStorageContext* storage = CurrentGuestStorageContext();
        if (!storage)
        {
            SetGuestLastError(ERROR_INVALID_FUNCTION);
        }
        return storage;
    }

    GuestKernelContext* CurrentKernelOrFail()
    {
        GuestKernelContext* kernel = CurrentGuestKernelContext();
        if (!kernel)
        {
            SetGuestLastError(ERROR_INVALID_FUNCTION);
        }
        return kernel;
    }

    GuestModuleLoader* CurrentModuleLoaderOrFail()
    {
        GuestModuleLoader* loader = CurrentGuestModuleLoader();
        if (!loader)
        {
            SetGuestLastError(ERROR_INVALID_FUNCTION);
        }
        return loader;
    }

    bool CopyGuestString(const std::wstring& value, DWORD capacity, LPWSTR buffer, DWORD* result)
    {
        const DWORD required = static_cast<DWORD>(value.size() + 1);
        if (capacity == 0)
        {
            *result = required;
            return true;
        }
        if (!buffer)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            *result = 0;
            return false;
        }
        if (capacity < required)
        {
            buffer[0] = L'\0';
            SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
            *result = required;
            return false;
        }

        memcpy(buffer, value.c_str(), required * sizeof(wchar_t));
        *result = static_cast<DWORD>(value.size());
        SetGuestLastError(ERROR_SUCCESS);
        return true;
    }

    UINT GuestFileApiCodePage()
    {
        const auto kernel = CurrentGuestKernelContext();
        return kernel && !kernel->FileApisUseAnsi() ? CP_OEMCP : CP_ACP;
    }

    DWORD CopyGuestAnsiString(LPCWSTR value, DWORD capacity, LPSTR buffer, UINT codePage = CP_ACP)
    {
        const int required = BridgeWideCharToMultiByte(codePage, 0, value, -1, nullptr, 0, nullptr, nullptr);
        if (!required || !capacity) return static_cast<DWORD>(required);
        if (!buffer)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        if (capacity < static_cast<DWORD>(required))
        {
            buffer[0] = '\0';
            SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
            return static_cast<DWORD>(required);
        }
        if (!BridgeWideCharToMultiByte(codePage, 0, value, -1, buffer, required, nullptr, nullptr))
            return 0;
        return static_cast<DWORD>(required - 1);
    }

    // Optional Win32 root paths preserve nullptr through the ANSI adapter.
    bool DecodeGuestAnsiPath(LPCSTR path, std::wstring& decoded, UINT codePage = GuestFileApiCodePage())
    {
        if (!path) return true;
        const int count = BridgeMultiByteToWideChar(codePage, 0, path, -1, nullptr, 0);
        if (!count) return false;
        try { decoded.resize(static_cast<size_t>(count)); }
        catch (const std::bad_alloc&)
        {
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return false;
        }
        return BridgeMultiByteToWideChar(codePage, 0, path, -1, decoded.data(), count) == count;
    }

    constexpr wchar_t GuestWindowsDirectory[] = L"C:\\Windows";
    constexpr wchar_t GuestSystemDirectory[] = L"C:\\Windows\\System32";
    constexpr wchar_t GuestVolumeLabel[] = L"Win32Bridge";
    constexpr wchar_t GuestFileSystemName[] = L"NTFS";
    constexpr DWORD GuestFileSystemFlags = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK;
    constexpr DWORD GuestMaximumFileComponent = 255;
    constexpr DWORD GuestSectorSize = 512;
    constexpr DWORD GuestSectorsPerCluster = 8;
    constexpr DWORD GuestClusterSize = GuestSectorSize * GuestSectorsPerCluster;
    constexpr FILE_STORAGE_INFO GuestStorageGeometry{
        GuestSectorSize, GuestSectorSize, GuestSectorSize, GuestSectorSize, 0, MAXDWORD, MAXDWORD};

    bool IsKernelLibrary(const std::wstring& library)
    {
        return _wcsicmp(library.c_str(), L"kernel32.dll") == 0 ||
            _wcsicmp(library.c_str(), L"kernelbase.dll") == 0 ||
            _wcsicmp(library.c_str(), L"ntdll.dll") == 0 ||
            _wcsnicmp(library.c_str(), L"api-ms-win-core-", 16) == 0;
    }

    bool IsGuestModuleName(const std::wstring& modulePath, LPCWSTR requestedName)
    {
        if (!requestedName)
        {
            return true;
        }

        const size_t slash = modulePath.find_last_of(L"\\\\/");
        const wchar_t* fileName = slash == std::wstring::npos
            ? modulePath.c_str()
            : modulePath.c_str() + slash + 1;
        return _wcsicmp(requestedName, modulePath.c_str()) == 0 ||
            _wcsicmp(requestedName, fileName) == 0;
    }

    bool IsVirtualDriveRoot(LPCWSTR path)
    {
        return !path || !*path || _wcsicmp(path, L"C:") == 0 ||
            _wcsicmp(path, L"C:\\") == 0 || _wcsicmp(path, L"\\\\?\\C:\\") == 0 ||
            _wcsicmp(path, GuestVolumeGuidPath) == 0;
    }
}

void Win32Bridge::Bridge::ResetGuestResourceHandles()
{
    {
        std::lock_guard<std::mutex> guard(g_guestResourcesLock);
        g_guestResources.clear();
        g_nextGuestResourceHandle.store(0x73000000);
    }
    ResetGuestFileMappings();
    ResetGuestDirectoryWatches();
    ResetGuestApcs();
}

void Win32Bridge::Bridge::ReleaseGuestFileMappingViews()
{
    const auto kernel = CurrentGuestKernelContext();
    std::lock_guard<std::mutex> guard(g_fileMappingsLock);
    for (auto it = g_fileMappingViews.begin(); it != g_fileMappingViews.end();)
    {
        if (it->second.owner == kernel) it = g_fileMappingViews.erase(it);
        else ++it;
    }
}

void Win32Bridge::Bridge::ReleaseGuestVirtualMemory()
{
    const auto kernel = CurrentGuestKernelContext();
    std::lock_guard<std::mutex> guard(g_guestVirtualMemoryLock);
    for (auto it = g_guestVirtualMemory.begin(); it != g_guestVirtualMemory.end();)
    {
        if (it->second.owner != kernel) { ++it; continue; }
        ::VirtualFree(reinterpret_cast<void*>(it->first), 0, MEM_RELEASE);
        it = g_guestVirtualMemory.erase(it);
    }
}

void Win32Bridge::Bridge::NotifyGuestDirectoryChange(
    const std::wstring& path, DWORD action, DWORD changeFilter)
{
    if (path.empty()) return;
    DeliverGuestDirectoryChanges({ GuestDirectoryChange{ path, action, changeFilter } });
}

void Win32Bridge::Bridge::CancelGuestFileIo(const void* fileDescription, const GuestKernelContext* owner)
{
    CancelGuestFileRequests(fileDescription, owner, 0);
}

void Win32Bridge::Bridge::NotifyGuestDirectoryRename(
    const std::wstring& oldPath, const std::wstring& newPath,
    DWORD changeFilter)
{
    DeliverGuestDirectoryChanges({
        GuestDirectoryChange{ oldPath, FILE_ACTION_RENAMED_OLD_NAME, changeFilter },
        GuestDirectoryChange{ newPath, FILE_ACTION_RENAMED_NEW_NAME, changeFilter }
    });
}

namespace {
    bool ReadHandleSecurityAttributes(LPSECURITY_ATTRIBUTES source, DWORD* flags, DWORD* error)
    {
        *flags = 0;
        if (!source) return true;
        __try
        {
            if (source->nLength < sizeof(SECURITY_ATTRIBUTES)) { *error = ERROR_INVALID_PARAMETER; return false; }
            if (source->bInheritHandle) *flags = 1u;
            return true;
        }
        __except(EXCEPTION_EXECUTE_HANDLER) { *error = ERROR_NOACCESS; return false; }
    }
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateFileW(
    LPCWSTR fileName,
    DWORD desiredAccess,
    DWORD shareMode,
    LPSECURITY_ATTRIBUTES security,
    DWORD creationDisposition,
    DWORD flagsAndAttributes,
    HANDLE templateFile)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD error = ERROR_SUCCESS;
    DWORD handleFlags = 0;
    if (!ReadHandleSecurityAttributes(security, &handleFlags, &error))
    { SetGuestLastError(error); return INVALID_HANDLE_VALUE; }
    if (!storage->CreateFile(
        fileName,
        desiredAccess,
        shareMode,
        creationDisposition,
        flagsAndAttributes,
        templateFile,
        &handle,
        &error))
    {
        SetGuestLastError(error);
        RuntimeDiagnostics::Record(
            L"STORAGE: CreateFileW failed; disposition " +
            std::to_wstring(creationDisposition) + L", flags/attributes " +
            std::to_wstring(flagsAndAttributes) + L", error " +
            std::to_wstring(error) + L".");
        return INVALID_HANDLE_VALUE;
    }
    const DWORD creationResult = error;
    if (!storage->FileHandleFlags(handle, &handleFlags, 1u, true, &error))
    { DWORD ignored = ERROR_SUCCESS; storage->CloseFile(handle, &ignored); SetGuestLastError(error); return INVALID_HANDLE_VALUE; }
    SetGuestLastError(creationResult);
    return handle;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateFileA(LPCSTR path, DWORD access, DWORD share,
    LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD attributes, HANDLE model)
{
    if (!path) { SetGuestLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
    std::wstring wide;
    if (!DecodeGuestAnsiPath(path, wide)) return INVALID_HANDLE_VALUE;
    try
    {
        return BridgeCreateFileW(wide.c_str(), access, share, security, disposition, attributes, model);
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

#include "Bridge/ConsoleShims.inl"

namespace
{
    HANDLE WINAPI BridgeCreateFile2(LPCWSTR path, DWORD access, DWORD share, DWORD disposition,
        const CREATEFILE2_EXTENDED_PARAMETERS* parameters) try
    {
        CREATEFILE2_EXTENDED_PARAMETERS input{};
        if (parameters)
        {
            DWORD size = 0;
            if (!CopyConsoleBytes(&size, parameters, sizeof(size)))
            { SetGuestLastError(ERROR_NOACCESS); return INVALID_HANDLE_VALUE; }
            if (size < sizeof(input))
            { SetGuestLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
            if (!CopyConsoleBytes(&input, parameters, sizeof(input)))
            { SetGuestLastError(ERROR_NOACCESS); return INVALID_HANDLE_VALUE; }
        }
        // The split fields cannot apply file-open flags from dwFileAttributes
        // or mutate attributes through dwFileFlags.
        const DWORD options = (input.dwFileAttributes & 0x0000ffffu) | (input.dwFileFlags & 0xffff0000u);
        return BridgeCreateFileW(path, access, share, input.lpSecurityAttributes,
            disposition, options, input.hTemplateFile);
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

#include "Bridge/PipeShims.inl"
#include "Bridge/OverlappedDiskIo.inl"

namespace
{
    bool BeginGuestDiskIo(LPOVERLAPPED overlapped, ULONGLONG& offset, HANDLE& event)
    {
        if (!overlapped) return true;
        OVERLAPPED captured{};
        if (!CopyConsoleBytes(&captured, overlapped, sizeof(captured)) ||
            !WriteGuestIoStatus(overlapped, GuestIoPending, 0))
            return false;
        offset = (static_cast<ULONGLONG>(captured.OffsetHigh) << 32) | captured.Offset;
        event = captured.hEvent;
        if (const auto kernel = CurrentGuestKernelContext())
            if (const HANDLE handle = GuestOverlappedEvent(event)) kernel->ResetEvent(handle, nullptr);
        return true;
    }

    bool FinishGuestDiskIo(const GuestIoCompletionBinding& binding, LPOVERLAPPED overlapped,
        HANDLE event, DWORD bytes, DWORD& error)
    {
        if (!overlapped) return error == ERROR_SUCCESS;
        if (!WriteGuestIoStatus(overlapped, GuestNtStatusForIoError(error), error ? 0 : bytes))
        {
            error = ERROR_NOACCESS;
            return false;
        }
        if (error) return false; // Immediate failures do not generate completion packets.
        if (const auto kernel = CurrentGuestKernelContext())
            if (const HANDLE handle = GuestOverlappedEvent(event)) kernel->SetEvent(handle, nullptr);
        void* const context = reinterpret_cast<ULONG_PTR>(event) & 1 ? nullptr : overlapped;
        const DWORD posted = PostGuestFileCompletion(binding, overlapped, context, GuestOverlappedEvent(event),
            ERROR_SUCCESS, bytes, false);
        if (posted != ERROR_SUCCESS && posted != ERROR_NOT_FOUND && posted != ERROR_INVALID_HANDLE)
            error = posted;
        return error == ERROR_SUCCESS;
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeReadFile(
    HANDLE file,
    LPVOID buffer,
    DWORD bytesToRead,
    LPDWORD bytesRead,
    LPOVERLAPPED overlapped)
{
    if (auto kernel = CurrentGuestKernelContext())
        if (kernel->Pipes().Owns(file))
        {
            if (overlapped) { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
            return TransferPipe(file, buffer, bytesToRead, bytesRead, false);
        }
    if (auto kernel = CurrentGuestKernelContext())
        if (kernel->Console().Owns(file))
        {
            if (overlapped) { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
            DWORD completed = 0;
            const BOOL result = BridgeReadConsoleA(file, buffer, bytesToRead, &completed, nullptr);
            if (bytesRead) *bytesRead = completed;
            return result;
        }
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }
    const auto captured = storage->CaptureDiskFile(file);
    if (captured.IsOverlapped() && (!overlapped || bytesToRead))
    {
        SetGuestLastError(SubmitGuestDiskRequest(*storage, file, captured, false, buffer,
            bytesToRead, bytesRead, overlapped, nullptr));
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    DWORD completed = 0;
    HANDLE event = nullptr;
    ULONGLONG offset = 0;
    if (!BeginGuestDiskIo(overlapped, offset, event))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    const auto binding = overlapped ? storage->IoCompletionBinding(file) : GuestIoCompletionBinding{};
    const auto fileSignal = storage->LookupFileSignal(file);
    fileSignal.Begin();
    const bool read = overlapped
        ? storage->ReadFileAt(file, buffer, bytesToRead, offset, &completed, &error)
        : storage->ReadFile(file, buffer, bytesToRead, &completed, &error);
    if (!read && !error) error = ERROR_READ_FAULT;
    if (read && overlapped && bytesToRead && !completed) error = ERROR_HANDLE_EOF;
    if (bytesRead && !CopyConsoleBytes(bytesRead, &completed, sizeof(completed))) error = ERROR_NOACCESS;
    const bool finished = FinishGuestDiskIo(binding, overlapped, event, completed, error);
    if (!captured.IsOverlapped() || !GuestOverlappedEvent(event)) fileSignal.Complete();
    SetGuestLastError(error);
    return finished ? TRUE : FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeWriteFile(
    HANDLE file,
    LPCVOID buffer,
    DWORD bytesToWrite,
    LPDWORD bytesWritten,
    LPOVERLAPPED overlapped)
{
    if (auto kernel = CurrentGuestKernelContext())
        if (kernel->Pipes().Owns(file))
        {
            if (overlapped) { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
            return TransferPipe(file, const_cast<void*>(buffer), bytesToWrite, bytesWritten, true);
        }
    if (auto kernel = CurrentGuestKernelContext())
        if (kernel->Console().Owns(file))
        {
            if (overlapped) { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
            DWORD completed = 0;
            const BOOL result = BridgeWriteConsoleA(file, buffer, bytesToWrite, &completed, nullptr);
            if (bytesWritten) *bytesWritten = completed;
            return result;
        }
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }
    const auto captured = storage->CaptureDiskFile(file);
    if (captured.IsOverlapped() && (!overlapped || bytesToWrite))
    {
        SetGuestLastError(SubmitGuestDiskRequest(*storage, file, captured, true, const_cast<void*>(buffer),
            bytesToWrite, bytesWritten, overlapped, nullptr));
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    DWORD completed = 0;
    HANDLE event = nullptr;
    ULONGLONG offset = 0;
    if (!BeginGuestDiskIo(overlapped, offset, event))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    const auto binding = overlapped ? storage->IoCompletionBinding(file) : GuestIoCompletionBinding{};
    const auto fileSignal = storage->LookupFileSignal(file);
    fileSignal.Begin();
    const bool written = overlapped
        ? storage->WriteFileAt(file, buffer, bytesToWrite, offset, &completed, &error)
        : storage->WriteFile(file, buffer, bytesToWrite, &completed, &error);
    if (!written && !error) error = ERROR_WRITE_FAULT;
    if (bytesWritten && !CopyConsoleBytes(bytesWritten, &completed, sizeof(completed))) error = ERROR_NOACCESS;
    const bool finished = FinishGuestDiskIo(binding, overlapped, event, completed, error);
    if (!captured.IsOverlapped() || !GuestOverlappedEvent(event)) fileSignal.Complete();
    if (!finished)
    {
        SetGuestLastError(error);
        RuntimeDiagnostics::Record(
            L"STORAGE: WriteFile failed for handle " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(file)) + L"; requested " +
            std::to_wstring(bytesToWrite) + L" byte(s), error " +
            std::to_wstring(error) + L".");
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetOverlappedResult(
    HANDLE file, LPOVERLAPPED overlapped, LPDWORD bytesTransferred, BOOL wait)
{
    if (!overlapped || !bytesTransferred)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (overlapped->Internal == GuestIoPending && wait)
    {
        const HANDLE event = GuestOverlappedEvent(overlapped->hEvent);
        if (BridgeWaitForSingleObject(event ? event : file, INFINITE) == WAIT_FAILED) return FALSE;
    }
    if (overlapped->Internal == GuestIoPending)
    {
        SetGuestLastError(ERROR_IO_INCOMPLETE);
        return FALSE;
    }
    if (overlapped->Internal != 0)
    {
        SetGuestLastError(GuestErrorForIoStatus(overlapped->Internal));
        return FALSE;
    }
    *bytesTransferred = static_cast<DWORD>(overlapped->InternalHigh);
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetOverlappedResultEx(
    HANDLE file, LPOVERLAPPED overlapped, LPDWORD bytesTransferred,
    DWORD milliseconds, BOOL alertable)
{
    if (!overlapped || !bytesTransferred)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (overlapped->Internal == GuestIoPending)
    {
        const HANDLE event = GuestOverlappedEvent(overlapped->hEvent);
        const DWORD waitResult = BridgeWaitForSingleObjectEx(event ? event : file, milliseconds, alertable);
        if (waitResult == WAIT_FAILED) return FALSE;
        if (waitResult != WAIT_OBJECT_0)
        {
            SetGuestLastError(waitResult);
            return FALSE;
        }
    }
    return BridgeGetOverlappedResult(file, overlapped, bytesTransferred, FALSE);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCloseHandle(HANDLE object)
{
    auto kernel = CurrentGuestKernelContext();
    if (kernel)
    {
        DWORD error = ERROR_INVALID_HANDLE;
        if (kernel->Pipes().Owns(object))
        { const bool result = kernel->Pipes().Close(object, &error); SetGuestLastError(error); return result ? TRUE : FALSE; }
        if (kernel->Console().Owns(object))
        { const bool result = kernel->Console().Close(object, &error); SetGuestLastError(error); return result ? TRUE : FALSE; }
        if (kernel->Owns(object))
        { const bool result = kernel->CloseHandle(object, &error); SetGuestLastError(error); return result ? TRUE : FALSE; }
    }

    GuestStorageContext* storage = CurrentGuestStorageContext();
    if (!storage)
    {
        SetGuestLastError(kernel ? ERROR_INVALID_HANDLE : ERROR_INVALID_FUNCTION);
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->CloseFile(object, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetFileSizeEx(HANDLE file, PLARGE_INTEGER fileSize)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->GetFileSize(file, fileSize, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetFileSize(HANDLE file, LPDWORD fileSizeHigh)
{
    LARGE_INTEGER size{};
    if (!BridgeGetFileSizeEx(file, &size))
    {
        return INVALID_FILE_SIZE;
    }
    const ULONGLONG value = static_cast<ULONGLONG>(size.QuadPart);
    if (fileSizeHigh)
    {
        *fileSizeHigh = static_cast<DWORD>(value >> 32);
    }
    return static_cast<DWORD>(value);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetFilePointerEx(
    HANDLE file,
    LARGE_INTEGER distance,
    PLARGE_INTEGER newPosition,
    DWORD moveMethod)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->SetFilePointer(file, distance, newPosition, moveMethod, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeSetFilePointer(HANDLE file, LONG distance, PLONG distanceHigh, DWORD moveMethod)
{
    LARGE_INTEGER request{};
    request.LowPart = static_cast<DWORD>(distance);
    if (distanceHigh)
    {
        request.HighPart = *distanceHigh;
    }
    LARGE_INTEGER position{};
    if (!BridgeSetFilePointerEx(file, request, &position, moveMethod))
    {
        return INVALID_SET_FILE_POINTER;
    }
    if (distanceHigh)
    {
        *distanceHigh = position.HighPart;
    }
    return position.LowPart;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFlushFileBuffers(HANDLE file)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->FlushFile(file, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCreateDirectoryW(LPCWSTR path, LPSECURITY_ATTRIBUTES)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->CreateDirectory(path, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDeleteFileW(LPCWSTR path)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->DeleteGuestFile(path, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeMoveFileW(LPCWSTR existingFileName, LPCWSTR newFileName)
{
    return BridgeMoveFileExW(existingFileName, newFileName, MOVEFILE_COPY_ALLOWED);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeMoveFileExW(
    LPCWSTR existingFileName,
    LPCWSTR newFileName,
    DWORD flags)
{
    return BridgeMoveFileWithProgressW(existingFileName, newFileName, nullptr, nullptr, flags);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeRemoveDirectoryW(LPCWSTR path)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->RemoveGuestDirectory(path, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetFileAttributesW(LPCWSTR path)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return INVALID_FILE_ATTRIBUTES;
    }

    DWORD error = ERROR_SUCCESS;
    const DWORD attributes = storage->GetGuestFileAttributes(path, &error);
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        SetGuestLastError(error);
        return INVALID_FILE_ATTRIBUTES;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return attributes;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetFileAttributesW(LPCWSTR path, DWORD attributes)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->SetGuestFileAttributes(path, attributes, &error))
    {
        SetGuestLastError(error);
        RuntimeDiagnostics::Record(
            L"STORAGE: SetFileAttributesW failed; attributes " +
            std::to_wstring(attributes) + L", error " +
            std::to_wstring(error) + L".");
        return FALSE;
    }
    RuntimeDiagnostics::Record(
        L"STORAGE: applied virtual file attributes " +
        std::to_wstring(attributes) + L".");
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeFindFirstFileW(LPCWSTR searchPattern, LPWIN32_FIND_DATAW findData)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD error = ERROR_SUCCESS;
    if (!storage->FindFirstGuestFile(searchPattern, findData, &handle, &error))
    {
        SetGuestLastError(error);
        const size_t length = searchPattern ? wcsnlen_s(searchPattern, 260) : 0;
        const std::wstring pattern = searchPattern
            ? std::wstring(searchPattern, length)
            : std::wstring(L"<null>");
        RecordStorageEnumeration((std::wstring(L"STORAGE: FindFirstFileW failed for virtual pattern '") +
            pattern + L"'; error " + std::to_wstring(error) + L".").c_str());
        return INVALID_HANDLE_VALUE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    RecordStorageEnumeration(L"STORAGE: FindFirstFileW returned virtual directory data.");
    return handle;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFindNextFileW(HANDLE findHandle, LPWIN32_FIND_DATAW findData)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->FindNextGuestFile(findHandle, findData, &error))
    {
        SetGuestLastError(error);
        if (error != ERROR_NO_MORE_FILES)
        {
            RecordStorageEnumeration((std::wstring(L"STORAGE: FindNextFileW failed; error ") +
                std::to_wstring(error) + L".").c_str());
        }
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFindClose(HANDLE findHandle)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->CloseFindHandle(findHandle, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetCurrentDirectoryW(LPCWSTR path)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!storage->SetCurrentDirectory(path, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetCurrentDirectoryW(DWORD bufferLength, LPWSTR buffer)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return 0;
    }

    DWORD result = 0;
    CopyGuestString(storage->CurrentDirectory(), bufferLength, buffer, &result);
    return result;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetTempPathW(DWORD bufferLength, LPWSTR buffer)
{
    const auto loader = CurrentGuestModuleLoader();
    if (!loader)
    {
        SetGuestLastError(ERROR_INVALID_FUNCTION);
        return 0;
    }

    try
    {
        std::wstring path;
        for (const auto* name : {L"TMP", L"TEMP", L"USERPROFILE"})
        {
            if (loader->Environment().Get(name, &path) && !path.empty()) break;
        }
        if (path.empty()) path = GuestWindowsDirectory;
        if (path.size() > MAX_PATH)
        {
            SetGuestLastError(ERROR_FILENAME_EXCED_RANGE);
            return 0;
        }

        wchar_t fullPath[MAX_PATH + 1]{};
        DWORD length = BridgeGetFullPathNameW(path.c_str(), ARRAYSIZE(fullPath), fullPath, nullptr);
        if (!length) return 0;
        if (length >= ARRAYSIZE(fullPath) || (length == MAX_PATH && fullPath[length - 1] != L'\\'))
        {
            SetGuestLastError(ERROR_FILENAME_EXCED_RANGE);
            return 0;
        }
        if (fullPath[length - 1] != L'\\') fullPath[length++] = L'\\';
        if (bufferLength <= length)
        {
            const wchar_t empty = L'\0';
            if (buffer && bufferLength && !CopyConsoleBytes(buffer, &empty, sizeof(empty)))
            {
                SetGuestLastError(ERROR_NOACCESS);
                return 0;
            }
            return length + 1;
        }
        if (!buffer || !CopyConsoleBytes(buffer, fullPath, (length + 1) * sizeof(wchar_t)))
        {
            SetGuestLastError(buffer ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
            return 0;
        }
        return length;
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetTempPath2W(DWORD bufferLength, LPWSTR buffer)
{
    // Guest processes use the standard non-SYSTEM temporary path policy.
    return BridgeGetTempPathW(bufferLength, buffer);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetLogicalDrives()
{
    // The bridge deliberately exposes only the one
    // LocalFolder-backed volume, rather than leaking host drives into a UWP
    // guest.  Some file managers obtain their root list through this compact
    // mask instead of GetLogicalDriveStringsW.
    SetGuestLastError(ERROR_SUCCESS);
    RecordStorageEnumeration(L"STORAGE: GetLogicalDrives returned virtual C: drive.");
    return 1u << (L'C' - L'A');
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetLogicalDriveStringsW(DWORD bufferLength, LPWSTR buffer)
{
    const std::wstring drives = L"C:\\";
    const DWORD required = static_cast<DWORD>(drives.size() + 2);
    if (bufferLength < required)
    {
        SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
        return required;
    }
    if (!buffer)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    memcpy(buffer, drives.c_str(), (drives.size() + 1) * sizeof(wchar_t));
    buffer[drives.size() + 1] = L'\0';
    SetGuestLastError(ERROR_SUCCESS);
    RecordStorageEnumeration(L"STORAGE: GetLogicalDriveStringsW returned virtual C: drive.");
    return static_cast<DWORD>(drives.size() + 1);
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetDriveTypeW(LPCWSTR rootPath)
{
    if (!IsVirtualDriveRoot(rootPath))
    {
        SetGuestLastError(ERROR_PATH_NOT_FOUND);
        return DRIVE_NO_ROOT_DIR;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return DRIVE_FIXED;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetDiskFreeSpaceExW(LPCWSTR rootPath, PULARGE_INTEGER available, PULARGE_INTEGER total, PULARGE_INTEGER freeBytes)
{
    const auto storage = CurrentGuestStorageContext();
    DWORD error = ERROR_INVALID_HANDLE;
    ULARGE_INTEGER callerFree{}, capacity{}, diskFree{};
    try
    {
        if (storage && storage->QueryDiskSpace(IsVirtualDriveRoot(rootPath) ? L"C:\\" : rootPath,
            callerFree, capacity, diskFree, &error))
        {
            if ((!available || CopyConsoleBytes(available, &callerFree, sizeof(callerFree))) &&
                (!total || CopyConsoleBytes(total, &capacity, sizeof(capacity))) &&
                (!freeBytes || CopyConsoleBytes(freeBytes, &diskFree, sizeof(diskFree)))) return TRUE;
            error = ERROR_NOACCESS;
        }
    }
    catch (const std::bad_alloc&)
    {
        error = ERROR_NOT_ENOUGH_MEMORY;
    }
    SetGuestLastError(error);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetDiskFreeSpaceW(LPCWSTR rootPath, LPDWORD sectors, LPDWORD bytes, LPDWORD freeClusters, LPDWORD totalClusters)
{
    if (!IsVirtualDriveRoot(rootPath) || !sectors || !bytes || !freeClusters || !totalClusters)
    {
        SetGuestLastError(!IsVirtualDriveRoot(rootPath) ? ERROR_PATH_NOT_FOUND : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ULARGE_INTEGER available{}, total{};
    if (!BridgeGetDiskFreeSpaceExW(rootPath, &available, &total, nullptr)) return FALSE;
    const auto free = static_cast<DWORD>((std::min)(available.QuadPart / GuestClusterSize, static_cast<ULONGLONG>(MAXDWORD)));
    const auto capacity = static_cast<DWORD>((std::min)(total.QuadPart / GuestClusterSize, static_cast<ULONGLONG>(MAXDWORD)));
    if (CopyConsoleBytes(sectors, &GuestSectorsPerCluster, sizeof(GuestSectorsPerCluster)) &&
        CopyConsoleBytes(bytes, &GuestSectorSize, sizeof(GuestSectorSize)) &&
        CopyConsoleBytes(freeClusters, &free, sizeof(free)) &&
        CopyConsoleBytes(totalClusters, &capacity, sizeof(capacity))) return TRUE;
    SetGuestLastError(ERROR_NOACCESS);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetVolumeInformationW(LPCWSTR rootPath, LPWSTR name, DWORD nameSize, LPDWORD serial, LPDWORD componentLength, LPDWORD flags, LPWSTR fsName, DWORD fsNameSize)
{
    if (!IsVirtualDriveRoot(rootPath)) { SetGuestLastError(ERROR_PATH_NOT_FOUND); return FALSE; }
    if ((name && nameSize < ARRAYSIZE(GuestVolumeLabel)) || (fsName && fsNameSize < ARRAYSIZE(GuestFileSystemName)))
    { SetGuestLastError(ERROR_MORE_DATA); return FALSE; }
    const DWORD volumeSerial = GuestStorageContext::VolumeSerialNumber();
    if ((name && !CopyConsoleBytes(name, GuestVolumeLabel, sizeof(GuestVolumeLabel))) ||
        (fsName && !CopyConsoleBytes(fsName, GuestFileSystemName, sizeof(GuestFileSystemName))) ||
        (serial && !CopyConsoleBytes(serial, &volumeSerial, sizeof(volumeSerial))) ||
        (componentLength && !CopyConsoleBytes(componentLength, &GuestMaximumFileComponent, sizeof(GuestMaximumFileComponent))) ||
        (flags && !CopyConsoleBytes(flags, &GuestFileSystemFlags, sizeof(GuestFileSystemFlags))))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    SetGuestLastError(ERROR_SUCCESS); return TRUE;
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetWindowsDirectoryW(LPWSTR buffer, UINT bufferLength)
{
    DWORD result = 0;
    CopyGuestString(GuestWindowsDirectory, bufferLength, buffer, &result);
    return result;
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetSystemDirectoryW(LPWSTR buffer, UINT bufferLength)
{
    DWORD result = 0;
    CopyGuestString(GuestSystemDirectory, bufferLength, buffer, &result);
    return result;
}


namespace
{
    UINT WINAPI BridgeGetWindowsDirectoryA(LPSTR buffer, UINT capacity)
    {
        return CopyGuestAnsiString(GuestWindowsDirectory, capacity, buffer);
    }

    UINT WINAPI BridgeGetSystemDirectoryA(LPSTR buffer, UINT capacity)
    {
        return CopyGuestAnsiString(GuestSystemDirectory, capacity, buffer);
    }

    DWORD WINAPI BridgeGetTempPathA(DWORD capacity, LPSTR buffer)
    {
        wchar_t path[MAX_PATH + 1]{};
        if (!BridgeGetTempPathW(ARRAYSIZE(path), path)) return 0;
        return CopyGuestAnsiString(path, capacity, buffer, GuestFileApiCodePage());
    }

    UINT GetGuestTempFileName(LPCWSTR path, LPCWSTR prefix, UINT unique, LPWSTR wideName, LPSTR ansiName)
    {
        if (!path || !*path || !prefix || (!wideName && !ansiName))
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        const size_t pathLength = wcslen(path);
        if (pathLength > MAX_PATH - 14)
        {
            SetGuestLastError(ERROR_BUFFER_OVERFLOW);
            return 0;
        }
        const DWORD attributes = BridgeGetFileAttributesW(path);
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        {
            SetGuestLastError(ERROR_DIRECTORY);
            return 0;
        }

        wchar_t candidate[MAX_PATH]{};
        wmemcpy(candidate, path, pathLength);
        size_t offset = pathLength;
        if (candidate[offset - 1] != L'\\' && candidate[offset - 1] != L'/')
            candidate[offset++] = L'\\';
        for (size_t index = 0; index < 3 && prefix[index]; ++index)
        {
            if (prefix[index] < L' ' || wcschr(L"\\/:*?\"<>|", prefix[index]))
            {
                SetGuestLastError(ERROR_INVALID_NAME);
                return 0;
            }
            candidate[offset++] = prefix[index];
        }

        // CREATE_NEW arbitrates collisions across sessions sharing the virtual drive.
        static std::atomic<UINT> nextSuffix{0};
        constexpr UINT SuffixCount = 0xffffu;
        const UINT start = unique ? (unique & SuffixCount)
            : (nextSuffix.fetch_add(1, std::memory_order_relaxed) % SuffixCount) + 1;
        for (UINT attempt = 0; attempt < SuffixCount; ++attempt)
        {
            const UINT suffix = unique ? start : ((start - 1 + attempt) % SuffixCount) + 1;
            swprintf_s(candidate + offset, ARRAYSIZE(candidate) - offset, L"%x.tmp", suffix);

            char encoded[MAX_PATH]{};
            if (ansiName && !BridgeWideCharToMultiByte(GuestFileApiCodePage(), 0, candidate, -1,
                encoded, ARRAYSIZE(encoded), nullptr, nullptr))
                return 0;

            if (!unique)
            {
                const HANDLE file = BridgeCreateFileW(candidate, GENERIC_WRITE, 0, nullptr,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE)
                {
                    const DWORD error = BridgeGetLastError();
                    if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) continue;
                    if (error == ERROR_ACCESS_DENIED)
                    {
                        const DWORD collision = BridgeGetFileAttributesW(candidate);
                        if (collision != INVALID_FILE_ATTRIBUTES && (collision & FILE_ATTRIBUTE_DIRECTORY))
                            continue;
                        SetGuestLastError(error);
                    }
                    return 0;
                }
                if (!BridgeCloseHandle(file)) return 0;
            }

            if (wideName) wcscpy_s(wideName, MAX_PATH, candidate);
            if (ansiName) strcpy_s(ansiName, MAX_PATH, encoded);
            SetGuestLastError(ERROR_SUCCESS);
            return unique ? unique : suffix;
        }
        SetGuestLastError(ERROR_FILE_EXISTS);
        return 0;
    }

    UINT WINAPI BridgeGetTempFileNameW(LPCWSTR path, LPCWSTR prefix, UINT unique, LPWSTR name)
    {
        return GetGuestTempFileName(path, prefix, unique, name, nullptr);
    }

    UINT WINAPI BridgeGetTempFileNameA(LPCSTR path, LPCSTR prefix, UINT unique, LPSTR name)
    {
        std::wstring widePath, widePrefix;
        if (!DecodeGuestAnsiPath(path, widePath) || !DecodeGuestAnsiPath(prefix, widePrefix))
            return 0;
        return GetGuestTempFileName(path ? widePath.c_str() : nullptr,
            prefix ? widePrefix.c_str() : nullptr, unique, nullptr, name);
    }

    HANDLE WINAPI BridgeCreateFileMappingA(HANDLE file, LPSECURITY_ATTRIBUTES security,
        DWORD protection, DWORD maximumSizeHigh, DWORD maximumSizeLow, LPCSTR name)
    {
        std::wstring wideName;
        if (!DecodeGuestAnsiPath(name, wideName, CP_ACP)) return nullptr;
        return BridgeCreateFileMappingW(file, security, protection, maximumSizeHigh, maximumSizeLow,
            name ? wideName.c_str() : nullptr);
    }

    HANDLE WINAPI BridgeOpenFileMappingA(DWORD access, BOOL inherit, LPCSTR name)
    {
        std::wstring wideName;
        if (!DecodeGuestAnsiPath(name, wideName, CP_ACP)) return nullptr;
        return BridgeOpenFileMappingW(access, inherit, name ? wideName.c_str() : nullptr);
    }

    DWORD WINAPI BridgeGetCompressedFileSizeA(LPCSTR name, LPDWORD sizeHigh)
    {
        std::wstring wideName;
        if (!DecodeGuestAnsiPath(name, wideName)) return INVALID_FILE_SIZE;
        return BridgeGetCompressedFileSizeW(name ? wideName.c_str() : nullptr, sizeHigh);
    }

    DWORD WINAPI BridgeGetLogicalDriveStringsA(DWORD capacity, LPSTR buffer)
    {
        constexpr char drives[] = "C:\\\0";
        if (capacity < sizeof(drives))
        {
            SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
            return sizeof(drives);
        }
        if (!buffer)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        memcpy(buffer, drives, sizeof(drives));
        SetGuestLastError(ERROR_SUCCESS);
        return sizeof(drives) - 1;
    }

    UINT WINAPI BridgeGetDriveTypeA(LPCSTR root)
    {
        std::wstring decoded;
        return DecodeGuestAnsiPath(root, decoded)
            ? BridgeGetDriveTypeW(root ? decoded.c_str() : nullptr) : DRIVE_NO_ROOT_DIR;
    }

    BOOL WINAPI BridgeGetDiskFreeSpaceA(LPCSTR root, LPDWORD sectors, LPDWORD bytes,
        LPDWORD freeClusters, LPDWORD totalClusters)
    {
        std::wstring decoded;
        return DecodeGuestAnsiPath(root, decoded) &&
            BridgeGetDiskFreeSpaceW(root ? decoded.c_str() : nullptr, sectors, bytes, freeClusters, totalClusters);
    }

    BOOL WINAPI BridgeGetDiskFreeSpaceExA(LPCSTR root, PULARGE_INTEGER available,
        PULARGE_INTEGER total, PULARGE_INTEGER freeBytes)
    {
        std::wstring decoded;
        return DecodeGuestAnsiPath(root, decoded) &&
            BridgeGetDiskFreeSpaceExW(root ? decoded.c_str() : nullptr, available, total, freeBytes);
    }

    BOOL WINAPI BridgeGetVolumeInformationA(LPCSTR root, LPSTR name, DWORD nameSize,
        LPDWORD serial, LPDWORD componentLength, LPDWORD flags, LPSTR fileSystem, DWORD fileSystemSize)
    {
        std::wstring decoded;
        if (!DecodeGuestAnsiPath(root, decoded)) return FALSE;
        wchar_t wideName[MAX_PATH]{}, wideFileSystem[MAX_PATH]{};
        DWORD volumeSerial = 0, maximumComponent = 0, fileSystemFlags = 0;
        if (!BridgeGetVolumeInformationW(root ? decoded.c_str() : nullptr,
            name ? wideName : nullptr, _countof(wideName), &volumeSerial, &maximumComponent,
            &fileSystemFlags, fileSystem ? wideFileSystem : nullptr, _countof(wideFileSystem))) return FALSE;

        const DWORD nameRequired = name ? CopyGuestAnsiString(wideName, 0, nullptr) : 0;
        const DWORD fileSystemRequired = fileSystem ? CopyGuestAnsiString(wideFileSystem, 0, nullptr) : 0;
        if ((name && !nameRequired) || (fileSystem && !fileSystemRequired)) return FALSE;
        if (nameSize < nameRequired || fileSystemSize < fileSystemRequired)
        {
            SetGuestLastError(ERROR_MORE_DATA);
            return FALSE;
        }
        if (name && !CopyGuestAnsiString(wideName, nameSize, name)) return FALSE;
        if (fileSystem && !CopyGuestAnsiString(wideFileSystem, fileSystemSize, fileSystem)) return FALSE;
        if (serial) *serial = volumeSerial;
        if (componentLength) *componentLength = maximumComponent;
        if (flags) *flags = fileSystemFlags;
        SetGuestLastError(ERROR_SUCCESS);
        return TRUE;
    }

    bool GetGuestModuleFilePath(HMODULE module, std::wstring& path, bool executableOnly = false)
    {
        if (const auto systemModule = FindBridgeSystemModule(module))
        {
            path = L"C:\\Windows\\System32\\" + std::wstring(systemModule->library);
        }
        else if (IsGuestMainModule(module))
        {
            GuestStorageContext* storage = CurrentStorageOrFail();
            if (!storage) return false;
            path = storage->ModulePath();
        }
        else
        {
            GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
            if (!loader) return false;
            DWORD error = ERROR_SUCCESS;
            if (!loader->GetModulePath(module, &path, &error, executableOnly))
            {
                SetGuestLastError(executableOnly && error == ERROR_MOD_NOT_FOUND ? ERROR_INVALID_HANDLE : error);
                return false;
            }
        }
        return true;
    }
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetModuleFileNameW(HMODULE module, LPWSTR buffer, DWORD bufferLength)
{
    std::wstring path;
    if (!GetGuestModuleFilePath(module, path)) return 0;
    DWORD result = 0;
    CopyGuestString(path, bufferLength, buffer, &result);
    return result;
}

namespace
{
HMODULE LookupGuestModuleByName(LPCWSTR moduleName, bool addReference, bool pin)
{
    const auto systemModule = FindBridgeSystemModule(moduleName);
    auto loader = CurrentGuestModuleLoader();
    const bool selectedProvider = loader && loader->HasDllProvider(moduleName);
    if (PreferGuestModuleImage(systemModule) || selectedProvider)
    {
        HMODULE module = nullptr;
        DWORD error = ERROR_MOD_NOT_FOUND;
        if (loader && loader->GetModuleHandle(moduleName, &module, &error, addReference, pin))
        {
            SetGuestLastError(ERROR_SUCCESS);
            return module;
        }
        if (selectedProvider || !IsUnqualifiedLibraryName(moduleName) || error != ERROR_MOD_NOT_FOUND)
        {
            SetGuestLastError(error);
            return nullptr;
        }
    }
    if (systemModule)
    {
        SetGuestLastError(ERROR_SUCCESS);
        RuntimeDiagnostics::Record(L"MODULE HANDLE: bridge " + std::wstring(systemModule->library) + L".");
        return reinterpret_cast<HMODULE>(systemModule->token);
    }

    GuestStorageContext* storage = CurrentStorageOrFail();
    if (!storage)
    {
        return nullptr;
    }

    if (IsGuestModuleName(storage->ModulePath(), moduleName))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return GuestMainModuleHandle();
    }

    loader = CurrentModuleLoaderOrFail();
    if (!loader) return nullptr;
    DWORD error = ERROR_SUCCESS;
    HMODULE module = nullptr;
    if (!loader->GetModuleHandle(moduleName, &module, &error, addReference, pin))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return module;
}
}

HMODULE WINAPI Win32Bridge::Bridge::BridgeGetModuleHandleW(LPCWSTR moduleName)
{
    return LookupGuestModuleByName(moduleName, false, false);
}

HMODULE WINAPI Win32Bridge::Bridge::BridgeGetModuleHandleA(LPCSTR moduleName)
{
    if (!moduleName)
    {
        return BridgeGetModuleHandleW(nullptr);
    }
    std::wstring wideName;
    for (size_t index = 0; moduleName[index] != '\0'; ++index)
    {
        const unsigned char value = static_cast<unsigned char>(moduleName[index]);
        if (value > 0x7f || index >= MAX_PATH)
        {
            SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
            return nullptr;
        }
        wideName.push_back(static_cast<wchar_t>(value));
    }
    return BridgeGetModuleHandleW(wideName.c_str());
}

HRSRC WINAPI Win32Bridge::Bridge::BridgeFindResourceA(
    HMODULE module,
    LPCSTR name,
    LPCSTR type)
{
    std::wstring wideNameStorage;
    std::wstring wideTypeStorage;
    LPCWSTR wideName = nullptr;
    LPCWSTR wideType = nullptr;
    if (!ConvertAnsiResourceIdentifier(name, &wideNameStorage, &wideName) ||
        !ConvertAnsiResourceIdentifier(type, &wideTypeStorage, &wideType))
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeFindResourceW(module, wideName, wideType);
}

HRSRC WINAPI Win32Bridge::Bridge::BridgeFindResourceW(
    HMODULE module,
    LPCWSTR name,
    LPCWSTR type)
{
    GuestResourceData resource;
    const GuestResourceStatus status =
        FindGuestResource(module, type, name, 0, false, &resource);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return nullptr;
    }
    const HRSRC handle = RegisterGuestResource(resource);
    SetGuestLastError(handle ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return handle;
}

HRSRC WINAPI Win32Bridge::Bridge::BridgeFindResourceExA(
    HMODULE module,
    LPCSTR type,
    LPCSTR name,
    WORD language)
{
    std::wstring wideNameStorage;
    std::wstring wideTypeStorage;
    LPCWSTR wideName = nullptr;
    LPCWSTR wideType = nullptr;
    if (!ConvertAnsiResourceIdentifier(name, &wideNameStorage, &wideName) ||
        !ConvertAnsiResourceIdentifier(type, &wideTypeStorage, &wideType))
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeFindResourceExW(module, wideType, wideName, language);
}

HRSRC WINAPI Win32Bridge::Bridge::BridgeFindResourceExW(
    HMODULE module,
    LPCWSTR type,
    LPCWSTR name,
    WORD language)
{
    GuestResourceData resource;
    const GuestResourceStatus status =
        FindGuestResource(module, type, name, language, true, &resource);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return nullptr;
    }
    const HRSRC handle = RegisterGuestResource(resource);
    SetGuestLastError(handle ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return handle;
}

HGLOBAL WINAPI Win32Bridge::Bridge::BridgeLoadResource(HMODULE module, HRSRC resourceHandle)
{
    GuestResourceData resource;
    if (!LookupGuestResource(resourceHandle, &resource) ||
        !ResourceModuleMatches(module, resource.module))
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return reinterpret_cast<HGLOBAL>(resourceHandle);
}

LPVOID WINAPI Win32Bridge::Bridge::BridgeLockResource(HGLOBAL resourceHandle)
{
    GuestResourceData resource;
    if (!LookupGuestResource(resourceHandle, &resource))
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return const_cast<BYTE*>(resource.data);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeSizeofResource(HMODULE module, HRSRC resourceHandle)
{
    GuestResourceData resource;
    if (!LookupGuestResource(resourceHandle, &resource) ||
        !ResourceModuleMatches(module, resource.module))
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    if (resource.size > MAXDWORD)
    {
        SetGuestLastError(ERROR_RESOURCE_DATA_NOT_FOUND);
        return 0;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(resource.size);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFreeResource(HGLOBAL resourceHandle)
{
    GuestResourceData resource;
    if (!LookupGuestResource(resourceHandle, &resource))
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    // Resource bytes belong to the mapped image. FreeResource is obsolete on
    // Win32 and does not release that storage; preserve the handle registry so
    // a later LockResource remains valid for the image lifetime.
    SetGuestLastError(ERROR_SUCCESS);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceTypesW(
    HMODULE module,
    ENUMRESTYPEPROCW callback,
    LONG_PTR parameter)
{
    if (!callback)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<GuestResourceIdentifier> types;
    const GuestResourceStatus status = EnumerateGuestResourceTypes(module, &types);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    const HMODULE callbackModule = NormalizeResourceModule(module);
    for (const auto& type : types)
    {
        if (!InvokeEnumResourceType(
            callback, callbackModule, ResourceIdentifierPointer(type), parameter))
        {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceTypesA(
    HMODULE module,
    ENUMRESTYPEPROCA callback,
    LONG_PTR parameter)
{
    if (!callback)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<GuestResourceIdentifier> types;
    const GuestResourceStatus status = EnumerateGuestResourceTypes(module, &types);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    const HMODULE callbackModule = NormalizeResourceModule(module);
    for (const auto& type : types)
    {
        std::string ansiType;
        LPSTR pointer = ConvertResourceIdentifierToAnsi(type, &ansiType);
        if (!pointer)
        {
            SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
            return FALSE;
        }
        if (!InvokeEnumResourceTypeA(callback, callbackModule, pointer, parameter))
        {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceTypesExA(
    HMODULE module,
    ENUMRESTYPEPROCA callback,
    LONG_PTR parameter,
    DWORD flags,
    LANGID)
{
    if (!EnumeratesLocalResources(flags))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FALSE;
    }
    return BridgeEnumResourceTypesA(module, callback, parameter);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceTypesExW(
    HMODULE module,
    ENUMRESTYPEPROCW callback,
    LONG_PTR parameter,
    DWORD flags,
    LANGID)
{
    if (!EnumeratesLocalResources(flags))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FALSE;
    }
    return BridgeEnumResourceTypesW(module, callback, parameter);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceNamesW(
    HMODULE module,
    LPCWSTR type,
    ENUMRESNAMEPROCW callback,
    LONG_PTR parameter)
{
    if (!callback || !type)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<GuestResourceIdentifier> names;
    const GuestResourceStatus status = EnumerateGuestResourceNames(module, type, &names);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    const HMODULE callbackModule = NormalizeResourceModule(module);
    for (const auto& name : names)
    {
        if (!InvokeEnumResourceName(
            callback, callbackModule, type, ResourceIdentifierPointer(name), parameter))
        {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceNamesA(
    HMODULE module,
    LPCSTR type,
    ENUMRESNAMEPROCA callback,
    LONG_PTR parameter)
{
    if (!callback || !type)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::wstring wideTypeStorage;
    LPCWSTR wideType = nullptr;
    if (!ConvertAnsiResourceIdentifier(type, &wideTypeStorage, &wideType))
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    std::vector<GuestResourceIdentifier> names;
    const GuestResourceStatus status = EnumerateGuestResourceNames(module, wideType, &names);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    const HMODULE callbackModule = NormalizeResourceModule(module);
    for (const auto& name : names)
    {
        std::string ansiName;
        LPSTR pointer = ConvertResourceIdentifierToAnsi(name, &ansiName);
        if (!pointer)
        {
            SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
            return FALSE;
        }
        if (!InvokeEnumResourceNameA(callback, callbackModule, type, pointer, parameter))
        {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceNamesExA(
    HMODULE module,
    LPCSTR type,
    ENUMRESNAMEPROCA callback,
    LONG_PTR parameter,
    DWORD flags,
    LANGID)
{
    if (!EnumeratesLocalResources(flags))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FALSE;
    }
    return BridgeEnumResourceNamesA(module, type, callback, parameter);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceNamesExW(
    HMODULE module,
    LPCWSTR type,
    ENUMRESNAMEPROCW callback,
    LONG_PTR parameter,
    DWORD flags,
    LANGID)
{
    if (!EnumeratesLocalResources(flags))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FALSE;
    }
    return BridgeEnumResourceNamesW(module, type, callback, parameter);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceLanguagesW(
    HMODULE module,
    LPCWSTR type,
    LPCWSTR name,
    ENUMRESLANGPROCW callback,
    LONG_PTR parameter)
{
    if (!callback || !type || !name)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<LANGID> languages;
    const GuestResourceStatus status =
        EnumerateGuestResourceLanguages(module, type, name, &languages);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    const HMODULE callbackModule = NormalizeResourceModule(module);
    for (LANGID language : languages)
    {
        if (!InvokeEnumResourceLanguage(
            callback, callbackModule, type, name, language, parameter))
        {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceLanguagesA(
    HMODULE module,
    LPCSTR type,
    LPCSTR name,
    ENUMRESLANGPROCA callback,
    LONG_PTR parameter)
{
    if (!callback || !type || !name)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::wstring wideTypeStorage;
    std::wstring wideNameStorage;
    LPCWSTR wideType = nullptr;
    LPCWSTR wideName = nullptr;
    if (!ConvertAnsiResourceIdentifier(type, &wideTypeStorage, &wideType) ||
        !ConvertAnsiResourceIdentifier(name, &wideNameStorage, &wideName))
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    std::vector<LANGID> languages;
    const GuestResourceStatus status =
        EnumerateGuestResourceLanguages(module, wideType, wideName, &languages);
    if (status != GuestResourceStatus::Success)
    {
        SetGuestLastError(ResourceStatusError(status));
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    const HMODULE callbackModule = NormalizeResourceModule(module);
    for (LANGID language : languages)
    {
        if (!InvokeEnumResourceLanguageA(
            callback, callbackModule, type, name, language, parameter))
        {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceLanguagesExA(
    HMODULE module,
    LPCSTR type,
    LPCSTR name,
    ENUMRESLANGPROCA callback,
    LONG_PTR parameter,
    DWORD flags,
    LANGID)
{
    if (!EnumeratesLocalResources(flags))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FALSE;
    }
    return BridgeEnumResourceLanguagesA(module, type, name, callback, parameter);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnumResourceLanguagesExW(
    HMODULE module,
    LPCWSTR type,
    LPCWSTR name,
    ENUMRESLANGPROCW callback,
    LONG_PTR parameter,
    DWORD flags,
    LANGID)
{
    if (!EnumeratesLocalResources(flags))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FALSE;
    }
    return BridgeEnumResourceLanguagesW(module, type, name, callback, parameter);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetTickCount()
{
    return static_cast<DWORD>(::GetTickCount64());
}

ULONGLONG WINAPI Win32Bridge::Bridge::BridgeGetTickCount64()
{
    return ::GetTickCount64();
}

BOOL WINAPI Win32Bridge::Bridge::BridgeQueryPerformanceCounter(PLARGE_INTEGER counter)
{
    if (!counter)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const BOOL result = ::QueryPerformanceCounter(counter);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeQueryPerformanceFrequency(PLARGE_INTEGER frequency)
{
    if (!frequency)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const BOOL result = ::QueryPerformanceFrequency(frequency);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetCurrentThreadId()
{
    if (g_guestThreadId == 0)
    {
        DWORD assigned = g_nextGuestThreadId.fetch_add(1);
        if (assigned == 0)
        {
            assigned = g_nextGuestThreadId.fetch_add(1);
        }
        g_guestThreadId = assigned;
    }
    return g_guestThreadId;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetCurrentProcessId()
{
    return g_guestProcessId;
}

void WINAPI Win32Bridge::Bridge::BridgeGetSystemTimeAsFileTime(LPFILETIME systemTime)
{
    if (!systemTime)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    ::GetSystemTimeAsFileTime(systemTime);
    SetGuestLastError(ERROR_SUCCESS);
}

void WINAPI Win32Bridge::Bridge::BridgeGetSystemTimePreciseAsFileTime(
    LPFILETIME systemTime)
{
    if (!systemTime)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    ::GetSystemTimePreciseAsFileTime(systemTime);
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeGetCurrentProcess()
{
    return reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-1));
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeGetCurrentThread()
{
    return reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-2));
}

LONG WINAPI Win32Bridge::Bridge::BridgeAppPolicyGetProcessTerminationMethod(
    HANDLE,
    int* policy)
{
    if (!policy)
    {
        return ERROR_INVALID_PARAMETER;
    }

    // AppPolicyProcessTerminationMethod_ExitProcess.  The desktop CRT probes
    // this dynamically while initializing worker threads; the bridge process
    // has normal ExitProcess semantics and does not expose the host's policy.
    *policy = 0;
    return ERROR_SUCCESS;
}

LPVOID WINAPI Win32Bridge::Bridge::BridgeVirtualAlloc(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protection)
{
    const DWORD supportedAllocation = MEM_RESERVE | MEM_COMMIT;
    if (size == 0 || (allocationType & ~supportedAllocation) != 0 ||
        (allocationType & supportedAllocation) == 0 ||
        (protection != PAGE_READWRITE && protection != PAGE_READONLY &&
            protection != PAGE_NOACCESS && protection != PAGE_EXECUTE_READ))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) { SetGuestLastError(ERROR_INVALID_HANDLE); return nullptr; }
    SYSTEM_INFO system{};
    BridgeGetSystemInfo(&system);
    const bool reserve = !address || (allocationType & MEM_RESERVE);
    void* base = nullptr;
    SIZE_T rounded = 0;
    if (!RoundGuestMemoryRange(address, size,
        reserve ? system.dwAllocationGranularity : system.dwPageSize, system.dwPageSize, base, rounded))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    std::lock_guard<std::mutex> guard(g_guestVirtualMemoryLock);
    if (!reserve && FindGuestVirtualReservation(kernel, reinterpret_cast<ULONG_PTR>(base), rounded) ==
        g_guestVirtualMemory.end())
    { SetGuestLastError(ERROR_INVALID_ADDRESS); return nullptr; }
    LPVOID allocation = VirtualAllocFromApp(base, rounded, allocationType, protection);
    if (allocation && reserve)
    {
        try { g_guestVirtualMemory.emplace(reinterpret_cast<ULONG_PTR>(allocation), GuestVirtualReservation{kernel, rounded}); }
        catch (const std::bad_alloc&)
        {
            ::VirtualFree(allocation, 0, MEM_RELEASE);
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    SetGuestLastError(allocation ? ERROR_SUCCESS : ::GetLastError());
    return allocation;
}

static BOOL FreeGuestVirtualMemory(LPVOID address, SIZE_T size, DWORD freeType, SIZE_T* extent = nullptr)
{
    if (!address || (freeType != MEM_RELEASE && freeType != MEM_DECOMMIT) ||
        (freeType == MEM_RELEASE && size != 0))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto kernel = CurrentGuestKernelContext();
    std::lock_guard<std::mutex> guard(g_guestVirtualMemoryLock);
    const auto value = reinterpret_cast<ULONG_PTR>(address);
    const auto found = FindGuestVirtualReservation(kernel, value, size);
    if (!kernel || found == g_guestVirtualMemory.end() ||
        ((freeType == MEM_RELEASE || !size) && found->first != value))
    { SetGuestLastError(ERROR_INVALID_ADDRESS); return FALSE; }
    const BOOL result = ::VirtualFree(address, size, freeType);
    if (result && extent) *extent = size ? size : found->second.size;
    if (result && freeType == MEM_RELEASE) g_guestVirtualMemory.erase(found);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeVirtualFree(LPVOID address, SIZE_T size, DWORD freeType)
{
    return FreeGuestVirtualMemory(address, size, freeType);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeVirtualProtect(LPVOID address, SIZE_T size, DWORD protection, PDWORD oldProtection)
{
    if (!address || size == 0 || !oldProtection ||
        (protection != PAGE_READWRITE && protection != PAGE_READONLY &&
            protection != PAGE_NOACCESS && protection != PAGE_EXECUTE_READ))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ULONG previous = 0;
    const BOOL result = VirtualProtectFromApp(address, size, protection, &previous);
    if (result)
    {
        *oldProtection = previous;
    }
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

SIZE_T WINAPI Win32Bridge::Bridge::BridgeGetLargePageMinimum()
{
    // Large pages require privileges unavailable to an AppContainer guest.
    SetGuestLastError(ERROR_SUCCESS);
    return 0;
}

HGLOBAL WINAPI Win32Bridge::Bridge::BridgeGlobalAlloc(UINT flags, SIZE_T bytes)
{
    const HGLOBAL memory = ::GlobalAlloc(flags, bytes);
    SetGuestLastError(memory ? ERROR_SUCCESS : ::GetLastError());
    return memory;
}

bool Win32Bridge::Bridge::IsGuestResourceMemory(HGLOBAL memory)
{
    return LookupGuestResource(memory, nullptr);
}

HGLOBAL WINAPI Win32Bridge::Bridge::BridgeGlobalReAlloc(HGLOBAL memory, SIZE_T bytes, UINT flags)
{
    if (IsGuestResourceMemory(memory))
    { SetGuestLastError(ERROR_INVALID_HANDLE); return nullptr; }
    const HGLOBAL result = ::GlobalReAlloc(memory, bytes, flags);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

HGLOBAL WINAPI Win32Bridge::Bridge::BridgeGlobalFree(HGLOBAL memory)
{
    if (IsGuestResourceMemory(memory))
    { SetGuestLastError(ERROR_INVALID_HANDLE); return memory; }
    const HGLOBAL result = ::GlobalFree(memory);
    SetGuestLastError(result ? ::GetLastError() : ERROR_SUCCESS);
    return result;
}

LPVOID WINAPI Win32Bridge::Bridge::BridgeGlobalLock(HGLOBAL memory)
{
    if (IsGuestResourceMemory(memory))
    { SetGuestLastError(ERROR_INVALID_HANDLE); return nullptr; }
    const auto result = ::GlobalLock(memory);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGlobalUnlock(HGLOBAL memory)
{
    if (IsGuestResourceMemory(memory))
    { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
    ::SetLastError(ERROR_SUCCESS);
    const BOOL stillLocked = ::GlobalUnlock(memory);
    SetGuestLastError(stillLocked ? ERROR_SUCCESS : ::GetLastError());
    return stillLocked;
}

SIZE_T WINAPI Win32Bridge::Bridge::BridgeGlobalSize(HGLOBAL memory)
{
    if (IsGuestResourceMemory(memory))
    { SetGuestLastError(ERROR_INVALID_HANDLE); return 0; }
    ::SetLastError(ERROR_SUCCESS);
    const SIZE_T size = ::GlobalSize(memory);
    SetGuestLastError(size ? ERROR_SUCCESS : ::GetLastError());
    return size;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeGetProcessHeap()
{
    return reinterpret_cast<HANDLE>(GuestProcessHeapToken);
}

namespace
{
    std::shared_ptr<void> RetainGuestHeap(HANDLE heap)
    {
        if (heap == BridgeGetProcessHeap())
            return std::shared_ptr<void>(std::shared_ptr<void>{}, ::GetProcessHeap());
        const auto kernel = CurrentGuestKernelContext();
        auto native = kernel ? kernel->RetainPrivateHeap(heap) : nullptr;
        if (!native) SetGuestLastError(ERROR_INVALID_HANDLE);
        return native;
    }

    bool CheckGuestHeapFlags(HANDLE heap, DWORD flags, DWORD allowed)
    {
        if (heap != BridgeGetProcessHeap()) allowed |= HEAP_NO_SERIALIZE;
        if (!(flags & ~allowed)) return true;
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return false;
    }

    LPVOID CallGuestHeapAllocator(std::shared_ptr<void>* heap, DWORD flags, LPVOID memory, SIZE_T bytes)
    {
        __try
        {
            return memory ? ::HeapReAlloc(heap->get(), flags, memory, bytes)
                : ::HeapAlloc(heap->get(), flags, bytes);
        }
        __finally
        {
            // HEAP_GENERATE_EXCEPTIONS can unwind through native SEH.
            if (AbnormalTermination()) heap->reset();
        }
    }

    HANDLE WINAPI BridgeHeapCreate(DWORD flags, SIZE_T initialSize, SIZE_T maximumSize)
    {
        const auto kernel = CurrentKernelOrFail();
        if (!kernel) return nullptr;
        DWORD error = ERROR_SUCCESS;
        const HANDLE heap = kernel->CreatePrivateHeap(flags, initialSize, maximumSize, &error);
        if (!heap) SetGuestLastError(error);
        return heap;
    }

    BOOL WINAPI BridgeHeapDestroy(HANDLE heap)
    {
        const auto kernel = CurrentGuestKernelContext();
        if (kernel && kernel->DestroyPrivateHeap(heap)) return TRUE;
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    DWORD WINAPI BridgeGetProcessHeaps(DWORD capacity, PHANDLE output)
    {
        const auto kernel = CurrentKernelOrFail();
        if (!kernel) return 0;
        try
        {
            std::vector<HANDLE> heaps{BridgeGetProcessHeap()};
            kernel->AppendPrivateHeaps(heaps);
            const DWORD count = static_cast<DWORD>(heaps.size());
            const DWORD copied = (std::min)(capacity, count);
            if (copied && (!output || !CopyConsoleBytes(output, heaps.data(), copied * sizeof(HANDLE))))
            {
                SetGuestLastError(output ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
                return 0;
            }
            return count;
        }
        catch (const std::bad_alloc&)
        {
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
    }

    SIZE_T WINAPI BridgeHeapCompact(HANDLE heap, DWORD flags)
    {
        if (!CheckGuestHeapFlags(heap, flags, 0)) return 0;
        const auto native = RetainGuestHeap(heap);
        if (!native) return 0;
        ::SetLastError(ERROR_SUCCESS);
        const auto result = ::HeapCompact(native.get(), flags);
        if (!result) SetGuestLastError(::GetLastError());
        return result;
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeHeapSetInformation(
    HANDLE heap, HEAP_INFORMATION_CLASS informationClass, PVOID information, SIZE_T length)
{
    if (informationClass == HeapEnableTerminationOnCorruption)
    {
        if (information || length)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        // Keep the host process-wide corruption policy under host control.
        return TRUE;
    }
    if (informationClass != HeapCompatibilityInformation || heap == BridgeGetProcessHeap())
    {
        SetGuestLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    ULONG compatibility = 0;
    if (!information || length != sizeof(compatibility))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!CopyConsoleBytes(&compatibility, information, sizeof(compatibility)))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    const auto native = RetainGuestHeap(heap);
    if (!native) return FALSE;
    const BOOL result = ::HeapSetInformation(native.get(), informationClass,
        &compatibility, sizeof(compatibility));
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

LPVOID WINAPI Win32Bridge::Bridge::BridgeHeapAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    if (!CheckGuestHeapFlags(heap, flags, HEAP_ZERO_MEMORY | HEAP_GENERATE_EXCEPTIONS)) return nullptr;
    auto native = RetainGuestHeap(heap);
    return native ? CallGuestHeapAllocator(&native, flags, nullptr, bytes) : nullptr;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeHeapFree(HANDLE heap, DWORD flags, LPVOID memory)
{
    if (!CheckGuestHeapFlags(heap, flags, 0)) return FALSE;
    const auto native = RetainGuestHeap(heap);
    if (!native) return FALSE;
    const BOOL result = ::HeapFree(native.get(), flags, memory);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

void WINAPI Win32Bridge::Bridge::BridgeInitializeCriticalSection(LPCRITICAL_SECTION criticalSection)
{
    if (!criticalSection)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    ::InitializeCriticalSection(criticalSection);
}

void WINAPI Win32Bridge::Bridge::BridgeEnterCriticalSection(LPCRITICAL_SECTION criticalSection)
{
    if (!criticalSection)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    ::EnterCriticalSection(criticalSection);
}

void WINAPI Win32Bridge::Bridge::BridgeLeaveCriticalSection(LPCRITICAL_SECTION criticalSection)
{
    if (!criticalSection)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    ::LeaveCriticalSection(criticalSection);
}

void WINAPI Win32Bridge::Bridge::BridgeDeleteCriticalSection(LPCRITICAL_SECTION criticalSection)
{
    if (!criticalSection)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    ::DeleteCriticalSection(criticalSection);
}

void WINAPI Win32Bridge::Bridge::BridgeGetSystemInfo(LPSYSTEM_INFO systemInfo)
{
    if (!systemInfo)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    if (!CopyConsoleBytes(systemInfo, &info, sizeof(info))) SetGuestLastError(ERROR_NOACCESS);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGlobalMemoryStatusEx(LPMEMORYSTATUSEX memoryStatus)
{
    DWORD length = 0;
    if (!memoryStatus)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!CopyConsoleBytes(&length, &memoryStatus->dwLength, sizeof(length)))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    if (length != sizeof(MEMORYSTATUSEX))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MEMORYSTATUSEX info{};
    info.dwLength = sizeof(info);
    if (!::GlobalMemoryStatusEx(&info))
    {
        SetGuestLastError(::GetLastError());
        return FALSE;
    }
    if (!CopyConsoleBytes(memoryStatus, &info, sizeof(info)))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsProcessorFeaturePresent(DWORD feature)
{
    return ::IsProcessorFeaturePresent(feature);
}

int WINAPI Win32Bridge::Bridge::BridgeLstrlenW(LPCWSTR text)
{
    if (!text)
    {
        SetGuestLastError(ERROR_SUCCESS);
        return 0;
    }
    const size_t length = wcslen(text);
    if (length > static_cast<size_t>((std::numeric_limits<int>::max)()))
    {
        SetGuestLastError(ERROR_BUFFER_OVERFLOW);
        return 0;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return static_cast<int>(length);
}

LPWSTR WINAPI Win32Bridge::Bridge::BridgeLstrcatW(LPWSTR destination, LPCWSTR source)
{
    if (!destination || !source)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    // Win32 lstrcat has no length argument. Preserve that ABI for compatible
    // callers; the bridge cannot invent a buffer size not supplied by guest.
    // lstrcatW has no destination capacity parameter.  Retain its documented
    // ABI rather than inventing one for the guest-facing shim.
#pragma warning(suppress : 4996)
    wcscat(destination, source);
    SetGuestLastError(ERROR_SUCCESS);
    return destination;
}

namespace
{
    UINT ResolveGuestCodePage(UINT codePage)
    {
        if (codePage == CP_ACP) return GuestAnsiCodePage;
        if (codePage == CP_OEMCP) return GuestOemCodePage;
        // CP_THREAD_ACP follows SetThreadLocale on the calling thread.
        return codePage;
    }
}

int WINAPI Win32Bridge::Bridge::BridgeWideCharToMultiByte(
    UINT codePage,
    DWORD flags,
    LPCWCH wideCharacters,
    int wideCharacterCount,
    LPSTR multiByte,
    int multiByteCount,
    LPCCH defaultCharacter,
    LPBOOL usedDefaultCharacter)
{
    const int result = ::WideCharToMultiByte(
        ResolveGuestCodePage(codePage), flags, wideCharacters, wideCharacterCount,
        multiByte, multiByteCount, defaultCharacter, usedDefaultCharacter);
    SetGuestLastError(result != 0 ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

int WINAPI Win32Bridge::Bridge::BridgeMultiByteToWideChar(
    UINT codePage,
    DWORD flags,
    LPCCH multiByte,
    int multiByteCount,
    LPWSTR wideCharacters,
    int wideCharacterCount)
{
    const int result = ::MultiByteToWideChar(
        ResolveGuestCodePage(codePage), flags, multiByte, multiByteCount, wideCharacters, wideCharacterCount);
    SetGuestLastError(result != 0 ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

LANGID WINAPI Win32Bridge::Bridge::BridgeGetSystemDefaultLangID()
{
    // The virtual system language is stable and intentionally independent of
    // host profile data. Applications may still load their packaged locale.
    return MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
}

LANGID WINAPI Win32Bridge::Bridge::BridgeGetUserDefaultLangID()
{
    return BridgeGetSystemDefaultLangID();
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetVersion()
{
    // Windows 10-compatible virtual version: major 10, minor 0.
    return 0x0000000a;
}

#include "Bridge/GuestMessages.h"

namespace
{
    template<class Char, class Formatter>
    DWORD TryFormatGuestMessage(Formatter native, DWORD flags, LPCVOID source, DWORD id,
        DWORD language, Char* buffer, DWORD capacity, va_list* arguments)
    {
        const DWORD saved = BridgeGetLastError();
        DWORD error = ERROR_SUCCESS;
        try
        {
            const DWORD n = GuestMessages::Format(native, flags, source, id, language,
                buffer, capacity, arguments, error);
            SetGuestLastError(n ? saved : error);
            return n;
        }
        catch (const std::bad_alloc&)
        {
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
    }

    template<class Char, class Formatter>
    DWORD FormatGuestMessage(Formatter native, DWORD flags, LPCVOID source, DWORD id,
        DWORD language, Char* buffer, DWORD capacity, va_list* arguments)
    {
        __try
        {
            return TryFormatGuestMessage(native, flags, source, id, language, buffer, capacity, arguments);
        }
        __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ?
            EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
        {
            SetGuestLastError(ERROR_NOACCESS);
            return 0;
        }
    }
}

#include "Bridge/Kernel32LocaleShims.inl"
#include "Bridge/Kernel32CoreShims.inl"
#include "Bridge/IoCompletionShims.inl"
#include "Bridge/EnvironmentShims.inl"

std::vector<std::wstring> Win32Bridge::Bridge::GetGuestInitialEnvironment()
{
    BuildGuestEnvironmentBlock();
    std::vector<std::wstring> result;
    for (const wchar_t* entry = g_guestEnvironmentBlock.data(); *entry; entry += wcslen(entry) + 1)
        result.emplace_back(entry);
    return result;
}

#include "Bridge/Kernel32ProfileShims.inl"

void WINAPI Win32Bridge::Bridge::BridgeGetStartupInfoA(LPSTARTUPINFOA startupInfo)
{
    if (!startupInfo) { SetGuestLastError(ERROR_INVALID_PARAMETER); return; }
    STARTUPINFOA info{};
    info.cb = sizeof(info);
    if (auto runtime = CurrentGuestRuntime()) runtime->GetStartupInfo(info);
    if (!CopyConsoleBytes(startupInfo, &info, sizeof(info))) SetGuestLastError(ERROR_NOACCESS);
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeGetStdHandle(DWORD id)
{
    auto kernel = CurrentGuestKernelContext(); DWORD error = ERROR_INVALID_FUNCTION;
    const HANDLE result = kernel ? kernel->Console().GetStandard(id, &error) : INVALID_HANDLE_VALUE;
    SetGuestLastError(error); return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetConsoleMode(HANDLE handle, LPDWORD mode)
{
    if (!mode) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    auto kernel = CurrentGuestKernelContext(); DWORD error = ERROR_INVALID_HANDLE;
    DWORD value = 0;
    const bool result = kernel && kernel->Console().Mode(handle, &value, false, &error);
    if (result && !CopyConsoleBytes(mode, &value, sizeof(value))) error = ERROR_NOACCESS;
    SetGuestLastError(error); return result && error == ERROR_SUCCESS ? TRUE : FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetPriorityClass(HANDLE process, DWORD)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel || !kernel->IsCurrentProcessHandle(process, PROCESS_SET_INFORMATION))
    { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
    SetGuestLastError(ERROR_SUCCESS); return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetProcessAffinityMask(HANDLE process, DWORD_PTR processMask)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel || !kernel->IsCurrentProcessHandle(process, PROCESS_SET_INFORMATION) || processMask == 0)
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SetGuestLastError(ERROR_SUCCESS); return TRUE;
}

DWORD_PTR WINAPI Win32Bridge::Bridge::BridgeSetThreadAffinityMask(HANDLE, DWORD_PTR threadMask)
{
    if (threadMask == 0) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
    SetGuestLastError(ERROR_SUCCESS); return threadMask;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetDefaultDllDirectories(DWORD directoryFlags)
{
    // The guest loader has no ambient desktop DLL search path. Retain this
    // setting so a later guest-DLL lookup can observe the caller's intended
    // policy, while always confining resolution to staged guest files and
    // bridge-provided system-module tokens.
    constexpr DWORD permittedFlags = 0x00000200u | // LOAD_LIBRARY_SEARCH_APPLICATION_DIR
        0x00000400u | // LOAD_LIBRARY_SEARCH_USER_DIRS
        0x00000800u | // LOAD_LIBRARY_SEARCH_SYSTEM32
        0x00001000u;  // LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
    if (directoryFlags == 0 || (directoryFlags & ~permittedFlags) != 0)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        RuntimeDiagnostics::Record(L"DLL SEARCH FAILED: unsupported SetDefaultDllDirectories flags.");
        return FALSE;
    }
    const auto loader = CurrentModuleLoaderOrFail();
    if (!loader) return FALSE;
    loader->SetDefaultDllDirectories(directoryFlags);
    SetGuestLastError(ERROR_SUCCESS);
    RuntimeDiagnostics::Record(L"DLL SEARCH: SetDefaultDllDirectories accepted.");
    return TRUE;
}

PVOID WINAPI Win32Bridge::Bridge::BridgeAddDllDirectory(LPCWSTR path)
{
    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader) return nullptr;
    DWORD error = ERROR_SUCCESS;
    PVOID cookie = nullptr;
    if (!loader->AddDllDirectory(path, &cookie, &error))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    SetGuestLastError(ERROR_SUCCESS);
    RuntimeDiagnostics::Record(L"DLL SEARCH: added a guest user directory.");
    return cookie;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeRemoveDllDirectory(PVOID cookie)
{
    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (!loader->RemoveDllDirectory(cookie, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetDllDirectoryW(LPCWSTR path)
{
    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (!loader->SetDllDirectory(path, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetDllDirectoryA(LPCSTR path)
{
    if (!path) return BridgeSetDllDirectoryW(nullptr);
    const int required = ::MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
    if (required <= 0)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    if (::MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
        path, -1, &wide[0], required) != required)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    return BridgeSetDllDirectoryW(wide.c_str());
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetDllDirectoryW(
    DWORD bufferLength, LPWSTR buffer)
{
    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader) return 0;
    DWORD error = ERROR_SUCCESS;
    const DWORD result = loader->GetDllDirectory(bufferLength, buffer, &error);
    SetGuestLastError(error);
    return result;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetDllDirectoryA(
    DWORD bufferLength, LPSTR buffer)
{
    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader) return 0;
    DWORD error = ERROR_SUCCESS;
    const DWORD wideCapacity = loader->GetDllDirectory(0, nullptr, &error);
    if (wideCapacity == 0) { SetGuestLastError(error); return 0; }
    std::wstring wide(static_cast<std::size_t>(wideCapacity), L'\0');
    loader->GetDllDirectory(wideCapacity, &wide[0], &error);
    if (error != ERROR_SUCCESS) { SetGuestLastError(error); return 0; }
    const int required = ::WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1,
        nullptr, 0, nullptr, nullptr);
    if (required <= 0)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return 0;
    }
    if (!buffer || bufferLength < static_cast<DWORD>(required))
    {
        if (buffer && bufferLength) buffer[0] = '\0';
        SetGuestLastError(buffer || bufferLength ? ERROR_INSUFFICIENT_BUFFER : ERROR_SUCCESS);
        return static_cast<DWORD>(required);
    }
    if (::WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1,
        buffer, required, nullptr, nullptr) != required)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return 0;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(required - 1);
}

HMODULE WINAPI Win32Bridge::Bridge::BridgeLoadLibraryW(LPCWSTR fileName)
{
    return BridgeLoadLibraryExW(fileName, nullptr, 0);
}

HMODULE WINAPI Win32Bridge::Bridge::BridgeLoadLibraryA(LPCSTR fileName)
{
    if (!fileName)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const int required = ::MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS, fileName, -1, nullptr, 0);
    if (required <= 0)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    std::wstring wideName(static_cast<std::size_t>(required), L'\0');
    if (::MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
        fileName, -1, &wideName[0], required) != required)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadLibraryW(wideName.c_str());
}

HMODULE WINAPI Win32Bridge::Bridge::BridgeLoadLibraryExA(
    LPCSTR fileName, HANDLE file, DWORD flags)
{
    if (!fileName)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const int required = ::MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS, fileName, -1, nullptr, 0);
    if (required <= 0)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    std::wstring wideName(static_cast<std::size_t>(required), L'\0');
    if (::MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
        fileName, -1, &wideName[0], required) != required)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadLibraryExW(wideName.c_str(), file, flags);
}

namespace
{
HMODULE LoadGuestLibrary(LPCWSTR fileName, HANDLE file, DWORD flags, LPCWSTR searchPath)
{
    constexpr DWORD AlteredSearch = 0x00000008u; // LOAD_WITH_ALTERED_SEARCH_PATH
    constexpr DWORD DllLoadDirectory = 0x00000100u;
    constexpr DWORD supportedSearchFlags = DllLoadDirectory |
        0x00000200u | // LOAD_LIBRARY_SEARCH_APPLICATION_DIR
        0x00000400u | // LOAD_LIBRARY_SEARCH_USER_DIRS
        0x00000800u | // LOAD_LIBRARY_SEARCH_SYSTEM32
        0x00001000u;  // LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
    constexpr DWORD supportedBehaviorFlags =
        0x00000001u | // DONT_RESOLVE_DLL_REFERENCES
        0x00000002u | // LOAD_LIBRARY_AS_DATAFILE
        0x00000020u | // LOAD_LIBRARY_AS_IMAGE_RESOURCE
        0x00000040u;  // LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE
    if (file != nullptr || (flags & ~(supportedSearchFlags | supportedBehaviorFlags | AlteredSearch)) != 0)
    {
        SetGuestLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    if ((flags & AlteredSearch) && (flags & supportedSearchFlags))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (!fileName || !*fileName)
    {
        SetGuestLastError(fileName ? ERROR_MOD_NOT_FOUND : ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const bool qualified = (fileName[0] == L'\\' || fileName[0] == L'/') ||
        (fileName[1] == L':' && (fileName[2] == L'\\' || fileName[2] == L'/'));
    if ((flags & DllLoadDirectory) && !qualified)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto systemModule = FindBridgeSystemModule(fileName);
    constexpr DWORD resourceOnlyFlags = 0x00000062u;
    auto loader = CurrentGuestModuleLoader();
    const bool selectedProvider = loader && (flags & resourceOnlyFlags) == 0 &&
        loader->HasDllProvider(fileName);
    if (systemModule && !PreferGuestModuleImage(systemModule) && !selectedProvider)
    {
        SetGuestLastError(ERROR_SUCCESS);
        RuntimeDiagnostics::Record(L"LOAD LIBRARY EX: bridge " + std::wstring(systemModule->library) + L".");
        return reinterpret_cast<HMODULE>(systemModule->token);
    }

    loader = CurrentModuleLoaderOrFail();
    if (!loader) return nullptr;

    DWORD error = ERROR_SUCCESS;
    HMODULE module = nullptr;
    const DWORD requestedSearchFlags = flags & (supportedSearchFlags | (qualified ? AlteredSearch : 0));
    const DWORD behaviorFlags = flags & supportedBehaviorFlags;
    if (!loader->LoadLibrary(
        fileName, &module, &error, requestedSearchFlags, behaviorFlags, searchPath))
    {
        if (systemModule && !selectedProvider && error == ERROR_MOD_NOT_FOUND &&
            !behaviorFlags && IsUnqualifiedLibraryName(fileName))
        {
            SetGuestLastError(ERROR_SUCCESS);
            RuntimeDiagnostics::Record(L"LOAD LIBRARY EX: bridge fallback " + std::wstring(systemModule->library) + L".");
            return reinterpret_cast<HMODULE>(systemModule->token);
        }
        SetGuestLastError(error);
        return nullptr;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return module;
}
}

HMODULE WINAPI Win32Bridge::Bridge::BridgeLoadLibraryExW(LPCWSTR fileName, HANDLE file, DWORD flags)
{
    return LoadGuestLibrary(fileName, file, flags, nullptr);
}

FARPROC WINAPI Win32Bridge::Bridge::BridgeGetProcAddress(HMODULE module, LPCSTR nameOrOrdinal)
{
    if (const BridgeSystemModule* systemModule = FindBridgeSystemModule(module))
    {
        DWORD error = ERROR_SUCCESS;
        FARPROC procedure = ResolveBridgeSystemProcedure(*systemModule, nameOrOrdinal, &error);
        SetGuestLastError(error);
        return procedure;
    }

    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader)
    {
        return nullptr;
    }
    DWORD error = ERROR_SUCCESS;
    FARPROC procedure = loader->GetProcAddress(module, nameOrOrdinal, &error);
    SetGuestLastError(error);
    return procedure;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFreeLibrary(HMODULE module)
{
    if (FindBridgeSystemModule(module))
    {
        // Bridge module tokens describe services owned by the runtime. They
        // have process lifetime and therefore have no unload side effects.
        SetGuestLastError(ERROR_SUCCESS);
        return TRUE;
    }

    GuestModuleLoader* loader = CurrentModuleLoaderOrFail();
    if (!loader)
    {
        return FALSE;
    }
    DWORD error = ERROR_SUCCESS;
    if (!loader->FreeLibrary(module, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

GuestCommandLineScope::GuestCommandLineScope(
    const std::wstring& commandLine,
    DWORD processId,
    DWORD threadId)
    : m_previous(std::move(g_guestCommandLine)),
      m_previousProcessId(g_guestProcessId),
      m_previousThreadId(g_guestThreadId)
{
    g_guestCommandLine = commandLine.empty() ? L"Win32BridgeGuest" : commandLine;
    g_guestProcessId = processId ? processId : 1;
    if (threadId) g_guestThreadId = threadId;
    m_previousUiScope = g_guestUiScope;
    m_previousActivity = g_guestActivity;
    g_guestActivity = {};
    g_guestUiScope = true;
    m_previousUiSnapshot.swap(g_guestUiSnapshot);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDisableThreadLibraryCalls(HMODULE module)
{
    GuestModuleLoader* loader = CurrentGuestModuleLoader();
    if (!loader)
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    DWORD error = ERROR_SUCCESS;
    if (!loader->DisableThreadNotifications(module, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

GuestCommandLineScope::~GuestCommandLineScope()
{
    if (!g_guestUiSnapshot.empty())
    {
        ULONG count = 0;
        ::SetThreadPreferredUILanguages(MUI_LANGUAGE_NAME,
            g_guestUiSnapshot.front() ? g_guestUiSnapshot.data() : nullptr, &count);
    }
    g_guestUiSnapshot = std::move(m_previousUiSnapshot);
    g_guestUiScope = m_previousUiScope;
    g_guestActivity = m_previousActivity;
    g_guestCommandLine = std::move(m_previous);
    g_guestProcessId = m_previousProcessId;
    g_guestThreadId = m_previousThreadId;
}

LPWSTR WINAPI Win32Bridge::Bridge::BridgeGetCommandLineW()
{
    auto loader = CurrentGuestModuleLoader();
    if (loader && loader->CrtState().wideCommandLine) return loader->CrtState().wideCommandLine;
    // The backing string is per guest thread and intentionally writable, as
    // required by the historical GetCommandLineW contract.
    return g_guestCommandLine.empty() ? const_cast<LPWSTR>(L"") : &g_guestCommandLine[0];
}

void WINAPI Win32Bridge::Bridge::BridgeOutputDebugStringW(LPCWSTR message)
{
    if (message) ::OutputDebugStringW(message);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsDebuggerPresent()
{
    return FALSE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetLastError()
{
    return g_guestLastError;
}

void WINAPI Win32Bridge::Bridge::BridgeSetLastError(DWORD error)
{
    SetGuestLastError(error);
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateEventW(
    LPSECURITY_ATTRIBUTES security,
    BOOL manualReset,
    BOOL initialState,
    LPCWSTR name)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS, flags = 0;
    if (!ReadHandleSecurityAttributes(security, &flags, &error))
    { SetGuestLastError(error); return nullptr; }
    HANDLE handle = kernel->CreateEvent(manualReset != FALSE, initialState != FALSE, name, &error, flags != 0);
    if (name && *name)
    {
        RuntimeDiagnostics::Record(
            handle
                ? L"KERNEL: opened or created named event '" + std::wstring(name) + L"'."
                : L"KERNEL: failed to create named event '" + std::wstring(name) +
                    L"'; error " + std::to_wstring(error) + L".");
    }
    SetGuestLastError(error);
    return handle;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetEvent(HANDLE eventHandle)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!kernel->SetEvent(eventHandle, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeResetEvent(HANDLE eventHandle)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!kernel->ResetEvent(eventHandle, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateMutexW(
    LPSECURITY_ATTRIBUTES security,
    BOOL initialOwner,
    LPCWSTR name)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS, flags = 0;
    if (!ReadHandleSecurityAttributes(security, &flags, &error))
    { SetGuestLastError(error); return nullptr; }
    HANDLE handle = kernel->CreateMutex(initialOwner != FALSE, name, &error, flags != 0);
    SetGuestLastError(error);
    return handle;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeReleaseMutex(HANDLE mutexHandle)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    if (!kernel->ReleaseMutex(mutexHandle, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateSemaphoreW(
    LPSECURITY_ATTRIBUTES security,
    LONG initialCount,
    LONG maximumCount,
    LPCWSTR name)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return nullptr;
    }
    DWORD error = ERROR_SUCCESS, flags = 0;
    if (!ReadHandleSecurityAttributes(security, &flags, &error))
    { SetGuestLastError(error); return nullptr; }
    HANDLE handle = kernel->CreateSemaphore(initialCount, maximumCount, name, &error, flags != 0);
    SetGuestLastError(error);
    return handle;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeReleaseSemaphore(HANDLE semaphoreHandle, LONG releaseCount, LPLONG previousCount)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return FALSE;
    }
    DWORD error = ERROR_SUCCESS;
    if (!kernel->ReleaseSemaphore(semaphoreHandle, releaseCount, previousCount, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

namespace
{
    bool HasPendingGuestApc()
    {
        const DWORD threadId = BridgeGetCurrentThreadId();
        std::lock_guard<std::mutex> guard(g_guestApcLock);
        return HasGuestApcLocked(threadId);
    }

    DWORD FinishGuestWait(DWORD result, DWORD error, bool updateLastError = true)
    {
        if (result == WAIT_IO_COMPLETION) DispatchGuestApcs(BridgeGetCurrentThreadId());
        else if (result == WAIT_FAILED)
        {
            if (error == ERROR_OPERATION_ABORTED) ExitGuestThreadOnShutdown();
            if (updateLastError) SetGuestLastError(error);
        }
        return result;
    }

    DWORD WaitForGuestObjects(DWORD count, const HANDLE* handles, bool waitAll, DWORD milliseconds,
        bool alertable, const std::function<bool()>* inputReady = nullptr)
    {
        ExitGuestThreadOnShutdown();
        auto kernel = CurrentKernelOrFail();
        if (!kernel) return WAIT_FAILED;

        DWORD error = ERROR_SUCCESS;
        const DWORD result = kernel->WaitForMultipleObjects(count, handles, waitAll, milliseconds,
            &error, alertable ? &HasPendingGuestApc : nullptr, inputReady);
        return FinishGuestWait(result, error);
    }
}

DWORD Win32Bridge::Bridge::WaitForGuestObjectsWithInput(DWORD count, const HANDLE* handles,
    bool waitAll, DWORD milliseconds, bool alertable, const std::function<bool()>& inputReady)
{
    return WaitForGuestObjects(count, handles, waitAll, milliseconds, alertable, &inputReady);
}

bool Win32Bridge::Bridge::CaptureGuestWaitHandles(DWORD count, const HANDLE* handles, HANDLE* copy)
{
    if (!count || count > MAXIMUM_WAIT_OBJECTS || !handles)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    if (!CopyConsoleBytes(copy, handles, sizeof(HANDLE) * count))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return false;
    }
    return true;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeWaitForSingleObject(HANDLE object, DWORD milliseconds)
{
    return WaitForGuestObjects(1, &object, false, milliseconds, false);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeWaitForSingleObjectEx(HANDLE object, DWORD milliseconds, BOOL alertable)
{
    return WaitForGuestObjects(1, &object, false, milliseconds, alertable != FALSE);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeSignalObjectAndWait(HANDLE signal, HANDLE wait, DWORD milliseconds, BOOL alertable)
{
    ExitGuestThreadOnShutdown();
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return WAIT_FAILED;
    DWORD error = ERROR_SUCCESS;
    const DWORD result = kernel->SignalObjectAndWait(signal, wait, milliseconds, &error,
        alertable ? &HasPendingGuestApc : nullptr);
    if (error == ERROR_INVALID_FUNCTION) error = ERROR_INVALID_HANDLE;
    return FinishGuestWait(result, error);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeWaitForMultipleObjects(
    DWORD count, const HANDLE* handles, BOOL waitAll, DWORD milliseconds)
{
    return BridgeWaitForMultipleObjectsEx(count, handles, waitAll, milliseconds, FALSE);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeWaitForMultipleObjectsEx(
    DWORD count, const HANDLE* handles, BOOL waitAll, DWORD milliseconds, BOOL alertable)
{
    std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> captured;
    if (!CaptureGuestWaitHandles(count, handles, captured.data())) return WAIT_FAILED;
    return WaitForGuestObjects(count, captured.data(), waitAll != FALSE, milliseconds, alertable != FALSE);
}

void WINAPI Win32Bridge::Bridge::BridgeSleep(DWORD milliseconds)
{
    ExitGuestThreadOnShutdown();
    if (!milliseconds) { std::this_thread::yield(); return; }
    if (auto kernel=CurrentGuestKernelContext())
    { if (kernel->WaitForStop(milliseconds)) ExitGuestThreadOnShutdown(); return; }
    if(milliseconds==INFINITE) { std::mutex lock;std::condition_variable changed;std::unique_lock<std::mutex> guard(lock);changed.wait(guard); }
    else std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetEndOfFile(HANDLE file)
{
    GuestStorageContext* storage = CurrentGuestStorageContext();
    if (!storage)
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    DWORD error = ERROR_SUCCESS;
    const BOOL result = storage->SetEndOfFile(file, &error) ? TRUE : FALSE;
    SetGuestLastError(error);
    return result;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeOpenEventW(
    DWORD desiredAccess,
    BOOL inheritHandle,
    LPCWSTR name)
{
    GuestKernelContext* kernel = CurrentGuestKernelContext();
    if (!kernel)
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    DWORD error = ERROR_SUCCESS;
    HANDLE handle = kernel->OpenEvent(desiredAccess, inheritHandle, name, &error);
    RuntimeDiagnostics::Record(
        handle
            ? L"KERNEL: opened named event '" + std::wstring(name ? name : L"") + L"'."
            : L"KERNEL: failed to open named event '" + std::wstring(name ? name : L"") +
                L"'; error " + std::to_wstring(error) + L".");
    SetGuestLastError(error);
    return handle;
}

static HANDLE OpenGuestFileMapping(DWORD access, bool inherit, LPCWSTR name)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) { SetGuestLastError(ERROR_INVALID_HANDLE); return nullptr; }
    std::lock_guard<std::mutex> guard(g_fileMappingsLock);
    const auto found = g_namedFileMappings.find(FileMappingNameKey(name));
    if (found == g_namedFileMappings.end())
    {
        SetGuestLastError(ERROR_FILE_NOT_FOUND);
        return nullptr;
    }
    const std::shared_ptr<GuestFileMapping> mapping = found->second.lock();
    if (!mapping)
    {
        g_namedFileMappings.erase(found);
        SetGuestLastError(ERROR_FILE_NOT_FOUND);
        return nullptr;
    }
    DWORD error = ERROR_SUCCESS;
    const HANDLE handle = kernel->CreateFileMappingHandle(mapping, access, inherit, &error);
    SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeOpenFileMappingW(DWORD desiredAccess, BOOL inherit, LPCWSTR name)
{
    if (!name || !*name || !desiredAccess || (desiredAccess & ~FullMappingAccess))
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    const DWORD access = (desiredAccess & FILE_MAP_COPY) && (desiredAccess & FILE_MAP_ALL_ACCESS) != FILE_MAP_ALL_ACCESS
        ? (desiredAccess & ~FILE_MAP_COPY) | FILE_MAP_READ : desiredAccess;
    return OpenGuestFileMapping(access, inherit != FALSE, name);
}

LPVOID WINAPI Win32Bridge::Bridge::BridgeMapViewOfFile(
    HANDLE handle,
    DWORD desiredAccess,
    DWORD offsetHigh,
    DWORD offsetLow,
    SIZE_T bytesToMap)
{
    constexpr DWORD FileMapCopy = 0x00000001u;
    constexpr DWORD FileMapWrite = 0x00000002u;
    constexpr DWORD FileMapRead = 0x00000004u;
    constexpr DWORD FileMapAllAccess = 0x000f001fu;
    constexpr DWORD FileMapExecute = 0x00000020u;
    const auto fail = [=](DWORD error, const wchar_t* reason) -> LPVOID
    {
        RuntimeDiagnostics::Record(
            L"STORAGE: MapViewOfFile failed (" + std::wstring(reason) +
            L"); access " + std::to_wstring(desiredAccess) +
            L", offset-high " + std::to_wstring(offsetHigh) +
            L", offset-low " + std::to_wstring(offsetLow) +
            L", bytes " + std::to_wstring(bytesToMap) +
            L", error " + std::to_wstring(error) + L".");
        SetGuestLastError(error);
        return nullptr;
    };
    const auto kernel = CurrentGuestKernelContext();
    DWORD handleAccess = 0;
    const auto mapping = kernel ? std::static_pointer_cast<GuestFileMapping>(
        kernel->LookupFileMappingHandle(handle, &handleAccess)) : nullptr;
    if (!mapping)
    {
        return fail(ERROR_INVALID_HANDLE, L"unknown mapping handle");
    }

    const DWORD pageProtection = mapping->protection & 0xffu;
    const bool writableMapping = IsWritableMappingProtection(pageProtection);
    const bool executableMapping = pageProtection == PAGE_EXECUTE_READ ||
        pageProtection == PAGE_EXECUTE_READWRITE || pageProtection == PAGE_EXECUTE_WRITECOPY;
    // FILE_MAP_ALL_ACCESS contains the numeric FILE_MAP_COPY bit.  Treating
    // access as a simple bit mask therefore rejects valid read/write views.
    // COPY is a distinct view mode; ALL_ACCESS has normal write semantics.
    const bool allAccess = (desiredAccess & FileMapAllAccess) == FileMapAllAccess;
    const bool copyRequested = !allAccess && (desiredAccess & FileMapCopy) != 0;
    const bool writeRequested = allAccess || (desiredAccess & FileMapWrite) != 0;
    const bool readRequested = allAccess || (desiredAccess & FileMapRead) != 0 ||
        desiredAccess == 0;
    const bool executeRequested = (desiredAccess & FileMapExecute) != 0;
    const DWORD dataAccess = writeRequested && !copyRequested ? FileMapWrite :
        (copyRequested || readRequested || !executeRequested ? FileMapRead : 0);
    const DWORD neededAccess = dataAccess | (executeRequested ? FileMapExecute : 0);
    if ((handleAccess & neededAccess) != neededAccess)
        return fail(ERROR_ACCESS_DENIED, L"view access exceeds the mapping handle rights");
    const bool readableMapping = pageProtection == PAGE_READONLY || pageProtection == PAGE_WRITECOPY ||
        writableMapping || executableMapping;
    if (writeRequested && !writableMapping)
    {
        return fail(ERROR_ACCESS_DENIED, L"write access is incompatible with protection");
    }
    if ((readRequested || copyRequested) && !readableMapping)
    {
        return fail(ERROR_ACCESS_DENIED, L"read access is incompatible with protection");
    }
    if (executeRequested && !executableMapping)
    {
        return fail(ERROR_ACCESS_DENIED, L"execute access is incompatible with protection");
    }

    ULARGE_INTEGER offset{};
    offset.HighPart = offsetHigh;
    offset.LowPart = offsetLow;
    SYSTEM_INFO systemInfo{};
    BridgeGetSystemInfo(&systemInfo);
    const DWORD granularity = systemInfo.dwAllocationGranularity
        ? systemInfo.dwAllocationGranularity
        : 65536;
    if ((offset.QuadPart % granularity) != 0)
    {
        return fail(ERROR_MAPPED_ALIGNMENT, L"unaligned file offset");
    }
    if (offset.QuadPart >= mapping->size)
    {
        return fail(ERROR_INVALID_PARAMETER, L"file offset exceeds mapping size");
    }
    const ULONGLONG remaining = mapping->size - offset.QuadPart;
    const SIZE_T viewSize = bytesToMap == 0
        ? static_cast<SIZE_T>(remaining)
        : bytesToMap;
    if (viewSize == 0 || viewSize > remaining)
    {
        return fail(ERROR_INVALID_PARAMETER, L"view size exceeds mapping size");
    }

    void* address = ::MapViewOfFileFromApp(mapping->nativeSection,
        desiredAccess ? desiredAccess : FileMapRead, offset.QuadPart, viewSize);
    if (!address) return fail(::GetLastError(), L"native section view failed");
    try
    {
        std::shared_ptr<void> allocation(address, [](void* view) { ::UnmapViewOfFile(view); });
        std::lock_guard<std::mutex> guard(g_fileMappingsLock);
        g_fileMappingViews.emplace(address, GuestMappingView{
            kernel, mapping, std::move(allocation), offset.QuadPart, viewSize, copyRequested});
    }
    catch (const std::bad_alloc&)
    {
        return fail(ERROR_NOT_ENOUGH_MEMORY, L"view registration failed");
    }
    RuntimeDiagnostics::Record(
        L"STORAGE: mapped a " + std::to_wstring(viewSize) +
        L"-byte guest file view with access " + std::to_wstring(desiredAccess) + L".");
    SetGuestLastError(ERROR_SUCCESS);
    return address;
}

static BOOL UnmapGuestFileView(LPCVOID baseAddress, bool allowInteriorAddress)
{
    if (!baseAddress)
    {
        SetGuestLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_fileMappingsLock);
    const auto owner = CurrentGuestKernelContext();
    auto found = g_fileMappingViews.find(baseAddress);
    if (found == g_fileMappingViews.end() && allowInteriorAddress)
    {
        const auto address = reinterpret_cast<ULONG_PTR>(baseAddress);
        SYSTEM_INFO system{};
        BridgeGetSystemInfo(&system);
        const SIZE_T pageSize = system.dwPageSize ? system.dwPageSize : 4096u;
        found = std::find_if(g_fileMappingViews.begin(), g_fileMappingViews.end(), [=](const auto& entry)
        {
            const auto start = reinterpret_cast<ULONG_PTR>(entry.first);
            if (entry.second.owner != owner || address < start) return false;
            const auto relative = address - start;
            return relative - relative % pageSize < entry.second.size;
        });
    }
    if (found == g_fileMappingViews.end() || found->second.owner != owner)
    {
        SetGuestLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    g_fileMappingViews.erase(found);
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeUnmapViewOfFile(LPCVOID baseAddress)
{
    return UnmapGuestFileView(baseAddress, false);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFlushViewOfFile(LPCVOID baseAddress, SIZE_T bytes)
{
    GuestMappingView view{};
    const auto kernel = CurrentGuestKernelContext();
    const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(baseAddress);
    SIZE_T displacement = 0;
    SIZE_T remaining = 0;
    {
        std::lock_guard<std::mutex> guard(g_fileMappingsLock);
        auto found = g_fileMappingViews.find(baseAddress);
        if (found == g_fileMappingViews.end())
        {
            found = std::find_if(g_fileMappingViews.begin(), g_fileMappingViews.end(), [&](const auto& entry)
            {
                const ULONG_PTR start = reinterpret_cast<ULONG_PTR>(entry.first);
                return entry.second.owner == kernel && address >= start && address - start < entry.second.size;
            });
        }
        if (found == g_fileMappingViews.end() || found->second.owner != kernel)
        { SetGuestLastError(ERROR_INVALID_ADDRESS); return FALSE; }
        view = found->second;
        displacement = address - reinterpret_cast<ULONG_PTR>(found->first);
        remaining = view.size - displacement;
    }
    if (bytes > remaining) { SetGuestLastError(ERROR_INVALID_ADDRESS); return FALSE; }

    DWORD error = ERROR_SUCCESS;
    const SIZE_T count = bytes ? bytes : remaining;
    if (!view.mapping->backing)
    {
        if (!::FlushViewOfFile(baseAddress, count)) error = ::GetLastError();
    }
    else if (!view.copyOnWrite && IsWritableMappingProtection(view.mapping->protection))
    {
        const auto offset = view.offset + displacement;
        error = view.mapping->backing.Flush(offset, view.mapping->memory + static_cast<SIZE_T>(offset), count);
    }
    SetGuestLastError(error);
    return error == ERROR_SUCCESS;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetFileInformationByHandle(HANDLE file, LPBY_HANDLE_FILE_INFORMATION information)
{
    GuestStorageContext* storage = CurrentGuestStorageContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const bool result = storage && storage->GetFileInformation(file, information, &error);
    SetGuestLastError(error);
    return result;
}

static BOOL WINAPI BridgeGetFileTime(HANDLE file, LPFILETIME creation, LPFILETIME access, LPFILETIME write)
{
    BY_HANDLE_FILE_INFORMATION information{};
    if (!BridgeGetFileInformationByHandle(file, &information)) return FALSE;
    if (creation) *creation = information.ftCreationTime;
    if (access) *access = information.ftLastAccessTime;
    if (write) *write = information.ftLastWriteTime;
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetFileTime(
    HANDLE file, const FILETIME* creation, const FILETIME* access, const FILETIME* write)
{
    FILETIME creationValue{}, accessValue{}, writeValue{};
    if ((creation && !CopyConsoleBytes(&creationValue, creation, sizeof(creationValue))) ||
        (access && !CopyConsoleBytes(&accessValue, access, sizeof(accessValue))) ||
        (write && !CopyConsoleBytes(&writeValue, write, sizeof(writeValue))))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    const auto storage = CurrentGuestStorageContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const bool result = storage && storage->SetFileTimes(file,
        creation ? &creationValue : nullptr, access ? &accessValue : nullptr,
        write ? &writeValue : nullptr, &error);
    SetGuestLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFileTimeToDosDateTime(const FILETIME* fileTime, LPWORD date, LPWORD time)
{
    if (!fileTime || !date || !time)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    SYSTEMTIME fields{};
    if (!::FileTimeToSystemTime(fileTime, &fields) || fields.wYear < 1980 || fields.wYear > 2107)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *date = static_cast<WORD>(((fields.wYear - 1980) << 9) | (fields.wMonth << 5) | fields.wDay);
    *time = static_cast<WORD>((fields.wHour << 11) | (fields.wMinute << 5) | (fields.wSecond >> 1));
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFileTimeToLocalFileTime(const FILETIME* fileTime, LPFILETIME localFileTime)
{
    const BOOL result = ::FileTimeToLocalFileTime(fileTime, localFileTime);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeLocalFileTimeToFileTime(const FILETIME* localFileTime, LPFILETIME fileTime)
{
    if (!localFileTime || !fileTime)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::LocalFileTimeToFileTime(localFileTime, fileTime);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDosDateTimeToFileTime(WORD date, WORD time, LPFILETIME fileTime)
{
    if (!fileTime)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    SYSTEMTIME fields{};
    fields.wYear = static_cast<WORD>(1980 + (date >> 9));
    fields.wMonth = (date >> 5) & 0x0f;
    fields.wDay = date & 0x1f;
    fields.wHour = time >> 11;
    fields.wMinute = (time >> 5) & 0x3f;
    fields.wSecond = (time & 0x1f) << 1;
    const BOOL result = ::SystemTimeToFileTime(&fields, fileTime);
    SetGuestLastError(result ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER);
    return result;
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetOEMCP()
{
    return GuestOemCodePage;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFileTimeToSystemTime(const FILETIME* fileTime, LPSYSTEMTIME systemTime)
{
    const BOOL result = ::FileTimeToSystemTime(fileTime, systemTime);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

LONG WINAPI Win32Bridge::Bridge::BridgeCompareFileTime(const FILETIME* first, const FILETIME* second)
{
    if (!first || !second)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    ULARGE_INTEGER a{};
    ULARGE_INTEGER b{};
    a.LowPart = first->dwLowDateTime;
    a.HighPart = first->dwHighDateTime;
    b.LowPart = second->dwLowDateTime;
    b.HighPart = second->dwHighDateTime;
    return a.QuadPart < b.QuadPart ? -1 : (a.QuadPart > b.QuadPart ? 1 : 0);
}

namespace
{
    BOOL QueryGuestCompletionTimes(HANDLE handle, bool process, LPFILETIME creation,
        LPFILETIME exit, LPFILETIME kernelTime, LPFILETIME userTime)
    {
        if (!creation || !exit || !kernelTime || !userTime)
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        const auto kernel = CurrentGuestKernelContext();
        GuestKernelContext::CompletionTimes times;
        DWORD error = ERROR_INVALID_HANDLE;
        if (!kernel || !kernel->GetCompletionTimes(handle, process, times, &error))
        { SetGuestLastError(error); return FALSE; }
        const auto toTime = [](ULONGLONG ticks)
        {
            return FILETIME{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
        };
        const FILETIME kernelResult = toTime(times.kernelTicks);
        const FILETIME userResult = toTime(times.userTicks);
        if (!CopyConsoleBytes(creation, &times.creation, sizeof(FILETIME)) ||
            !CopyConsoleBytes(exit, &times.exit, sizeof(FILETIME)) ||
            !CopyConsoleBytes(kernelTime, &kernelResult, sizeof(FILETIME)) ||
            !CopyConsoleBytes(userTime, &userResult, sizeof(FILETIME)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        return TRUE;
    }

    BOOL WINAPI BridgeGetThreadTimes(HANDLE thread, LPFILETIME creation, LPFILETIME exit,
        LPFILETIME kernel, LPFILETIME user)
    {
        return QueryGuestCompletionTimes(thread, false, creation, exit, kernel, user);
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetProcessTimes(HANDLE process, LPFILETIME creation,
    LPFILETIME exit, LPFILETIME kernel, LPFILETIME user)
{
    return QueryGuestCompletionTimes(process, true, creation, exit, kernel, user);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetProcessAffinityMask(HANDLE, PDWORD_PTR processMask, PDWORD_PTR systemMask)
{
    if (!processMask || !systemMask)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *processMask = 1;
    *systemMask = 1;
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeResumeThread(HANDLE thread)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    DWORD previousCount = MAXDWORD;
    if (kernel) kernel->ResumeThread(thread, &previousCount, &error);
    SetGuestLastError(error);
    return previousCount;
}

static DWORD WINAPI BridgeSuspendThread(HANDLE thread)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE, previousCount = MAXDWORD;
    if (kernel) kernel->SuspendStartingThread(thread, &previousCount, &error);
    SetGuestLastError(error);
    return previousCount;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeTerminateProcess(HANDLE process, UINT exitCode)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel || !kernel->IsCurrentProcessHandle(process, PROCESS_TERMINATE))
    {
        DWORD error = ERROR_INVALID_HANDLE;
        const bool terminated = kernel && kernel->TerminateSuspendedProcess(process, exitCode, &error);
        SetGuestLastError(error);
        return terminated ? TRUE : FALSE;
    }

    // TerminateProcess(GetCurrentProcess(), ...) must not return to the guest.
    // Returning TRUE while leaving the mapped image alive is especially
    // dangerous after a fatal startup exception: CRT teardown and application
    // recovery code continue to run over partially-destroyed state.  End only
    // the emulated process; RequestGuestExit transfers control to the runtime's
    // outer guest boundary and never terminates the UWP host process.
    RuntimeDiagnostics::Record(
        L"PROCESS: guest requested termination with exit code " +
        std::to_wstring(exitCode) + L".");
    if (RequestGuestExit(exitCode, false))
    {
        // RequestGuestExit does not return while a guest entry boundary is
        // active.  Keep the return for the benefit of static analysis.
        return TRUE;
    }

    // A current-process pseudo handle outside a guest boundary is not a
    // terminable bridge process.  Do not claim success and let execution
    // continue in an invalid state.
    SetGuestLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDeviceIoControl(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD bytesReturned, LPOVERLAPPED)
{
    if (bytesReturned) *bytesReturned = 0;
    SetGuestLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeFindFirstStreamW(LPCWSTR, DWORD, LPVOID, DWORD)
{
    SetGuestLastError(ERROR_HANDLE_EOF);
    return INVALID_HANDLE_VALUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeFindNextStreamW(HANDLE, LPVOID)
{
    SetGuestLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCreateHardLinkW(
    LPCWSTR newFileName,
    LPCWSTR existingFileName,
    LPSECURITY_ATTRIBUTES)
{
    RuntimeDiagnostics::Record(
        L"STORAGE: CreateHardLinkW is not implemented (existing '" +
        std::wstring(existingFileName ? existingFileName : L"") + L"', new '" +
        std::wstring(newFileName ? newFileName : L"") + L"').");
    SetGuestLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeFormatMessageW(DWORD flags, LPCVOID source, DWORD messageId,
    DWORD languageId, LPWSTR buffer, DWORD size, va_list* arguments)
{
    return FormatGuestMessage(::FormatMessageW, flags, source, messageId, languageId, buffer, size, arguments);
}

HLOCAL WINAPI Win32Bridge::Bridge::BridgeLocalFree(HLOCAL memory)
{
    return reinterpret_cast<HLOCAL>(BridgeGlobalFree(reinterpret_cast<HGLOBAL>(memory)));
}

HLOCAL WINAPI Win32Bridge::Bridge::BridgeLocalAlloc(UINT flags, SIZE_T bytes)
{
    return reinterpret_cast<HLOCAL>(BridgeGlobalAlloc(flags, bytes));
}

LONG WINAPI Win32Bridge::Bridge::BridgeUnhandledExceptionFilter(EXCEPTION_POINTERS*)
{
    return EXCEPTION_EXECUTE_HANDLER;
}

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI Win32Bridge::Bridge::BridgeSetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
    static std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> current{ nullptr };
    return current.exchange(filter);
}

PRUNTIME_FUNCTION WINAPI Win32Bridge::Bridge::BridgeRtlLookupFunctionEntry(
    DWORD64 controlPc,
    PDWORD64 imageBase,
    PUNWIND_HISTORY_TABLE historyTable)
{
    return ::RtlLookupFunctionEntry(controlPc, imageBase, historyTable);
}

PEXCEPTION_ROUTINE WINAPI Win32Bridge::Bridge::BridgeRtlVirtualUnwind(
    DWORD handlerType,
    DWORD64 imageBase,
    DWORD64 controlPc,
    PRUNTIME_FUNCTION functionEntry,
    PCONTEXT contextRecord,
    PVOID* handlerData,
    PDWORD64 establisherFrame,
    PKNONVOLATILE_CONTEXT_POINTERS contextPointers)
{
    return ::RtlVirtualUnwind(
        handlerType,
        imageBase,
        controlPc,
        functionEntry,
        contextRecord,
        handlerData,
        establisherFrame,
        contextPointers);
}

void WINAPI Win32Bridge::Bridge::BridgeRtlCaptureContext(PCONTEXT contextRecord)
{
    if (contextRecord) ::RtlCaptureContext(contextRecord);
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeOpenProcess(DWORD access, BOOL inherit, DWORD processId)
{
    auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_PARAMETER;
    const HANDLE handle = kernel ? kernel->OpenCompletion(processId, true, inherit != FALSE, &error, access) : nullptr;
    SetGuestLastError(error);
    return handle;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetProcessId(HANDLE process)
{
    if (process == BridgeGetCurrentProcess()) return BridgeGetCurrentProcessId();
    auto kernel = CurrentGuestKernelContext();
    DWORD id = 0, error = ERROR_INVALID_HANDLE;
    if (kernel) kernel->GetCompletionId(process, true, &id, &error, PROCESS_QUERY_LIMITED_INFORMATION);
    SetGuestLastError(error);
    return id;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetThreadId(HANDLE thread)
{
    if (thread == BridgeGetCurrentThread()) return BridgeGetCurrentThreadId();
    auto kernel = CurrentGuestKernelContext();
    DWORD id = 0, error = ERROR_INVALID_HANDLE;
    if (kernel) kernel->GetCompletionId(thread, false, &id, &error, THREAD_QUERY_LIMITED_INFORMATION);
    SetGuestLastError(error);
    return id;
}

static DWORD WINAPI BridgeGetProcessIdOfThread(HANDLE thread)
{
    if (thread == BridgeGetCurrentThread()) return BridgeGetCurrentProcessId();
    const auto kernel = CurrentGuestKernelContext();
    DWORD id = 0, error = ERROR_INVALID_HANDLE;
    if (kernel) kernel->GetCompletionId(thread, false, &id, &error, THREAD_QUERY_LIMITED_INFORMATION, true);
    SetGuestLastError(error);
    return id;
}
HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateToolhelp32Snapshot(DWORD flags, DWORD processId)
{
    constexpr DWORD SnapProcess = 0x00000002u;
    constexpr DWORD SnapThread = 0x00000004u;
    constexpr DWORD SnapModule = 0x00000008u;
    constexpr DWORD SnapModule32 = 0x00000010u;
    constexpr DWORD Inherit = 0x80000000u;
    constexpr DWORD ModuleFlags = SnapModule | SnapModule32;
    const DWORD currentProcess = BridgeGetCurrentProcessId();
    if (flags == 0 || !(flags & ~Inherit))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (flags & ~(ModuleFlags | SnapProcess | SnapThread | Inherit))
    {
        SetGuestLastError(ERROR_NOT_SUPPORTED);
        return INVALID_HANDLE_VALUE;
    }
    auto kernel = CurrentGuestKernelContext();
    auto runtime = CurrentGuestRuntime();
    if (!kernel || !runtime)
    {
        SetGuestLastError(ERROR_INVALID_FUNCTION);
        return INVALID_HANDLE_VALUE;
    }
    try
    {
        auto snapshot = std::make_shared<GuestToolhelpSnapshot>();
        snapshot->processId = currentProcess;
        if ((flags & ModuleFlags) &&
            !runtime->CaptureToolhelpModules(*snapshot, processId ? processId : currentProcess,
                (flags & SnapModule) != 0))
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return INVALID_HANDLE_VALUE;
        }
        if (flags & (SnapProcess | SnapThread))
            kernel->CaptureToolhelpProcesses(*snapshot, (flags & SnapProcess) != 0, (flags & SnapThread) != 0);
        DWORD error = ERROR_SUCCESS;
        const HANDLE handle = kernel->CreateToolhelpSnapshot(std::move(snapshot), (flags & Inherit) != 0, &error);
        if (handle) return handle;
        SetGuestLastError(error);
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
    }
    return INVALID_HANDLE_VALUE;
}

namespace
{
    // tlhelp32.h hides these declarations in UWP SDK partitions.
    template<typename Char>
    struct GuestToolhelpModuleEntry
    {
        DWORD size;
        DWORD moduleId;
        DWORD processId;
        DWORD globalUsage;
        DWORD processUsage;
        BYTE* base;
        DWORD imageSize;
        HMODULE module;
        Char name[256];
        Char path[MAX_PATH];
    };
    static_assert(sizeof(GuestToolhelpModuleEntry<wchar_t>) == 1080, "MODULEENTRY32W x64 ABI");
    static_assert(sizeof(GuestToolhelpModuleEntry<char>) == 568, "MODULEENTRY32 x64 ABI");

    template<typename Char, size_t Capacity>
    bool CopyToolhelpModuleText(Char (&destination)[Capacity], const wchar_t* text, size_t length)
    {
        const size_t count = (std::min)(length, Capacity - 1);
        if constexpr (std::is_same_v<Char, wchar_t>)
        {
            std::copy_n(text, count, destination);
            return true;
        }
        else
        {
            return !count || ::WideCharToMultiByte(GuestAnsiCodePage, 0, text, static_cast<int>(count),
                destination, static_cast<int>(Capacity - 1), nullptr, nullptr) != 0;
        }
    }

    template<typename Char>
    BOOL ReadToolhelpModule(HANDLE handle, GuestToolhelpModuleEntry<Char>* output, bool first)
    {
        DWORD size = 0;
        if (!output)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (!CopyConsoleBytes(&size, output, sizeof(size)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        if (size < sizeof(GuestToolhelpModuleEntry<Char>) ||
            (std::is_same_v<Char, wchar_t> && size != sizeof(GuestToolhelpModuleEntry<Char>)))
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const auto kernel = CurrentGuestKernelContext();
        const auto snapshot = kernel ? kernel->LookupToolhelpSnapshot(handle) : nullptr;
        if (!snapshot)
        {
            SetGuestLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        std::lock_guard<std::mutex> guard(snapshot->lock);
        const size_t index = first ? 0 : snapshot->nextModule;
        if (index >= snapshot->modules.size())
        {
            SetGuestLastError(ERROR_NO_MORE_FILES);
            return FALSE;
        }

        const auto& entry = snapshot->modules[index];
        GuestToolhelpModuleEntry<Char> result{};
        result.size = size;
        result.moduleId = 1;
        result.processId = snapshot->processId;
        result.globalUsage = result.processUsage = 0xffffu;
        result.base = reinterpret_cast<BYTE*>(entry.module);
        result.imageSize = entry.imageSize;
        result.module = entry.module;
        const size_t separator = entry.path.find_last_of(L"\\/");
        const size_t basename = separator == std::wstring::npos ? 0 : separator + 1;
        if (!CopyToolhelpModuleText(result.name, entry.path.data() + basename, entry.path.size() - basename) ||
            !CopyToolhelpModuleText(result.path, entry.path.data(), entry.path.size()))
        {
            SetGuestLastError(::GetLastError());
            return FALSE;
        }
        if (!CopyConsoleBytes(output, &result, sizeof(result)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        snapshot->nextModule = index + 1;
        return TRUE;
    }

    BOOL WINAPI BridgeModule32FirstW(HANDLE handle, GuestToolhelpModuleEntry<wchar_t>* output)
    { return ReadToolhelpModule(handle, output, true); }

    BOOL WINAPI BridgeModule32NextW(HANDLE handle, GuestToolhelpModuleEntry<wchar_t>* output)
    { return ReadToolhelpModule(handle, output, false); }

    BOOL WINAPI BridgeModule32FirstA(HANDLE handle, GuestToolhelpModuleEntry<char>* output)
    { return ReadToolhelpModule(handle, output, true); }

    BOOL WINAPI BridgeModule32NextA(HANDLE handle, GuestToolhelpModuleEntry<char>* output)
    { return ReadToolhelpModule(handle, output, false); }

    struct GuestToolhelpThreadEntry
    {
        DWORD size;
        DWORD usage;
        DWORD id;
        DWORD processId;
        LONG basePriority;
        LONG deltaPriority;
        DWORD flags;
    };
    static_assert(sizeof(GuestToolhelpThreadEntry) == 28, "THREADENTRY32 ABI");

    BOOL ReadToolhelpThread(HANDLE handle, GuestToolhelpThreadEntry* output, bool first)
    {
        DWORD size = 0;
        if (!output)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (!CopyConsoleBytes(&size, output, sizeof(size)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        if (size < sizeof(GuestToolhelpThreadEntry))
        {
            SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        const auto kernel = CurrentGuestKernelContext();
        const auto snapshot = kernel ? kernel->LookupToolhelpSnapshot(handle) : nullptr;
        if (!snapshot)
        {
            SetGuestLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        std::lock_guard<std::mutex> guard(snapshot->lock);
        const size_t index = first ? 0 : snapshot->nextThread;
        if (index >= snapshot->threads.size())
        {
            SetGuestLastError(ERROR_NO_MORE_FILES);
            return FALSE;
        }
        // Guest threads currently share a normal base scheduling priority.
        constexpr LONG normalBasePriority = 8;
        const auto& thread = snapshot->threads[index];
        const GuestToolhelpThreadEntry result{ sizeof(GuestToolhelpThreadEntry), 0, thread.id,
            thread.processId, normalBasePriority, 0, 0 };
        if (!CopyConsoleBytes(output, &result, sizeof(result)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        snapshot->nextThread = index + 1;
        return TRUE;
    }

    BOOL WINAPI BridgeThread32First(HANDLE handle, GuestToolhelpThreadEntry* output)
    { return ReadToolhelpThread(handle, output, true); }

    BOOL WINAPI BridgeThread32Next(HANDLE handle, GuestToolhelpThreadEntry* output)
    { return ReadToolhelpThread(handle, output, false); }

    template<typename Char>
    struct GuestToolhelpProcessEntry
    {
        DWORD size;
        DWORD usage;
        DWORD processId;
        ULONG_PTR defaultHeap;
        DWORD moduleId;
        DWORD threadCount;
        DWORD parentId;
        LONG basePriority;
        DWORD flags;
        Char name[MAX_PATH];
    };
    static_assert(sizeof(GuestToolhelpProcessEntry<wchar_t>) == 568, "PROCESSENTRY32W x64 ABI");
    static_assert(sizeof(GuestToolhelpProcessEntry<char>) == 304, "PROCESSENTRY32 x64 ABI");

    template<typename Char>
    BOOL ReadToolhelpProcess(HANDLE handle, GuestToolhelpProcessEntry<Char>* output, bool first)
    {
        DWORD size = 0;
        if (!output || !CopyConsoleBytes(&size, output, sizeof(size)))
        {
            SetGuestLastError(output ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (size < sizeof(GuestToolhelpProcessEntry<Char>) ||
            (std::is_same_v<Char, wchar_t> && size != sizeof(GuestToolhelpProcessEntry<Char>)))
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const auto kernel = CurrentGuestKernelContext();
        const auto snapshot = kernel ? kernel->LookupToolhelpSnapshot(handle) : nullptr;
        if (!snapshot)
        {
            SetGuestLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        std::lock_guard<std::mutex> guard(snapshot->lock);
        const size_t index = first ? 0 : snapshot->nextProcess;
        if (index >= snapshot->processes.size())
        {
            SetGuestLastError(ERROR_NO_MORE_FILES);
            return FALSE;
        }
        const auto& process = snapshot->processes[index];
        GuestToolhelpProcessEntry<Char> result{};
        result.size = size;
        result.processId = process.id;
        result.parentId = process.parentId;
        result.threadCount = process.threadCount;
        result.basePriority = 8;
        const auto separator = process.path.find_last_of(L"\\/");
        const size_t basename = separator == std::wstring::npos ? 0 : separator + 1;
        if (!CopyToolhelpModuleText(result.name, process.path.data() + basename, process.path.size() - basename))
        {
            SetGuestLastError(::GetLastError());
            return FALSE;
        }
        if (!CopyConsoleBytes(output, &result, sizeof(result)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        snapshot->nextProcess = index + 1;
        return TRUE;
    }

    BOOL WINAPI BridgeProcess32FirstA(HANDLE handle, GuestToolhelpProcessEntry<char>* output)
    { return ReadToolhelpProcess(handle, output, true); }

    BOOL WINAPI BridgeProcess32NextA(HANDLE handle, GuestToolhelpProcessEntry<char>* output)
    { return ReadToolhelpProcess(handle, output, false); }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeProcess32FirstW(HANDLE handle, LPVOID output)
{
    return ReadToolhelpProcess(handle, static_cast<GuestToolhelpProcessEntry<wchar_t>*>(output), true);
}
BOOL WINAPI Win32Bridge::Bridge::BridgeProcess32NextW(HANDLE handle, LPVOID output)
{
    return ReadToolhelpProcess(handle, static_cast<GuestToolhelpProcessEntry<wchar_t>*>(output), false);
}

namespace
{
    struct CopyFileHandle final
    {
        HANDLE value = INVALID_HANDLE_VALUE;
        ~CopyFileHandle() { Close(); }

        BOOL Close()
        {
            if (value == INVALID_HANDLE_VALUE) return TRUE;
            const HANDLE closing = value;
            value = INVALID_HANDLE_VALUE;
            return BridgeCloseHandle(closing);
        }
    };

    bool InvokeCopyProgress(LPPROGRESS_ROUTINE progress, LARGE_INTEGER total, LARGE_INTEGER transferred,
        DWORD reason, HANDLE source, HANDLE destination, LPVOID context, DWORD* result)
    {
        __try
        {
            *result = progress(total, transferred, total, transferred, 1, reason, source, destination, context);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }
}

static BOOL CopyGuestFile(
    LPCWSTR existingFileName,
    LPCWSTR newFileName,
    LPPROGRESS_ROUTINE progress,
    LPVOID context,
    LPBOOL cancel,
    DWORD flags,
    bool moveSource) try
{
    if (!existingFileName || !newFileName)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const auto storage = CurrentStorageOrFail();
    if (!storage) return FALSE;

    constexpr DWORD TransferSize = 64 * 1024;
    const std::unique_ptr<BYTE[]> buffer(new (std::nothrow) BYTE[TransferSize]);
    if (!buffer)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    constexpr DWORD CopyFileFailIfExists = 0x00000001;
    bool canDeleteSource = moveSource;
    CopyFileHandle sourceHandle;
    HANDLE& source = sourceHandle.value;
    source = BridgeCreateFileW(
        existingFileName,
        GENERIC_READ | (canDeleteSource ? DELETE : 0),
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (source == INVALID_HANDLE_VALUE && canDeleteSource)
    {
        const DWORD openError = BridgeGetLastError();
        if (openError == ERROR_ACCESS_DENIED || openError == ERROR_SHARING_VIOLATION)
        {
            canDeleteSource = false;
            source = BridgeCreateFileW(existingFileName, GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
    }
    if (source == INVALID_HANDLE_VALUE)
    {
        return FALSE;
    }
    BY_HANDLE_FILE_INFORMATION metadata{};
    DWORD error = ERROR_SUCCESS;
    if (!storage->GetFileInformation(source, &metadata, &error))
    {
        sourceHandle.Close();
        SetGuestLastError(error);
        return FALSE;
    }
    LARGE_INTEGER total{}, transferred{};
    total.HighPart = static_cast<LONG>(metadata.nFileSizeHigh);
    total.LowPart = metadata.nFileSizeLow;
    CopyFileHandle destinationHandle;
    if (!storage->OpenCopyDestination(
        newFileName,
        GENERIC_WRITE | ((progress || cancel) ? DELETE : 0),
        metadata.dwFileAttributes, (flags & CopyFileFailIfExists) != 0,
        &destinationHandle.value, &error))
    {
        sourceHandle.Close();
        SetGuestLastError(error);
        return FALSE;
    }
    const HANDLE destination = destinationHandle.value;

    RuntimeDiagnostics::Record(L"STORAGE: CopyFileExW copying inside the virtual C: drive.");
    DWORD failure = ERROR_SUCCESS;
    bool discard = false;
    const auto reportProgress = [&](DWORD reason)
    {
        DWORD response = PROGRESS_CONTINUE;
        if (progress && !InvokeCopyProgress(progress, total, transferred, reason, source,
                destination, context, &response))
        {
            failure = ERROR_NOACCESS;
            discard = true;
        }
        else if (response == PROGRESS_CANCEL || response == PROGRESS_STOP)
        {
            failure = ERROR_REQUEST_ABORTED;
            discard = response == PROGRESS_CANCEL;
        }
        else if (response == PROGRESS_QUIET)
        {
            progress = nullptr;
        }
    };

    reportProgress(CALLBACK_STREAM_SWITCH);
    while (failure == ERROR_SUCCESS)
    {
        BOOL cancelled = FALSE;
        if (cancel && !CopyConsoleBytes(&cancelled, cancel, sizeof(cancelled)))
        {
            failure = ERROR_NOACCESS;
            discard = true;
            break;
        }
        if (cancelled)
        {
            failure = ERROR_REQUEST_ABORTED;
            discard = true;
            break;
        }
        DWORD read = 0;
        if (!BridgeReadFile(source, buffer.get(), TransferSize, &read, nullptr))
        {
            failure = BridgeGetLastError();
            break;
        }
        if (read == 0)
        {
            break;
        }
        DWORD writtenTotal = 0;
        while (writtenTotal < read)
        {
            DWORD written = 0;
            if (!BridgeWriteFile(
                destination,
                buffer.get() + writtenTotal,
                read - writtenTotal,
                &written,
                nullptr))
            {
                failure = BridgeGetLastError();
                break;
            }
            if (!written)
            {
                failure = ERROR_WRITE_FAULT;
                break;
            }
            writtenTotal += written;
        }
        if (failure == ERROR_SUCCESS)
        {
            transferred.QuadPart += writtenTotal;
            reportProgress(CALLBACK_CHUNK_FINISHED);
        }
    }

    if (failure == ERROR_SUCCESS && !BridgeFlushFileBuffers(destination))
    {
        failure = BridgeGetLastError();
    }
    if (failure == ERROR_SUCCESS)
    {
        FILE_BASIC_INFO update{};
        update.FileAttributes = (metadata.dwFileAttributes & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_ARCHIVE;
        update.LastWriteTime.LowPart = metadata.ftLastWriteTime.dwLowDateTime;
        update.LastWriteTime.HighPart = static_cast<LONG>(metadata.ftLastWriteTime.dwHighDateTime);
        if (!storage->SetFileBasicInfo(destination, update, &error))
        {
            update.LastWriteTime.QuadPart = 0;
            if (storage->SetFileBasicInfo(destination, update, &error))
                RuntimeDiagnostics::Record(L"STORAGE: CopyFileExW could not preserve last-write time.");
            else
                failure = error;
        }
    }
    if (discard)
    {
        DWORD cleanupError = ERROR_SUCCESS;
        if (!storage->SetFileDisposition(destination, true, &cleanupError))
            RuntimeDiagnostics::Record(L"STORAGE: unable to discard cancelled copy; error " +
                std::to_wstring(cleanupError) + L".");
    }
    if (!destinationHandle.Close() && failure == ERROR_SUCCESS)
        failure = BridgeGetLastError();
    if (failure == ERROR_SUCCESS && moveSource)
    {
        DWORD deleteError = ERROR_SUCCESS;
        if (!canDeleteSource || !storage->SetFileDisposition(source, true, &deleteError))
            RuntimeDiagnostics::Record(L"STORAGE: MoveFileWithProgressW copied the file and retained its source.");
    }
    sourceHandle.Close();
    if (failure != ERROR_SUCCESS)
    {
        SetGuestLastError(failure);
        RuntimeDiagnostics::Record(L"STORAGE: CopyFileExW failed in the virtual C: drive.");
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    RuntimeDiagnostics::Record(L"STORAGE: CopyFileExW completed in the virtual C: drive.");
    return TRUE;
}
catch (const std::bad_alloc&)
{
    SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCopyFileExW(LPCWSTR existingFileName, LPCWSTR newFileName,
    LPPROGRESS_ROUTINE progress, LPVOID context, LPBOOL cancel, DWORD flags)
{
    return CopyGuestFile(existingFileName, newFileName, progress, context, cancel, flags, false);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeMoveFileWithProgressW(LPCWSTR existingFileName, LPCWSTR newFileName,
    LPPROGRESS_ROUTINE progress, LPVOID context, DWORD flags)
{
    const auto storage = CurrentStorageOrFail();
    if (!storage) return FALSE;
    try
    {
        DWORD error = ERROR_SUCCESS;
        if (storage->MoveGuestPath(existingFileName, newFileName, flags, &error))
        {
            SetGuestLastError(ERROR_SUCCESS);
            return TRUE;
        }
        if (error == ERROR_NOT_SAME_DEVICE && (flags & MOVEFILE_COPY_ALLOWED))
        {
            const DWORD attributes = storage->GetGuestFileAttributes(existingFileName, &error);
            if (attributes == INVALID_FILE_ATTRIBUTES)
            {
                SetGuestLastError(error);
                return FALSE;
            }
            if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                constexpr DWORD failIfExists = 0x1; // COPY_FILE_FAIL_IF_EXISTS
                const DWORD copyFlags = (flags & MOVEFILE_REPLACE_EXISTING) ? 0 : failIfExists;
                return CopyGuestFile(existingFileName, newFileName, progress, context, nullptr, copyFlags, true);
            }
            error = ERROR_NOT_SAME_DEVICE;
        }
        SetGuestLastError(error);
        return FALSE;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetCompressedFileSizeW(LPCWSTR fileName, LPDWORD fileSizeHigh)
{
    HANDLE file = BridgeCreateFileW(fileName, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return INVALID_FILE_SIZE;
    const DWORD size = BridgeGetFileSize(file, fileSizeHigh);
    const DWORD error = BridgeGetLastError();
    BridgeCloseHandle(file);
    SetGuestLastError(error);
    return size;
}
HANDLE WINAPI Win32Bridge::Bridge::BridgeFindFirstChangeNotificationW(
    LPCWSTR path, BOOL watchSubtree, DWORD notifyFilter)
{
    GuestStorageContext* storage = CurrentStorageOrFail();
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!storage || !kernel)
    {
        return INVALID_HANDLE_VALUE;
    }
    if (!path || !*path)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    constexpr DWORD SupportedFilters =
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS |
        FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_SECURITY;
    if (notifyFilter == 0 || (notifyFilter & ~SupportedFilters) != 0)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }

    DWORD error = ERROR_SUCCESS;
    const DWORD attributes = storage->GetGuestFileAttributes(path, &error);
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        SetGuestLastError(error == ERROR_SUCCESS ? ERROR_PATH_NOT_FOUND : error);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE notification = kernel->CreateEvent(false, false, nullptr, &error);
    std::wstring canonical;
    if (notification && !storage->CanonicalPath(path, &canonical, &error))
    {
        kernel->CloseHandle(notification, nullptr);
        notification = nullptr;
    }
    if (notification)
    {
        try
        {
            GuestFindChangeWatch watch;
            watch.eventHandle = notification;
            watch.path = std::move(canonical);
            watch.subtree = watchSubtree != FALSE;
            watch.filter = notifyFilter;
            std::lock_guard<std::mutex> guard(g_findChangeWatchesLock);
            g_findChangeWatches.emplace(
                reinterpret_cast<ULONG_PTR>(notification), std::move(watch));
        }
        catch (const std::bad_alloc&)
        {
            kernel->CloseHandle(notification, nullptr);
            notification = nullptr;
            error = ERROR_NOT_ENOUGH_MEMORY;
        }
    }
    SetGuestLastError(error);
    if (notification)
    {
        RuntimeDiagnostics::Record(L"STORAGE: created a guest-local directory change notification.");
    }
    return notification ? notification : INVALID_HANDLE_VALUE;
}
BOOL WINAPI Win32Bridge::Bridge::BridgeFindNextChangeNotification(HANDLE changeHandle)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return FALSE;
    }
    {
        std::lock_guard<std::mutex> guard(g_findChangeWatchesLock);
        const auto found = g_findChangeWatches.find(
            reinterpret_cast<ULONG_PTR>(changeHandle));
        if (found == g_findChangeWatches.end())
        {
            SetGuestLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        found->second.armed = true;
    }
    DWORD error = ERROR_SUCCESS;
    const bool reset = kernel->ResetEvent(changeHandle, &error);
    SetGuestLastError(error);
    return reset ? TRUE : FALSE;
}
BOOL WINAPI Win32Bridge::Bridge::BridgeFindCloseChangeNotification(HANDLE changeHandle)
{
    GuestKernelContext* kernel = CurrentKernelOrFail();
    if (!kernel)
    {
        return FALSE;
    }
    {
        std::lock_guard<std::mutex> guard(g_findChangeWatchesLock);
        if (g_findChangeWatches.erase(
            reinterpret_cast<ULONG_PTR>(changeHandle)) == 0)
        {
            SetGuestLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
    }
    DWORD error = ERROR_SUCCESS;
    const bool closed = kernel->CloseHandle(changeHandle, &error);
    SetGuestLastError(error);
    return closed ? TRUE : FALSE;
}
static HANDLE CreateGuestFileMapping(
    HANDLE file,
    LPSECURITY_ATTRIBUTES security,
    DWORD protection,
    DWORD maximumSizeHigh,
    DWORD maximumSizeLow,
    LPCWSTR name,
    DWORD handleAccess,
    bool openExisting)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) { SetGuestLastError(ERROR_INVALID_HANDLE); return nullptr; }
    const DWORD pageProtection = protection & 0xffu;
    if (pageProtection != PAGE_READONLY && pageProtection != PAGE_READWRITE &&
        pageProtection != PAGE_WRITECOPY && pageProtection != PAGE_EXECUTE_READ &&
        pageProtection != PAGE_EXECUTE_READWRITE &&
        pageProtection != PAGE_EXECUTE_WRITECOPY)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    DWORD flags = 0, error = ERROR_SUCCESS;
    if (!ReadHandleSecurityAttributes(security, &flags, &error))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    const std::wstring nameKey = FileMappingNameKey(name);
    std::unique_lock<std::mutex> creation(g_namedMappingCreationLock, std::defer_lock);
    if (!nameKey.empty())
    {
        creation.lock();
        std::lock_guard<std::mutex> guard(g_fileMappingsLock);
        const auto named = g_namedFileMappings.find(nameKey);
        if (named != g_namedFileMappings.end())
        {
            const std::shared_ptr<GuestFileMapping> existing = named->second.lock();
            if (existing)
            {
                if (!openExisting) { SetGuestLastError(ERROR_ALREADY_EXISTS); return nullptr; }
                const HANDLE handle = kernel->CreateFileMappingHandle(existing, handleAccess,
                    (flags & GuestKernelContext::HandleInherit) != 0, &error);
                SetGuestLastError(handle ? ERROR_ALREADY_EXISTS : error);
                return handle;
            }
            g_namedFileMappings.erase(named);
        }
    }

    ULARGE_INTEGER requestedSize{};
    requestedSize.HighPart = maximumSizeHigh;
    requestedSize.LowPart = maximumSizeLow;
    ULONGLONG mappingSize = requestedSize.QuadPart;
    ULONGLONG sourceSize = 0;
    std::shared_ptr<GuestFileMapping> mapping;
    try { mapping = std::make_shared<GuestFileMapping>(); }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    if (file == INVALID_HANDLE_VALUE)
    {
        if (mappingSize == 0)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
    }
    else
    {
        const auto storage = CurrentGuestStorageContext();
        const bool executable = pageProtection == PAGE_EXECUTE_READ ||
            pageProtection == PAGE_EXECUTE_READWRITE || pageProtection == PAGE_EXECUTE_WRITECOPY;
        error = storage ? storage->CaptureMappedFile(file, IsWritableMappingProtection(protection),
            executable, mapping->backing, sourceSize, mappingSize, protection,
            (protection == PAGE_READONLY || protection == PAGE_WRITECOPY || protection == PAGE_READWRITE)
                ? &mapping->nativeSection : nullptr) : ERROR_INVALID_HANDLE;
        if (error != ERROR_SUCCESS)
        {
            SetGuestLastError(error);
            return nullptr;
        }
        if (mappingSize == 0) mappingSize = sourceSize;
        if (mappingSize == 0)
        {
            SetGuestLastError(ERROR_FILE_INVALID);
            return nullptr;
        }
    }

    if (mappingSize > static_cast<ULONGLONG>((std::numeric_limits<SIZE_T>::max)()))
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    mapping->size = static_cast<SIZE_T>(mappingSize);
    mapping->protection = protection;
    const bool fileSection = mapping->nativeSection != nullptr;
    DWORD nativeProtection = protection;
    if (mapping->backing)
    {
        // The host section holds a snapshot for WinRT-backed files. Keep an
        // internal write view to populate/flush it, while guest views enforce
        // the original protection and access independently.
        if ((protection & ~(0xffu | SEC_COMMIT | SEC_RESERVE)) != 0)
        {
            SetGuestLastError(ERROR_NOT_SUPPORTED);
            return nullptr;
        }
        const bool executable = pageProtection == PAGE_EXECUTE_READ ||
            pageProtection == PAGE_EXECUTE_READWRITE || pageProtection == PAGE_EXECUTE_WRITECOPY;
        nativeProtection = executable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    }
    // Guest names remain in the bridge namespace, even with native views.
    if (!fileSection)
        mapping->nativeSection = ::CreateFileMappingFromApp(INVALID_HANDLE_VALUE,
            nullptr, nativeProtection, mappingSize, nullptr);
    if (!mapping->nativeSection)
    {
        SetGuestLastError(::GetLastError());
        return nullptr;
    }
    if (fileSection)
        RuntimeDiagnostics::Record(protection == PAGE_READWRITE ?
            L"FILE MAPPING: native shared writable file section." : protection == PAGE_WRITECOPY ?
            L"FILE MAPPING: native copy-on-write file section." :
            L"FILE MAPPING: native read-only file section.");
    else if (mapping->backing)
    {
        RuntimeDiagnostics::Record(L"FILE MAPPING: stream-backed section.");
        mapping->memory = static_cast<BYTE*>(::MapViewOfFileFromApp(mapping->nativeSection,
            FILE_MAP_WRITE, 0, mapping->size));
        if (!mapping->memory)
        {
            SetGuestLastError(::GetLastError());
            return nullptr;
        }
        error = mapping->backing.Populate(mapping->memory, mapping->size);
        if (error != ERROR_SUCCESS)
        {
            SetGuestLastError(error);
            return nullptr;
        }
    }

    HANDLE handle = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_fileMappingsLock);
        try
        {
            handle = kernel->CreateFileMappingHandle(mapping, handleAccess,
                (flags & GuestKernelContext::HandleInherit) != 0, &error);
            if (handle && !nameKey.empty()) g_namedFileMappings[nameKey] = mapping;
        }
        catch (const std::bad_alloc&)
        {
            if (handle) kernel->CloseHandle(handle, nullptr);
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    if (!handle)
    {
        SetGuestLastError(error);
        return nullptr;
    }
    RuntimeDiagnostics::Record(
        L"STORAGE: created a " + std::to_wstring(mapping->size) +
        L"-byte guest file mapping.");
    SetGuestLastError(ERROR_SUCCESS);
    return handle;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateFileMappingW(
    HANDLE file, LPSECURITY_ATTRIBUTES security, DWORD protection,
    DWORD maximumSizeHigh, DWORD maximumSizeLow, LPCWSTR name)
{
    return CreateGuestFileMapping(file, security, protection, maximumSizeHigh, maximumSizeLow,
        name, FullMappingAccess, true);
}
namespace
{
    constexpr ULONGLONG GuestAttributeListMagic = 0x5742333241545452ull;
    constexpr DWORD MaximumGuestAttributes = 64;
    constexpr ULONG_PTR GuestProcThreadAttributeHandleList = 0x00020002u;

    struct GuestAttributeListHeader { ULONGLONG magic; DWORD capacity, count; };
    struct GuestAttributeEntry { ULONG_PTR attribute; SIZE_T size; const void* value; };

    template<class StartupInfo>
    struct GuestStartupInfoEx { StartupInfo startup; const void* attributes; };

    DWORD ReadGuestAttributeList(const void* list, GuestAttributeListHeader& header)
    {
        if (!list) return ERROR_INVALID_PARAMETER;
        if (!CopyConsoleBytes(&header, list, sizeof(header))) return ERROR_NOACCESS;
        if (header.magic != GuestAttributeListMagic || header.capacity > MaximumGuestAttributes ||
            header.count > header.capacity || header.count > 1) return ERROR_INVALID_PARAMETER;
        return ERROR_SUCCESS;
    }

    DWORD CaptureInheritedHandleList(const void* list, bool inheritHandles, std::unordered_set<ULONG_PTR>& handles)
    {
        if (!list) return ERROR_SUCCESS;
        GuestAttributeListHeader header{};
        const DWORD status = ReadGuestAttributeList(list, header);
        if (status != ERROR_SUCCESS || !header.count) return status;
        if (!inheritHandles) return ERROR_INVALID_PARAMETER;
        GuestAttributeEntry entry{};
        if (!CopyConsoleBytes(&entry, static_cast<const BYTE*>(list) + sizeof(header), sizeof(entry)))
            return ERROR_NOACCESS;
        if (entry.attribute != GuestProcThreadAttributeHandleList) return ERROR_NOT_SUPPORTED;
        if (!entry.value || !entry.size || entry.size % sizeof(HANDLE)) return ERROR_BAD_LENGTH;
        try
        {
            std::vector<HANDLE> values;
            const SIZE_T count = entry.size / sizeof(HANDLE);
            if (count > values.max_size() || count > handles.max_size()) return ERROR_NOT_ENOUGH_MEMORY;
            values.resize(count);
            if (!CopyConsoleBytes(values.data(), entry.value, entry.size)) return ERROR_NOACCESS;
            for (const HANDLE value : values)
            {
                if (!value || value == BridgeGetCurrentProcess() || value == BridgeGetCurrentThread())
                    return ERROR_INVALID_HANDLE;
                handles.insert(reinterpret_cast<ULONG_PTR>(value));
            }
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
        return ERROR_SUCCESS;
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCreateProcessW(
    LPCWSTR applicationName,
    LPWSTR commandLine,
    LPSECURITY_ATTRIBUTES processAttributes,
    LPSECURITY_ATTRIBUTES threadAttributes,
    BOOL inheritHandles,
    DWORD creationFlags,
    LPVOID environment,
    LPCWSTR currentDirectory,
    LPSTARTUPINFOW startupInfo,
    LPPROCESS_INFORMATION processInformation)
{
    if (processInformation) ZeroMemory(processInformation, sizeof(*processInformation));
    const bool extended = (creationFlags & EXTENDED_STARTUPINFO_PRESENT) != 0;
    const SIZE_T startupSize = extended ? sizeof(GuestStartupInfoEx<STARTUPINFOW>) : sizeof(STARTUPINFOW);
    if (!processInformation || !startupInfo || startupInfo->cb < startupSize)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::unordered_set<ULONG_PTR> inheritedHandles;
    if (extended)
    {
        const auto extra = reinterpret_cast<const GuestStartupInfoEx<STARTUPINFOW>*>(startupInfo);
        const void* attributes = nullptr;
        if (!CopyConsoleBytes(&attributes, &extra->attributes, sizeof(attributes)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        const DWORD status = CaptureInheritedHandleList(attributes, inheritHandles != FALSE, inheritedHandles);
        if (status != ERROR_SUCCESS) { SetGuestLastError(status); return FALSE; }
    }
    DWORD processHandleFlags = 0, threadHandleFlags = 0, securityError = ERROR_SUCCESS;
    if (!ReadHandleSecurityAttributes(processAttributes, &processHandleFlags, &securityError) ||
        !ReadHandleSecurityAttributes(threadAttributes, &threadHandleFlags, &securityError))
    {
        SetGuestLastError(securityError);
        return FALSE;
    }
    std::vector<std::wstring> explicitEnvironment;
    if (environment)
    {
        try
        {
            constexpr DWORD CreateUnicodeEnvironment = 0x00000400;
            if (creationFlags & CreateUnicodeEnvironment)
            {
                const wchar_t* entry = static_cast<const wchar_t*>(environment);
                while (*entry)
                {
                    explicitEnvironment.emplace_back(entry);
                    entry += wcslen(entry) + 1;
                }
            }
            else
            {
                const char* entry = static_cast<const char*>(environment);
                while (*entry)
                {
                    std::wstring wide;
                    if (!EnvironmentWide(entry, &wide)) { SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION); return FALSE; }
                    explicitEnvironment.push_back(std::move(wide));
                    entry += strlen(entry) + 1;
                }
            }
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }
    const bool explicitStandard = (startupInfo->dwFlags & GuestStartupUsesStandardHandles) != 0;
    if (explicitStandard && !inheritHandles && (startupInfo->hStdInput || startupInfo->hStdOutput || startupInfo->hStdError))
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }

    if ((creationFlags & 0x00000018u) == 0x00000018u) // DETACHED_PROCESS and CREATE_NEW_CONSOLE
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    constexpr DWORD unsupportedFlags = DEBUG_PROCESS | DEBUG_ONLY_THIS_PROCESS |
        CREATE_BREAKAWAY_FROM_JOB;
    if ((creationFlags & unsupportedFlags) != 0)
    {
        RuntimeDiagnostics::Record(
            L"PROCESS: unsupported CreateProcessW flags " +
            std::to_wstring(creationFlags) + L".");
        SetGuestLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    std::vector<BYTE> startupCrtData;
    if (inheritHandles && startupInfo->cbReserved2 && startupInfo->lpReserved2)
    {
        try { startupCrtData.resize(startupInfo->cbReserved2); }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
        if (!CopyConsoleBytes(startupCrtData.data(), startupInfo->lpReserved2, startupCrtData.size()))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    }

    const std::wstring fullCommandLine = commandLine ? commandLine : L"";
    const auto lookup = applicationName ? ExecutableLookup::ExactPath : ExecutableLookup::CommandLine;
    std::vector<std::wstring> executableCandidates;
    if (applicationName)
    {
        executableCandidates.emplace_back(applicationName);
    }
    else
    {
        if (fullCommandLine.empty() || fullCommandLine.front() == L' ' || fullCommandLine.front() == L'\t')
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (fullCommandLine.front() == L'\"')
        {
            const size_t end = fullCommandLine.find(L'\"', 1);
            if (end == std::wstring::npos)
            {
                SetGuestLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            executableCandidates.emplace_back(fullCommandLine.substr(1, end - 1));
        }
        else
        {
            // CreateProcess probes each whitespace-delimited prefix when the
            // executable is not quoted.  This preserves the Win32 ambiguity
            // rules for paths such as "C:\\Program Files\\tool arg" rather
            // than assuming that the first token is always the image name.
            size_t end = 0;
            while (end < fullCommandLine.size())
            {
                end = fullCommandLine.find_first_of(L" \t", end);
                const size_t candidateEnd = end == std::wstring::npos
                    ? fullCommandLine.size() : end;
                executableCandidates.emplace_back(fullCommandLine.substr(0, candidateEnd));
                if (end == std::wstring::npos) break;
                end = fullCommandLine.find_first_not_of(L" \t", end);
                if (end == std::wstring::npos) break;
            }
        }
    }
    GuestRuntime* runtime = CurrentGuestRuntime();
    if (!runtime)
    {
        SetGuestLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    std::wstring childDirectory;
    if (currentDirectory)
    {
        GuestStorageContext* storage = CurrentGuestStorageContext();
        DWORD directoryError = ERROR_INVALID_FUNCTION;
        if (!storage || !storage->CanonicalPath(currentDirectory, &childDirectory, &directoryError))
        {
            SetGuestLastError(directoryError);
            return FALSE;
        }
        const DWORD attributes = storage->GetGuestFileAttributes(childDirectory.c_str(), &directoryError);
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            SetGuestLastError(directoryError == ERROR_SUCCESS ? ERROR_DIRECTORY : directoryError);
            return FALSE;
        }
    }
    DWORD error = ERROR_FILE_NOT_FOUND;
    for (const std::wstring& executable : executableCandidates)
    {
        std::wstring effectiveCommandLine = fullCommandLine;
        if (effectiveCommandLine.empty())
            effectiveCommandLine = L"\"" + executable + L"\"";
        else if (!applicationName && effectiveCommandLine.front() != L'\"' &&
            executable.find_first_of(L" \t") != std::wstring::npos)
            effectiveCommandLine = L"\"" + executable + L"\"" + fullCommandLine.substr(executable.size());

        if (runtime->LaunchChildProcess(
            executable.c_str(), lookup, effectiveCommandLine.c_str(), currentDirectory ? childDirectory.c_str() : nullptr,
            processInformation, &error, environment ? &explicitEnvironment : nullptr, creationFlags,
            inheritHandles != FALSE, startupInfo, startupCrtData,
            processHandleFlags != 0, threadHandleFlags != 0,
            inheritedHandles.empty() ? nullptr : &inheritedHandles))
        {
            SetGuestLastError(ERROR_SUCCESS);
            return TRUE;
        }
        if (applicationName || (error != ERROR_FILE_NOT_FOUND &&
            error != ERROR_PATH_NOT_FOUND && error != ERROR_DIRECTORY && error != ERROR_MOD_NOT_FOUND))
        {
            break;
        }
    }
    SetGuestLastError(error);
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCreateProcessA(
    LPCSTR applicationName, LPSTR commandLine, LPSECURITY_ATTRIBUTES processAttributes,
    LPSECURITY_ATTRIBUTES threadAttributes, BOOL inheritHandles, DWORD creationFlags,
    LPVOID environment, LPCSTR currentDirectory, LPSTARTUPINFOA startupInfo,
    LPPROCESS_INFORMATION processInformation)
{
    if (processInformation) ZeroMemory(processInformation, sizeof(*processInformation));
    const bool extended = (creationFlags & EXTENDED_STARTUPINFO_PRESENT) != 0;
    const SIZE_T startupSize = extended ? sizeof(GuestStartupInfoEx<STARTUPINFOA>) : sizeof(STARTUPINFOA);
    if (!startupInfo || startupInfo->cb < startupSize)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto widen = [](LPCSTR value, std::wstring* output) -> bool
    {
        output->clear();
        if (!value) return true;
        const int required = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, value, -1, nullptr, 0);
        if (required <= 0) return false;
        output->resize(static_cast<size_t>(required));
        if (MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
            value, -1, &(*output)[0], required) != required) return false;
        output->resize(static_cast<size_t>(required - 1));
        return true;
    };
    std::wstring application, command, directory, reserved, desktop, title;
    if (!widen(applicationName, &application) || !widen(commandLine, &command) ||
        !widen(currentDirectory, &directory) || !widen(startupInfo->lpReserved, &reserved) ||
        !widen(startupInfo->lpDesktop, &desktop) || !widen(startupInfo->lpTitle, &title))
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    GuestStartupInfoEx<STARTUPINFOW> startup{};
    if (extended)
    {
        const auto extra = reinterpret_cast<const GuestStartupInfoEx<STARTUPINFOA>*>(startupInfo);
        if (!CopyConsoleBytes(&startup.attributes, &extra->attributes, sizeof(startup.attributes)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    }
    auto& wide = startup.startup;
    wide.cb = static_cast<DWORD>(extended ? sizeof(startup) : sizeof(wide));
    CopyStartupInfoFields(wide, *startupInfo);
    wide.lpReserved = startupInfo->lpReserved ? const_cast<LPWSTR>(reserved.c_str()) : nullptr;
    wide.lpDesktop = startupInfo->lpDesktop ? const_cast<LPWSTR>(desktop.c_str()) : nullptr;
    wide.lpTitle = startupInfo->lpTitle ? const_cast<LPWSTR>(title.c_str()) : nullptr;
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    return BridgeCreateProcessW(
        applicationName ? application.c_str() : nullptr,
        commandLine ? mutableCommand.data() : nullptr,
        processAttributes, threadAttributes, inheritHandles, creationFlags,
        environment, currentDirectory ? directory.c_str() : nullptr,
        &wide, processInformation);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetExitCodeProcess(HANDLE process, LPDWORD exitCode)
{
    GuestKernelContext* kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const BOOL result = kernel && kernel->GetExitCode(process, true, exitCode, &error) ? TRUE : FALSE;
    SetGuestLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetExitCodeThread(HANDLE thread, LPDWORD exitCode)
{
    GuestKernelContext* kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const BOOL result = kernel && kernel->GetExitCode(thread, false, exitCode, &error) ? TRUE : FALSE;
    SetGuestLastError(error);
    return result;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCreateThread(
    LPSECURITY_ATTRIBUTES security,
    SIZE_T stackSize,
    LPTHREAD_START_ROUTINE startAddress,
    LPVOID parameter,
    DWORD creationFlags,
    LPDWORD threadId)
{
    GuestRuntime* runtime = CurrentGuestRuntime();
    if (!runtime)
    {
        if (threadId) *threadId = 0;
        SetGuestLastError(ERROR_INVALID_FUNCTION);
        return nullptr;
    }
    DWORD error = ERROR_SUCCESS, flags = 0;
    if (!ReadHandleSecurityAttributes(security, &flags, &error))
    { SetGuestLastError(error); return nullptr; }
    HANDLE handle = runtime->LaunchThread(
        stackSize, startAddress, parameter, creationFlags, threadId, &error, flags != 0);
    SetGuestLastError(error);
    return handle;
}
void WINAPI Win32Bridge::Bridge::BridgeRaiseException(
    DWORD code, DWORD flags, DWORD argumentCount, const ULONG_PTR* arguments)
{
    // RuntimeImage registers every mapped x64 exception directory through
    // RtlAddFunctionTable before execution. Raising through the host primitive
    // therefore preserves normal SEH/C++ dispatch while keeping the mapped
    // image's unwind RVAs relative to its actual allocation base.
    constexpr DWORD MaximumArguments = EXCEPTION_MAXIMUM_PARAMETERS;
    const DWORD safeCount = (std::min)(argumentCount, MaximumArguments);
    ::RaiseException(code, flags, safeCount, safeCount ? arguments : nullptr);
}

#include "Bridge/NativeGuestShims.inl"
#include "Bridge/ExtendedKernelShims.inl"
#include "Bridge/HybridKernel.inl"

namespace
{
    constexpr DWORD PsapiQueryAndRead = 0x0400u | 0x0010u;
    bool CapturePsapiModules(HANDLE process, GuestToolhelpSnapshot& snapshot, bool nativeModules)
    {
        DWORD id = BridgeGetCurrentProcessId();
        if (process != BridgeGetCurrentProcess())
        {
            const auto kernel = CurrentGuestKernelContext();
            DWORD error = ERROR_INVALID_HANDLE;
            if (!kernel || !kernel->GetCompletionId(process, true, &id, &error, PsapiQueryAndRead))
            {
                SetGuestLastError(error);
                return false;
            }
        }
        const auto runtime = CurrentGuestRuntime();
        if (runtime && runtime->CaptureToolhelpModules(snapshot, id, nativeModules)) return true;
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return false;
    }

    const GuestModuleSnapshotEntry* FindPsapiModule(const GuestToolhelpSnapshot& snapshot, HMODULE module)
    {
        if (snapshot.modules.empty()) return nullptr;
        if (!module) return &snapshot.modules.front();
        const auto found = std::find_if(snapshot.modules.begin(), snapshot.modules.end(),
            [module](const GuestModuleSnapshotEntry& entry) { return entry.module == module; });
        return found == snapshot.modules.end() ? nullptr : &*found;
    }

    BOOL WINAPI BridgeEnumProcessModulesEx(HANDLE process, HMODULE* modules, DWORD bytes,
        DWORD* bytesNeeded, DWORD filter)
    {
        if (!bytesNeeded || (bytes >= sizeof(HMODULE) && !modules) || filter > 3)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        try
        {
            GuestToolhelpSnapshot snapshot;
            if (!CapturePsapiModules(process, snapshot, filter != 1)) return FALSE; // LIST_MODULES_32BIT
            std::vector<HMODULE> handles;
            const DWORD needed = static_cast<DWORD>(snapshot.modules.size() * sizeof(HMODULE));
            const size_t count = (std::min)(snapshot.modules.size(), bytes / sizeof(HMODULE));
            handles.reserve(count);
            for (size_t index = 0; index < count; ++index) handles.push_back(snapshot.modules[index].module);
            if ((count && !CopyConsoleBytes(modules, handles.data(), count * sizeof(HMODULE))) ||
                !CopyConsoleBytes(bytesNeeded, &needed, sizeof(needed)))
            {
                SetGuestLastError(ERROR_NOACCESS);
                return FALSE;
            }
            return TRUE;
        }
        catch (const std::bad_alloc&)
        {
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
    }

    BOOL WINAPI BridgeEnumProcessModules(HANDLE process, HMODULE* modules, DWORD bytes, DWORD* bytesNeeded)
    {
        return BridgeEnumProcessModulesEx(process, modules, bytes, bytesNeeded, 0);
    }

    BOOL WINAPI BridgeEnumProcesses(DWORD* ids, DWORD bytes, DWORD* bytesWritten)
    {
        if (!bytesWritten || (!ids && bytes >= sizeof(DWORD)))
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        const auto kernel = CurrentGuestKernelContext();
        if (!kernel) { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
        try
        {
            GuestToolhelpSnapshot snapshot;
            kernel->CaptureToolhelpProcesses(snapshot, true, false);
            const size_t count = (std::min)(snapshot.processes.size(), bytes / sizeof(DWORD));
            std::vector<DWORD> processIds;
            processIds.reserve(count);
            for (size_t index = 0; index < count; ++index)
                processIds.push_back(snapshot.processes[index].id);
            const DWORD written = static_cast<DWORD>(count * sizeof(DWORD));
            if ((written && !CopyConsoleBytes(ids, processIds.data(), written)) ||
                !CopyConsoleBytes(bytesWritten, &written, sizeof(written)))
            { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
            return TRUE;
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }

    DWORD WINAPI BridgeGetProcessImageFileNameW(HANDLE process, LPWSTR path, DWORD capacity)
    {
        return BridgeQueryFullProcessImageNameW(process, 1, path, &capacity) ? capacity : 0;
    }

    DWORD WINAPI BridgeGetProcessImageFileNameA(HANDLE process, LPSTR path, DWORD capacity)
    {
        return BridgeQueryFullProcessImageNameA(process, 1, path, &capacity) ? capacity : 0;
    }

    template<typename Char>
    DWORD GetPsapiModuleName(HANDLE process, HMODULE module, Char* output, DWORD capacity, bool baseName)
    {
        if (!output || !capacity)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        try
        {
            std::wstring path;
            if (!baseName && !module)
            {
                if (!GetGuestProcessImagePath(process, false, path)) return 0;
            }
            else if (process == BridgeGetCurrentProcess())
            {
                if (!GetGuestModuleFilePath(module, path, true)) return 0;
            }
            else
            {
                GuestToolhelpSnapshot snapshot;
                if (!CapturePsapiModules(process, snapshot, true)) return 0;
                const auto entry = FindPsapiModule(snapshot, module);
                if (!entry)
                {
                    SetGuestLastError(ERROR_INVALID_HANDLE);
                    return 0;
                }
                path = entry->path;
            }
            if (baseName)
            {
                const auto separator = path.find_last_of(L"\\/");
                if (separator != std::wstring::npos) path.erase(0, separator + 1);
            }
            std::basic_string<Char> value;
            if constexpr (std::is_same_v<Char, wchar_t>)
            {
                value = std::move(path);
            }
            else
            {
                const int length = static_cast<int>(path.size());
                const int bytes = ::WideCharToMultiByte(GuestAnsiCodePage, 0, path.data(), length,
                    nullptr, 0, nullptr, nullptr);
                if (bytes <= 0)
                {
                    SetGuestLastError(::GetLastError());
                    return 0;
                }
                value.resize(bytes);
                if (!::WideCharToMultiByte(GuestAnsiCodePage, 0, path.data(), length,
                    value.data(), bytes, nullptr, nullptr))
                {
                    SetGuestLastError(::GetLastError());
                    return 0;
                }
            }
            const bool truncated = value.size() >= capacity;
            if (truncated) value.resize(capacity - 1);
            if (!CopyConsoleBytes(output, value.c_str(), (value.size() + 1) * sizeof(Char)))
            {
                SetGuestLastError(ERROR_NOACCESS);
                return 0;
            }
            return truncated ? capacity : static_cast<DWORD>(value.size());
        }
        catch (const std::bad_alloc&)
        {
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
    }

    DWORD WINAPI BridgeGetModuleFileNameExW(HANDLE process, HMODULE module, LPWSTR output, DWORD capacity)
    {
        return GetPsapiModuleName(process, module, output, capacity, false);
    }

    DWORD WINAPI BridgeGetModuleFileNameExA(HANDLE process, HMODULE module, LPSTR output, DWORD capacity)
    {
        return GetPsapiModuleName(process, module, output, capacity, false);
    }

    DWORD WINAPI BridgeGetModuleBaseNameW(HANDLE process, HMODULE module, LPWSTR output, DWORD capacity)
    {
        return GetPsapiModuleName(process, module, output, capacity, true);
    }

    DWORD WINAPI BridgeGetModuleBaseNameA(HANDLE process, HMODULE module, LPSTR output, DWORD capacity)
    {
        return GetPsapiModuleName(process, module, output, capacity, true);
    }

    struct GuestModuleInformation
    {
        LPVOID base;
        DWORD size;
        LPVOID entryPoint;
    };
    static_assert(sizeof(GuestModuleInformation) == 24, "MODULEINFO x64 ABI");

    BOOL WINAPI BridgeGetModuleInformation(HANDLE process, HMODULE module,
        GuestModuleInformation* information, DWORD bytes)
    {
        if (!information || bytes < sizeof(GuestModuleInformation))
        {
            SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        try
        {
            GuestToolhelpSnapshot snapshot;
            if (!CapturePsapiModules(process, snapshot, true)) return FALSE;
            if (process == BridgeGetCurrentProcess() && module && IsGuestMainModule(module))
                module = GuestMainModuleHandle();
            const auto entry = FindPsapiModule(snapshot, module);
            if (!entry)
            {
                SetGuestLastError(ERROR_INVALID_HANDLE);
                return FALSE;
            }
            const GuestModuleInformation result{ entry->module, entry->imageSize,
                entry->entryPointRva
                    ? reinterpret_cast<LPVOID>(reinterpret_cast<ULONG_PTR>(entry->module) + entry->entryPointRva)
                    : nullptr };
            if (!CopyConsoleBytes(information, &result, sizeof(result)))
            {
                SetGuestLastError(ERROR_NOACCESS);
                return FALSE;
            }
            return TRUE;
        }
        catch (const std::bad_alloc&)
        {
            SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
    }
}

bool Win32Bridge::Bridge::InvokeX86KernelAdapter(LPCWSTR name, const DWORD* a, void* const* buffers, ULONG_PTR& result)
{
#define X86_KERNEL(label, words, call, ...) \
    if (wcscmp(name, label) == 0) { result = static_cast<ULONG_PTR>(call); return true; }
#include "Bridge/X86/GeneratedScalarAdapters.inl"
#undef X86_KERNEL
    return false;
}

namespace
{
    ATOM WINAPI BridgeGlobalAddAtomW(LPCWSTR name)
    {
        try
        {
            const auto atom = GuestAtoms::Shared().Lookup(name, true);
            if (!atom) BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return atom;
        }
        catch (const std::bad_alloc&) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    ATOM WINAPI BridgeGlobalFindAtomW(LPCWSTR name)
    {
        const auto atom = GuestAtoms::Shared().Lookup(name, false);
        if (!atom) BridgeSetLastError(ERROR_FILE_NOT_FOUND);
        return atom;
    }

    ATOM WINAPI BridgeGlobalDeleteAtom(ATOM atom)
    {
        if (GuestAtoms::Shared().Release(atom)) return 0;
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return atom;
    }
}

ImportResolution Win32Bridge::Bridge::ResolveKernel32Import(const ImportedSymbol& symbol)
{
    auto resolution = CompatibilityCatalog::Resolve(symbol);
    const bool psapi = _wcsicmp(symbol.library.c_str(), L"psapi.dll") == 0;
    if (!symbol.importedByOrdinal && (psapi || IsKernelLibrary(symbol.library)))
    {
        const wchar_t* name = symbol.name.c_str();
        if (!psapi && symbol.name.compare(0, 3, L"K32") == 0) name += 3;
        else if (!psapi) name = L"";
        if (wcscmp(name, L"EnumProcesses") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest process enumeration.", reinterpret_cast<ULONGLONG>(&BridgeEnumProcesses) };
        if (wcscmp(name, L"GetProcessImageFileNameW") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest process image path.", reinterpret_cast<ULONGLONG>(&BridgeGetProcessImageFileNameW) };
        if (wcscmp(name, L"GetProcessImageFileNameA") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest process image path.", reinterpret_cast<ULONGLONG>(&BridgeGetProcessImageFileNameA) };
        if (wcscmp(name, L"EnumProcessModules") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest module enumeration.", reinterpret_cast<ULONGLONG>(&BridgeEnumProcessModules) };
        if (wcscmp(name, L"EnumProcessModulesEx") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest module enumeration.", reinterpret_cast<ULONGLONG>(&BridgeEnumProcessModulesEx) };
        if (wcscmp(name, L"GetModuleInformation") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest image metadata.", reinterpret_cast<ULONGLONG>(&BridgeGetModuleInformation) };
        if (wcscmp(name, L"GetModuleFileNameExW") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest module path.", reinterpret_cast<ULONGLONG>(&BridgeGetModuleFileNameExW) };
        if (wcscmp(name, L"GetModuleFileNameExA") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest module path.", reinterpret_cast<ULONGLONG>(&BridgeGetModuleFileNameExA) };
        if (wcscmp(name, L"GetModuleBaseNameW") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest module base name.", reinterpret_cast<ULONGLONG>(&BridgeGetModuleBaseNameW) };
        if (wcscmp(name, L"GetModuleBaseNameA") == 0)
            return { ImportDisposition::NeedsBridge, L"Guest module base name.", reinterpret_cast<ULONGLONG>(&BridgeGetModuleBaseNameA) };
    }
    if (!symbol.importedByOrdinal && _wcsicmp(symbol.library.c_str(), L"normaliz.dll") == 0)
    {
        if (symbol.name == L"NormalizeString" || symbol.name == L"IsNormalizedString" ||
            symbol.name == L"IdnToAscii" || symbol.name == L"IdnToUnicode" ||
            symbol.name == L"IdnToNameprepUnicode")
            return ResolveExtendedKernelImport(symbol);
        return resolution;
    }
    if (symbol.importedByOrdinal || !IsKernelLibrary(symbol.library))
    {
        return resolution;
    }

    if (const auto address = HybridKernelExport(symbol))
        return {ImportDisposition::NeedsBridge, L"Hybrid NT runtime service.", address};

    if (_wcsicmp(symbol.library.c_str(), L"ntdll.dll") != 0)
    {
        if (symbol.name == L"GlobalAddAtomW")
            return {ImportDisposition::NeedsBridge, L"Guest global atom", reinterpret_cast<ULONGLONG>(&BridgeGlobalAddAtomW)};
        if (symbol.name == L"GlobalFindAtomW")
            return {ImportDisposition::NeedsBridge, L"Guest global atom", reinterpret_cast<ULONGLONG>(&BridgeGlobalFindAtomW)};
        if (symbol.name == L"GlobalDeleteAtom")
            return {ImportDisposition::NeedsBridge, L"Guest global atom", reinterpret_cast<ULONGLONG>(&BridgeGlobalDeleteAtom)};
        const auto extra = ResolveExtendedKernelImport(symbol);
        if (extra.targetAddress) return extra;
    }
    const auto native = ResolveNativeGuestImport(symbol);
    if (native.targetAddress) return native;
    if (_wcsicmp(symbol.name.c_str(), L"createfilea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFileA);
    if (_wcsicmp(symbol.name.c_str(), L"createfilew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"createfile2") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFile2);
    else if (_wcsicmp(symbol.name.c_str(), L"readfile") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReadFile);
    else if (_wcsicmp(symbol.name.c_str(), L"writefile") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWriteFile);
    else if (_wcsicmp(symbol.name.c_str(), L"getoverlappedresult") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetOverlappedResult);
    else if (_wcsicmp(symbol.name.c_str(), L"getoverlappedresultex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetOverlappedResultEx);
    else if (_wcsicmp(symbol.name.c_str(), L"closehandle") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseHandle);
    else if (_wcsicmp(symbol.name.c_str(), L"getfilesizeex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileSizeEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getfilesize") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileSize);
    else if (_wcsicmp(symbol.name.c_str(), L"setfilepointerex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFilePointerEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setfilepointer") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFilePointer);
    else if (_wcsicmp(symbol.name.c_str(), L"flushfilebuffers") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlushFileBuffers);
    else if (_wcsicmp(symbol.name.c_str(), L"setendoffile") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetEndOfFile);
    if (_wcsicmp(symbol.name.c_str(), L"openeventw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenEventW);
    else if (_wcsicmp(symbol.name.c_str(), L"openfilemappingw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenFileMappingW);
    else if (_wcsicmp(symbol.name.c_str(), L"openfilemappinga") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenFileMappingA);
    else if (_wcsicmp(symbol.name.c_str(), L"mapviewoffile") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMapViewOfFile);
    else if (_wcsicmp(symbol.name.c_str(), L"unmapviewoffile") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnmapViewOfFile);
    else if (_wcsicmp(symbol.name.c_str(), L"flushviewoffile") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlushViewOfFile);
    else if (_wcsicmp(symbol.name.c_str(), L"getfileinformationbyhandle") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileInformationByHandle);
    else if (_wcsicmp(symbol.name.c_str(), L"setfiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"getfiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"filetimetodosdatetime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFileTimeToDosDateTime);
    else if (_wcsicmp(symbol.name.c_str(), L"filetimetolocalfiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFileTimeToLocalFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"localfiletimetofiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalFileTimeToFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"dosdatetimetofiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDosDateTimeToFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"getoemcp") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetOEMCP);
    else if (_wcsicmp(symbol.name.c_str(), L"filetimetosystemtime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFileTimeToSystemTime);
    else if (_wcsicmp(symbol.name.c_str(), L"comparefiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCompareFileTime);
    if (_wcsicmp(symbol.name.c_str(), L"getprocesstimes") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessTimes);
    else if (_wcsicmp(symbol.name.c_str(), L"getthreadtimes") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThreadTimes);
    else if (_wcsicmp(symbol.name.c_str(), L"getprocessaffinitymask") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessAffinityMask);
    else if (_wcsicmp(symbol.name.c_str(), L"resumethread") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeResumeThread);
    else if (_wcsicmp(symbol.name.c_str(), L"terminateprocess") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTerminateProcess);
    else if (_wcsicmp(symbol.name.c_str(), L"deviceiocontrol") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeviceIoControl);
    else if (_wcsicmp(symbol.name.c_str(), L"findfirststreamw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindFirstStreamW);
    else if (_wcsicmp(symbol.name.c_str(), L"findnextstreamw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindNextStreamW);
    else if (_wcsicmp(symbol.name.c_str(), L"createhardlinkw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateHardLinkW);
    else if (_wcsicmp(symbol.name.c_str(), L"movefilewithprogressw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveFileWithProgressW);
    else if (_wcsicmp(symbol.name.c_str(), L"movefilewithprogressa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveFileWithProgressA);
    else if (_wcsicmp(symbol.name.c_str(), L"formatmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFormatMessageW);
    if (_wcsicmp(symbol.name.c_str(), L"localfree") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalFree);
    else if (_wcsicmp(symbol.name.c_str(), L"localalloc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"unhandledexceptionfilter") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnhandledExceptionFilter);
    else if (_wcsicmp(symbol.name.c_str(), L"setunhandledexceptionfilter") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetUnhandledExceptionFilter);
    else if (_wcsicmp(symbol.name.c_str(), L"rtllookupfunctionentry") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlLookupFunctionEntry);
    else if (_wcsicmp(symbol.name.c_str(), L"rtlvirtualunwind") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlVirtualUnwind);
    else if (_wcsicmp(symbol.name.c_str(), L"rtlcapturecontext") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlCaptureContext);
    else if (_wcsicmp(symbol.name.c_str(), L"openprocess") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenProcess);
    else if (_wcsicmp(symbol.name.c_str(), L"createtoolhelp32snapshot") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateToolhelp32Snapshot);
    else if (_wcsicmp(symbol.name.c_str(), L"thread32first") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeThread32First);
    else if (_wcsicmp(symbol.name.c_str(), L"thread32next") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeThread32Next);
    else if (_wcsicmp(symbol.name.c_str(), L"module32firstw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModule32FirstW);
    else if (_wcsicmp(symbol.name.c_str(), L"module32nextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModule32NextW);
    else if (_wcsicmp(symbol.name.c_str(), L"module32first") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"module32firsta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModule32FirstA);
    else if (_wcsicmp(symbol.name.c_str(), L"module32next") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"module32nexta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModule32NextA);
    if (_wcsicmp(symbol.name.c_str(), L"process32firstw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeProcess32FirstW);
    else if (_wcsicmp(symbol.name.c_str(), L"process32nextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeProcess32NextW);
    else if (_wcsicmp(symbol.name.c_str(), L"process32first") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"process32firsta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeProcess32FirstA);
    else if (_wcsicmp(symbol.name.c_str(), L"process32next") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"process32nexta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeProcess32NextA);
    else if (_wcsicmp(symbol.name.c_str(), L"copyfileexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyFileExW);
    else if (_wcsicmp(symbol.name.c_str(), L"copyfileexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyFileExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcompressedfilesizew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCompressedFileSizeW);
    else if (_wcsicmp(symbol.name.c_str(), L"getcompressedfilesizea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCompressedFileSizeA);
    else if (_wcsicmp(symbol.name.c_str(), L"findfirstchangenotificationw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindFirstChangeNotificationW);
    else if (_wcsicmp(symbol.name.c_str(), L"findnextchangenotification") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindNextChangeNotification);
    else if (_wcsicmp(symbol.name.c_str(), L"findclosechangenotification") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindCloseChangeNotification);
    if (_wcsicmp(symbol.name.c_str(), L"createfilemappingw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFileMappingW);
    else if (_wcsicmp(symbol.name.c_str(), L"createfilemappinga") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateFileMappingA);
    else if (_wcsicmp(symbol.name.c_str(), L"createprocessw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateProcessW);
    else if (_wcsicmp(symbol.name.c_str(), L"createprocessa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateProcessA);
    else if (_wcsicmp(symbol.name.c_str(), L"getexitcodeprocess") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetExitCodeProcess);
    else if (_wcsicmp(symbol.name.c_str(), L"getprocessid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessId);
    else if (_wcsicmp(symbol.name.c_str(), L"getthreadid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThreadId);
    else if (_wcsicmp(symbol.name.c_str(), L"getprocessidofthread") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessIdOfThread);
    else if (_wcsicmp(symbol.name.c_str(), L"getexitcodethread") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetExitCodeThread);
    else if (_wcsicmp(symbol.name.c_str(), L"createthread") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateThread);
    else if (_wcsicmp(symbol.name.c_str(), L"raiseexception") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRaiseException);
    else if (_wcsicmp(symbol.name.c_str(), L"createdirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"createdirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"deletefilew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"deletefilea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"movefilew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"movefilea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"movefileexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveFileExW);
    else if (_wcsicmp(symbol.name.c_str(), L"movefileexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveFileExA);
    else if (_wcsicmp(symbol.name.c_str(), L"removedirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemoveDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"removedirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemoveDirectoryA);
    if (_wcsicmp(symbol.name.c_str(), L"getfileattributesw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileAttributesW);
    else if (_wcsicmp(symbol.name.c_str(), L"getfileattributesa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileAttributesA);
    else if (_wcsicmp(symbol.name.c_str(), L"setfileattributesw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileAttributesW);
    else if (_wcsicmp(symbol.name.c_str(), L"setfileattributesa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileAttributesA);
    else if (_wcsicmp(symbol.name.c_str(), L"findfirstfilew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindFirstFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"findfirstfilea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindFirstFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"findnextfilew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindNextFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"findnextfilea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindNextFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"findclose") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindClose);
    else if (_wcsicmp(symbol.name.c_str(), L"setcurrentdirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCurrentDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"setcurrentdirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCurrentDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentdirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentdirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"gettemppathw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTempPathW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettemppatha") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"gettemppath2a") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTempPathA);
    else if (_wcsicmp(symbol.name.c_str(), L"gettempfilenamew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTempFileNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettempfilenamea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTempFileNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"gettemppath2w") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTempPath2W);
    if (_wcsicmp(symbol.name.c_str(), L"getlogicaldrives") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLogicalDrives);
    else if (_wcsicmp(symbol.name.c_str(), L"getlogicaldrivestringsw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLogicalDriveStringsW);
    else if (_wcsicmp(symbol.name.c_str(), L"getlogicaldrivestringsa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLogicalDriveStringsA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdrivetypew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDriveTypeW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdrivetypea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDriveTypeA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdiskfreespaceexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDiskFreeSpaceExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdiskfreespaceexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDiskFreeSpaceExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdiskfreespacew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDiskFreeSpaceW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdiskfreespacea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDiskFreeSpaceA);
    else if (_wcsicmp(symbol.name.c_str(), L"getvolumeinformationw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetVolumeInformationW);
    else if (_wcsicmp(symbol.name.c_str(), L"getvolumeinformationa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetVolumeInformationA);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowsdirectoryw") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"getsystemwindowsdirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowsDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowsdirectorya") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"getsystemwindowsdirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowsDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemdirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemdirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"expandenvironmentstringsw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExpandEnvironmentStringsW);
    if (_wcsicmp(symbol.name.c_str(), L"getmodulefilenamew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetModuleFileNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getmodulehandlew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetModuleHandleW);
    else if (_wcsicmp(symbol.name.c_str(), L"getmodulehandlea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetModuleHandleA);
    else if (_wcsicmp(symbol.name.c_str(), L"findresourcea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindResourceA);
    else if (_wcsicmp(symbol.name.c_str(), L"findresourcew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindResourceW);
    else if (_wcsicmp(symbol.name.c_str(), L"findresourceexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindResourceExA);
    else if (_wcsicmp(symbol.name.c_str(), L"findresourceexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindResourceExW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadresource") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadResource);
    else if (_wcsicmp(symbol.name.c_str(), L"lockresource") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLockResource);
    else if (_wcsicmp(symbol.name.c_str(), L"sizeofresource") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSizeofResource);
    else if (_wcsicmp(symbol.name.c_str(), L"freeresource") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeResource);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcetypesa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceTypesA);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcetypesw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceTypesW);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcetypesexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceTypesExA);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcetypesexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceTypesExW);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcenamesa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceNamesA);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcenamesw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceNamesW);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcenamesexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceNamesExA);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcenamesexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceNamesExW);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcelanguagesa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceLanguagesA);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcelanguagesw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceLanguagesW);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcelanguagesexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceLanguagesExA);
    else if (_wcsicmp(symbol.name.c_str(), L"enumresourcelanguagesexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumResourceLanguagesExW);
    else if (_wcsicmp(symbol.name.c_str(), L"createactctxw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateActCtxW);
    else if (_wcsicmp(symbol.name.c_str(), L"createactctxa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateActCtxA);
    else if (_wcsicmp(symbol.name.c_str(), L"addrefactctx") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAddRefActCtx);
    else if (_wcsicmp(symbol.name.c_str(), L"releaseactctx") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseActCtx);
    else if (_wcsicmp(symbol.name.c_str(), L"activateactctx") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeActivateActCtx);
    else if (_wcsicmp(symbol.name.c_str(), L"deactivateactctx") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeactivateActCtx);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentactctx") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentActCtx);
    else if (_wcsicmp(symbol.name.c_str(), L"queryactctxw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryActCtxW);
    else if (_wcsicmp(symbol.name.c_str(), L"queryactctxsettingsw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryActCtxSettingsW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettickcount") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTickCount);
    else if (_wcsicmp(symbol.name.c_str(), L"gettickcount64") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTickCount64);
    else if (_wcsicmp(symbol.name.c_str(), L"queryperformancecounter") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryPerformanceCounter);
    else if (_wcsicmp(symbol.name.c_str(), L"queryperformancefrequency") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryPerformanceFrequency);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentthreadid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentThreadId);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentprocessid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentProcessId);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentprocess") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentProcess);
    else if (_wcsicmp(symbol.name.c_str(), L"getcurrentthread") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCurrentThread);
    else if (_wcsicmp(symbol.name.c_str(), L"apppolicygetprocessterminationmethod") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAppPolicyGetProcessTerminationMethod);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemtimeasfiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemTimeAsFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemtimepreciseasfiletime") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemTimePreciseAsFileTime);
    else if (_wcsicmp(symbol.name.c_str(), L"virtualalloc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeVirtualAlloc);
    if (_wcsicmp(symbol.name.c_str(), L"virtualfree") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeVirtualFree);
    else if (_wcsicmp(symbol.name.c_str(), L"virtualprotect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeVirtualProtect);
    else if (_wcsicmp(symbol.name.c_str(), L"getlargepageminimum") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLargePageMinimum);
    else if (_wcsicmp(symbol.name.c_str(), L"globalalloc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"globalrealloc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalReAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"globalfree") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalFree);
    else if (_wcsicmp(symbol.name.c_str(), L"globallock") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalLock);
    else if (_wcsicmp(symbol.name.c_str(), L"globalunlock") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalUnlock);
    else if (_wcsicmp(symbol.name.c_str(), L"globalsize") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalSize);
    else if (_wcsicmp(symbol.name.c_str(), L"getprocessheap") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessHeap);
    else if (_wcsicmp(symbol.name.c_str(), L"getprocessheaps") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessHeaps);
    else if (_wcsicmp(symbol.name.c_str(), L"heapcreate") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapCreate);
    else if (_wcsicmp(symbol.name.c_str(), L"heapdestroy") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapDestroy);
    else if (_wcsicmp(symbol.name.c_str(), L"heapcompact") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapCompact);
    if (_wcsicmp(symbol.name.c_str(), L"heapalloc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"heapfree") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapFree);
    else if (_wcsicmp(symbol.name.c_str(), L"initializecriticalsection") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitializeCriticalSection);
    else if (_wcsicmp(symbol.name.c_str(), L"entercriticalsection") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnterCriticalSection);
    else if (_wcsicmp(symbol.name.c_str(), L"leavecriticalsection") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLeaveCriticalSection);
    else if (_wcsicmp(symbol.name.c_str(), L"deletecriticalsection") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteCriticalSection);
    else if (_wcsicmp(symbol.name.c_str(), L"getsysteminfo") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"globalmemorystatusex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGlobalMemoryStatusEx);
    else if (_wcsicmp(symbol.name.c_str(), L"isprocessorfeaturepresent") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsProcessorFeaturePresent);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrlenw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrlenW);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcatw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcatW);
    else if (_wcsicmp(symbol.name.c_str(), L"widechartomultibyte") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWideCharToMultiByte);
    else if (_wcsicmp(symbol.name.c_str(), L"multibytetowidechar") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMultiByteToWideChar);
    if (_wcsicmp(symbol.name.c_str(), L"getsystemdefaultlangid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemDefaultLangID);
    else if (_wcsicmp(symbol.name.c_str(), L"getuserdefaultlangid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetUserDefaultLangID);
    else if (_wcsicmp(symbol.name.c_str(), L"getversion") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetVersion);
    else if (_wcsicmp(symbol.name.c_str(), L"getstartupinfoa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStartupInfoA);
    else if (_wcsicmp(symbol.name.c_str(), L"getstdhandle") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStdHandle);
    else if (_wcsicmp(symbol.name.c_str(), L"getconsolemode") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetConsoleMode);
    else if (_wcsicmp(symbol.name.c_str(), L"setpriorityclass") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPriorityClass);
    else if (_wcsicmp(symbol.name.c_str(), L"setprocessaffinitymask") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetProcessAffinityMask);
    else if (_wcsicmp(symbol.name.c_str(), L"setthreadaffinitymask") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetThreadAffinityMask);
    if (_wcsicmp(symbol.name.c_str(), L"loadlibraryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadLibraryW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadlibrarya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadLibraryA);
    else if (_wcsicmp(symbol.name.c_str(), L"loadlibraryexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadLibraryExW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadlibraryexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadLibraryExA);
    else if (_wcsicmp(symbol.name.c_str(), L"setdefaultdlldirectories") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDefaultDllDirectories);
    else if (_wcsicmp(symbol.name.c_str(), L"adddlldirectory") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAddDllDirectory);
    else if (_wcsicmp(symbol.name.c_str(), L"removedlldirectory") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemoveDllDirectory);
    else if (_wcsicmp(symbol.name.c_str(), L"setdlldirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDllDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"setdlldirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDllDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdlldirectoryw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDllDirectoryW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdlldirectorya") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDllDirectoryA);
    else if (_wcsicmp(symbol.name.c_str(), L"getprocaddress") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcAddress);
    else if (_wcsicmp(symbol.name.c_str(), L"freelibrary") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeLibrary);
    else if (_wcsicmp(symbol.name.c_str(), L"disablethreadlibrarycalls") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDisableThreadLibraryCalls);
    else if (_wcsicmp(symbol.name.c_str(), L"getcommandlinew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCommandLineW);
    else if (_wcsicmp(symbol.name.c_str(), L"outputdebugstringw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOutputDebugStringW);
    else if (_wcsicmp(symbol.name.c_str(), L"isdebuggerpresent") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsDebuggerPresent);
    else if (_wcsicmp(symbol.name.c_str(), L"getlasterror") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLastError);
    else if (_wcsicmp(symbol.name.c_str(), L"setlasterror") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetLastError);
    if (_wcsicmp(symbol.name.c_str(), L"createeventw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateEventW);
    else if (_wcsicmp(symbol.name.c_str(), L"setevent") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetEvent);
    else if (_wcsicmp(symbol.name.c_str(), L"resetevent") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeResetEvent);
    else if (_wcsicmp(symbol.name.c_str(), L"createmutexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateMutexW);
    else if (_wcsicmp(symbol.name.c_str(), L"releasemutex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseMutex);
    else if (_wcsicmp(symbol.name.c_str(), L"createsemaphorew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateSemaphoreW);
    else if (_wcsicmp(symbol.name.c_str(), L"releasesemaphore") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseSemaphore);
    else if (_wcsicmp(symbol.name.c_str(), L"waitforsingleobject") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWaitForSingleObject);
    else if (_wcsicmp(symbol.name.c_str(), L"waitformultipleobjects") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWaitForMultipleObjects);
    else if (_wcsicmp(symbol.name.c_str(), L"sleep") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSleep);

    if (_wcsicmp(symbol.name.c_str(), L"getlocaltime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLocalTime);
    else if (_wcsicmp(symbol.name.c_str(), L"getdateformatw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDateFormatW);
    else if (_wcsicmp(symbol.name.c_str(), L"gettimeformatw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTimeFormatW);
    else if (_wcsicmp(symbol.name.c_str(), L"getuserdefaultuilanguage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetUserDefaultUILanguage);
    else if (_wcsicmp(symbol.name.c_str(), L"findnlsstring") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindNLSString);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcmpw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcmpW);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcmpiw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcmpiW);
    else if (_wcsicmp(symbol.name.c_str(), L"getversionexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetVersionExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getversionexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetVersionExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcomputernamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetComputerNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcomputernamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetComputerNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getcomputernameexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetComputerNameExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcomputernameexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetComputerNameExW);
    else if (_wcsicmp(symbol.name.c_str(), L"wow64disablewow64fsredirection") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWow64DisableWow64FsRedirection);
    else if (_wcsicmp(symbol.name.c_str(), L"wow64revertwow64fsredirection") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWow64RevertWow64FsRedirection);
    else if (_wcsicmp(symbol.name.c_str(), L"freelibraryandexitthread") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeLibraryAndExitThread);
    else if (_wcsicmp(symbol.name.c_str(), L"iswow64process") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsWow64Process);
    else if (_wcsicmp(symbol.name.c_str(), L"localrealloc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalReAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"localsize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalSize);
    else if (_wcsicmp(symbol.name.c_str(), L"locallock") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalLock);
    else if (_wcsicmp(symbol.name.c_str(), L"localunlock") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLocalUnlock);
    else if (_wcsicmp(symbol.name.c_str(), L"getacp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetACP);
    else if (_wcsicmp(symbol.name.c_str(), L"getstartupinfow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStartupInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"getfullpathnamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFullPathNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getfullpathnamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFullPathNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"foldstringw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFoldStringW);
    else if (_wcsicmp(symbol.name.c_str(), L"heapsetinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapSetInformation);
    else if (_wcsicmp(symbol.name.c_str(), L"muldiv") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMulDiv);
    else if (_wcsicmp(symbol.name.c_str(), L"getlocaleinfow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLocaleInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"seterrormode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetErrorMode);
    else if (_wcsicmp(symbol.name.c_str(), L"geterrormode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetErrorMode);
    else if (_wcsicmp(symbol.name.c_str(), L"getthreaderrormode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThreadErrorMode);
    else if (_wcsicmp(symbol.name.c_str(), L"setthreaderrormode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetThreadErrorMode);
    else if (_wcsicmp(symbol.name.c_str(), L"rtlinitunicodestring") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlInitUnicodeString);
    else if (_wcsicmp(symbol.name.c_str(), L"ntquerylicensevalue") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeNtQueryLicenseValue);
    else if (_wcsicmp(symbol.name.c_str(), L"winsqmincrementdword") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWinSqmIncrementDWORD);
    else if (_wcsicmp(symbol.name.c_str(), L"winsqmaddtostream") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWinSqmAddToStream);

    if (_wcsicmp(symbol.name.c_str(), L"acquiresrwlockexclusive") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAcquireSRWLockExclusive);
    else if (_wcsicmp(symbol.name.c_str(), L"releasesrwlockexclusive") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseSRWLockExclusive);
    else if (_wcsicmp(symbol.name.c_str(), L"tryacquiresrwlockexclusive") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTryAcquireSRWLockExclusive);
    else if (_wcsicmp(symbol.name.c_str(), L"sleepconditionvariablesrw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSleepConditionVariableSRW);
    else if (_wcsicmp(symbol.name.c_str(), L"wakeallconditionvariable") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWakeAllConditionVariable);
    else if (_wcsicmp(symbol.name.c_str(), L"initializecriticalsectionandspincount") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitializeCriticalSectionAndSpinCount);
    else if (_wcsicmp(symbol.name.c_str(), L"initializecriticalsectionex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitializeCriticalSectionEx);
    else if (_wcsicmp(symbol.name.c_str(), L"initoncebegininitialize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitOnceBeginInitialize);
    else if (_wcsicmp(symbol.name.c_str(), L"initoncecomplete") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitOnceComplete);
    else if (_wcsicmp(symbol.name.c_str(), L"initializeslisthead") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitializeSListHead);
    else if (_wcsicmp(symbol.name.c_str(), L"interlockedflushslist") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInterlockedFlushSList);
    else if (_wcsicmp(symbol.name.c_str(), L"tlsalloc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTlsAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"tlsfree") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTlsFree);
    else if (_wcsicmp(symbol.name.c_str(), L"tlsgetvalue") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTlsGetValue);
    else if (_wcsicmp(symbol.name.c_str(), L"tlssetvalue") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTlsSetValue);
    else if (_wcsicmp(symbol.name.c_str(), L"flsalloc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlsAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"flsfree") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlsFree);
    else if (_wcsicmp(symbol.name.c_str(), L"flsgetvalue") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlsGetValue);
    else if (_wcsicmp(symbol.name.c_str(), L"flsgetvalue2") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlsGetValue);
    else if (_wcsicmp(symbol.name.c_str(), L"flssetvalue") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlsSetValue);
    else if (_wcsicmp(symbol.name.c_str(), L"reggetvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegGetValueW);
    else if (_wcsicmp(symbol.name.c_str(), L"reggetvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegGetValueA);
    else if (_wcsicmp(symbol.name.c_str(), L"regdeletetreew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteTreeW);
    else if (_wcsicmp(symbol.name.c_str(), L"regdeletetreea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteTreeA);
    else if (_wcsicmp(symbol.name.c_str(), L"regenumkeyexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegEnumKeyExA);
    else if (_wcsicmp(symbol.name.c_str(), L"regnotifychangekeyvalue") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegNotifyChangeKeyValue);
    else if (_wcsicmp(symbol.name.c_str(), L"regopencurrentuser") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegOpenCurrentUser);
    else if (_wcsicmp(symbol.name.c_str(), L"regsetkeyvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegSetKeyValueA);
    else if (_wcsicmp(symbol.name.c_str(), L"regsetkeyvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegSetKeyValueW);
    else if (_wcsicmp(symbol.name.c_str(), L"regdeletekeyvaluea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyValueA);

    // Keep the dispatch chains short enough for MSVC's nesting limit.
    if (_wcsicmp(symbol.name.c_str(), L"regdeletekeyvaluew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyValueW);
    else if (_wcsicmp(symbol.name.c_str(), L"heaprealloc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapReAlloc);
    else if (_wcsicmp(symbol.name.c_str(), L"heapsize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHeapSize);
    else if (_wcsicmp(symbol.name.c_str(), L"encodepointer") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEncodePointer);
    else if (_wcsicmp(symbol.name.c_str(), L"decodepointer") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDecodePointer);
    else if (_wcsicmp(symbol.name.c_str(), L"waitforsingleobjectex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWaitForSingleObjectEx);
    else if (_wcsicmp(symbol.name.c_str(), L"signalobjectandwait") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSignalObjectAndWait);
    else if (_wcsicmp(symbol.name.c_str(), L"waitformultipleobjectsex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWaitForMultipleObjectsEx);
    else if (_wcsicmp(symbol.name.c_str(), L"sleepex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSleepEx);
    else if (_wcsicmp(symbol.name.c_str(), L"arefileapisansi") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAreFileApisANSI);
    else if (_wcsicmp(symbol.name.c_str(), L"setfileapistoansi") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileApisToANSI);
    else if (_wcsicmp(symbol.name.c_str(), L"setfileapistooem") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileApisToOEM);
    else if (_wcsicmp(symbol.name.c_str(), L"getnativesysteminfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetNativeSystemInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getproductinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProductInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getuserdefaultlcid") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetUserDefaultLCID);
    else if (_wcsicmp(symbol.name.c_str(), L"isvalidcodepage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsValidCodePage);
    else if (_wcsicmp(symbol.name.c_str(), L"isvalidlocale") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsValidLocale);
    else if (_wcsicmp(symbol.name.c_str(), L"comparestringordinal") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCompareStringOrdinal);
    else if (_wcsicmp(symbol.name.c_str(), L"comparestringw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCompareStringW);
    else if (_wcsicmp(symbol.name.c_str(), L"comparestringex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCompareStringEx);
    else if (_wcsicmp(symbol.name.c_str(), L"lcmapstringw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLCMapStringW);
    else if (_wcsicmp(symbol.name.c_str(), L"lcmapstringa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLCMapStringA);
    else if (_wcsicmp(symbol.name.c_str(), L"lcmapstringex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLCMapStringEx);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcmpia") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcmpiA);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcpyw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcpyW);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcpynw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcpynW);
    else if (_wcsicmp(symbol.name.c_str(), L"lstrcpyna") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLstrcpynA);
    else if (_wcsicmp(symbol.name.c_str(), L"getconsoleoutputcp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetConsoleOutputCP);
    else if (_wcsicmp(symbol.name.c_str(), L"getcpinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCPInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getcommandlinea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCommandLineA);
    else if (symbol.name == L"GetEnvironmentVariableW") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetEnvironmentVariableW);
    else if (symbol.name == L"GetEnvironmentVariableA") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetEnvironmentVariableA);
    else if (symbol.name == L"GetEnvironmentStrings") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetEnvironmentStringsA);
    else if (symbol.name == L"GetEnvironmentStringsA") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetEnvironmentStringsA);
    else if (symbol.name == L"FreeEnvironmentStringsA") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeEnvironmentStringsA);
    else if (symbol.name == L"SetEnvironmentVariableA") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetEnvironmentVariableA);
    else if (symbol.name == L"ExpandEnvironmentStringsA") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExpandEnvironmentStringsA);
    else if (_wcsicmp(symbol.name.c_str(), L"getenvironmentstringsw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetEnvironmentStringsW);
    else if (_wcsicmp(symbol.name.c_str(), L"freeenvironmentstringsw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeEnvironmentStringsW);

    if (_wcsicmp(symbol.name.c_str(), L"setenvironmentvariablew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetEnvironmentVariableW);
    else if (_wcsicmp(symbol.name.c_str(), L"createthreadpoolwork") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateThreadpoolWork);
    else if (_wcsicmp(symbol.name.c_str(), L"submitthreadpoolwork") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSubmitThreadpoolWork);
    else if (_wcsicmp(symbol.name.c_str(), L"closethreadpoolwork") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseThreadpoolWork);
    else if (_wcsicmp(symbol.name.c_str(), L"freelibrarywhencallbackreturns") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeLibraryWhenCallbackReturns);
    else if (_wcsicmp(symbol.name.c_str(), L"registerapplicationrestart") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterApplicationRestart);
    else if (_wcsicmp(symbol.name.c_str(), L"unregisterapplicationrestart") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnregisterApplicationRestart);
    else if (_wcsicmp(symbol.name.c_str(), L"getapplicationrestartsettings") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetApplicationRestartSettings);
    else if (_wcsicmp(symbol.name.c_str(), L"queueuserapc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueueUserAPC);
    else if (_wcsicmp(symbol.name.c_str(), L"terminatethread") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTerminateThread);
    else if (_wcsicmp(symbol.name.c_str(), L"suspendthread") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSuspendThread);
    else if (_wcsicmp(symbol.name.c_str(), L"setstdhandle") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetStdHandle);
    else if (_wcsicmp(symbol.name.c_str(), L"cancelio") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCancelIo);
    else if (_wcsicmp(symbol.name.c_str(), L"lockfile") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLockFile);
    else if (_wcsicmp(symbol.name.c_str(), L"lockfileex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLockFileEx);
    else if (_wcsicmp(symbol.name.c_str(), L"unlockfile") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnlockFile);
    else if (_wcsicmp(symbol.name.c_str(), L"unlockfileex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnlockFileEx);
    else if (_wcsicmp(symbol.name.c_str(), L"readdirectorychangesw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReadDirectoryChangesW);
    else if (_wcsicmp(symbol.name.c_str(), L"createpipe") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePipe);
    else if (_wcsicmp(symbol.name.c_str(), L"peeknamedpipe") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePeekNamedPipe);
    else if (_wcsicmp(symbol.name.c_str(), L"gethandleinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetHandleInformation);
    else if (_wcsicmp(symbol.name.c_str(), L"sethandleinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetHandleInformation);
    else if (_wcsicmp(symbol.name.c_str(), L"duplicatehandle") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDuplicateHandle);
    else if (_wcsicmp(symbol.name.c_str(), L"allocconsole") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAllocConsole);
    else if (_wcsicmp(symbol.name.c_str(), L"freeconsole") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFreeConsole);
    else if (_wcsicmp(symbol.name.c_str(), L"setconsolemode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleMode);
    else if (_wcsicmp(symbol.name.c_str(), L"getconsolecp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetConsoleCP);
    else if (_wcsicmp(symbol.name.c_str(), L"setconsolecp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleCP);
    else if (_wcsicmp(symbol.name.c_str(), L"setconsoleoutputcp") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleOutputCP);
    else if (_wcsicmp(symbol.name.c_str(), L"readconsolea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReadConsoleA);

    if (_wcsicmp(symbol.name.c_str(), L"writeconsolea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWriteConsoleA);
    else if (_wcsicmp(symbol.name.c_str(), L"readconsolew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReadConsoleW);
    else if (_wcsicmp(symbol.name.c_str(), L"writeconsolew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWriteConsoleW);
    else if (_wcsicmp(symbol.name.c_str(), L"copyfilew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"copyfilea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"findfirstfileexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindFirstFileExW);
    else if (_wcsicmp(symbol.name.c_str(), L"findfirstfileexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindFirstFileExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getfileattributesexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileAttributesExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getfileattributesexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileAttributesExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getfiletype") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileType);
    else if (_wcsicmp(symbol.name.c_str(), L"getfinalpathnamebyhandlew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFinalPathNameByHandleW);
    else if (_wcsicmp(symbol.name.c_str(), L"getfinalpathnamebyhandlea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFinalPathNameByHandleA);
    else if (_wcsicmp(symbol.name.c_str(), L"getfileinformationbyhandleex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFileInformationByHandleEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setfileinformationbyhandle") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFileInformationByHandle);
    else if (_wcsicmp(symbol.name.c_str(), L"getlongpathnamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLongPathNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getlongpathnamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLongPathNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"getshortpathnamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetShortPathNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getshortpathnamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetShortPathNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"replacefilew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReplaceFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"replacefilea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReplaceFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"queryfullprocessimagenamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryFullProcessImageNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"queryfullprocessimagenamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeQueryFullProcessImageNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"getmodulehandleexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetModuleHandleExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getmodulehandleexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetModuleHandleExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getlocaleinfoa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLocaleInfoA);
    else if (_wcsicmp(symbol.name.c_str(), L"getlocaleinfoex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLocaleInfoEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getstringtypew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStringTypeW);
    else if (_wcsicmp(symbol.name.c_str(), L"getstringtypeexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStringTypeExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getstringtypeexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetStringTypeExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdateformatex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDateFormatEx);
    else if (_wcsicmp(symbol.name.c_str(), L"gettimeformatex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTimeFormatEx);
    else if (_wcsicmp(symbol.name.c_str(), L"gettimezoneinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTimeZoneInformation);
    else if (_wcsicmp(symbol.name.c_str(), L"getdynamictimezoneinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDynamicTimeZoneInformation);
    else if (_wcsicmp(symbol.name.c_str(), L"enumdynamictimezoneinformation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumDynamicTimeZoneInformation);
    else if (_wcsicmp(symbol.name.c_str(), L"getdynamictimezoneinformationeffectiveyears") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDynamicTimeZoneInformationEffectiveYears);
    else if (_wcsicmp(symbol.name.c_str(), L"gettimezoneinformationforyear") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTimeZoneInformationForYear);
    else if (_wcsicmp(symbol.name.c_str(), L"systemtimetotzspecificlocaltime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSystemTimeToTzSpecificLocalTime);
    else if (_wcsicmp(symbol.name.c_str(), L"systemtimetotzspecificlocaltimeex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSystemTimeToTzSpecificLocalTimeEx);
    else if (_wcsicmp(symbol.name.c_str(), L"tzspecificlocaltimetosystemtime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTzSpecificLocalTimeToSystemTime);
    else if (_wcsicmp(symbol.name.c_str(), L"tzspecificlocaltimetosystemtimeex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTzSpecificLocalTimeToSystemTimeEx);

    if (_wcsicmp(symbol.name.c_str(), L"formatmessagea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFormatMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"rtlpctofileheader") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlPcToFileHeader);
    else if (_wcsicmp(symbol.name.c_str(), L"rtlunwind") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlUnwind);
    else if (_wcsicmp(symbol.name.c_str(), L"rtlunwindex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRtlUnwindEx);
    else if (_wcsicmp(symbol.name.c_str(), L"exitprocess") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExitProcess);
    else if (_wcsicmp(symbol.name.c_str(), L"exitthread") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExitThread);

    if (symbol.name == L"SetConsoleCtrlHandler") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleCtrlHandler);
    if (symbol.name == L"GetConsoleScreenBufferInfo") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetConsoleScreenBufferInfo);
    if (symbol.name == L"SetConsoleCursorPosition") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleCursorPosition);
    if (symbol.name == L"SetConsoleTextAttribute") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleTextAttribute);
    if (symbol.name == L"FillConsoleOutputCharacterW") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFillConsoleOutputCharacterW);
    if (symbol.name == L"FillConsoleOutputAttribute") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFillConsoleOutputAttribute);
    if (symbol.name == L"ScrollConsoleScreenBufferW") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeScrollConsoleScreenBufferW);
    if (symbol.name == L"FlushConsoleInputBuffer") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlushConsoleInputBuffer);
    if (symbol.name == L"SetConsoleTitleW") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetConsoleTitleW);
    if (symbol.name == L"GetConsoleTitleW") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetConsoleTitleW);
    if (symbol.name == L"GetConsoleWindow") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetConsoleWindow);

    if (resolution.targetAddress != 0)
    {
        resolution.disposition = ImportDisposition::NeedsBridge;
        const bool synchronizationImport =
            _wcsicmp(symbol.name.c_str(), L"createeventw") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"setevent") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"resetevent") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"createmutexw") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"releasemutex") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"createsemaphorew") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"releasesemaphore") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"waitforsingleobject") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"waitformultipleobjects") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"sleep") == 0;
        const bool runtimeBasicsImport =
            _wcsicmp(symbol.name.c_str(), L"getmodulehandlew") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"getmodulehandlea") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"gettickcount") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"gettickcount64") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"queryperformancecounter") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"queryperformancefrequency") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"getcurrentthreadid") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"getcurrentprocessid") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"loadlibraryw") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"loadlibrarya") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"loadlibraryexw") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"getprocaddress") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"freelibrary") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"getcommandlinew") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"outputdebugstringw") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"isdebuggerpresent") == 0;
        if (_wcsicmp(symbol.name.c_str(), L"closehandle") == 0)
        {
            resolution.note = L"Guest-handle adapter: closes virtual files or guest-local synchronization objects.";
        }
        else if (runtimeBasicsImport)
        {
            resolution.note = L"Core runtime adapter: guest module identity, monotonic time, local process/thread IDs, and diagnostics.";
        }
        else
        {
            resolution.note = synchronizationImport
                ? L"Kernel synchronization adapter: guest-local events, mutexes, waits, and cooperative sleep."
                : L"Virtual storage adapter: maps the guest C: drive to the app LocalFolder sandbox.";
        }
    }
    return resolution;
}
