namespace Win32Bridge
{
namespace Bridge
{
// Included by Kernel32Shims.cpp. These adapters cover process-neutral
// Kernel32 primitives used by modern desktop applications. Filesystem and
// process APIs remain routed through the guest-specific subsystems.

void WINAPI BridgeInitializeSRWLock(PSRWLOCK lock)
{
    if (lock) ::InitializeSRWLock(lock);
}

void WINAPI BridgeAcquireSRWLockExclusive(PSRWLOCK lock)
{
    if (lock) ::AcquireSRWLockExclusive(lock);
}

void WINAPI BridgeReleaseSRWLockExclusive(PSRWLOCK lock)
{
    if (lock) ::ReleaseSRWLockExclusive(lock);
}

BOOLEAN WINAPI BridgeTryAcquireSRWLockExclusive(PSRWLOCK lock)
{
    return lock ? ::TryAcquireSRWLockExclusive(lock) : FALSE;
}

void WINAPI BridgeAcquireSRWLockShared(PSRWLOCK lock)
{
    if (lock) ::AcquireSRWLockShared(lock);
}

void WINAPI BridgeReleaseSRWLockShared(PSRWLOCK lock)
{
    if (lock) ::ReleaseSRWLockShared(lock);
}

BOOLEAN WINAPI BridgeTryAcquireSRWLockShared(PSRWLOCK lock)
{
    return lock ? ::TryAcquireSRWLockShared(lock) : FALSE;
}

void WINAPI BridgeInitializeConditionVariable(PCONDITION_VARIABLE condition)
{
    if (condition) ::InitializeConditionVariable(condition);
}

BOOL WINAPI BridgeSleepConditionVariableCS(
    PCONDITION_VARIABLE condition, PCRITICAL_SECTION section, DWORD milliseconds)
{
    if (!condition || !section)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::SleepConditionVariableCS(condition, section, milliseconds);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

BOOL WINAPI BridgeSleepConditionVariableSRW(
    PCONDITION_VARIABLE condition, PSRWLOCK lock, DWORD milliseconds, ULONG flags)
{
    if (!condition || !lock || (flags & ~CONDITION_VARIABLE_LOCKMODE_SHARED) != 0)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::SleepConditionVariableSRW(condition, lock, milliseconds, flags);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

void WINAPI BridgeWakeConditionVariable(PCONDITION_VARIABLE condition)
{
    if (condition) ::WakeConditionVariable(condition);
}

void WINAPI BridgeWakeAllConditionVariable(PCONDITION_VARIABLE condition)
{
    if (condition) ::WakeAllConditionVariable(condition);
}

BOOL WINAPI BridgeWaitOnAddress(volatile void* address, void* comparison, SIZE_T size, DWORD milliseconds)
{
    ExitGuestThreadOnShutdown();
    const BOOL result = ::WaitOnAddress(address, comparison, size, milliseconds);
    const DWORD error = result ? ERROR_SUCCESS : ::GetLastError();
    ExitGuestThreadOnShutdown();
    if (!result) SetGuestLastError(error);
    return result;
}

void WINAPI BridgeWakeByAddressSingle(void* address)
{
    ::WakeByAddressSingle(address);
}

void WINAPI BridgeWakeByAddressAll(void* address)
{
    ::WakeByAddressAll(address);
}

BOOL WINAPI BridgeTryEnterCriticalSection(LPCRITICAL_SECTION section)
{
    return section ? ::TryEnterCriticalSection(section) : FALSE;
}

DWORD WINAPI BridgeSetCriticalSectionSpinCount(LPCRITICAL_SECTION section, DWORD spinCount)
{
    return section ? ::SetCriticalSectionSpinCount(section, spinCount) : 0;
}

BOOL WINAPI BridgeInitializeCriticalSectionAndSpinCount(
    LPCRITICAL_SECTION section, DWORD spinCount)
{
    if (!section)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::InitializeCriticalSectionAndSpinCount(section, spinCount);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

BOOL WINAPI BridgeInitializeCriticalSectionEx(
    LPCRITICAL_SECTION section, DWORD spinCount, DWORD flags)
{
    if (!section)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::InitializeCriticalSectionEx(section, spinCount, flags);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

void WINAPI BridgeInitOnceInitialize(PINIT_ONCE once)
{
    if (once) ::InitOnceInitialize(once);
}

BOOL WINAPI BridgeInitOnceBeginInitialize(
    LPINIT_ONCE once, DWORD flags, PBOOL pending, LPVOID* context)
{
    if (!once || !pending)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::InitOnceBeginInitialize(once, flags, pending, context);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

BOOL WINAPI BridgeInitOnceComplete(
    LPINIT_ONCE once, DWORD flags, LPVOID context)
{
    if (!once)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::InitOnceComplete(once, flags, context);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

namespace
{
    struct GuestInitOnceInvocation
    {
        PINIT_ONCE_FN callback;
        void* parameter;
        bool failed = false;
    };

    BOOL CALLBACK InvokeGuestInitOnce(PINIT_ONCE once, void* parameter, void** context)
    {
        auto& invocation = *static_cast<GuestInitOnceInvocation*>(parameter);
        const BOOL result = invocation.callback(once, invocation.parameter, context);
        invocation.failed = !result;
        return result;
    }
}

BOOL WINAPI BridgeInitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN callback, void* parameter, void** context)
{
    if (!once || !callback)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    GuestInitOnceInvocation invocation{callback, parameter};
    const BOOL result = ::InitOnceExecuteOnce(once, &InvokeGuestInitOnce, &invocation, context);
    // A callback that returns FALSE supplies the guest last-error itself.
    if (!result && !invocation.failed) SetGuestLastError(::GetLastError());
    return result;
}

void WINAPI BridgeInitializeSListHead(PSLIST_HEADER head)
{
    if (head) ::InitializeSListHead(head);
}

PSLIST_ENTRY WINAPI BridgeInterlockedFlushSList(PSLIST_HEADER head)
{
    // The guest uses the same aligned x64 SLIST ABI. Preserve the native
    // atomic exchange and returned chain, including for CRT cleanup lists.
    return ::InterlockedFlushSList(head);
}

DWORD WINAPI BridgeTlsAlloc()
{
    const DWORD index = ::TlsAlloc();
    SetGuestLastError(index == TLS_OUT_OF_INDEXES ? ERROR_NOT_ENOUGH_MEMORY : ERROR_SUCCESS);
    return index;
}

BOOL WINAPI BridgeTlsFree(DWORD index)
{
    const BOOL result = ::TlsFree(index);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

LPVOID WINAPI BridgeTlsGetValue(DWORD index)
{
    ::SetLastError(ERROR_SUCCESS);
    LPVOID value = ::TlsGetValue(index);
    SetGuestLastError(::GetLastError());
    return value;
}

BOOL WINAPI BridgeTlsSetValue(DWORD index, LPVOID value)
{
    const BOOL result = ::TlsSetValue(index, value);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

namespace
{
    constexpr DWORD MaximumGuestFlsSlots = 128;
    constexpr unsigned MaximumGuestFlsCallbackPasses = 4;

    struct GuestFlsSlot final
    {
        PFLS_CALLBACK_FUNCTION callback = nullptr;
        ULONG generation = 1;
        bool active = false;
    };

    std::mutex g_guestFlsLock;
    std::array<GuestFlsSlot, MaximumGuestFlsSlots> g_guestFlsSlots{};
    thread_local PVOID g_guestFlsValues[MaximumGuestFlsSlots]{};
    thread_local ULONG g_guestFlsGenerations[MaximumGuestFlsSlots]{};

    bool InvokeGuestFlsCallbackSeh(PFLS_CALLBACK_FUNCTION callback, PVOID value)
    {
        __try
        {
            return InvokeCrtFunction<void>(nullptr, callback, value);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    ULONG NextGuestFlsGeneration(ULONG generation)
    {
        ++generation;
        return generation == 0 ? 1 : generation;
    }
}

DWORD WINAPI BridgeFlsAlloc(PFLS_CALLBACK_FUNCTION callback)
{
    std::lock_guard<std::mutex> guard(g_guestFlsLock);
    // Slot zero is reserved by the Windows FLS layout.
    for (DWORD index = 1; index < MaximumGuestFlsSlots; ++index)
    {
        GuestFlsSlot& slot = g_guestFlsSlots[index];
        if (slot.active) continue;
        slot.active = true;
        slot.callback = callback;
        slot.generation = NextGuestFlsGeneration(slot.generation);
        SetGuestLastError(ERROR_SUCCESS);
        return index;
    }
    SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FLS_OUT_OF_INDEXES;
}

BOOL WINAPI BridgeFlsFree(DWORD index)
{
    if (index == 0 || index >= MaximumGuestFlsSlots)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    PFLS_CALLBACK_FUNCTION callback = nullptr;
    PVOID value = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_guestFlsLock);
        GuestFlsSlot& slot = g_guestFlsSlots[index];
        if (!slot.active)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (g_guestFlsGenerations[index] == slot.generation)
        {
            value = g_guestFlsValues[index];
            callback = slot.callback;
        }
        g_guestFlsValues[index] = nullptr;
        g_guestFlsGenerations[index] = 0;
        slot.active = false;
        slot.callback = nullptr;
        slot.generation = NextGuestFlsGeneration(slot.generation);
    }
    if (callback && value && !InvokeGuestFlsCallbackSeh(callback, value))
        RuntimeDiagnostics::Record(L"FLS: guest callback raised an exception while freeing an index.");
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

PVOID WINAPI BridgeFlsGetValue(DWORD index)
{
    if (index == 0 || index >= MaximumGuestFlsSlots)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    std::lock_guard<std::mutex> guard(g_guestFlsLock);
    const GuestFlsSlot& slot = g_guestFlsSlots[index];
    if (!slot.active)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return g_guestFlsGenerations[index] == slot.generation
        ? g_guestFlsValues[index] : nullptr;
}

BOOL WINAPI BridgeFlsSetValue(DWORD index, PVOID value)
{
    if (index == 0 || index >= MaximumGuestFlsSlots)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_guestFlsLock);
    const GuestFlsSlot& slot = g_guestFlsSlots[index];
    if (!slot.active)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    g_guestFlsValues[index] = value;
    g_guestFlsGenerations[index] = slot.generation;
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

void InvokeGuestFlsCallbacksForCurrentThread()
{
    for (unsigned pass = 0; pass < MaximumGuestFlsCallbackPasses; ++pass)
    {
        std::array<PFLS_CALLBACK_FUNCTION, MaximumGuestFlsSlots> callbacks{};
        std::array<PVOID, MaximumGuestFlsSlots> values{};
        bool any = false;
        {
            std::lock_guard<std::mutex> guard(g_guestFlsLock);
            for (DWORD index = 1; index < MaximumGuestFlsSlots; ++index)
            {
                const GuestFlsSlot& slot = g_guestFlsSlots[index];
                if (!slot.active || !slot.callback ||
                    g_guestFlsGenerations[index] != slot.generation ||
                    !g_guestFlsValues[index])
                    continue;
                callbacks[index] = slot.callback;
                values[index] = g_guestFlsValues[index];
                // Clear before invoking, matching FLS destructor semantics and
                // allowing a callback to install a new value for another pass.
                g_guestFlsValues[index] = nullptr;
                any = true;
            }
        }
        if (!any) break;
        for (DWORD index = 1; index < MaximumGuestFlsSlots; ++index)
        {
            if (callbacks[index] &&
                !InvokeGuestFlsCallbackSeh(callbacks[index], values[index]))
                RuntimeDiagnostics::Record(
                    L"FLS: guest callback raised an exception during thread detach.");
        }
    }
}

LPVOID WINAPI BridgeHeapReAlloc(
    HANDLE heap, DWORD flags, LPVOID memory, SIZE_T bytes)
{
    if (!memory)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (!CheckGuestHeapFlags(heap, flags,
        HEAP_ZERO_MEMORY | HEAP_GENERATE_EXCEPTIONS | HEAP_REALLOC_IN_PLACE_ONLY))
        return nullptr;
    auto native = RetainGuestHeap(heap);
    return native ? CallGuestHeapAllocator(&native, flags, memory, bytes) : nullptr;
}

SIZE_T WINAPI BridgeHeapSize(
    HANDLE heap, DWORD flags, LPCVOID memory)
{
    if (!memory)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return static_cast<SIZE_T>(-1);
    }
    if (!CheckGuestHeapFlags(heap, flags, 0)) return static_cast<SIZE_T>(-1);
    const auto native = RetainGuestHeap(heap);
    return native ? ::HeapSize(native.get(), flags, memory) : static_cast<SIZE_T>(-1);
}

PVOID WINAPI BridgeEncodePointer(PVOID pointer)
{
    return ::EncodePointer(pointer);
}

PVOID WINAPI BridgeDecodePointer(PVOID pointer)
{
    return ::DecodePointer(pointer);
}

DWORD WINAPI BridgeSleepEx(DWORD milliseconds, BOOL alertable)
{
    if (!alertable)
    {
        BridgeSleep(milliseconds);
        return 0;
    }

    ExitGuestThreadOnShutdown();
    const DWORD threadId = BridgeGetCurrentThreadId();
    const auto kernel = CurrentGuestKernelContext();
    const bool infinite = milliseconds == INFINITE;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    const auto ready = [kernel, threadId]()
    { return (kernel && kernel->IsStopping()) || HasGuestApcLocked(threadId); };
    for (;;)
    {
        std::unique_lock<std::mutex> guard(g_guestApcLock);
        if (infinite)
            g_guestApcChanged.wait(guard, ready);
        else if (!g_guestApcChanged.wait_until(guard, deadline, ready))
            return 0;
        guard.unlock();
        ExitGuestThreadOnShutdown();
        // Cancellation can remove the timer APC between waking and taking the queue.
        if (DispatchGuestApcs(threadId)) return WAIT_IO_COMPLETION;
    }
}

void WakeGuestAlertableWaits()
{
    std::lock_guard<std::mutex> guard(g_guestApcLock);
    g_guestApcChanged.notify_all();
}

BOOL WINAPI BridgeAreFileApisANSI()
{
    const auto kernel = CurrentGuestKernelContext();
    return !kernel || kernel->FileApisUseAnsi();
}

void WINAPI BridgeSetFileApisToANSI()
{
    if (const auto kernel = CurrentGuestKernelContext()) kernel->SetFileApisUseAnsi(true);
}

void WINAPI BridgeSetFileApisToOEM()
{
    if (const auto kernel = CurrentGuestKernelContext()) kernel->SetFileApisUseAnsi(false);
}

void WINAPI BridgeGetNativeSystemInfo(LPSYSTEM_INFO information)
{
    if (!information)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return;
    }
    SYSTEM_INFO info{};
    ::GetNativeSystemInfo(&info);
    if (!CopyConsoleBytes(information, &info, sizeof(info))) SetGuestLastError(ERROR_NOACCESS);
}

BOOL WINAPI BridgeGetProductInfo(
    DWORD, DWORD, DWORD, DWORD, PDWORD productType)
{
    if (!productType)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *productType = PRODUCT_PROFESSIONAL;
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

LCID WINAPI BridgeGetUserDefaultLCID()
{
    return MAKELCID(BridgeGetUserDefaultLangID(), SORT_DEFAULT);
}

BOOL WINAPI BridgeIsValidCodePage(UINT codePage)
{
    return ::IsValidCodePage(codePage);
}

BOOL WINAPI BridgeIsValidLocale(LCID locale, DWORD flags)
{
    if (flags != LCID_INSTALLED && flags != LCID_SUPPORTED) return FALSE;
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    return ReadGuestLocaleName(locale, name) && ::IsValidLocaleName(name);
}

int WINAPI BridgeCompareStringOrdinal(
    LPCWCH first, int firstCount, LPCWCH second, int secondCount, BOOL ignoreCase)
{
    return GuestNlsResult(::CompareStringOrdinal(first, firstCount, second, secondCount, ignoreCase));
}

int WINAPI BridgeCompareStringW(
    LCID locale, DWORD flags, PCNZWCH first, int firstCount,
    PCNZWCH second, int secondCount)
{
    return GuestNlsResult(::CompareStringW(BridgeConvertDefaultLocale(locale), flags,
        first, firstCount, second, secondCount));
}

int WINAPI BridgeCompareStringEx(
    LPCWSTR localeName, DWORD flags, LPCWCH first, int firstCount,
    LPCWCH second, int secondCount, LPNLSVERSIONINFO version,
    LPVOID reserved, LPARAM parameter)
{
    return GuestNlsResult(::CompareStringEx(GuestNlsLocaleName(localeName), flags, first, firstCount,
        second, secondCount, version, reserved, parameter));
}

int WINAPI BridgeCompareStringA(LCID locale, DWORD flags, LPCSTR first, int firstCount,
    LPCSTR second, int secondCount)
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!ReadGuestLocaleName(locale, name)) return 0;
    const UINT codePage = GuestLocaleCodePage(name, flags);
    try
    {
        std::wstring left, right;
        if (!DecodeGuestNlsText(codePage, first, firstCount, left) ||
            !DecodeGuestNlsText(codePage, second, secondCount, right)) return 0;
        return GuestNlsResult(::CompareStringEx(name, flags & ~LOCALE_USE_CP_ACP,
            left.c_str(), firstCount < 0 ? -1 : static_cast<int>(left.size()),
            right.c_str(), secondCount < 0 ? -1 : static_cast<int>(right.size()), nullptr, nullptr, 0));
    }
    catch (const std::bad_alloc&)
    { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
}

int WINAPI BridgeLCMapStringW(
    LCID locale, DWORD flags, LPCWCH source, int sourceCount,
    LPWSTR destination, int destinationCount)
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    return ReadGuestLocaleName(locale, name) ? GuestNlsResult(::LCMapStringEx(name,
        flags & ~LOCALE_USE_CP_ACP, source, sourceCount, destination, destinationCount,
        nullptr, nullptr, 0)) : 0;
}

int WINAPI BridgeLCMapStringA(
    LCID locale, DWORD flags, LPCSTR source, int sourceCount,
    LPSTR destination, int destinationCount)
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!ReadGuestLocaleName(locale, name)) return 0;
    const UINT codePage = GuestLocaleCodePage(name, flags);
    flags &= ~LOCALE_USE_CP_ACP;
    try
    {
        std::wstring wide;
        if (!DecodeGuestNlsText(codePage, source, sourceCount, wide)) return 0;
        const int length = sourceCount < 0 ? -1 : static_cast<int>(wide.size());
        const auto map = [&](LPWSTR output, int capacity)
        {
            return ::LCMapStringEx(name, flags, wide.c_str(), length, output, capacity,
                nullptr, nullptr, 0);
        };
        if (flags & LCMAP_SORTKEY)
            return GuestNlsResult(map(reinterpret_cast<LPWSTR>(destination), destinationCount));
        return FormatGuestNlsAnsi(codePage, destination, destinationCount, map);
    }
    catch (const std::bad_alloc&)
    { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
}

int WINAPI BridgeLCMapStringEx(
    LPCWSTR localeName, DWORD flags, LPCWCH source, int sourceCount,
    LPWSTR destination, int destinationCount, LPNLSVERSIONINFO version,
    LPVOID reserved, LPARAM parameter)
{
    return GuestNlsResult(::LCMapStringEx(GuestNlsLocaleName(localeName), flags, source, sourceCount,
        destination, destinationCount, version, reserved, parameter));
}

int WINAPI BridgeLstrcmpiA(LPCSTR first, LPCSTR second)
{
    const int result = _stricmp(first ? first : "", second ? second : "");
    return result < 0 ? -1 : result > 0 ? 1 : 0;
}

LPWSTR WINAPI BridgeLstrcpyW(LPWSTR destination, LPCWSTR source)
{
    if (!destination || !source) return nullptr;
#pragma warning(suppress : 4996)
    return wcscpy(destination, source);
}

LPWSTR WINAPI BridgeLstrcpynW(
    LPWSTR destination, LPCWSTR source, int maximumLength)
{
    if (!destination || !source || maximumLength <= 0) return nullptr;
    wcsncpy_s(destination, static_cast<size_t>(maximumLength), source,
        static_cast<size_t>(maximumLength - 1));
    return destination;
}

LPSTR WINAPI BridgeLstrcpynA(
    LPSTR destination, LPCSTR source, int maximumLength)
{
    if (!destination || !source || maximumLength <= 0) return nullptr;
    strncpy_s(destination, static_cast<size_t>(maximumLength), source,
        static_cast<size_t>(maximumLength - 1));
    return destination;
}

BOOL WINAPI BridgeGetCPInfo(UINT codePage, LPCPINFO information)
{
    if (!information)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const BOOL result = ::GetCPInfo(ResolveGuestCodePage(codePage), information);
    SetGuestLastError(result ? ERROR_SUCCESS : ::GetLastError());
    return result;
}

namespace
{
    thread_local std::vector<char> g_guestCommandLineA;
    thread_local std::vector<wchar_t> g_guestEnvironmentBlock;

    void BuildGuestEnvironmentBlock()
    {
        static const wchar_t values[] =
            L"ALLUSERSPROFILE=C:\\ProgramData\0"
            L"APPDATA=C:\\Users\\Default\\AppData\\Roaming\0"
            L"HOMEDRIVE=C:\0"
            L"HOMEPATH=\\Users\\Default\0"
            L"LOCALAPPDATA=C:\\Users\\Default\\AppData\\Local\0"
            L"COMSPEC=C:\\Windows\\System32\\cmd.exe\0"
            L"PATHEXT=.COM;.EXE;.BAT;.CMD\0"
            L"OS=Windows_NT\0"
            L"PATH=C:\\Windows\\System32;C:\\Windows\0"
            L"PROGRAMDATA=C:\\ProgramData\0"
            L"PROGRAMFILES=C:\\Program Files\0"
            L"SYSTEMDRIVE=C:\0"
            L"SYSTEMROOT=C:\\Windows\0"
            L"TEMP=C:\\Users\\Default\\AppData\\Local\\Temp\0"
            L"TMP=C:\\Users\\Default\\AppData\\Local\\Temp\0"
            L"USERPROFILE=C:\\Users\\Default\0"
            L"WINDIR=C:\\Windows\0\0";
        g_guestEnvironmentBlock.assign(values, values + ARRAYSIZE(values));
    }
}

LPSTR WINAPI BridgeGetCommandLineA()
{
    auto loader = CurrentGuestModuleLoader();
    if (loader && loader->CrtState().narrowCommandLine) return loader->CrtState().narrowCommandLine;
    LPCWSTR wide = BridgeGetCommandLineW();
    const int required = ::WideCharToMultiByte(
        CP_ACP, 0, wide ? wide : L"", -1, nullptr, 0, nullptr, nullptr);
    if (required <= 0) return nullptr;
    g_guestCommandLineA.resize(static_cast<size_t>(required));
    if (::WideCharToMultiByte(CP_ACP, 0, wide ? wide : L"", -1,
        g_guestCommandLineA.data(), required, nullptr, nullptr) != required)
        return nullptr;
    return g_guestCommandLineA.data();
}

void WINAPI BridgeFreeLibraryWhenCallbackReturns(
    PTP_CALLBACK_INSTANCE, HMODULE)
{
    // Callback cleanup groups are not exposed yet. Keeping the module loaded
    // is safer than releasing code while its callback is still executing.
}

HRESULT WINAPI BridgeRegisterApplicationRestart(
    PCWSTR, DWORD)
{
    return S_OK;
}

HRESULT WINAPI BridgeUnregisterApplicationRestart()
{
    return S_OK;
}

HRESULT WINAPI BridgeGetApplicationRestartSettings(
    HANDLE, PWSTR commandLine, PDWORD characterCount, PDWORD flags)
{
    if (flags) *flags = 0;
    if (characterCount && commandLine && *characterCount) commandLine[0] = L'\0';
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

DWORD WINAPI BridgeQueueUserAPC(
    PAPCFUNC procedure, HANDLE thread, ULONG_PTR parameter)
{
    if (!procedure)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    GuestKernelContext* kernel = CurrentGuestKernelContext();
    DWORD threadId = 0;
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->GetThreadId(thread, &threadId, &error))
    {
        SetGuestLastError(error);
        return 0;
    }
    const bool queued = QueueGuestApcByThreadId(threadId, procedure, parameter);
    SetGuestLastError(queued ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return queued ? 1u : 0u;
}

BOOL WINAPI BridgeTerminateThread(HANDLE thread, DWORD exitCode)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const bool stopped = kernel && kernel->TerminateGuestThread(thread, exitCode, &error);
    if (!stopped) SetGuestLastError(error);
    return stopped ? TRUE : FALSE;
}

BOOL WINAPI BridgeSetStdHandle(DWORD id, HANDLE value)
{
    auto kernel = CurrentGuestKernelContext(); DWORD error = ERROR_INVALID_FUNCTION;
    const bool result = kernel && kernel->Console().SetStandard(id, value, &error);
    SetGuestLastError(error); return result ? TRUE : FALSE;
}

BOOL WINAPI BridgeCancelIo(HANDLE file)
{
    const auto storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    const auto description = storage ? storage->RetainFileDescription(file) : nullptr;
    if (!kernel || !description)
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    CancelGuestFileRequests(description.get(), kernel, BridgeGetCurrentThreadId());
    return TRUE;
}

BOOL WINAPI BridgeLockFileEx(HANDLE file, DWORD flags, DWORD reserved, DWORD lengthLow,
    DWORD lengthHigh, LPOVERLAPPED overlapped)
{
    if (!overlapped || reserved || (flags & ~3u) != 0)
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestStorageContext* storage = CurrentGuestStorageContext();
    if (!storage) { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
    OVERLAPPED captured{};
    if (!CopyConsoleBytes(&captured, overlapped, sizeof(captured)))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    const ULONGLONG offset = (static_cast<ULONGLONG>(captured.OffsetHigh) << 32) | captured.Offset;
    const ULONGLONG length = (static_cast<ULONGLONG>(lengthHigh) << 32) | lengthLow;
    void* const context = (reinterpret_cast<ULONG_PTR>(captured.hEvent) & 1) ? nullptr : overlapped;
    const GuestDiskCompletionTarget target{overlapped, context,
        GuestOverlappedEvent(captured.hEvent), nullptr, nullptr, true};
    const DWORD error = RequestGuestRangeLock(*storage, file, offset, length,
        (flags & 2u) != 0, (flags & 1u) != 0, 0, target);
    SetGuestLastError(error);
    if (error == ERROR_OPERATION_ABORTED) ExitGuestThreadOnShutdown();
    return error == ERROR_SUCCESS;
}

BOOL WINAPI BridgeUnlockFileEx(HANDLE file, DWORD reserved, DWORD lengthLow,
    DWORD lengthHigh, LPOVERLAPPED overlapped)
{
    if (!overlapped || reserved) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestStorageContext* storage = CurrentGuestStorageContext();
    if (!storage) { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
    OVERLAPPED captured{};
    if (!CopyConsoleBytes(&captured, overlapped, sizeof(captured)))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    const ULONGLONG offset = (static_cast<ULONGLONG>(captured.OffsetHigh) << 32) | captured.Offset;
    const ULONGLONG length = (static_cast<ULONGLONG>(lengthHigh) << 32) | lengthLow;
    DWORD error = ERROR_SUCCESS;
    if (!WriteGuestIoStatus(overlapped, GuestIoPending, 0))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    storage->UnlockFileRange(file, offset, length, &error);
    if (!WriteGuestIoStatus(overlapped, GuestNtStatusForIoError(error), 0)) error = ERROR_NOACCESS;
    SetGuestLastError(error);
    return error == ERROR_SUCCESS;
}

BOOL WINAPI BridgeLockFile(HANDLE file, DWORD offsetLow, DWORD offsetHigh,
    DWORD lengthLow, DWORD lengthHigh)
{
    GuestStorageContext* storage = CurrentGuestStorageContext();
    if (!storage) { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const ULONGLONG offset = (static_cast<ULONGLONG>(offsetHigh) << 32) | offsetLow;
    const ULONGLONG length = (static_cast<ULONGLONG>(lengthHigh) << 32) | lengthLow;
    DWORD error = ERROR_SUCCESS;
    const bool locked = storage->LockFileRange(file, offset, length, true, true, &error);
    SetGuestLastError(error);
    return locked ? TRUE : FALSE;
}

BOOL WINAPI BridgeUnlockFile(HANDLE file, DWORD offsetLow, DWORD offsetHigh,
    DWORD lengthLow, DWORD lengthHigh)
{
    OVERLAPPED value{}; value.Offset = offsetLow; value.OffsetHigh = offsetHigh;
    return BridgeUnlockFileEx(file, 0, lengthLow, lengthHigh, &value);
}

BOOL WINAPI BridgeReadDirectoryChangesW(
    HANDLE directory, LPVOID buffer, DWORD bufferSize, BOOL watchSubtree,
    DWORD notifyFilter, LPDWORD bytesReturned, LPOVERLAPPED overlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE completionRoutine)
{
    if (!overlapped && bytesReturned && !StoreDirectoryBytesLeaf(bytesReturned, 0))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    constexpr DWORD SupportedFilters =
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS |
        FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_SECURITY;
    if (!buffer || bufferSize < FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName) ||
        notifyFilter == 0 || (notifyFilter & ~SupportedFilters) != 0 ||
        (completionRoutine && !overlapped))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    GuestStorageContext* storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    std::wstring path;
    if (!storage || !kernel || !storage->IsDirectoryHandle(directory, &error) ||
        !storage->GetFilePath(directory, &path, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    const auto description = storage->RetainFileDescription(directory);
    if (!description)
    {
        SetGuestLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    std::shared_ptr<GuestDirectoryChangeWatch> watch;
    try
    {
        watch = std::make_shared<GuestDirectoryChangeWatch>();
        watch->fileDescription = description;
        watch->fileSignal = storage->LookupFileSignal(directory);
        watch->path = std::move(path);
        watch->subtree = watchSubtree != FALSE;
        watch->filter = notifyFilter;
        watch->buffer = static_cast<BYTE*>(buffer);
        watch->bufferSize = bufferSize;
        watch->bytesReturned = overlapped ? nullptr : bytesReturned;
        watch->overlapped = overlapped;
        watch->completionRoutine = completionRoutine;
        watch->threadId = BridgeGetCurrentThreadId();
        watch->owner = kernel->shared_from_this();
        watch->ownerIdentity = kernel;
        if (overlapped) watch->binding = storage->IoCompletionBinding(directory);
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    if (watch->binding.port && completionRoutine)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try
    {
        std::lock_guard<std::mutex> guard(g_directoryWatchesLock);
        if (kernel->IsStopping() || storage->RetainFileDescription(directory) != description)
        {
            SetGuestLastError(kernel->IsStopping() ? ERROR_OPERATION_ABORTED : ERROR_INVALID_HANDLE);
            return FALSE;
        }
        g_directoryWatches.push_back(watch);
        if (overlapped)
        {
            if (!InitializeDirectoryOverlappedLeaf(overlapped, watch->overlappedEvent))
            {
                g_directoryWatches.pop_back();
                SetGuestLastError(ERROR_NOACCESS);
                return FALSE;
            }
            if (completionRoutine) watch->overlappedEvent = nullptr;
            const HANDLE event = GuestOverlappedEvent(watch->overlappedEvent);
            DWORD eventError = ERROR_SUCCESS;
            if (event && !kernel->CaptureIoEvent(event, watch->event, &eventError))
            {
                g_directoryWatches.pop_back();
                WriteGuestIoStatus(overlapped, GuestNtStatusForIoError(eventError), 0);
                SetGuestLastError(eventError);
                return FALSE;
            }
            watch->event.Set(false);
        }
        watch->fileSignal.Begin();
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    if (overlapped)
    {
        SetGuestLastError(ERROR_SUCCESS);
        return TRUE;
    }

    std::unique_lock<std::mutex> guard(watch->lock);
    watch->changed.wait(guard, [&watch]() { return watch->completed; });
    if (watch->completionError != ERROR_SUCCESS)
    {
        SetGuestLastError(watch->completionError);
        return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeCopyFileW(
    LPCWSTR existingFileName, LPCWSTR newFileName, BOOL failIfExists)
{
    constexpr DWORD CopyFileFailIfExists = 0x00000001;
    return BridgeCopyFileExW(existingFileName, newFileName, nullptr, nullptr,
        nullptr, failIfExists ? CopyFileFailIfExists : 0);
}

HANDLE WINAPI BridgeFindFirstFileExW(
    LPCWSTR pattern, FINDEX_INFO_LEVELS informationLevel, LPVOID findData,
    FINDEX_SEARCH_OPS searchOperation, LPVOID searchFilter, DWORD flags)
{
    constexpr DWORD SupportedFlags = FIND_FIRST_EX_LARGE_FETCH | FIND_FIRST_EX_CASE_SENSITIVE;
    if (!findData || (informationLevel != FindExInfoStandard && informationLevel != FindExInfoBasic) ||
        searchFilter || (flags & ~SupportedFlags) != 0)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    // The directory filter is advisory on native FAT/NTFS. The guest volume
    // uses case-insensitive directory lookup and contains no device entries.
    if (searchOperation == FindExSearchLimitToDevices)
    {
        SetGuestLastError(ERROR_NOT_SUPPORTED);
        return INVALID_HANDLE_VALUE;
    }
    if (searchOperation != FindExSearchNameMatch && searchOperation != FindExSearchLimitToDirectories)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    return BridgeFindFirstFileW(pattern, static_cast<LPWIN32_FIND_DATAW>(findData));
}

bool CopyGuestFindDataA(const WIN32_FIND_DATAW& source, LPWIN32_FIND_DATAA destination)
{
    WIN32_FIND_DATAA result{};
    result.dwFileAttributes = source.dwFileAttributes;
    result.ftCreationTime = source.ftCreationTime;
    result.ftLastAccessTime = source.ftLastAccessTime;
    result.ftLastWriteTime = source.ftLastWriteTime;
    result.nFileSizeHigh = source.nFileSizeHigh;
    result.nFileSizeLow = source.nFileSizeLow;
    result.dwReserved0 = source.dwReserved0;
    result.dwReserved1 = source.dwReserved1;
    const UINT codePage = GuestFileApiCodePage();
    if (!BridgeWideCharToMultiByte(codePage, 0, source.cFileName, -1,
            result.cFileName, _countof(result.cFileName), nullptr, nullptr) ||
        !BridgeWideCharToMultiByte(codePage, 0, source.cAlternateFileName, -1,
            result.cAlternateFileName, _countof(result.cAlternateFileName), nullptr, nullptr))
        return false;
    if (!CopyConsoleBytes(destination, &result, sizeof(result)))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return false;
    }
    return true;
}

HANDLE WINAPI BridgeFindFirstFileExA(LPCSTR pattern, FINDEX_INFO_LEVELS informationLevel,
    LPVOID findData, FINDEX_SEARCH_OPS searchOperation, LPVOID searchFilter, DWORD flags)
{
    if (!findData)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    std::wstring decoded;
    if (!DecodeGuestAnsiPath(pattern, decoded)) return INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAW wide{};
    const HANDLE search = BridgeFindFirstFileExW(pattern ? decoded.c_str() : nullptr, informationLevel,
        &wide, searchOperation, searchFilter, flags);
    if (search == INVALID_HANDLE_VALUE) return search;
    if (CopyGuestFindDataA(wide, static_cast<LPWIN32_FIND_DATAA>(findData))) return search;
    const DWORD error = BridgeGetLastError();
    BridgeFindClose(search);
    SetGuestLastError(error);
    return INVALID_HANDLE_VALUE;
}

HANDLE WINAPI BridgeFindFirstFileA(LPCSTR pattern, LPWIN32_FIND_DATAA findData)
{
    return BridgeFindFirstFileExA(pattern, FindExInfoStandard, findData, FindExSearchNameMatch, nullptr, 0);
}

BOOL WINAPI BridgeFindNextFileA(HANDLE search, LPWIN32_FIND_DATAA findData)
{
    if (!findData)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    WIN32_FIND_DATAW wide{};
    return BridgeFindNextFileW(search, &wide) && CopyGuestFindDataA(wide, findData);
}

BOOL WINAPI BridgeGetFileAttributesExW(
    LPCWSTR fileName, GET_FILEEX_INFO_LEVELS informationLevel, LPVOID information)
{
    if (!fileName || !information || informationLevel != GetFileExInfoStandard)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const wchar_t* leaf = fileName;
    for (const wchar_t* current = fileName; *current; ++current)
        if (*current == L'\\' || *current == L'/') leaf = current + 1;
    if (wcspbrk(leaf, L"*?"))
    {
        SetGuestLastError(ERROR_INVALID_NAME);
        return FALSE;
    }
    WIN32_FIND_DATAW data{};
    HANDLE find = BridgeFindFirstFileW(fileName, &data);
    if (find == INVALID_HANDLE_VALUE) return FALSE;
    BridgeFindClose(find);
    WIN32_FILE_ATTRIBUTE_DATA result{};
    result.dwFileAttributes = data.dwFileAttributes;
    result.ftCreationTime = data.ftCreationTime;
    result.ftLastAccessTime = data.ftLastAccessTime;
    result.ftLastWriteTime = data.ftLastWriteTime;
    result.nFileSizeHigh = data.nFileSizeHigh;
    result.nFileSizeLow = data.nFileSizeLow;
    *static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(information) = result;
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeGetFileAttributesExA(
    LPCSTR fileName, GET_FILEEX_INFO_LEVELS informationLevel, LPVOID information)
{
    std::wstring decoded;
    return DecodeGuestAnsiPath(fileName, decoded) &&
        BridgeGetFileAttributesExW(fileName ? decoded.c_str() : nullptr, informationLevel, information);
}

DWORD WINAPI BridgeGetFileType(HANDLE file)
{
    if (auto kernel = CurrentGuestKernelContext())
        if (kernel->Pipes().Owns(file)) { SetGuestLastError(ERROR_SUCCESS); return FILE_TYPE_PIPE; }
    if (auto kernel = CurrentGuestKernelContext())
        if (kernel->Console().Owns(file)) { SetGuestLastError(ERROR_SUCCESS); return FILE_TYPE_CHAR; }
    GuestStorageContext* storage = CurrentGuestStorageContext();
    std::wstring ignored;
    DWORD error = ERROR_INVALID_HANDLE;
    if (storage && storage->GetFilePath(file, &ignored, &error))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FILE_TYPE_DISK;
    }
    LARGE_INTEGER size{};
    if (BridgeGetFileSizeEx(file, &size))
    {
        SetGuestLastError(ERROR_SUCCESS);
        return FILE_TYPE_DISK;
    }
    SetGuestLastError(ERROR_INVALID_HANDLE);
    return FILE_TYPE_UNKNOWN;
}

void FormatGuestVolumeDevicePath(std::wstring& canonical)
{
    canonical.replace(0, 2, GuestVolumeDevicePath);
}

bool QueryGuestFinalPath(HANDLE file, DWORD flags, std::wstring& canonical) try
{
    constexpr DWORD volumeGuid = 0x1;
    constexpr DWORD volumeNt = 0x2;
    constexpr DWORD volumeNone = 0x4;
    const DWORD volume = flags & (volumeGuid | volumeNt | volumeNone);
    if (volume && (volume & (volume - 1)))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    GuestStorageContext* storage = CurrentGuestStorageContext();
    DWORD error = ERROR_SUCCESS;
    if (!storage || !storage->GetFilePath(file, &canonical, &error))
    {
        SetGuestLastError(storage ? error : ERROR_INVALID_HANDLE);
        return false;
    }
    if (volume == volumeGuid)
        canonical.replace(0, 3, GuestVolumeGuidPath);
    else if (volume == volumeNt)
        FormatGuestVolumeDevicePath(canonical);
    else if (volume == volumeNone)
        canonical.erase(0, 2);
    else
        canonical.insert(0, L"\\\\?\\");
    if (volume == 0 || volume == volumeGuid) SetGuestLastError(ERROR_SUCCESS);
    return true;
}
catch (const std::bad_alloc&)
{
    SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
    return false;
}

DWORD WINAPI BridgeGetFinalPathNameByHandleW(
    HANDLE file, LPWSTR path, DWORD characterCount, DWORD flags)
{
    std::wstring canonical;
    if (!QueryGuestFinalPath(file, flags, canonical)) return 0;
    const DWORD required = static_cast<DWORD>(canonical.size());
    if (characterCount <= required)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return required + 1;
    }
    if (!path || !CopyConsoleBytes(path, canonical.c_str(), (canonical.size() + 1) * sizeof(wchar_t)))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return 0;
    }
    return required;
}

DWORD WINAPI BridgeGetFinalPathNameByHandleA(
    HANDLE file, LPSTR path, DWORD byteCount, DWORD flags) try
{
    std::wstring canonical;
    if (!QueryGuestFinalPath(file, flags, canonical)) return 0;
    const UINT codePage = GuestFileApiCodePage();
    const int required = BridgeWideCharToMultiByte(codePage, 0, canonical.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (!required) return 0;
    // The ANSI adapter reports the size without the terminator, even when the
    // caller must allocate one more byte before retrying.
    if (byteCount < static_cast<DWORD>(required)) return static_cast<DWORD>(required - 1);
    std::string encoded(static_cast<size_t>(required), '\0');
    if (!BridgeWideCharToMultiByte(codePage, 0, canonical.c_str(), -1, encoded.data(),
        required, nullptr, nullptr)) return 0;
    if (!path || !CopyConsoleBytes(path, encoded.data(), encoded.size()))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return 0;
    }
    return static_cast<DWORD>(required - 1);
}
catch (const std::bad_alloc&)
{
    SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

DWORD QueryGuestFileNameInfo(GuestStorageContext& storage, HANDLE file, void* output,
    DWORD capacity, DWORD& written) try
{
    written = 0;
    if (capacity < sizeof(FILE_NAME_INFO)) return ERROR_BAD_LENGTH;
    std::wstring canonical;
    DWORD error = ERROR_SUCCESS;
    if (!storage.GetFilePath(file, &canonical, &error)) return error;
    constexpr DWORD header = offsetof(FILE_NAME_INFO, FileName);
    constexpr size_t drivePrefix = 2;
    const DWORD nameBytes = static_cast<DWORD>((canonical.size() - drivePrefix) * sizeof(wchar_t));
    const DWORD available = (capacity - header) & ~DWORD{1};
    const DWORD copied = (std::min)(available, nameBytes);
    if (!output || !CopyConsoleBytes(output, &nameBytes, sizeof(nameBytes)) ||
        (copied && !CopyConsoleBytes(static_cast<BYTE*>(output) + header,
            canonical.data() + drivePrefix, copied))) return ERROR_NOACCESS;
    written = header + copied;
    return copied == nameBytes ? ERROR_SUCCESS : ERROR_MORE_DATA;
}
catch (const std::bad_alloc&)
{
    return ERROR_NOT_ENOUGH_MEMORY;
}

namespace
{
    DWORD QueryWin32GuestDirectory(HANDLE directory, FILE_INFO_BY_HANDLE_CLASS kind, void* output, DWORD capacity);

    DWORD QueryGuestFileAlignment(HANDLE file, FILE_ALIGNMENT_INFO& alignment)
    {
        const auto storage = CurrentGuestStorageContext();
        const auto kernel = CurrentGuestKernelContext();
        if (!(storage && storage->OwnsFile(file)) && !(kernel && kernel->Pipes().Owns(file)))
            return ERROR_INVALID_HANDLE;
        // Guest file and pipe I/O uses byte-addressable buffers.
        alignment.AlignmentRequirement = 0;
        return ERROR_SUCCESS;
    }
}

BOOL WINAPI BridgeGetFileInformationByHandleEx(
    HANDLE file, FILE_INFO_BY_HANDLE_CLASS informationClass,
    LPVOID information, DWORD informationSize)
{
    if (!information)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (informationClass == FileNameInfo)
    {
        const auto storage = CurrentStorageOrFail();
        if (!storage) return FALSE;
        DWORD written = 0;
        const DWORD error = QueryGuestFileNameInfo(*storage, file, information, informationSize, written);
        if (error) SetGuestLastError(error);
        return error == ERROR_SUCCESS;
    }
    if (informationClass == FileAlignmentInfo)
    {
        if (informationSize < sizeof(FILE_ALIGNMENT_INFO))
        { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
        FILE_ALIGNMENT_INFO alignment{};
        DWORD error = QueryGuestFileAlignment(file, alignment);
        if (!error && !CopyConsoleBytes(information, &alignment, sizeof(alignment))) error = ERROR_NOACCESS;
        if (error) SetGuestLastError(error);
        return error == ERROR_SUCCESS;
    }
    if (informationClass == FileStorageInfo)
    {
        if (informationSize < sizeof(FILE_STORAGE_INFO))
        { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
        const auto storage = CurrentGuestStorageContext();
        if (!storage || !storage->OwnsFile(file))
        {
            const auto kernel = CurrentGuestKernelContext();
            SetGuestLastError(kernel && kernel->Pipes().Owns(file) ? ERROR_NOT_SUPPORTED : ERROR_INVALID_HANDLE);
            return FALSE;
        }
        if (!CopyConsoleBytes(information, &GuestStorageGeometry, sizeof(GuestStorageGeometry)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        return TRUE;
    }
    if (informationClass == FileFullDirectoryInfo || informationClass == FileFullDirectoryRestartInfo ||
        informationClass == FileIdBothDirectoryInfo || informationClass == FileIdBothDirectoryRestartInfo ||
        informationClass == FileIdExtdDirectoryInfo || informationClass == FileIdExtdDirectoryRestartInfo)
    {
        const DWORD error = QueryWin32GuestDirectory(file, informationClass, information, informationSize);
        if (error) SetGuestLastError(error);
        return error == ERROR_SUCCESS;
    }
    if (informationClass == FileAttributeTagInfo)
    {
        if (informationSize < sizeof(FILE_ATTRIBUTE_TAG_INFO))
        { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
        const auto storage = CurrentStorageOrFail();
        if (!storage) return FALSE;
        BY_HANDLE_FILE_INFORMATION fileInfo{};
        DWORD error = ERROR_SUCCESS;
        if (!storage->GetFileInformation(file, &fileInfo, &error))
        { SetGuestLastError(error); return FALSE; }
        const FILE_ATTRIBUTE_TAG_INFO result{fileInfo.dwFileAttributes, 0};
        if (!CopyConsoleBytes(information, &result, sizeof(result)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        return TRUE;
    }
    if (informationClass == FileIdInfo)
    {
        if (informationSize < sizeof(FILE_ID_INFO))
        { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
        const auto storage = CurrentStorageOrFail();
        if (!storage) return FALSE;
        FILE_ID_INFO result{};
        DWORD error = ERROR_SUCCESS;
        if (storage->GetFileId(file, result, &error) &&
            !CopyConsoleBytes(information, &result, sizeof(result))) error = ERROR_NOACCESS;
        if (error) SetGuestLastError(error);
        return error == ERROR_SUCCESS;
    }
    if (informationClass == FileStandardInfo)
    {
        if (informationSize < sizeof(FILE_STANDARD_INFO))
        { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
        const auto storage = CurrentStorageOrFail();
        if (!storage) return FALSE;
        FILE_STANDARD_INFO result{};
        DWORD error = ERROR_SUCCESS;
        if (storage->GetFileStandardInfo(file, &result, &error) &&
            !CopyConsoleBytes(information, &result, sizeof(result))) error = ERROR_NOACCESS;
        if (error) SetGuestLastError(error);
        return error == ERROR_SUCCESS;
    }
    if (informationClass == FileBasicInfo)
    {
        if (informationSize < sizeof(FILE_BASIC_INFO))
        { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
        const auto storage = CurrentStorageOrFail();
        if (!storage) return FALSE;
        BY_HANDLE_FILE_INFORMATION source{};
        FILE_BASIC_INFO result{};
        DWORD error = ERROR_SUCCESS;
        if (!storage->GetFileInformation(file, &source, &error, &result.ChangeTime))
        { SetGuestLastError(error); return FALSE; }
        result.CreationTime.LowPart = source.ftCreationTime.dwLowDateTime;
        result.CreationTime.HighPart = source.ftCreationTime.dwHighDateTime;
        result.LastAccessTime.LowPart = source.ftLastAccessTime.dwLowDateTime;
        result.LastAccessTime.HighPart = source.ftLastAccessTime.dwHighDateTime;
        result.LastWriteTime.LowPart = source.ftLastWriteTime.dwLowDateTime;
        result.LastWriteTime.HighPart = source.ftLastWriteTime.dwHighDateTime;
        result.FileAttributes = source.dwFileAttributes;
        if (!CopyConsoleBytes(information, &result, sizeof(result)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        return TRUE;
    }
    SetGuestLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

DWORD SetGuestFileInformation(HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind,
    const void* information, DWORD length, bool nativeName)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return ERROR_INVALID_HANDLE;
    DWORD error = ERROR_SUCCESS;
    switch (kind)
    {
    case FileEndOfFileInfo:
    case FileAllocationInfo:
    {
        LARGE_INTEGER size{};
        if (length < sizeof(size)) return ERROR_BAD_LENGTH;
        if (!information || !CopyConsoleBytes(&size, information, sizeof(size))) return ERROR_NOACCESS;
        if (kind == FileAllocationInfo) storage->SetFileAllocationSize(file, size, &error);
        else storage->SetFileSize(file, size, &error);
        return error;
    }
    case FileDispositionInfo:
    case FileDispositionInfoEx:
    {
        bool remove = false;
        if (kind == FileDispositionInfoEx)
        {
            DWORD flags = 0;
            if (length < sizeof(flags)) return ERROR_BAD_LENGTH;
            if (!information || !CopyConsoleBytes(&flags, information, sizeof(flags))) return ERROR_NOACCESS;
            if ((flags & ~1u) != 0) return ERROR_NOT_SUPPORTED;
            remove = (flags & 1u) != 0;
        }
        else
        {
            BOOLEAN mark = FALSE;
            if (length < sizeof(mark)) return ERROR_BAD_LENGTH;
            if (!information || !CopyConsoleBytes(&mark, information, sizeof(mark))) return ERROR_NOACCESS;
            remove = mark != FALSE;
        }
        storage->SetFileDisposition(file, remove, &error);
        return error;
    }
    case FileRenameInfo:
    case FileRenameInfoEx:
    {
        struct RenameInformation
        {
            DWORD flags;
            HANDLE root;
            DWORD nameBytes;
            wchar_t name[1];
        };
        constexpr size_t HeaderSize = offsetof(RenameInformation, name);
        static_assert(HeaderSize == 20, "x64 file rename information ABI");
        if (length < HeaderSize + sizeof(wchar_t)) return ERROR_BAD_LENGTH;
        RenameInformation rename{};
        if (!information || !CopyConsoleBytes(&rename, information, HeaderSize)) return ERROR_NOACCESS;
        if (!rename.nameBytes || (rename.nameBytes % sizeof(wchar_t)) != 0) return ERROR_INVALID_PARAMETER;
        if (rename.nameBytes > length - HeaderSize) return ERROR_BAD_LENGTH;
        if (rename.nameBytes / sizeof(wchar_t) > 32767) return ERROR_FILENAME_EXCED_RANGE;
        const bool extended = kind == FileRenameInfoEx;
        if (extended && (rename.flags & ~1u) != 0) return ERROR_NOT_SUPPORTED;
        const bool replace = extended ? (rename.flags & 1u) != 0 : (rename.flags & 0xffu) != 0;
        try
        {
            std::wstring name(rename.nameBytes / sizeof(wchar_t), L'\0');
            if (!CopyConsoleBytes(&name[0], static_cast<const BYTE*>(information) + HeaderSize, rename.nameBytes))
                return ERROR_NOACCESS;
            if (name.back() == L'\0') name.pop_back();
            if (name.empty() || name.find(L'\0') != std::wstring::npos) return ERROR_INVALID_NAME;
            storage->RenameFile(file, rename.root, name.c_str(), replace, nativeName, &error);
            return error;
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }
    case FileBasicInfo:
    {
        FILE_BASIC_INFO basic{};
        if (length < sizeof(basic)) return ERROR_BAD_LENGTH;
        if (!information || !CopyConsoleBytes(&basic, information, sizeof(basic))) return ERROR_NOACCESS;
        storage->SetFileBasicInfo(file, basic, &error);
        return error;
    }
    case FileIoPriorityHintInfo:
        return ERROR_NOT_SUPPORTED;
    default: return ERROR_INVALID_PARAMETER;
    }
}

BOOL WINAPI BridgeSetFileInformationByHandle(
    HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID information, DWORD length)
{
    const DWORD error = SetGuestFileInformation(file, kind, information, length, false);
    if (error) SetGuestLastError(error);
    return error == ERROR_SUCCESS;
}

bool GuestPathExistsForNameConversion(LPCWSTR path)
{
    if (!path || !*path) { SetGuestLastError(ERROR_INVALID_PARAMETER); return false; }
    const auto storage = CurrentStorageOrFail();
    if (!storage) return false;
    DWORD error = ERROR_SUCCESS;
    try
    {
        if (storage->GetGuestFileAttributes(path, &error) != INVALID_FILE_ATTRIBUTES) return true;
    }
    catch (const std::bad_alloc&) { error = ERROR_NOT_ENOUGH_MEMORY; }
    SetGuestLastError(error);
    return false;
}

DWORD WINAPI BridgeGetLongPathNameW(LPCWSTR path, LPWSTR output, DWORD capacity)
{
    // The guest volume has no alternate 8.3 names. Validate the object and
    // retain the supplied spelling, including relative and extended paths.
    if (!GuestPathExistsForNameConversion(path)) return 0;
    const auto required = static_cast<DWORD>(wcslen(path) + 1);
    if (capacity < required) return required;
    if (!output) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (output != path && !CopyConsoleBytes(output, path, required * sizeof(wchar_t)))
    { SetGuestLastError(ERROR_NOACCESS); return 0; }
    return required - 1;
}

DWORD WINAPI BridgeGetLongPathNameA(LPCSTR path, LPSTR output, DWORD capacity)
{
    const UINT codePage = GuestFileApiCodePage();
    std::wstring wide;
    if (!DecodeGuestAnsiPath(path, wide, codePage) ||
        !GuestPathExistsForNameConversion(path ? wide.c_str() : nullptr)) return 0;
    const auto required = static_cast<DWORD>(strlen(path) + 1);
    if (capacity < required) return required;
    if (!output) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (output != path && !CopyConsoleBytes(output, path, required))
    { SetGuestLastError(ERROR_NOACCESS); return 0; }
    return required - 1;
}

DWORD WINAPI BridgeGetShortPathNameW(LPCWSTR path, LPWSTR output, DWORD capacity)
{
    return BridgeGetLongPathNameW(path, output, capacity);
}

DWORD WINAPI BridgeGetShortPathNameA(LPCSTR path, LPSTR output, DWORD capacity)
{
    return BridgeGetLongPathNameA(path, output, capacity);
}

BOOL WINAPI BridgeReplaceFileW(
    LPCWSTR replaced, LPCWSTR replacement, LPCWSTR backup,
    DWORD flags, LPVOID exclude, LPVOID reserved)
{
    constexpr DWORD KnownFlags = REPLACEFILE_WRITE_THROUGH |
        REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS;
    if (!replaced || !replacement || exclude || reserved || (flags & ~KnownFlags))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto storage = CurrentStorageOrFail();
    if (!storage) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL replacedFile = storage->ReplaceGuestFile(replaced, replacement, backup, &error);
    SetGuestLastError(error);
    return replacedFile;
}

BOOL WINAPI BridgeCreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES security)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide) && BridgeCreateDirectoryW(path ? wide.c_str() : nullptr, security);
}

BOOL WINAPI BridgeRemoveDirectoryA(LPCSTR path)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide) && BridgeRemoveDirectoryW(path ? wide.c_str() : nullptr);
}

BOOL WINAPI BridgeDeleteFileA(LPCSTR path)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide) && BridgeDeleteFileW(path ? wide.c_str() : nullptr);
}

DWORD WINAPI BridgeGetFileAttributesA(LPCSTR path)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide)
        ? BridgeGetFileAttributesW(path ? wide.c_str() : nullptr) : INVALID_FILE_ATTRIBUTES;
}

BOOL WINAPI BridgeSetFileAttributesA(LPCSTR path, DWORD attributes)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide) &&
        BridgeSetFileAttributesW(path ? wide.c_str() : nullptr, attributes);
}

BOOL WINAPI BridgeSetCurrentDirectoryA(LPCSTR path)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide) && BridgeSetCurrentDirectoryW(path ? wide.c_str() : nullptr);
}

DWORD WINAPI BridgeGetCurrentDirectoryA(DWORD capacity, LPSTR buffer)
{
    const auto storage = CurrentStorageOrFail();
    return storage ? CopyGuestAnsiString(storage->CurrentDirectory().c_str(), capacity, buffer, GuestFileApiCodePage()) : 0;
}

BOOL WINAPI BridgeMoveFileExA(LPCSTR source, LPCSTR target, DWORD flags)
{
    std::wstring wideSource, wideTarget;
    return DecodeGuestAnsiPath(source, wideSource) && DecodeGuestAnsiPath(target, wideTarget) &&
        BridgeMoveFileExW(source ? wideSource.c_str() : nullptr, target ? wideTarget.c_str() : nullptr, flags);
}

BOOL WINAPI BridgeMoveFileA(LPCSTR source, LPCSTR target)
{
    return BridgeMoveFileExA(source, target, MOVEFILE_COPY_ALLOWED);
}

BOOL WINAPI BridgeMoveFileWithProgressA(LPCSTR source, LPCSTR target, LPPROGRESS_ROUTINE progress,
    LPVOID context, DWORD flags)
{
    std::wstring wideSource, wideTarget;
    return DecodeGuestAnsiPath(source, wideSource) && DecodeGuestAnsiPath(target, wideTarget) &&
        BridgeMoveFileWithProgressW(source ? wideSource.c_str() : nullptr, target ? wideTarget.c_str() : nullptr,
            progress, context, flags);
}

BOOL WINAPI BridgeCopyFileExA(LPCSTR source, LPCSTR target, LPPROGRESS_ROUTINE progress,
    LPVOID context, LPBOOL cancel, DWORD flags)
{
    std::wstring wideSource, wideTarget;
    return DecodeGuestAnsiPath(source, wideSource) && DecodeGuestAnsiPath(target, wideTarget) &&
        BridgeCopyFileExW(source ? wideSource.c_str() : nullptr, target ? wideTarget.c_str() : nullptr,
            progress, context, cancel, flags);
}

BOOL WINAPI BridgeCopyFileA(LPCSTR source, LPCSTR target, BOOL failIfExists)
{
    constexpr DWORD FailIfExists = 1;
    return BridgeCopyFileExA(source, target, nullptr, nullptr, nullptr, failIfExists ? FailIfExists : 0);
}

BOOL WINAPI BridgeReplaceFileA(
    LPCSTR replaced, LPCSTR replacement, LPCSTR backup,
    DWORD flags, LPVOID exclude, LPVOID reserved)
{
    std::wstring target, incoming, saved;
    return DecodeGuestAnsiPath(replaced, target) && DecodeGuestAnsiPath(replacement, incoming) &&
        DecodeGuestAnsiPath(backup, saved) &&
        BridgeReplaceFileW(replaced ? target.c_str() : nullptr, replacement ? incoming.c_str() : nullptr,
            backup ? saved.c_str() : nullptr, flags, exclude, reserved);
}

bool GetGuestProcessImagePath(HANDLE process, bool nativePath, std::wstring& path)
{
    if (process == BridgeGetCurrentProcess())
    {
        const auto storage = CurrentGuestStorageContext();
        if (!storage)
        {
            SetGuestLastError(ERROR_INVALID_HANDLE);
            return false;
        }
        path = storage->ModulePath();
    }
    else
    {
        const auto kernel = CurrentGuestKernelContext();
        DWORD error = ERROR_INVALID_HANDLE;
        if (!kernel || !kernel->GetProcessImagePath(process, path, &error))
        {
            SetGuestLastError(error);
            return false;
        }
    }
    if (nativePath) FormatGuestVolumeDevicePath(path);
    return true;
}

template<typename Char>
BOOL QueryGuestProcessImageName(HANDLE process, DWORD flags, Char* path, PDWORD characterCount)
{
    if (flags > 1 || !path || !characterCount)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD capacity = 0;
    if (!CopyConsoleBytes(&capacity, characterCount, sizeof(capacity)))
    {
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    try
    {
        std::wstring wide;
        if (!GetGuestProcessImagePath(process, flags != 0, wide)) return FALSE;
        std::basic_string<Char> value;
        if constexpr (std::is_same_v<Char, wchar_t>)
        {
            value = std::move(wide);
        }
        else
        {
            const int count = static_cast<int>(wide.size());
            const int needed = ::WideCharToMultiByte(GuestAnsiCodePage, 0, wide.data(), count,
                nullptr, 0, nullptr, nullptr);
            if (needed <= 0)
            {
                SetGuestLastError(::GetLastError());
                return FALSE;
            }
            value.resize(needed);
            if (!::WideCharToMultiByte(GuestAnsiCodePage, 0, wide.data(), count,
                value.data(), needed, nullptr, nullptr))
            {
                SetGuestLastError(::GetLastError());
                return FALSE;
            }
        }
        if (capacity <= value.size())
        {
            SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        const DWORD written = static_cast<DWORD>(value.size());
        if (!CopyConsoleBytes(path, value.c_str(), (written + 1) * sizeof(Char)) ||
            !CopyConsoleBytes(characterCount, &written, sizeof(written)))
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

BOOL WINAPI BridgeQueryFullProcessImageNameW(HANDLE process, DWORD flags, LPWSTR path, PDWORD characterCount)
{
    return QueryGuestProcessImageName(process, flags, path, characterCount);
}

BOOL WINAPI BridgeQueryFullProcessImageNameA(HANDLE process, DWORD flags, LPSTR path, PDWORD characterCount)
{
    return QueryGuestProcessImageName(process, flags, path, characterCount);
}

BOOL WINAPI BridgeGetModuleHandleExW(
    DWORD flags, LPCWSTR moduleName, HMODULE* module)
{
    constexpr DWORD FromAddress = 0x00000004;
    constexpr DWORD UnchangedRefcount = 0x00000002;
    constexpr DWORD Pin = 0x00000001;
    const bool addReference = (flags & UnchangedRefcount) == 0;
    const bool pin = (flags & Pin) != 0;
    if (!module || (flags & ~(FromAddress | UnchangedRefcount | Pin)) != 0 ||
        ((flags & Pin) != 0 && (flags & UnchangedRefcount) != 0))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if ((flags & FromAddress) != 0)
    {
        if (!moduleName)
        {
            SetGuestLastError(ERROR_MOD_NOT_FOUND);
            return FALSE;
        }
        const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(moduleName);
        const BYTE* mainBase = CurrentGuestImageBase();
        const size_t mainSize = CurrentGuestImageSize();
        if (mainBase && address >= reinterpret_cast<ULONG_PTR>(mainBase) &&
            address - reinterpret_cast<ULONG_PTR>(mainBase) < mainSize)
        {
            *module = GuestMainModuleHandle();
        }
        else
        {
            GuestModuleLoader* loader = CurrentGuestModuleLoader();
            DWORD error = ERROR_SUCCESS;
            if (!loader || !loader->GetModuleHandleFromAddress(address, module, &error, addReference, pin))
            {
                *module = nullptr;
                SetGuestLastError(error == ERROR_SUCCESS ? ERROR_MOD_NOT_FOUND : error);
                return FALSE;
            }
        }
    }
    else
    {
        *module = LookupGuestModuleByName(moduleName, addReference, pin);
        if (!*module) return FALSE;
    }
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI BridgeGetModuleHandleExA(
    DWORD flags, LPCSTR moduleName, HMODULE* module)
{
    constexpr DWORD FromAddress = 0x00000004;
    if ((flags & FromAddress) != 0)
        return BridgeGetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(moduleName), module);
    if (!moduleName) return BridgeGetModuleHandleExW(flags, nullptr, module);

    const int required = ::MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS, moduleName, -1, nullptr, 0);
    if (required <= 0)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    std::wstring wide(static_cast<size_t>(required), L'\0');
    if (::MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, moduleName, -1,
            &wide[0], required) != required)
    {
        SetGuestLastError(ERROR_NO_UNICODE_TRANSLATION);
        return FALSE;
    }
    return BridgeGetModuleHandleExW(flags, wide.c_str(), module);
}

int WINAPI BridgeGetLocaleInfoA(
    LCID locale, LCTYPE type, LPSTR data, int characterCount)
{
    return GuestNlsResult(::GetLocaleInfoA(BridgeConvertDefaultLocale(locale), type, data, characterCount));
}

int WINAPI BridgeGetLocaleInfoEx(
    LPCWSTR localeName, LCTYPE type, LPWSTR data, int characterCount)
{
    return GuestNlsResult(::GetLocaleInfoEx(GuestNlsLocaleName(localeName), type, data, characterCount));
}

BOOL WINAPI BridgeGetStringTypeW(
    DWORD type, LPCWCH source, int count, LPWORD result)
{
    return GuestNlsResult(::GetStringTypeW(type, source, count, result));
}

BOOL WINAPI BridgeGetStringTypeExW(
    LCID locale, DWORD type, LPCWCH source, int count, LPWORD result)
{
    return GuestNlsResult(::GetStringTypeExW(BridgeConvertDefaultLocale(locale), type, source, count, result));
}

BOOL WINAPI BridgeGetStringTypeExA(
    LCID locale, DWORD type, LPCSTR source, int count, LPWORD result)
{
    return GuestNlsResult(::GetStringTypeExA(BridgeConvertDefaultLocale(locale), type, source, count, result));
}

int WINAPI BridgeGetDateFormatEx(
    LPCWSTR localeName, DWORD flags, const SYSTEMTIME* date, LPCWSTR format,
    LPWSTR buffer, int characterCount, LPCWSTR calendar)
{
    return GuestNlsResult(::GetDateFormatEx(GuestNlsLocaleName(localeName), flags, date, format,
        buffer, characterCount, calendar));
}

int WINAPI BridgeGetTimeFormatEx(
    LPCWSTR localeName, DWORD flags, const SYSTEMTIME* time, LPCWSTR format,
    LPWSTR buffer, int characterCount)
{
    return GuestNlsResult(::GetTimeFormatEx(GuestNlsLocaleName(localeName), flags, time, format,
        buffer, characterCount));
}

static DWORD GuestTimeZoneId(DWORD result)
{
    if (result == TIME_ZONE_ID_INVALID) SetGuestLastError(::GetLastError());
    return result;
}

DWORD WINAPI BridgeGetTimeZoneInformation(
    LPTIME_ZONE_INFORMATION information)
{
    if (!information)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return TIME_ZONE_ID_INVALID;
    }
    return GuestTimeZoneId(::GetTimeZoneInformation(information));
}

DWORD WINAPI BridgeGetDynamicTimeZoneInformation(PDYNAMIC_TIME_ZONE_INFORMATION information)
{
    if (!information)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return TIME_ZONE_ID_INVALID;
    }
    return GuestTimeZoneId(::GetDynamicTimeZoneInformation(information));
}

DWORD WINAPI BridgeEnumDynamicTimeZoneInformation(
    DWORD index, PDYNAMIC_TIME_ZONE_INFORMATION information)
{
    if (!information) return ERROR_INVALID_PARAMETER;
    return ::EnumDynamicTimeZoneInformation(index, information);
}

DWORD WINAPI BridgeGetDynamicTimeZoneInformationEffectiveYears(
    PDYNAMIC_TIME_ZONE_INFORMATION information, LPDWORD firstYear, LPDWORD lastYear)
{
    if (!information || !firstYear || !lastYear) return ERROR_INVALID_PARAMETER;
    return ::GetDynamicTimeZoneInformationEffectiveYears(information, firstYear, lastYear);
}

BOOL WINAPI BridgeGetTimeZoneInformationForYear(
    USHORT year, PDYNAMIC_TIME_ZONE_INFORMATION zone, LPTIME_ZONE_INFORMATION information)
{
    if (!information)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return GuestNlsResult(::GetTimeZoneInformationForYear(year, zone, information));
}

template<typename Zone>
static BOOL ConvertGuestTimeZoneTime(
    BOOL (WINAPI* convert)(const Zone*, const SYSTEMTIME*, LPSYSTEMTIME),
    const Zone* zone, const SYSTEMTIME* input, LPSYSTEMTIME output)
{
    if (!input || !output)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return GuestNlsResult(convert(zone, input, output));
}

BOOL WINAPI BridgeSystemTimeToTzSpecificLocalTime(
    const TIME_ZONE_INFORMATION* zone, const SYSTEMTIME* universal,
    LPSYSTEMTIME local)
{
    return ConvertGuestTimeZoneTime(::SystemTimeToTzSpecificLocalTime, zone, universal, local);
}

BOOL WINAPI BridgeSystemTimeToTzSpecificLocalTimeEx(
    const DYNAMIC_TIME_ZONE_INFORMATION* zone, const SYSTEMTIME* universal, LPSYSTEMTIME local)
{
    return ConvertGuestTimeZoneTime(::SystemTimeToTzSpecificLocalTimeEx, zone, universal, local);
}

BOOL WINAPI BridgeTzSpecificLocalTimeToSystemTime(
    const TIME_ZONE_INFORMATION* zone, const SYSTEMTIME* local, LPSYSTEMTIME universal)
{
    return ConvertGuestTimeZoneTime(::TzSpecificLocalTimeToSystemTime, zone, local, universal);
}

BOOL WINAPI BridgeTzSpecificLocalTimeToSystemTimeEx(
    const DYNAMIC_TIME_ZONE_INFORMATION* zone, const SYSTEMTIME* local, LPSYSTEMTIME universal)
{
    return ConvertGuestTimeZoneTime(::TzSpecificLocalTimeToSystemTimeEx, zone, local, universal);
}

DWORD WINAPI BridgeFormatMessageA(
    DWORD flags, LPCVOID source, DWORD messageId, DWORD languageId,
    LPSTR buffer, DWORD size, va_list* arguments)
{
    return FormatGuestMessage(::FormatMessageA, flags, source, messageId, languageId,
        buffer, size, arguments);
}

PVOID WINAPI BridgeRtlPcToFileHeader(PVOID pc, PVOID* base)
{
    if (!base) return nullptr;
    *base = nullptr;
    if (!pc) return nullptr;
    if (const auto image = CrtGuestImageBase(pc))
    {
        *base = reinterpret_cast<PVOID>(image);
        return *base;
    }
    // AllocationBase is not an image test: heap and stack addresses must not
    // look like PE headers. Native metadata may also be used across the ABI.
    return ::RtlPcToFileHeader(pc, base);
}

void WINAPI BridgeRtlUnwind(
    PVOID targetFrame,
    PVOID targetIp,
    PEXCEPTION_RECORD record,
    PVOID returnValue)
{
    // RtlUnwind is not equivalent to raising the supplied exception again.
    // Re-raising restarts first-pass dispatch and recursively enters the same
    // language handler until the thread exhausts its stack.  The mapped x64
    // images have their .pdata registered with RtlAddFunctionTable, so the
    // host unwinder can walk guest and bridge frames as one native stack.
    ::RtlUnwind(targetFrame, targetIp, record, returnValue);
}

void WINAPI BridgeRtlUnwindEx(
    PVOID targetFrame,
    PVOID targetIp,
    PEXCEPTION_RECORD record,
    PVOID returnValue,
    PCONTEXT context,
    PUNWIND_HISTORY_TABLE historyTable)
{
    if (!context)
    {
        // The native contract requires a context for RtlUnwindEx.  Preserve
        // useful RtlUnwind behavior for malformed callers without fabricating
        // an exception or recursively dispatching it.
        ::RtlUnwind(targetFrame, targetIp, record, returnValue);
        return;
    }
    ::RtlUnwindEx(targetFrame, targetIp, record, returnValue,
        context, historyTable);
}

void WINAPI BridgeExitProcess(UINT exitCode)
{
    if (RequestGuestExit(exitCode, false))
        return;
    const ULONG_PTR argument = exitCode;
    ::RaiseException(0xE0424242u, EXCEPTION_NONCONTINUABLE, 1, &argument);
}

void WINAPI BridgeExitThread(DWORD exitCode)
{
    if (RequestGuestExit(exitCode, true))
        return;
    const ULONG_PTR arguments[2] = { exitCode, 1 };
    ::RaiseException(0xE0424242u, EXCEPTION_NONCONTINUABLE, 2, arguments);
}

}
}
