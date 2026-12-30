// NT ABI adapters. All handles/paths stay in the guest namespace.
#include <cstdarg>
namespace Win32Bridge { namespace Bridge {
namespace {
// LiberNT spec2def emits this warning even when a generated function just
// returns a default value. Retain the symbol only, never the arguments.
void RecordGuestSpecWarning(const char* format) noexcept
{
    constexpr char prefix[] = "WARNING: calling stub ";
    char begin[sizeof(prefix) - 1];
    if (!CopyConsoleBytes(begin, format, sizeof(begin)) || memcmp(begin, prefix, sizeof(begin))) return;
    WCHAR name[192]{};
    for (size_t i = 0; i + 1 < _countof(name); ++i)
    {
        char c = 0;
        if (!CopyConsoleBytes(&c, format + sizeof(begin) + i, 1)) return;
        if (i && c == '(')
        {
            try { RuntimeDiagnostics::Record(std::wstring(L"GUEST STUB CALL: ") + name); }
            catch (...) {}
            return;
        }
        if (c <= ' ' || c > '~' || c == '%') return;
        name[i] = c;
    }
}

ULONG __cdecl GuestDbgPrint(const char* format, ...)
{
    if (!format) return 0xc000000du;
    RecordGuestSpecWarning(format);
    // Delegate formatting to NT, including the NT-specific counted strings.
    // No access to a desktop debugger handle or to the host process table.
    using Print = ULONG (__cdecl*)(ULONG, ULONG, const char*, va_list);
    static const Print print = []() -> Print {
        HMODULE nt = nullptr;
        if (!::GetModuleHandleExW(0, L"ntdll.dll", &nt)) return nullptr;
        auto fn = reinterpret_cast<Print>(::GetProcAddress(nt, "vDbgPrintEx"));
        if (!fn) ::FreeLibrary(nt);
        return fn;
    }();
    if (!print) return 0xc00000bbu;
    va_list args;
    va_start(args, format);
    const ULONG result = print(0xffffffffu, 0, format, args);
    va_end(args);
    return result;
}
// NT create options (ReactOS sdk/include/ndk/iotypes.h); distinct from Win32 FILE_FLAG_* flags.
constexpr ULONG GuestNtFileDirectoryFile=0x00000001u;
constexpr ULONG GuestNtFileSynchronousIoAlert=0x00000010u;
constexpr ULONG GuestNtFileSynchronousIoNonalert=0x00000020u;
constexpr ULONG GuestNtFileNonDirectoryFile=0x00000040u;
constexpr ULONG GuestNtFileDeleteOnClose=0x00001000u;
constexpr ULONG GuestNtFileOpenForBackupIntent=0x00004000u;
constexpr ULONG GuestNtFileOpenReparsePoint=0x00200000u;
struct GuestUnicodeString { USHORT length, maximumLength; wchar_t* buffer; };
struct GuestRelativeName { GuestUnicodeString name; HANDLE directory; void* reference; };
struct GuestObjectAttributes { ULONG length; HANDLE root; GuestUnicodeString* name; ULONG attributes; void* security; void* qos; };
struct GuestIoStatus { LONG_PTR status; ULONG_PTR information; };
static_assert(sizeof(GuestUnicodeString)==16 && sizeof(GuestObjectAttributes)==48 && sizeof(GuestIoStatus)==16,"NT x64 ABI");
constexpr LONG NtInvalidHandle=static_cast<LONG>(0xc0000008u),NtInvalidParameter=static_cast<LONG>(0xc000000du),NtNotSupported=static_cast<LONG>(0xc00000bbu),NtLengthMismatch=static_cast<LONG>(0xc0000004u);
LONG NativeStatus(DWORD error) {
    switch(error){case 0:return 0;case ERROR_FILE_NOT_FOUND:return static_cast<LONG>(0xc0000034u);case ERROR_MOD_NOT_FOUND:return static_cast<LONG>(0xc0000135u);case ERROR_PROC_NOT_FOUND:return static_cast<LONG>(0xc0000139u);case ERROR_PATH_NOT_FOUND:return static_cast<LONG>(0xc000003au);case ERROR_ACCESS_DENIED:return static_cast<LONG>(0xc0000022u);case ERROR_INVALID_HANDLE:return NtInvalidHandle;case ERROR_INVALID_PARAMETER:return NtInvalidParameter;case ERROR_SHARING_VIOLATION:return static_cast<LONG>(0xc0000043u);case ERROR_NOT_ENOUGH_MEMORY:return static_cast<LONG>(0xc0000017u);case ERROR_BAD_LENGTH:return NtLengthMismatch;case ERROR_INSUFFICIENT_BUFFER:return static_cast<LONG>(0xc0000023u);default:return NtNotSupported;}
}

LONG NTAPI GuestNtQueryPerformanceCounter(LARGE_INTEGER* counter, LARGE_INTEGER* frequency)
{
    constexpr LONG accessViolation = static_cast<LONG>(0xc0000005u);
    if (!counter) return accessViolation;
    LARGE_INTEGER ticks{}, rate{};
    if (!::QueryPerformanceCounter(&ticks) || (frequency && !::QueryPerformanceFrequency(&rate)))
        return NtNotSupported;
    if (!CopyConsoleBytes(counter, &ticks, sizeof(ticks)) ||
        (frequency && !CopyConsoleBytes(frequency, &rate, sizeof(rate)))) return accessViolation;
    return 0;
}

BOOL NTAPI GuestRtlQueryPerformanceCounter(LARGE_INTEGER* counter)
{
    return GuestNtQueryPerformanceCounter(counter, nullptr) == 0;
}

BOOL NTAPI GuestRtlQueryPerformanceFrequency(LARGE_INTEGER* frequency)
{
    LARGE_INTEGER rate{};
    return frequency && ::QueryPerformanceFrequency(&rate) &&
        CopyConsoleBytes(frequency, &rate, sizeof(rate));
}

LONG NTAPI GuestNtQuerySystemTime(LARGE_INTEGER* output)
{
    FILETIME time{};
    ::GetSystemTimeAsFileTime(&time);
    return output && CopyConsoleBytes(output, &time, sizeof(time)) ? 0 : static_cast<LONG>(0xc0000005u);
}

bool CopyNativeWaitDeadline(const LARGE_INTEGER* timeout, GuestKernelContext::WaitDeadline& deadline)
{
    deadline = (GuestKernelContext::WaitDeadline::max)();
    if (!timeout) return true;

    LARGE_INTEGER value{};
    if (!CopyConsoleBytes(&value, timeout, sizeof(value))) return false;
    deadline = GuestKernelContext::DeadlineFromNtTime(value.QuadPart);
    return true;
}

LONG FinishNativeWait(DWORD result, DWORD error)
{
    FinishGuestWait(result, error, false);
    if (result != WAIT_FAILED) return static_cast<LONG>(result);
    switch (error)
    {
    case ERROR_INVALID_FUNCTION: return static_cast<LONG>(0xc0000024u); // STATUS_OBJECT_TYPE_MISMATCH
    case ERROR_NOT_OWNER: return static_cast<LONG>(0xc0000046u);
    case ERROR_TOO_MANY_POSTS: return static_cast<LONG>(0xc0000047u);
    case ERROR_OPERATION_ABORTED: return static_cast<LONG>(0xc0000120u);
    default: return NativeStatus(error);
    }
}

LONG WaitForNativeGuestObjects(ULONG count, const HANDLE* handles, bool all, BOOLEAN alertable,
    const LARGE_INTEGER* timeout)
{
    ExitGuestThreadOnShutdown();
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    GuestKernelContext::WaitDeadline deadline;
    if (!CopyNativeWaitDeadline(timeout, deadline)) return static_cast<LONG>(0xc0000005u);
    DWORD error = ERROR_SUCCESS;
    const DWORD result = kernel->WaitForMultipleObjectsUntil(count, handles, all, deadline, &error,
        alertable ? &HasPendingGuestApc : nullptr);
    // All arguments have been captured and validated. INVALID_PARAMETER here
    // identifies duplicate dispatcher objects in a wait-all set.
    if (result == WAIT_FAILED && error == ERROR_INVALID_PARAMETER) return static_cast<LONG>(0xc0000030u);
    return FinishNativeWait(result, error);
}

LONG WINAPI GuestNtWaitForSingleObject(HANDLE handle, BOOLEAN alertable, const LARGE_INTEGER* timeout)
{
    return WaitForNativeGuestObjects(1, &handle, false, alertable, timeout);
}

LONG WINAPI GuestNtWaitForMultipleObjects(ULONG count, const HANDLE* handles, ULONG waitType, BOOLEAN alertable,
    const LARGE_INTEGER* timeout)
{
    if (!count || count > MAXIMUM_WAIT_OBJECTS) return static_cast<LONG>(0xc00000efu);
    if (waitType > 1) return static_cast<LONG>(0xc00000f1u);
    std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> captured;
    if (!handles || !CopyConsoleBytes(captured.data(), handles, count * sizeof(HANDLE)))
        return static_cast<LONG>(0xc0000005u);
    return WaitForNativeGuestObjects(count, captured.data(), waitType == 0, alertable, timeout);
}

LONG WINAPI GuestNtSignalAndWaitForSingleObject(HANDLE signal, HANDLE wait, BOOLEAN alertable,
    const LARGE_INTEGER* timeout)
{
    ExitGuestThreadOnShutdown();
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    GuestKernelContext::WaitDeadline deadline;
    if (!CopyNativeWaitDeadline(timeout, deadline)) return static_cast<LONG>(0xc0000005u);
    DWORD error = ERROR_SUCCESS;
    const DWORD result = kernel->SignalObjectAndWaitUntil(signal, wait, deadline, &error,
        alertable ? &HasPendingGuestApc : nullptr);
    return FinishNativeWait(result, error);
}

constexpr LONG NtAccessViolation = static_cast<LONG>(0xc0000005u);
constexpr LONG NtUnsuccessful = static_cast<LONG>(0xc0000001u);
constexpr LONG NtInvalidParameter2 = static_cast<LONG>(0xc00000f0u);
constexpr LONG NtInvalidParameter3 = static_cast<LONG>(0xc00000f1u);
constexpr LONG NtInvalidInfoClass = static_cast<LONG>(0xc0000003u);
constexpr LONG NtObjectTypeMismatch = static_cast<LONG>(0xc0000024u);
constexpr LONG NtObjectNameInvalid = static_cast<LONG>(0xc0000033u);
constexpr LONG NtObjectNameCollision = static_cast<LONG>(0xc0000035u);
constexpr LONG NtObjectPathSyntaxBad = static_cast<LONG>(0xc000003bu);
constexpr LONG NtDatatypeMisalignment = static_cast<LONG>(0x80000002u);
constexpr LONG NtTimerResumeIgnored = 0x40000025L;
constexpr LONG NtObjectNameExists = 0x40000000L;

struct GuestClientId { HANDLE process; HANDLE thread; };
static_assert(sizeof(GuestClientId) == 16, "CLIENT_ID x64 ABI");

LONG OpenNativeGuestCompletion(bool process, HANDLE* output, DWORD access,
    const GuestObjectAttributes* attributes, const GuestClientId* clientId)
{
    constexpr ULONG ObjectInherit = 0x00000002u;
    constexpr LONG InvalidClientId = static_cast<LONG>(0xc000000bu);
    GuestObjectAttributes capturedAttributes{};
    GuestClientId capturedId{};
    if (!output || !attributes || !CopyConsoleBytes(&capturedAttributes, attributes, sizeof(capturedAttributes)))
        return NtAccessViolation;
    if (capturedAttributes.length != sizeof(capturedAttributes)) return NtInvalidParameter;
    if (capturedAttributes.name)
    {
        GuestUnicodeString name{};
        if (!CopyConsoleBytes(&name, capturedAttributes.name, sizeof(name))) return NtAccessViolation;
        if (name.length) return NtObjectNameInvalid;
    }
    if (!clientId) return NtInvalidParameter;
    if (!CopyConsoleBytes(&capturedId, clientId, sizeof(capturedId))) return NtAccessViolation;
    const auto pid = reinterpret_cast<ULONG_PTR>(capturedId.process);
    const auto tid = reinterpret_cast<ULONG_PTR>(capturedId.thread);
    if (pid > MAXDWORD || tid > MAXDWORD || !(process ? pid : tid)) return InvalidClientId;

    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    DWORD error = ERROR_SUCCESS;
    const HANDLE handle = kernel->OpenCompletion(static_cast<DWORD>(process ? pid : tid), process,
        (capturedAttributes.attributes & ObjectInherit) != 0, &error, access, process ? 0 : static_cast<DWORD>(pid));
    if (!handle) return error == ERROR_INVALID_PARAMETER ? InvalidClientId : NativeStatus(error);
    if (CopyConsoleBytes(output, &handle, sizeof(handle))) return 0;
    kernel->CloseHandle(handle, nullptr);
    return NtAccessViolation;
}

LONG WINAPI GuestNtOpenProcess(HANDLE* output, DWORD access,
    const GuestObjectAttributes* attributes, const GuestClientId* clientId)
{
    return OpenNativeGuestCompletion(true, output, access, attributes, clientId);
}

LONG WINAPI GuestNtOpenThread(HANDLE* output, DWORD access,
    const GuestObjectAttributes* attributes, const GuestClientId* clientId)
{
    return OpenNativeGuestCompletion(false, output, access, attributes, clientId);
}

LONG WINAPI GuestNtResumeThread(HANDLE thread, ULONG* previousCount)
{
    DWORD count = 0;
    if (previousCount)
    {
        if (reinterpret_cast<ULONG_PTR>(previousCount) % alignof(ULONG)) return NtDatatypeMisalignment;
        if (!CopyConsoleBytes(&count, previousCount, sizeof(count)) ||
            !CopyConsoleBytes(previousCount, &count, sizeof(count))) return NtAccessViolation;
    }
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->ResumeThread(thread, &count, &error)) return NativeStatus(error);
    return !previousCount || CopyConsoleBytes(previousCount, &count, sizeof(count)) ? 0 : NtAccessViolation;
}

bool CaptureLocalSyncTimeout(const LARGE_INTEGER* timeout, DWORD& milliseconds)
{
    milliseconds = INFINITE;
    if (!timeout) return true;
    GuestKernelContext::WaitDeadline deadline;
    if (!CopyNativeWaitDeadline(timeout, deadline)) return false;
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero())
    {
        milliseconds = 0;
        return true;
    }
    auto rounded = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    if (rounded < remaining) ++rounded;
    constexpr auto MaxFiniteWait = static_cast<std::chrono::milliseconds::rep>(INFINITE - 1);
    milliseconds = static_cast<DWORD>((std::min)(rounded.count(), MaxFiniteWait));
    return true;
}

LONG LocalSyncStatus(BOOL succeeded)
{
    if (succeeded) return 0;
    const DWORD error = ::GetLastError();
    switch (error)
    {
    case ERROR_TIMEOUT: return static_cast<LONG>(WAIT_TIMEOUT);
    case ERROR_NOACCESS: return NtAccessViolation;
    case ERROR_GEN_FAILURE: return NtUnsuccessful;
    default: return error == ERROR_SUCCESS ? NtUnsuccessful : NativeStatus(error);
    }
}

LONG WINAPI GuestRtlWaitOnAddress(volatile void* address, const void* comparison, SIZE_T size,
    const LARGE_INTEGER* timeout)
{
    DWORD milliseconds;
    if (!CaptureLocalSyncTimeout(timeout, milliseconds)) return NtAccessViolation;
    ExitGuestThreadOnShutdown();
    const LONG status = LocalSyncStatus(::WaitOnAddress(address, const_cast<void*>(comparison), size, milliseconds));
    ExitGuestThreadOnShutdown();
    return status;
}

LONG WINAPI GuestRtlSleepConditionVariableCS(PCONDITION_VARIABLE condition, PCRITICAL_SECTION section,
    const LARGE_INTEGER* timeout)
{
    if (!condition || !section) return NtAccessViolation;
    DWORD milliseconds;
    if (!CaptureLocalSyncTimeout(timeout, milliseconds)) return NtAccessViolation;
    return LocalSyncStatus(::SleepConditionVariableCS(condition, section, milliseconds));
}

LONG WINAPI GuestRtlSleepConditionVariableSRW(PCONDITION_VARIABLE condition, PSRWLOCK lock,
    const LARGE_INTEGER* timeout, ULONG flags)
{
    if (!condition || !lock) return NtAccessViolation;
    if (flags & ~CONDITION_VARIABLE_LOCKMODE_SHARED) return NtInvalidParameter;
    DWORD milliseconds;
    if (!CaptureLocalSyncTimeout(timeout, milliseconds)) return NtAccessViolation;
    return LocalSyncStatus(::SleepConditionVariableSRW(condition, lock, milliseconds, flags));
}

LONG WINAPI GuestRtlInitializeCriticalSection(LPCRITICAL_SECTION section)
{
    if (!section) return NtAccessViolation;
    ::InitializeCriticalSection(section);
    return 0;
}

LONG WINAPI GuestRtlInitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION section, DWORD spinCount)
{
    if (!section) return NtAccessViolation;
    return LocalSyncStatus(::InitializeCriticalSectionAndSpinCount(section, spinCount));
}

LONG WINAPI GuestRtlInitializeCriticalSectionEx(LPCRITICAL_SECTION section, DWORD spinCount, DWORD flags)
{
    if (!section) return NtAccessViolation;
    return LocalSyncStatus(::InitializeCriticalSectionEx(section, spinCount, flags));
}

LONG WINAPI GuestRtlEnterCriticalSection(LPCRITICAL_SECTION section)
{
    if (!section) return NtAccessViolation;
    ::EnterCriticalSection(section);
    return 0;
}

LONG WINAPI GuestRtlLeaveCriticalSection(LPCRITICAL_SECTION section)
{
    if (!section) return NtAccessViolation;
    ::LeaveCriticalSection(section);
    return 0;
}

LONG WINAPI GuestRtlDeleteCriticalSection(LPCRITICAL_SECTION section)
{
    if (!section) return NtAccessViolation;
    ::DeleteCriticalSection(section);
    return 0;
}

BOOLEAN WINAPI GuestRtlTryEnterCriticalSection(LPCRITICAL_SECTION section)
{
    return BridgeTryEnterCriticalSection(section) != FALSE;
}

LONG WINAPI GuestRtlRunOnceBeginInitialize(PINIT_ONCE once, ULONG flags, void** context)
{
    if (!once) return NtAccessViolation;
    BOOL pending = FALSE;
    if (::InitOnceBeginInitialize(once, flags, &pending, context))
        return pending ? 0x103L : 0; // STATUS_PENDING
    const LONG status = LocalSyncStatus(FALSE);
    return status == NtInvalidParameter ? NtInvalidParameter2 : status;
}

LONG WINAPI GuestRtlRunOnceComplete(PINIT_ONCE once, ULONG flags, void* context)
{
    if (!once) return NtAccessViolation;
    if (reinterpret_cast<ULONG_PTR>(context) & ((1u << INIT_ONCE_CTX_RESERVED_BITS) - 1))
        return NtInvalidParameter3;
    const LONG status = LocalSyncStatus(::InitOnceComplete(once, flags, context));
    return status == NtInvalidParameter ? NtInvalidParameter2 : status;
}

LONG WINAPI GuestRtlRunOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN callback, void* parameter, void** context)
{
    if (!callback) return NtAccessViolation;
    const LONG begin = GuestRtlRunOnceBeginInitialize(once, 0, context);
    if (begin != 0x103L) return begin;
    if (!callback(once, parameter, context))
    {
        GuestRtlRunOnceComplete(once, INIT_ONCE_INIT_FAILED, nullptr);
        return NtUnsuccessful;
    }
    return GuestRtlRunOnceComplete(once, 0, context ? *context : nullptr);
}

struct GuestTimerBasicInformation
{
    LONGLONG remaining;
    BOOLEAN signaled;
    BYTE reserved[7];
};

struct GuestTimerCoalescingInformation
{
    LONGLONG due;
    GuestKernelContext::WaitableTimerApc::Procedure callback;
    void* argument;
    const void* wakeContext;
    ULONG period;
    ULONG tolerableDelay;
    BOOLEAN* previousState;
};
static_assert(sizeof(GuestTimerBasicInformation) == 16, "TimerBasicInformation x64 ABI");
static_assert(sizeof(GuestTimerCoalescingInformation) == 48, "TimerSetCoalescableTimer x64 ABI");

bool ProbeNativeOutput(void* address, size_t size)
{
    const auto start = reinterpret_cast<ULONG_PTR>(address);
    if (!start || !size || size - 1 > (std::numeric_limits<ULONG_PTR>::max)() - start) return false;
    constexpr size_t PageSize = 4096;
    __try
    {
        auto bytes = static_cast<volatile BYTE*>(address);
        bytes[0] = bytes[0];
        for (size_t offset = PageSize - (start % PageSize); offset < size; offset += PageSize)
            bytes[offset] = bytes[offset];
        bytes[size - 1] = bytes[size - 1];
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

LONG NativeObjectStatus(DWORD error)
{
    switch (error)
    {
    case ERROR_INVALID_FUNCTION: return NtObjectTypeMismatch;
    case ERROR_ALREADY_EXISTS: return NtObjectNameCollision;
    case ERROR_INVALID_NAME:
    case ERROR_FILENAME_EXCED_RANGE: return NtObjectNameInvalid;
    case ERROR_TOO_MANY_OPEN_FILES: return static_cast<LONG>(0xc000011fu);
    default: return NativeStatus(error);
    }
}

LONG CaptureNativeObjectName(const GuestObjectAttributes* attributes, bool opening, std::wstring& name,
    bool& inherit, GuestKernelContext::NativeObjectNameOptions& options)
{
    if (!attributes) return opening ? NtInvalidParameter : 0;
    GuestObjectAttributes captured{};
    if (!CopyConsoleBytes(&captured, attributes, sizeof(captured))) return NtAccessViolation;
    if (captured.length != sizeof(captured)) return NtInvalidParameter;

    constexpr ULONG Inherit = 0x02;
    constexpr ULONG CaseInsensitive = 0x40;
    constexpr ULONG OpenIf = 0x80;
    if (captured.attributes & ~(Inherit | CaseInsensitive | OpenIf)) return NtInvalidParameter;
    if (captured.root || captured.security || captured.qos) return NtNotSupported;
    inherit = (captured.attributes & Inherit) != 0;
    options.ignoreCase = (captured.attributes & CaseInsensitive) != 0;
    options.openIf = (captured.attributes & OpenIf) != 0;
    if (!captured.name) return opening ? NtInvalidParameter : 0;

    GuestUnicodeString unicode{};
    if (!CopyConsoleBytes(&unicode, captured.name, sizeof(unicode))) return NtAccessViolation;
    if (unicode.length > unicode.maximumLength || unicode.length % sizeof(wchar_t)) return NtObjectNameInvalid;
    if (!unicode.length) return opening ? NtObjectNameInvalid : 0;
    if (!unicode.buffer) return NtAccessViolation;

    try
    {
        std::wstring path(unicode.length / sizeof(wchar_t), L'\0');
        if (!CopyConsoleBytes(&path[0], unicode.buffer, unicode.length)) return NtAccessViolation;
        if (path.find(L'\0') != std::wstring::npos) return NtObjectNameInvalid;
        if (path.front() != L'\\') return NtObjectPathSyntaxBad;

        // The guest has a single virtual session (TokenSessionId == 0). Its
        // BaseNamedObjects directory is shared with Win32 named handles.
        for (const wchar_t* prefix : {L"\\BaseNamedObjects\\", L"\\Sessions\\0\\BaseNamedObjects\\"})
        {
            const size_t length = wcslen(prefix);
            if (path.size() < length) continue;
            if (::CompareStringOrdinal(path.c_str(), static_cast<int>(length), prefix,
                static_cast<int>(length), options.ignoreCase) != CSTR_EQUAL) continue;
            name = path.substr(length);
            if (name.empty()) return NtObjectNameInvalid;
            // Let the common registry parse its exact Global and Local prefixes.
            if (options.ignoreCase)
            {
                if (name.size() >= 6 && ::CompareStringOrdinal(name.c_str(), 6, L"Local\\", 6, TRUE) == CSTR_EQUAL)
                    name.replace(0, 6, L"Local\\");
                else if (name.size() >= 7 && ::CompareStringOrdinal(name.c_str(), 7, L"Global\\", 7, TRUE) == CSTR_EQUAL)
                    name.replace(0, 7, L"Global\\");
            }
            return 0;
        }
        return NativeStatus(ERROR_PATH_NOT_FOUND);
    }
    catch (const std::bad_alloc&)
    {
        return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    }
}

template<class Operation>
LONG WithNativeObjectName(HANDLE* output, const GuestObjectAttributes* attributes, bool opening,
    const Operation& operation)
{
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    std::wstring name;
    bool inherit = false;
    GuestKernelContext::NativeObjectNameOptions options;
    const LONG capture = CaptureNativeObjectName(attributes, opening, name, inherit, options);
    if (capture != 0) return capture;
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    DWORD error = ERROR_SUCCESS;
    const HANDLE handle = operation(*kernel, name.empty() ? nullptr : name.c_str(), inherit, options, error);
    if (!handle) return NativeObjectStatus(error);
    if (!CopyConsoleBytes(output, &handle, sizeof(handle)))
    {
        kernel->CloseHandle(handle, nullptr);
        return NtAccessViolation;
    }
    return error == ERROR_ALREADY_EXISTS ? NtObjectNameExists : 0;
}

LONG WINAPI GuestNtCreateTimer(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes, ULONG type)
{
    if (type > 1) return static_cast<LONG>(0xc00000f2u); // STATUS_INVALID_PARAMETER_4
    return WithNativeObjectName(output, attributes, false,
        [access, type](GuestKernelContext& kernel, LPCWSTR name, bool inherit,
            const GuestKernelContext::NativeObjectNameOptions& options, DWORD& error)
        { return kernel.CreateTimerObject(type == 0, name, &error, inherit, access, &options); });
}

LONG WINAPI GuestNtOpenTimer(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes)
{
    return WithNativeObjectName(output, attributes, true,
        [access](GuestKernelContext& kernel, LPCWSTR name, bool inherit,
            const GuestKernelContext::NativeObjectNameOptions& options, DWORD& error)
        { return kernel.OpenTimerObject(access, inherit, name, &error, &options); });
}

LONG SetNativeTimer(HANDLE handle, LONGLONG due, LONG period, ULONG tolerableDelay,
    GuestKernelContext::WaitableTimerApc::Procedure callback, void* parameter, bool resume, BOOLEAN* previousState)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    bool signaled = false;
    DWORD error = ERROR_SUCCESS;
    if (!ArmGuestWaitableTimer(*kernel, handle, due, period, callback, parameter, tolerableDelay,
        error, previousState ? &signaled : nullptr)) return NativeObjectStatus(error);
    // Windows commits the new schedule even if the optional state write faults.
    const BOOLEAN state = signaled;
    if (previousState) CopyConsoleBytes(previousState, &state, sizeof(state));
    return resume ? NtTimerResumeIgnored : 0;
}

LONG WINAPI GuestNtSetTimer(HANDLE handle, const LARGE_INTEGER* dueTime,
    GuestKernelContext::WaitableTimerApc::Procedure callback, void* parameter, BOOLEAN resume, LONG period,
    BOOLEAN* previousState)
{
    if (period < 0) return static_cast<LONG>(0xc00000f4u); // STATUS_INVALID_PARAMETER_6
    LARGE_INTEGER due{};
    if (!dueTime || !CopyConsoleBytes(&due, dueTime, sizeof(due))) return NtAccessViolation;
    return SetNativeTimer(handle, due.QuadPart, period, 0, callback, parameter, resume != FALSE, previousState);
}

LONG WINAPI GuestNtSetTimerEx(HANDLE handle, ULONG informationClass, const void* information, ULONG length)
{
    if (informationClass != 0) return NtInvalidInfoClass;
    if (length != sizeof(GuestTimerCoalescingInformation)) return NtLengthMismatch;
    if (reinterpret_cast<ULONG_PTR>(information) % alignof(ULONG)) return NtDatatypeMisalignment;
    GuestTimerCoalescingInformation captured{};
    if (!information || !CopyConsoleBytes(&captured, information, sizeof(captured))) return NtAccessViolation;
    if (captured.period > static_cast<ULONG>(LONG_MAX)) return static_cast<LONG>(0xc00000f1u); // STATUS_INVALID_PARAMETER_3
    return SetNativeTimer(handle, captured.due, static_cast<LONG>(captured.period), captured.tolerableDelay,
        captured.callback, captured.argument, captured.wakeContext != nullptr, captured.previousState);
}

LONG WINAPI GuestNtCancelTimer(HANDLE handle, BOOLEAN* currentState)
{
    if (currentState && !ProbeNativeOutput(currentState, sizeof(*currentState))) return NtAccessViolation;
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    bool signaled = false;
    DWORD error = ERROR_SUCCESS;
    if (!kernel->CancelTimerObject(handle, &error, currentState ? &signaled : nullptr))
        return NativeObjectStatus(error);
    const BOOLEAN state = signaled;
    return !currentState || CopyConsoleBytes(currentState, &state, sizeof(state)) ? 0 : NtAccessViolation;
}

LONG WINAPI GuestNtQueryTimer(HANDLE handle, ULONG informationClass, void* information, ULONG length, ULONG* returned)
{
    if (informationClass != 0) return NtInvalidInfoClass;
    constexpr ULONG Required = sizeof(GuestTimerBasicInformation);
    if (length != Required) return NtLengthMismatch;
    if (reinterpret_cast<ULONG_PTR>(information) % alignof(ULONG)) return NtDatatypeMisalignment;
    if (!ProbeNativeOutput(information, Required) ||
        (returned && !ProbeNativeOutput(returned, sizeof(*returned)))) return NtAccessViolation;
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    GuestTimerBasicInformation captured{};
    bool signaled = false;
    DWORD error = ERROR_SUCCESS;
    if (!kernel->QueryTimerObject(handle, captured.remaining, signaled, &error)) return NativeObjectStatus(error);
    captured.signaled = signaled;
    if (!CopyConsoleBytes(information, &captured, sizeof(captured)) ||
        (returned && !CopyConsoleBytes(returned, &Required, sizeof(Required)))) return NtAccessViolation;
    return 0;
}

LONG WINAPI GuestNtCreateIoCompletion(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes,
    ULONG concurrency)
{
    return WithNativeObjectName(output, attributes, false,
        [access, concurrency](GuestKernelContext& kernel, LPCWSTR name, bool inherit,
            const GuestKernelContext::NativeObjectNameOptions& options, DWORD& error)
        { return kernel.CreateIoPort(concurrency, &error, name, inherit, access, &options); });
}

LONG WINAPI GuestNtOpenIoCompletion(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes)
{
    return WithNativeObjectName(output, attributes, true,
        [access](GuestKernelContext& kernel, LPCWSTR name, bool inherit,
            const GuestKernelContext::NativeObjectNameOptions& options, DWORD& error)
        { return kernel.OpenIoPort(access, inherit, name, &error, options); });
}

LONG WINAPI GuestNtQueryIoCompletion(HANDLE handle, ULONG informationClass, void* information, ULONG length,
    ULONG* returned)
{
    if (informationClass != 0) return NtInvalidInfoClass;
    constexpr ULONG Required = sizeof(LONG);
    if (length != Required) return NtLengthMismatch;
    if (reinterpret_cast<ULONG_PTR>(information) % alignof(LONG)) return NtDatatypeMisalignment;
    if (!ProbeNativeOutput(information, Required) ||
        (returned && !ProbeNativeOutput(returned, sizeof(*returned)))) return NtAccessViolation;

    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    DWORD error = ERROR_SUCCESS;
    const auto port = kernel->LookupIoPort(handle, &error, GuestKernelContext::IoCompletionQuery, true);
    if (!port) return NativeObjectStatus(error);
    const LONG depth = port->QueryDepth();
    if (!CopyConsoleBytes(information, &depth, sizeof(depth)) ||
        (returned && !CopyConsoleBytes(returned, &Required, sizeof(Required)))) return NtAccessViolation;
    return 0;
}

LONG WINAPI GuestNtSetIoCompletion(HANDLE handle, void* key, void* context, LONG status, ULONG_PTR information)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    DWORD error = ERROR_SUCCESS;
    const auto port = kernel->LookupIoPort(handle, &error, GuestKernelContext::IoCompletionModify, true);
    if (port)
        error = port->Post(GuestIoPacket{information, reinterpret_cast<ULONG_PTR>(key),
            static_cast<LPOVERLAPPED>(context), static_cast<ULONG>(status)});
    return NativeObjectStatus(error);
}

LONG FinishNativeIoCompletionWait(DWORD error)
{
    switch (error)
    {
    case ERROR_SUCCESS: return 0;
    case WAIT_TIMEOUT: return WAIT_TIMEOUT;
    case WAIT_IO_COMPLETION:
        DispatchGuestApcs(BridgeGetCurrentThreadId());
        return WAIT_IO_COMPLETION;
    case ERROR_ABANDONED_WAIT_0: return WAIT_ABANDONED_0;
    case ERROR_OPERATION_ABORTED:
        ExitGuestThreadOnShutdown();
        return static_cast<LONG>(0xc0000120u);
    default: return NativeObjectStatus(error);
    }
}

LONG WINAPI GuestNtRemoveIoCompletion(HANDLE port, void** key, void** context, GuestIoStatus* io,
    const LARGE_INTEGER* timeout)
{
    ExitGuestThreadOnShutdown();
    GuestKernelContext::WaitDeadline deadline;
    if (!CopyNativeWaitDeadline(timeout, deadline) || !ProbeNativeOutput(key, sizeof(*key)) ||
        !ProbeNativeOutput(context, sizeof(*context)) || !ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;

    GuestIoPacket packet{};
    ULONG removed = 0;
    const DWORD error = DequeueGuestIo(port, &packet, 1, removed, deadline, false, true);
    if (!removed) return FinishNativeIoCompletionWait(error);
    void* const completionKey = reinterpret_cast<void*>(packet.key);
    void* const completionContext = packet.overlapped;
    const GuestIoStatus result{static_cast<LONG_PTR>(PublishGuestIoPacket(packet)), packet.information};
    if (!CopyConsoleBytes(key, &completionKey, sizeof(completionKey)) ||
        !CopyConsoleBytes(context, &completionContext, sizeof(completionContext)) ||
        !CopyConsoleBytes(io, &result, sizeof(result))) return NtAccessViolation;
    return 0;
}

struct GuestIoCompletionEntry
{
    ULONG_PTR key;
    void* context;
    GuestIoStatus io;
};
static_assert(sizeof(GuestIoCompletionEntry) == 32, "FILE_IO_COMPLETION_INFORMATION x64 ABI");

LONG WINAPI GuestNtRemoveIoCompletionEx(HANDLE port, GuestIoCompletionEntry* output, ULONG capacity,
    ULONG* returned, const LARGE_INTEGER* timeout, BOOLEAN alertable)
{
    ExitGuestThreadOnShutdown();
    if (!capacity) return NtInvalidParameter;
    if (reinterpret_cast<ULONG_PTR>(output) % alignof(GuestIoCompletionEntry)) return NtDatatypeMisalignment;
    GuestKernelContext::WaitDeadline deadline;
    if (!CopyNativeWaitDeadline(timeout, deadline) ||
        !ProbeNativeOutput(output, static_cast<size_t>(capacity) * sizeof(*output)) ||
        !ProbeNativeOutput(returned, sizeof(*returned))) return NtAccessViolation;

    constexpr ULONG Batch = GuestIoCompletionPort::MaximumBatch;
    ULONG total = 0;
    DWORD error = ERROR_SUCCESS;
    while (total < capacity)
    {
        GuestIoPacket packets[Batch]{};
        ULONG removed = 0;
        error = DequeueGuestIo(port, packets, (std::min)(capacity - total, Batch), removed,
            total ? IoCompletionDeadline(0) : deadline, !total && alertable, true);
        if (!removed) break;
        GuestIoCompletionEntry entries[Batch]{};
        for (ULONG index = 0; index < removed; ++index)
        {
            const auto& packet = packets[index];
            entries[index] = {packet.key, packet.overlapped,
                {static_cast<LONG_PTR>(PublishGuestIoPacket(packet)), packet.information}};
        }
        if (!CopyConsoleBytes(output + total, entries, removed * sizeof(*entries))) return NtAccessViolation;
        total += removed;
    }
    if (!CopyConsoleBytes(returned, &total, sizeof(total))) return NtAccessViolation;
    return total ? 0 : FinishNativeIoCompletionWait(error);
}

void NativeIoResult(GuestIoStatus* output,LONG status,ULONG_PTR information=0){if(output){GuestIoStatus result{status,information};CopyConsoleBytes(output,&result,sizeof(result));}}
ULONG WINAPI GuestEventRegister(const GUID* id,void*,void*,ULONGLONG* handle){
    if(!id||!handle)return ERROR_INVALID_PARAMETER;
    GUID copy{};
    if(!CopyConsoleBytes(&copy,id,sizeof(copy)))return ERROR_NOACCESS;
    auto kernel=CurrentGuestKernelContext();
    if (!kernel) return ERROR_INVALID_HANDLE;
    ULONGLONG token = 0;
    const ULONG status = kernel->RegisterTraceProvider(copy, &token);
    if (!CopyConsoleBytes(handle, &token, sizeof(token)))
    {
        if (!status) kernel->UnregisterTraceProvider(token);
        return ERROR_NOACCESS;
    }
    return status;
}
ULONG WINAPI GuestEventUnregister(ULONGLONG handle){auto kernel=CurrentGuestKernelContext();return kernel?kernel->UnregisterTraceProvider(handle):ERROR_INVALID_HANDLE;}
ULONG WINAPI GuestEventWriteTransfer(ULONGLONG handle,const void* descriptor,const GUID*,const GUID*,ULONG count,const void* data){
    if(!descriptor||(count&&!data))return ERROR_INVALID_PARAMETER;auto kernel=CurrentGuestKernelContext();return kernel?kernel->WriteTraceEvent(handle):ERROR_INVALID_HANDLE;
}
// Guest providers have no active trace controller. Never forward guest
// callbacks, logger handles or event payloads to a host tracing session.
struct GuestTraceGuid { const GUID* id; HANDLE registration; };
ULONG WINAPI GuestRegisterTrace(void* callback, void* context, const GUID* id, ULONG count,
    GuestTraceGuid* entries, const void*, const void*, ULONGLONG* output)
{
    if (!callback || !output || (count && !entries)) return ERROR_INVALID_PARAMETER;
    ULONGLONG token = 0;
    ULONG status = GuestEventRegister(id, callback, context, &token);
    if (status) return status;
    static std::atomic<ULONGLONG> nextClass{0x723000000000ull};
    for (ULONG i = 0; i < count; ++i)
    {
        const auto value = nextClass.fetch_add(1);
        if (!CopyConsoleBytes(&entries[i].registration, &value, sizeof(value)))
        { status = ERROR_NOACCESS; break; }
    }
    if (!status && !CopyConsoleBytes(output, &token, sizeof(token))) status = ERROR_NOACCESS;
    if (status) GuestEventUnregister(token);
    return status;
}
ULONGLONG WINAPI GuestTraceLogger(void*) { SetGuestLastError(ERROR_INVALID_HANDLE); return ~0ULL; }
ULONG WINAPI GuestTraceFlags(ULONGLONG) { SetGuestLastError(ERROR_INVALID_HANDLE); return 0; }
BYTE WINAPI GuestTraceLevel(ULONGLONG) { SetGuestLastError(ERROR_INVALID_HANDLE); return 0; }
ULONG __cdecl GuestTraceMessage(ULONGLONG, ULONG, const GUID*, USHORT, ...) { return ERROR_INVALID_HANDLE; }
ULONG WINAPI GuestTraceMessageVa(ULONGLONG, ULONG, const GUID*, USHORT, va_list) { return ERROR_INVALID_HANDLE; }
BOOLEAN WINAPI GuestEventEnabled(ULONGLONG, const void*) { return FALSE; }
BOOLEAN WINAPI GuestProviderEnabled(ULONGLONG, BYTE, ULONGLONG) { return FALSE; }
ULONG WINAPI GuestEventWrite(ULONGLONG h, const void* desc, ULONG count, const void* data)
{
    return GuestEventWriteTransfer(h, desc, nullptr, nullptr, count, data);
}
ULONG WINAPI GuestEventString(ULONGLONG h, BYTE, ULONGLONG, LPCWSTR message)
{
    return GuestEventWrite(h, message, 0, nullptr);
}
ULONG WINAPI GuestEventWriteEx(ULONGLONG h, const void* desc, ULONGLONG, ULONG,
    const GUID* activity, const GUID* related, ULONG count, const void* data)
{
    return GuestEventWriteTransfer(h, desc, activity, related, count, data);
}
ULONG WINAPI GuestEventActivity(ULONG control, GUID* value)
{
    if (!value || control < 1 || control > 5) return ERROR_INVALID_PARAMETER;
    GUID next{};
    if ((control == 2 || control == 4) && !CopyConsoleBytes(&next, value, sizeof(next)))
        return ERROR_NOACCESS;
    if (control == 3 || control == 5)
    {
        const HRESULT hr = ::CoCreateGuid(&next);
        if (FAILED(hr)) return HRESULT_CODE(hr);
    }
    const GUID result = control == 3 ? next : g_guestActivity;
    if (control != 2 && !CopyConsoleBytes(value, &result, sizeof(result))) return ERROR_NOACCESS;
    if (control == 2 || control == 4 || control == 5) g_guestActivity = next;
    return ERROR_SUCCESS;
}
ULONG WINAPI GuestEventSetInformation(ULONGLONG handle,ULONG kind,void* information,ULONG length){
    if(length>65535||(!information&&length))return ERROR_INVALID_PARAMETER;std::vector<BYTE> copy(length);
    if(length&&!CopyConsoleBytes(copy.data(),information,length))return ERROR_NOACCESS;
    auto kernel=CurrentGuestKernelContext();return kernel?kernel->SetTraceInformation(handle,kind,copy.data(),length):ERROR_INVALID_HANDLE;
}
BOOL WINAPI GuestRevertToSelf(){SetGuestLastError(0);return TRUE;} // Guest identity is never impersonated into the host.
BOOL WINAPI GuestGetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR descriptor,PSID* owner,LPBOOL defaulted){
    if(!descriptor||!owner||!defaulted){SetGuestLastError(ERROR_INVALID_PARAMETER);return FALSE;}
    struct Header{BYTE revision,reserved;WORD control;} header{};
    if(!CopyConsoleBytes(&header,descriptor,sizeof(header))||header.revision!=1){SetGuestLastError(ERROR_INVALID_SECURITY_DESCR);return FALSE;}
    PSID sid=nullptr;
    if(header.control&0x8000u){DWORD offset=0;if(!CopyConsoleBytes(&offset,static_cast<BYTE*>(descriptor)+4,4)){SetGuestLastError(ERROR_INVALID_SECURITY_DESCR);return FALSE;}if(offset)sid=static_cast<BYTE*>(descriptor)+offset;}
    else {SECURITY_DESCRIPTOR absolute{};if(!CopyConsoleBytes(&absolute,descriptor,sizeof(absolute))){SetGuestLastError(ERROR_INVALID_SECURITY_DESCR);return FALSE;}sid=absolute.Owner;}
    *owner=sid;*defaulted=(header.control&1)!=0;SetGuestLastError(0);return TRUE;
}
struct PreserveNativeLastError
{
    const DWORD saved = BridgeGetLastError();
    ~PreserveNativeLastError() { SetGuestLastError(saved); }
};

constexpr size_t MaximumEnvironmentCharacters = 512u * 1024u;
constexpr LONG NtVariableNotFound = static_cast<LONG>(0xc0000100u);
constexpr LONG NtBufferTooSmall = static_cast<LONG>(0xc0000023u);

ProcessEnvironment* NativeProcessEnvironment()
{
    const auto loader = CurrentGuestModuleLoader();
    return loader ? &loader->Environment() : nullptr;
}

LONG CaptureEnvironmentBlock(const wchar_t* input, size_t capacity, ProcessEnvironment& environment)
{
    std::vector<std::wstring> entries;
    std::wstring entry;
    for (size_t offset = 0; offset < capacity; ++offset)
    {
        wchar_t value = 0;
        if (!CopyConsoleBytes(&value, input + offset, sizeof(value))) return NtAccessViolation;
        if (value) entry.push_back(value);
        else if (entry.empty())
        {
            environment.Initialize(entries);
            return 0;
        }
        else
        {
            entries.push_back(std::move(entry));
            entry.clear();
        }
    }
    return NtInvalidParameter;
}

LONG CaptureNativeWideText(const wchar_t* input, size_t count, std::wstring& text)
{
    if (count > MaximumEnvironmentCharacters) return NtInvalidParameter;
    text.resize(count);
    if (count && (!input || !CopyConsoleBytes(&text[0], input, count * sizeof(wchar_t)))) return NtAccessViolation;
    return 0;
}

LONG CaptureNativeWideText(const GuestUnicodeString* input, std::wstring& text)
{
    GuestUnicodeString captured{};
    if (!input) return NtInvalidParameter;
    if (!CopyConsoleBytes(&captured, input, sizeof(captured))) return NtAccessViolation;
    if (captured.length > captured.maximumLength || captured.length % sizeof(wchar_t)) return NtInvalidParameter;
    return CaptureNativeWideText(captured.buffer, captured.length / sizeof(wchar_t), text);
}

LONG ReadNativeEnvironmentValue(const wchar_t* block, const std::wstring& name, std::wstring& value)
{
    if (name.empty() || name.find(L'\0') != std::wstring::npos) return NtVariableNotFound;
    ProcessEnvironment temporary;
    auto* environment = NativeProcessEnvironment();
    if (block)
    {
        const LONG status = CaptureEnvironmentBlock(block, MaximumEnvironmentCharacters, temporary);
        if (status) return status;
        environment = &temporary;
    }
    return environment && environment->Get(name, &value) ? 0 : NtVariableNotFound;
}

LONG ReturnNativeEnvironmentBlock(ProcessEnvironment& environment, const std::vector<wchar_t>& contents,
    wchar_t** output)
{
    if (contents.size() > MaximumEnvironmentCharacters) return NtInvalidParameter;
    auto* block = environment.AllocateNativeBlock(contents);
    if (!block) return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    if (CopyConsoleBytes(output, &block, sizeof(block))) return 0;
    environment.FreeNativeBlock(block);
    return NtAccessViolation;
}

LONG NTAPI GuestRtlCreateEnvironment(BOOLEAN inherit, wchar_t** output)
{
    const auto environment = NativeProcessEnvironment();
    if (!environment) return NtInvalidHandle;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    try
    {
        const auto contents = inherit ? environment->Block() : std::vector<wchar_t>(2, L'\0');
        return ReturnNativeEnvironmentBlock(*environment, contents, output);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlCreateEnvironmentEx(const wchar_t* source, wchar_t** output, ULONG flags)
{
    constexpr ULONG Empty = 4;
    if (flags & ~Empty) return NtNotSupported;
    if ((flags & Empty) || !source) return GuestRtlCreateEnvironment((flags & Empty) == 0, output);
    const auto environment = NativeProcessEnvironment();
    if (!environment) return NtInvalidHandle;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    try
    {
        ProcessEnvironment temporary;
        const LONG status = CaptureEnvironmentBlock(source, MaximumEnvironmentCharacters, temporary);
        return status ? status : ReturnNativeEnvironmentBlock(*environment, temporary.Block(), output);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlDestroyEnvironment(wchar_t* block)
{
    const auto environment = NativeProcessEnvironment();
    return !block || (environment && environment->FreeNativeBlock(block)) ? 0 : NtInvalidParameter;
}

LONG NTAPI GuestRtlQueryEnvironmentVariable(const wchar_t* block, const wchar_t* name, SIZE_T nameLength,
    wchar_t* output, SIZE_T capacity, SIZE_T* returned)
{
    if (!returned) return NtInvalidParameter;
    try
    {
        std::wstring key, value;
        LONG status = CaptureNativeWideText(name, nameLength, key);
        if (status) return status;
        status = ReadNativeEnvironmentValue(block, key, value);
        SIZE_T length = value.size();
        if (!status && length >= capacity)
        {
            status = NtBufferTooSmall;
            ++length;
            constexpr wchar_t empty = 0;
            if (capacity && (!output || !CopyConsoleBytes(output, &empty, sizeof(empty)))) return NtAccessViolation;
        }
        if (!CopyConsoleBytes(returned, &length, sizeof(length))) return NtAccessViolation;
        if (status) return status;
        const SIZE_T copied = (std::min)(capacity, length + 1);
        return (!copied || (output && CopyConsoleBytes(output, value.c_str(), copied * sizeof(wchar_t))))
            ? 0 : NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlQueryEnvironmentVariableU(const wchar_t* block, const GuestUnicodeString* name,
    GuestUnicodeString* output)
{
    if (!output) return NtInvalidParameter;
    try
    {
        GuestUnicodeString result{};
        if (!CopyConsoleBytes(&result, output, sizeof(result))) return NtAccessViolation;
        std::wstring key, value;
        LONG status = CaptureNativeWideText(name, key);
        if (status) return status;
        status = ReadNativeEnvironmentValue(block, key, value);
        const size_t bytes = value.size() * sizeof(wchar_t);
        if (bytes > USHRT_MAX) return NtInvalidParameter;
        result.length = static_cast<USHORT>(bytes);
        if (!status && bytes + sizeof(wchar_t) > result.maximumLength)
        {
            status = NtBufferTooSmall;
            constexpr wchar_t empty = 0;
            if (result.maximumLength >= sizeof(wchar_t) &&
                (!result.buffer || !CopyConsoleBytes(result.buffer, &empty, sizeof(empty)))) return NtAccessViolation;
        }
        if (!status)
        {
            const size_t capacity = result.maximumLength - result.maximumLength % sizeof(wchar_t);
            const size_t copied = (std::min)(capacity, bytes + sizeof(wchar_t));
            if (copied && (!result.buffer || !CopyConsoleBytes(result.buffer, value.c_str(), copied)))
                return NtAccessViolation;
        }
        return CopyConsoleBytes(output, &result, sizeof(result)) ? status : NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG SetNativeEnvironmentVariable(wchar_t** block, const std::wstring& name, const wchar_t* value)
{
    auto* current = NativeProcessEnvironment();
    if (!current) return NtInvalidHandle;
    wchar_t* original = nullptr;
    ProcessEnvironment temporary;
    auto* selected = current;
    if (block)
    {
        if (!ProbeNativeOutput(block, sizeof(*block)) || !CopyConsoleBytes(&original, block, sizeof(original)))
            return NtAccessViolation;
        if (original)
        {
            if (!current->OwnsNativeBlock(original)) return NtInvalidParameter;
            const LONG status = CaptureEnvironmentBlock(original, MaximumEnvironmentCharacters, temporary);
            if (status) return status;
        }
        selected = &temporary;
    }
    const DWORD error = selected->Set(name.c_str(), value, true);
    if (error) return error == ERROR_ENVVAR_NOT_FOUND ? NtVariableNotFound : NativeStatus(error);
    if (!block) return 0;
    const auto contents = temporary.Block();
    if (contents.size() > MaximumEnvironmentCharacters) return NtInvalidParameter;
    auto* replacement = current->AllocateNativeBlock(contents);
    if (!replacement) return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    if (!CopyConsoleBytes(block, &replacement, sizeof(replacement)))
    {
        current->FreeNativeBlock(replacement);
        return NtAccessViolation;
    }
    if (original) current->FreeNativeBlock(original);
    return 0;
}

LONG NTAPI GuestRtlSetEnvironmentVariable(wchar_t** block, const GuestUnicodeString* name,
    const GuestUnicodeString* value)
{
    try
    {
        std::wstring key, data;
        const LONG nameStatus = CaptureNativeWideText(name, key);
        if (nameStatus) return nameStatus;
        const LONG valueStatus = value ? CaptureNativeWideText(value, data) : 0;
        if (valueStatus) return valueStatus;
        if (key.find(L'\0') != std::wstring::npos || data.find(L'\0') != std::wstring::npos) return NtInvalidParameter;
        return SetNativeEnvironmentVariable(block, key, value ? data.c_str() : nullptr);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlSetEnvironmentVar(wchar_t** block, const wchar_t* name, SIZE_T nameLength,
    const wchar_t* value, SIZE_T valueLength)
{
    try
    {
        std::wstring key, data;
        const LONG nameStatus = CaptureNativeWideText(name, nameLength, key);
        if (nameStatus) return nameStatus;
        const LONG valueStatus = CaptureNativeWideText(value, valueLength, data);
        if (valueStatus) return valueStatus;
        if (key.find(L'\0') != std::wstring::npos || data.find(L'\0') != std::wstring::npos) return NtInvalidParameter;
        return SetNativeEnvironmentVariable(block, key, value ? data.c_str() : nullptr);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlSetEnvironmentStrings(const wchar_t* block, SIZE_T bytes)
{
    const auto environment = NativeProcessEnvironment();
    if (!environment) return NtInvalidHandle;
    if (!block || !bytes || bytes % sizeof(wchar_t) || bytes / sizeof(wchar_t) > MaximumEnvironmentCharacters)
        return NtInvalidParameter;
    try { return CaptureEnvironmentBlock(block, bytes / sizeof(wchar_t), *environment); }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlExpandEnvironmentStrings(const wchar_t* block, const wchar_t* source, SIZE_T sourceLength,
    wchar_t* output, SIZE_T capacity, SIZE_T* returned)
{
    try
    {
        std::wstring text;
        LONG status = CaptureNativeWideText(source, sourceLength, text);
        if (status) return status;
        ProcessEnvironment temporary;
        auto* environment = NativeProcessEnvironment();
        if (block)
        {
            status = CaptureEnvironmentBlock(block, MaximumEnvironmentCharacters, temporary);
            if (status) return status;
            environment = &temporary;
        }
        if (!environment) return NtInvalidHandle;
        const auto expanded = environment->Expand(text);
        const SIZE_T required = expanded.size() + 1;
        if (returned && !CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
        if (!output || capacity < required) return NtBufferTooSmall;
        return CopyConsoleBytes(output, expanded.c_str(), required * sizeof(wchar_t)) ? 0 : NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlExpandEnvironmentStringsU(const wchar_t* block, const GuestUnicodeString* source,
    GuestUnicodeString* output, ULONG* returned)
{
    if (!source || !output) return NtInvalidParameter;
    GuestUnicodeString input{}, result{};
    if (!CopyConsoleBytes(&input, source, sizeof(input)) || !CopyConsoleBytes(&result, output, sizeof(result)))
        return NtAccessViolation;
    if (input.length > input.maximumLength || input.length % sizeof(wchar_t)) return NtInvalidParameter;
    SIZE_T required = 0;
    const LONG status = GuestRtlExpandEnvironmentStrings(block, input.buffer, input.length / sizeof(wchar_t),
        result.buffer, result.maximumLength / sizeof(wchar_t), &required);
    if (required > ULONG_MAX / sizeof(wchar_t)) return NtInvalidParameter;
    const ULONG bytes = static_cast<ULONG>(required * sizeof(wchar_t));
    if (returned && !CopyConsoleBytes(returned, &bytes, sizeof(bytes))) return NtAccessViolation;
    if (status) return status;
    result.length = static_cast<USHORT>(bytes - sizeof(wchar_t));
    return CopyConsoleBytes(output, &result, sizeof(result)) ? 0 : NtAccessViolation;
}

ULONG NTAPI GuestRtlGetCurrentDirectoryU(ULONG capacity, wchar_t* output)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return 0;
    try
    {
        const auto path = storage->CurrentDirectory();
        const ULONG bytes = static_cast<ULONG>(path.size() * sizeof(wchar_t));
        const ULONG required = bytes + sizeof(wchar_t);
        if (capacity < required) return required;
        return output && CopyConsoleBytes(output, path.c_str(), required) ? bytes : 0;
    }
    catch (const std::bad_alloc&) { return 0; }
}

LONG NTAPI GuestRtlSetCurrentDirectoryU(const GuestUnicodeString* input)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    try
    {
        std::wstring path;
        const LONG status = CaptureNativeWideText(input, path);
        if (status) return status;
        if (path.find(L'\0') != std::wstring::npos) return NtObjectNameInvalid;
        DWORD error = ERROR_SUCCESS;
        return storage->SetCurrentDirectory(path.c_str(), &error) ? 0 : NativeObjectStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

struct GuestThreadAttribute
{
    ULONG_PTR attribute;
    SIZE_T size;
    void* value;
    SIZE_T* returned;
};
static_assert(sizeof(GuestThreadAttribute) == 32, "PS_ATTRIBUTE x64 ABI");

LONG CreateNativeGuestThread(HANDLE process, DWORD access, LPTHREAD_START_ROUTINE entry, void* argument,
    bool suspended, bool inherit, HANDLE* output, GuestClientId* clientId, SIZE_T* clientIdLength)
{
    const auto kernel = CurrentGuestKernelContext();
    const auto runtime = CurrentGuestRuntime();
    if (!kernel || !runtime || !kernel->IsCurrentProcessHandle(process, PROCESS_CREATE_THREAD))
        return NtInvalidHandle;
    if (!entry || (suspended && !output)) return NtInvalidParameter;
    if ((output && !ProbeNativeOutput(output, sizeof(*output))) ||
        (clientId && !ProbeNativeOutput(clientId, sizeof(*clientId))) ||
        (clientIdLength && !ProbeNativeOutput(clientIdLength, sizeof(*clientIdLength))))
        return NtAccessViolation;
    DWORD error = ERROR_SUCCESS, id = 0;
    const HANDLE thread = runtime->LaunchThread(0, entry, argument, suspended ? CREATE_SUSPENDED : 0,
        &id, &error, inherit, access);
    if (!thread)
        return error == ERROR_OPERATION_ABORTED ? static_cast<LONG>(0xc0000120u) : NativeStatus(error);
    const GuestClientId identity{reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(BridgeGetCurrentProcessId())),
        reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(id))};
    constexpr SIZE_T IdentitySize = sizeof(identity);
    const bool copied = (!clientId || CopyConsoleBytes(clientId, &identity, sizeof(identity))) &&
        (!clientIdLength || CopyConsoleBytes(clientIdLength, &IdentitySize, sizeof(IdentitySize))) &&
        (!output || CopyConsoleBytes(output, &thread, sizeof(thread)));
    if (!copied && suspended) kernel->TerminateGuestThread(thread, ERROR_OPERATION_ABORTED, nullptr, false);
    if (!copied || !output) kernel->CloseHandle(thread, nullptr);
    return copied ? 0 : NtAccessViolation;
}

LONG NTAPI GuestNtCreateThreadEx(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes,
    HANDLE process, LPTHREAD_START_ROUTINE entry, void* argument, ULONG flags, SIZE_T zeroBits,
    SIZE_T stackCommit, SIZE_T stackReserve, const void* attributeList)
{
    const PreserveNativeLastError preserve;
    constexpr ULONG Suspended = 1, Inherit = 2;
    if (!output) return NtInvalidParameter;
    if ((flags & ~Suspended) || zeroBits || stackCommit || stackReserve) return NtNotSupported;
    bool inherit = false;
    if (attributes)
    {
        GuestObjectAttributes object{};
        if (!CopyConsoleBytes(&object, attributes, sizeof(object))) return NtAccessViolation;
        if (object.length != sizeof(object)) return NtInvalidParameter;
        if (object.root || object.name || object.security || object.qos || (object.attributes & ~Inherit))
            return NtNotSupported;
        inherit = (object.attributes & Inherit) != 0;
    }
    GuestThreadAttribute attr{};
    if (attributeList)
    {
        SIZE_T totalLength = 0;
        if (!CopyConsoleBytes(&totalLength, attributeList, sizeof(totalLength))) return NtAccessViolation;
        if (totalLength != sizeof(totalLength))
        {
            if (totalLength != sizeof(totalLength) + sizeof(attr)) return NtNotSupported;
            if (!CopyConsoleBytes(&attr, static_cast<const BYTE*>(attributeList) + sizeof(totalLength), sizeof(attr)))
                return NtAccessViolation;
            constexpr ULONG_PTR ClientIdAttribute = 0x10003;
            if (attr.attribute != ClientIdAttribute) return NtNotSupported;
            if (attr.size != sizeof(GuestClientId) || !attr.value) return NtInvalidParameter;
        }
    }
    return CreateNativeGuestThread(process, access, entry, argument, (flags & Suspended) != 0,
        inherit, output, static_cast<GuestClientId*>(attr.value), attr.returned);
}

LONG NTAPI GuestRtlCreateUserThread(HANDLE process, void* security, BOOLEAN suspend, ULONG zeroBits,
    SIZE_T stackReserve, SIZE_T stackCommit, LPTHREAD_START_ROUTINE entry, void* argument,
    HANDLE* output, GuestClientId* clientId)
{
    const PreserveNativeLastError preserve;
    if (security || zeroBits || stackReserve || stackCommit) return NtNotSupported;
    return CreateNativeGuestThread(process, THREAD_ALL_ACCESS, entry, argument,
        suspend != FALSE, false, output, clientId, nullptr);
}

LONG NTAPI GuestNtSuspendThread(HANDLE thread, ULONG* previousCount)
{
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    if (previousCount && !ProbeNativeOutput(previousCount, sizeof(*previousCount))) return NtAccessViolation;
    DWORD count = 0, error = ERROR_SUCCESS;
    if (!kernel->SuspendStartingThread(thread, &count, &error))
        return error == ERROR_SIGNAL_REFUSED ? static_cast<LONG>(0xc000004au) : NativeStatus(error);
    return !previousCount || CopyConsoleBytes(previousCount, &count, sizeof(count)) ? 0 : NtAccessViolation;
}

LONG NTAPI GuestNtTerminateThread(HANDLE thread, LONG status)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    return kernel && kernel->TerminateGuestThread(thread ? thread : BridgeGetCurrentThread(),
        static_cast<DWORD>(status), &error) ? 0 : NativeStatus(error);
}

void NTAPI GuestRtlExitUserThread(LONG status)
{
    BridgeExitThread(static_cast<DWORD>(status));
}

DWORD NativeSectionHandleAccess(DWORD access)
{
    if (access & (MAXIMUM_ALLOWED | GENERIC_ALL)) access |= SECTION_ALL_ACCESS;
    if (access & GENERIC_READ) access |= STANDARD_RIGHTS_READ | SECTION_QUERY | SECTION_MAP_READ;
    if (access & GENERIC_WRITE) access |= STANDARD_RIGHTS_WRITE | SECTION_MAP_WRITE;
    if (access & GENERIC_EXECUTE) access |= STANDARD_RIGHTS_EXECUTE | SECTION_MAP_EXECUTE;
    if (access & SECTION_MAP_EXECUTE) access |= FILE_MAP_EXECUTE;
    return access & ~(MAXIMUM_ALLOWED | GENERIC_ALL | GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE);
}

LONG NTAPI GuestNtCreateSection(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes,
    const LARGE_INTEGER* maximumSize, ULONG protection, ULONG allocationAttributes, HANDLE file)
{
    const PreserveNativeLastError preserve;
    if ((allocationAttributes & ~(SEC_COMMIT | SEC_FILE)) || (protection & ~0xffu)) return NtNotSupported;
    if ((allocationAttributes & SEC_FILE) && !file) return NtInvalidParameter;
    if (file == INVALID_HANDLE_VALUE) return NtInvalidHandle;
    LARGE_INTEGER captured{};
    if (maximumSize && !CopyConsoleBytes(&captured, maximumSize, sizeof(captured))) return NtAccessViolation;
    if (captured.QuadPart < 0 || (!file && !captured.QuadPart)) return NtInvalidParameter;
    try
    {
        return WithNativeObjectName(output, attributes, false,
            [&](GuestKernelContext&, LPCWSTR name, bool inherit,
                const GuestKernelContext::NativeObjectNameOptions& options, DWORD& error)
            {
                SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, inherit};
                const auto section = CreateGuestFileMapping(file ? file : INVALID_HANDLE_VALUE, &security,
                    protection | SEC_COMMIT, static_cast<DWORD>(captured.HighPart), captured.LowPart,
                    name, NativeSectionHandleAccess(access), options.openIf);
                error = BridgeGetLastError();
                return section;
            });
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtOpenSection(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes)
{
    const PreserveNativeLastError preserve;
    try
    {
        return WithNativeObjectName(output, attributes, true,
            [&](GuestKernelContext&, LPCWSTR name, bool inherit,
                const GuestKernelContext::NativeObjectNameOptions&, DWORD& error)
            {
                const auto section = OpenGuestFileMapping(NativeSectionHandleAccess(access), inherit, name);
                error = BridgeGetLastError();
                return section;
            });
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

bool OwnNativeMemoryProcess(HANDLE process, DWORD access)
{
    if (process == BridgeGetCurrentProcess()) return true;
    const auto kernel = CurrentGuestKernelContext();
    DWORD id = 0;
    return kernel && kernel->GetCompletionId(process, true, &id, nullptr, access) &&
        id == BridgeGetCurrentProcessId();
}

LONG NativeSectionStatus(DWORD error)
{
    if (error == ERROR_MAPPED_ALIGNMENT) return static_cast<LONG>(0xc0000220u);
    if (error == ERROR_INVALID_ADDRESS) return static_cast<LONG>(0xc0000019u);
    if (error == ERROR_FILE_INVALID) return static_cast<LONG>(0xc000011eu);
    return NativeObjectStatus(error);
}

LONG NTAPI GuestNtMapViewOfSection(HANDLE section, HANDLE process, void** base, ULONG_PTR zeroBits,
    SIZE_T commitSize, LARGE_INTEGER* sectionOffset, SIZE_T* viewSize, ULONG inheritDisposition,
    ULONG allocationType, ULONG protection)
{
    const PreserveNativeLastError preserve;
    if (!OwnNativeMemoryProcess(process, PROCESS_VM_OPERATION)) return NtInvalidHandle;
    if (!ProbeNativeOutput(base, sizeof(*base)) || !ProbeNativeOutput(viewSize, sizeof(*viewSize)) ||
        (sectionOffset && !ProbeNativeOutput(sectionOffset, sizeof(*sectionOffset)))) return NtAccessViolation;
    if (inheritDisposition != 1 && inheritDisposition != 2) return NtInvalidParameter;
    void* requestedAddress = nullptr;
    SIZE_T size = 0;
    LARGE_INTEGER offset{};
    if (!CopyConsoleBytes(&requestedAddress, base, sizeof(requestedAddress)) ||
        !CopyConsoleBytes(&size, viewSize, sizeof(size)) ||
        (sectionOffset && !CopyConsoleBytes(&offset, sectionOffset, sizeof(offset)))) return NtAccessViolation;
    if (requestedAddress || zeroBits || allocationType) return NtNotSupported;
    if (offset.QuadPart < 0) return NtInvalidParameter;
    DWORD mapAccess = 0;
    switch (protection)
    {
    case PAGE_READONLY: mapAccess = FILE_MAP_READ; break;
    case PAGE_READWRITE: mapAccess = FILE_MAP_WRITE; break;
    case PAGE_WRITECOPY: mapAccess = FILE_MAP_COPY; break;
    case PAGE_EXECUTE_READ: mapAccess = FILE_MAP_EXECUTE | FILE_MAP_READ; break;
    case PAGE_EXECUTE_READWRITE: mapAccess = FILE_MAP_EXECUTE | FILE_MAP_WRITE; break;
    case PAGE_EXECUTE_WRITECOPY: mapAccess = FILE_MAP_EXECUTE | FILE_MAP_COPY; break;
    default: return NtNotSupported;
    }
    const auto kernel = CurrentGuestKernelContext();
    const auto mapping = kernel ? std::static_pointer_cast<GuestFileMapping>(kernel->LookupFileMappingHandle(section, nullptr))
                                : nullptr;
    if (!mapping) return NtInvalidHandle;
    if (mapping->protection & SEC_RESERVE) return NtNotSupported;
    SYSTEM_INFO system{};
    BridgeGetSystemInfo(&system);
    const DWORD granularity = system.dwAllocationGranularity ? system.dwAllocationGranularity : 65536u;
    offset.QuadPart -= offset.QuadPart % granularity;
    if (static_cast<ULONGLONG>(offset.QuadPart) >= mapping->size) return NtInvalidParameter;
    const SIZE_T remaining = mapping->size - static_cast<SIZE_T>(offset.QuadPart);
    if (!size) size = remaining;
    if (size > remaining || commitSize > size) return NtInvalidParameter;
    const SIZE_T pageSize = system.dwPageSize ? system.dwPageSize : 4096u;
    const SIZE_T padding = (pageSize - size % pageSize) % pageSize;
    if (padding > (std::numeric_limits<SIZE_T>::max)() - size) return NtInvalidParameter;
    const SIZE_T mappedExtent = size + padding;
    try
    {
        void* address = BridgeMapViewOfFile(section, mapAccess, static_cast<DWORD>(offset.HighPart),
            offset.LowPart, size);
        if (!address) return NativeSectionStatus(BridgeGetLastError());
        if (CopyConsoleBytes(viewSize, &mappedExtent, sizeof(mappedExtent)) &&
            (!sectionOffset || CopyConsoleBytes(sectionOffset, &offset, sizeof(offset))) &&
            CopyConsoleBytes(base, &address, sizeof(address))) return 0;
        UnmapGuestFileView(address, false);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtUnmapViewOfSection(HANDLE process, void* address)
{
    const PreserveNativeLastError preserve;
    if (!OwnNativeMemoryProcess(process, PROCESS_VM_OPERATION)) return NtInvalidHandle;
    return UnmapGuestFileView(address, true) ? 0 : NativeSectionStatus(BridgeGetLastError());
}

LONG NTAPI GuestNtQuerySection(HANDLE section, ULONG kind, void* output, SIZE_T length, SIZE_T* returned)
{
    if (kind != 0) return NtInvalidInfoClass;
    struct BasicSection { void* base; ULONG attributes; LARGE_INTEGER size; };
    static_assert(sizeof(BasicSection) == 24, "SECTION_BASIC_INFORMATION x64 ABI");
    constexpr SIZE_T Required = sizeof(BasicSection);
    if (length < Required) return NtLengthMismatch;
    const auto kernel = CurrentGuestKernelContext();
    DWORD access = 0;
    const auto mapping = kernel ? std::static_pointer_cast<GuestFileMapping>(
        kernel->LookupFileMappingHandle(section, &access)) : nullptr;
    if (!mapping) return NtInvalidHandle;
    if (!(access & SECTION_QUERY)) return static_cast<LONG>(0xc0000022u);
    BasicSection info{};
    info.attributes = mapping->protection & ~0xffu;
    if (mapping->backing) info.attributes |= SEC_FILE;
    if (!(info.attributes & (SEC_COMMIT | SEC_RESERVE))) info.attributes |= SEC_COMMIT;
    info.size.QuadPart = static_cast<LONGLONG>(mapping->size);
    if (!output || !CopyConsoleBytes(output, &info, Required) ||
        (returned && !CopyConsoleBytes(returned, &Required, sizeof(Required)))) return NtAccessViolation;
    return 0;
}

LONG CaptureNativeMemoryRange(void** base, SIZE_T* size, void*& address, SIZE_T& bytes)
{
    if (!ProbeNativeOutput(base, sizeof(*base)) || !ProbeNativeOutput(size, sizeof(*size)) ||
        !CopyConsoleBytes(&address, base, sizeof(address)) || !CopyConsoleBytes(&bytes, size, sizeof(bytes)))
        return NtAccessViolation;
    return 0;
}

LONG ReturnNativeMemoryRange(void** base, SIZE_T* size, void* address, SIZE_T bytes)
{
    return CopyConsoleBytes(base, &address, sizeof(address)) &&
        CopyConsoleBytes(size, &bytes, sizeof(bytes)) ? 0 : NtAccessViolation;
}

LONG NTAPI GuestNtAllocateVirtualMemory(HANDLE process, void** base, ULONG_PTR zeroBits, SIZE_T* size,
    ULONG allocationType, ULONG protection)
{
    const PreserveNativeLastError preserve;
    if (!OwnNativeMemoryProcess(process, PROCESS_VM_OPERATION)) return NtInvalidHandle;
    if (zeroBits) return NtNotSupported;
    void* address = nullptr;
    SIZE_T bytes = 0;
    const LONG captured = CaptureNativeMemoryRange(base, size, address, bytes);
    if (captured) return captured;

    SYSTEM_INFO system{};
    BridgeGetSystemInfo(&system);
    const bool reserve = !address || (allocationType & MEM_RESERVE);
    const auto alignment = reserve ? system.dwAllocationGranularity : system.dwPageSize;
    if (!RoundGuestMemoryRange(address, bytes, alignment, system.dwPageSize, address, bytes))
        return NtInvalidParameter;
    void* allocation = BridgeVirtualAlloc(address, bytes, allocationType, protection);
    if (!allocation) return NativeSectionStatus(BridgeGetLastError());
    const LONG status = ReturnNativeMemoryRange(base, size, allocation, bytes);
    if (status && reserve) BridgeVirtualFree(allocation, 0, MEM_RELEASE);
    return status;
}

LONG NTAPI GuestNtFreeVirtualMemory(HANDLE process, void** base, SIZE_T* size, ULONG freeType)
{
    const PreserveNativeLastError preserve;
    if (!OwnNativeMemoryProcess(process, PROCESS_VM_OPERATION)) return NtInvalidHandle;
    void* address = nullptr;
    SIZE_T bytes = 0;
    const LONG captured = CaptureNativeMemoryRange(base, size, address, bytes);
    if (captured) return captured;
    if (!address || (freeType != MEM_RELEASE && freeType != MEM_DECOMMIT) ||
        (freeType == MEM_RELEASE && bytes)) return NtInvalidParameter;

    SYSTEM_INFO system{};
    BridgeGetSystemInfo(&system);
    if (bytes && !RoundGuestMemoryRange(address, bytes, system.dwPageSize, system.dwPageSize, address, bytes))
        return NtInvalidParameter;
    SIZE_T extent = 0;
    if (!FreeGuestVirtualMemory(address, bytes, freeType, &extent))
        return NativeSectionStatus(BridgeGetLastError());
    return ReturnNativeMemoryRange(base, size, address, extent);
}

LONG NTAPI GuestNtProtectVirtualMemory(HANDLE process, void** base, SIZE_T* size,
    ULONG protection, ULONG* oldProtection)
{
    const PreserveNativeLastError preserve;
    if (!OwnNativeMemoryProcess(process, PROCESS_VM_OPERATION)) return NtInvalidHandle;
    if (!ProbeNativeOutput(oldProtection, sizeof(*oldProtection))) return NtAccessViolation;
    void* address = nullptr;
    SIZE_T bytes = 0;
    const LONG captured = CaptureNativeMemoryRange(base, size, address, bytes);
    if (captured) return captured;

    SYSTEM_INFO system{};
    BridgeGetSystemInfo(&system);
    if (!address || !RoundGuestMemoryRange(address, bytes, system.dwPageSize, system.dwPageSize, address, bytes))
        return NtInvalidParameter;
    const auto kernel = CurrentGuestKernelContext();
    std::lock_guard<std::mutex> guard(g_guestVirtualMemoryLock);
    if (FindGuestVirtualReservation(kernel, reinterpret_cast<ULONG_PTR>(address), bytes) == g_guestVirtualMemory.end())
        return static_cast<LONG>(0xc0000019u);
    DWORD previous = 0;
    if (!BridgeVirtualProtect(address, bytes, protection, &previous)) return NativeSectionStatus(BridgeGetLastError());
    return !CopyConsoleBytes(oldProtection, &previous, sizeof(previous)) ? NtAccessViolation :
        ReturnNativeMemoryRange(base, size, address, bytes);
}

bool ReadGuestMemoryBasicInformation(void* address, MEMORY_BASIC_INFORMATION& result)
{
    const auto kernel = CurrentGuestKernelContext();
    const auto value = reinterpret_cast<ULONG_PTR>(address);
    {
        std::lock_guard<std::mutex> guard(g_guestVirtualMemoryLock);
        if (FindGuestVirtualReservation(kernel, value, 1) != g_guestVirtualMemory.end())
            return ::VirtualQuery(address, &result, sizeof(result)) != 0;
    }
    {
        std::lock_guard<std::mutex> guard(g_fileMappingsLock);
        const auto found = std::find_if(g_fileMappingViews.begin(), g_fileMappingViews.end(), [=](const auto& entry)
        {
            const auto start = reinterpret_cast<ULONG_PTR>(entry.first);
            return entry.second.owner == kernel && value >= start && value - start < entry.second.size;
        });
        if (found != g_fileMappingViews.end()) return ::VirtualQuery(address, &result, sizeof(result)) != 0;
    }
    const ULONG_PTR image = reinterpret_cast<ULONG_PTR>(CurrentGuestImageBase());
    HMODULE module = nullptr;
    if (image && value >= image && value - image < CurrentGuestImageSize())
        module = reinterpret_cast<HMODULE>(image);
    else if (const auto loader = CurrentGuestModuleLoader())
        loader->GetModuleHandleFromAddress(value, &module, nullptr, false, false);
    if (!module || !::VirtualQuery(address, &result, sizeof(result)) || result.AllocationBase != module) return false;
    result.Type = MEM_IMAGE;
    return true;
}

LONG NTAPI GuestNtQueryVirtualMemory(HANDLE process, void* address, ULONG kind, void* output,
    SIZE_T length, SIZE_T* returned)
{
    if (!OwnNativeMemoryProcess(process, PROCESS_QUERY_INFORMATION)) return NtInvalidHandle;
    if (kind != 0) return NtInvalidInfoClass;
    constexpr SIZE_T Required = sizeof(MEMORY_BASIC_INFORMATION);
    if (length < Required) return NtLengthMismatch;
    MEMORY_BASIC_INFORMATION result{};
    if (!ReadGuestMemoryBasicInformation(address, result)) return static_cast<LONG>(0xc0000019u);
    if (!output || !CopyConsoleBytes(output, &result, Required) ||
        (returned && !CopyConsoleBytes(returned, &Required, sizeof(Required)))) return NtAccessViolation;
    return 0;
}


LONG NativeLoaderStatus(DWORD error, bool ordinal = false)
{
    switch (error)
    {
    case ERROR_PROC_NOT_FOUND: return static_cast<LONG>(ordinal ? 0xc0000138u : 0xc0000139u);
    case ERROR_BAD_EXE_FORMAT: return static_cast<LONG>(0xc000007bu);
    case ERROR_DLL_INIT_FAILED: return static_cast<LONG>(0xc0000142u);
    default: return NativeStatus(error);
    }
}

LONG CaptureNativeModuleName(const GuestUnicodeString* input, std::wstring& name)
{
    if (!input) return NtInvalidParameter;
    GuestUnicodeString string{};
    if (!CopyConsoleBytes(&string, input, sizeof(string))) return NtAccessViolation;
    if (string.length > string.maximumLength || string.length % sizeof(wchar_t)) return NtInvalidParameter;
    name.resize(string.length / sizeof(wchar_t));
    if (!name.empty() &&
        (!string.buffer || !CopyConsoleBytes(&name[0], string.buffer, string.length))) return NtAccessViolation;
    if (name.find(L'\0') != std::wstring::npos) return NtInvalidParameter;
    if (name.compare(0, 4, L"\\??\\") == 0) name.erase(0, 4);
    return 0;
}

LONG WINAPI GuestLdrLoadDll(LPCWSTR searchPath, const ULONG* dllCharacteristics,
    const GuestUnicodeString* name, HMODULE* output)
{
    const PreserveNativeLastError preserve;
    if (!output) return NtInvalidParameter;
    HMODULE module = nullptr;
    if (!ProbeNativeOutput(output, sizeof(module))) return NtAccessViolation;
    try
    {
        std::wstring library, directories;
        const LONG status = CaptureNativeModuleName(name, library);
        if (status) return status;
        if (searchPath)
        {
            for (size_t index = 0; index < 32768; ++index)
            {
                wchar_t ch = 0;
                if (!CopyConsoleBytes(&ch, searchPath + index, sizeof(ch))) return NtAccessViolation;
                if (!ch) break;
                directories.push_back(ch);
            }
            if (directories.size() == 32768) return NtInvalidParameter;
        }
        ULONG characteristics = 0;
        if (dllCharacteristics && !CopyConsoleBytes(&characteristics, dllCharacteristics, sizeof(characteristics)))
            return NtAccessViolation;
        if (characteristics & ~IMAGE_FILE_EXECUTABLE_IMAGE) return NtNotSupported;
        const DWORD flags = characteristics ? DONT_RESOLVE_DLL_REFERENCES : 0;
        module = LoadGuestLibrary(library.c_str(), nullptr, flags, searchPath ? directories.c_str() : nullptr);
        if (!module) return NativeLoaderStatus(BridgeGetLastError());
        if (CopyConsoleBytes(output, &module, sizeof(module))) return 0;
        BridgeFreeLibrary(module);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG WINAPI GuestLdrGetDllHandleEx(ULONG flags, LPCWSTR, const ULONG*,
    const GuestUnicodeString* name, HMODULE* output)
{
    const PreserveNativeLastError preserve;
    constexpr ULONG Unchanged = 1, Pin = 2;
    HMODULE module = nullptr;
    if (output && !ProbeNativeOutput(output, sizeof(module))) return NtAccessViolation;
    if ((flags & ~7u) || (flags & (Unchanged | Pin)) == (Unchanged | Pin) ||
        (!output && !(flags & Pin))) return NtInvalidParameter;
    try
    {
        std::wstring library;
        const LONG status = CaptureNativeModuleName(name, library);
        if (status) return status;
        module = LookupGuestModuleByName(library.c_str(), !(flags & Unchanged), (flags & Pin) != 0);
        if (!module) return NativeLoaderStatus(BridgeGetLastError());
        if (!output || CopyConsoleBytes(output, &module, sizeof(module))) return 0;
        if (!(flags & (Unchanged | Pin))) BridgeFreeLibrary(module);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG WINAPI GuestLdrGetDllHandle(LPCWSTR searchPath, const ULONG* characteristics,
    const GuestUnicodeString* name, HMODULE* output)
{
    return GuestLdrGetDllHandleEx(1, searchPath, characteristics, name, output);
}

LONG WINAPI GuestLdrAddRefDll(ULONG flags, HMODULE module)
{
    if (flags & ~1u) return NtInvalidParameter;
    if (FindBridgeSystemModule(module) || IsGuestMainModule(module)) return 0;
    const auto loader = CurrentGuestModuleLoader();
    DWORD error = ERROR_MOD_NOT_FOUND;
    return loader && loader->AddReference(module, (flags & 1u) != 0, &error) ? 0 : NativeLoaderStatus(error);
}

LONG WINAPI GuestLdrUnloadDll(HMODULE module)
{
    const PreserveNativeLastError preserve;
    return BridgeFreeLibrary(module) ? 0 : NativeLoaderStatus(BridgeGetLastError());
}

LONG WINAPI GuestLdrDisableThreadCalloutsForDll(HMODULE module)
{
    const PreserveNativeLastError preserve;
    if (FindBridgeSystemModule(module)) return 0;
    return BridgeDisableThreadLibraryCalls(module) ? 0 : NativeLoaderStatus(BridgeGetLastError());
}

struct GuestAnsiString { USHORT length, maximumLength; const char* buffer; };

// NT counted strings use byte counts even for UTF-16. See ReactOS
// sdk/lib/rtl/unicode.c for exact-fit and empty-source behavior.
template<class String, class Char>
LONG NTAPI GuestInitCountedEx(String* out, const Char* source)
{
    if (!out) return NtInvalidParameter;
    if (!source) { *out = {}; return 0; }
    const size_t count = std::char_traits<Char>::length(source);
    if (count >= 65535 / sizeof(Char)) return static_cast<LONG>(0xc0000106u);
    *out = {static_cast<USHORT>(count * sizeof(Char)),
        static_cast<USHORT>((count + 1) * sizeof(Char)), const_cast<Char*>(source)};
    return 0;
}

void NTAPI GuestInitAnsi(GuestAnsiString* out, const char* source)
{
    if (out && GuestInitCountedEx(out, source) != 0) *out = {65534, 65535, source};
}

template<class String>
LONG WriteGuestCounted(String* out, const void* source, size_t bytes, bool append)
{
    if (!out) return NtInvalidParameter;
    if (append && !bytes) return 0;
    const size_t start = append ? out->length : 0;
    if (append && (start > out->maximumLength || bytes > out->maximumLength - start))
        return NtBufferTooSmall;
    if (!append && bytes > out->maximumLength) bytes = out->maximumLength;
    auto dest = static_cast<BYTE*>(const_cast<void*>(static_cast<const void*>(out->buffer)));
    if (bytes && (!dest || !source)) return NtInvalidParameter;
    if (bytes) memmove(dest + start, source, bytes);
    out->length = static_cast<USHORT>(start + bytes);
    if (sizeof(*out->buffer) == 2 && dest && out->maximumLength - out->length >= 2)
        memset(dest + out->length, 0, 2);
    return 0;
}

template<class String>
void NTAPI GuestCopyCounted(String* out, const String* source)
{
    if (!source) { if (out) out->length = 0; return; }
    WriteGuestCounted(out, source->buffer, source->length, false);
}

template<class String>
LONG NTAPI GuestAppendCounted(String* out, const String* source)
{
    return source ? WriteGuestCounted(out, source->buffer, source->length, true) : NtInvalidParameter;
}

template<class String, class Char>
LONG NTAPI GuestAppendTerminated(String* out, const Char* source)
{
    return source ? WriteGuestCounted(out, source,
        std::char_traits<Char>::length(source) * sizeof(Char), true) : 0;
}
static_assert(sizeof(GuestAnsiString) == 16, "ANSI_STRING x64 ABI");

LONG WINAPI GuestLdrGetProcedureAddress(HMODULE module, const GuestAnsiString* name,
    ULONG ordinal, FARPROC* output)
{
    const PreserveNativeLastError preserve;
    if (!output) return NtInvalidParameter;
    FARPROC procedure = nullptr;
    if (!CopyConsoleBytes(output, &procedure, sizeof(procedure))) return NtAccessViolation;
    if (!name && !ordinal) return NtInvalidParameter;
    try
    {
        std::string symbol;
        LPCSTR requested = nullptr;
        if (name)
        {
            GuestAnsiString string{};
            if (!CopyConsoleBytes(&string, name, sizeof(string))) return NtAccessViolation;
            if (!string.length || string.length > string.maximumLength) return NtInvalidParameter;
            symbol.resize(string.length);
            if (!string.buffer || !CopyConsoleBytes(&symbol[0], string.buffer, string.length)) return NtAccessViolation;
            if (symbol.find('\0') != std::string::npos) return NtInvalidParameter;
            requested = symbol.c_str();
        }
        else
        {
            if (ordinal > 0xffffu) return NativeLoaderStatus(ERROR_PROC_NOT_FOUND, true);
            requested = reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(ordinal));
        }
        procedure = BridgeGetProcAddress(module, requested);
        if (!procedure) return NativeLoaderStatus(BridgeGetLastError(), !name);
        return CopyConsoleBytes(output, &procedure, sizeof(procedure)) ? 0 : NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG WINAPI GuestNtClose(HANDLE handle)
{
    const PreserveNativeLastError preserve;
    const auto registry = CurrentGuestRegistryContext();
    if (registry && registry->CloseKey(reinterpret_cast<HKEY>(handle), nullptr)) return 0;
    if (BridgeCloseHandle(handle)) return 0;
    const DWORD error = BridgeGetLastError();
    DWORD flags = 0;
    if (error == ERROR_INVALID_HANDLE && BridgeGetHandleInformation(handle, &flags) &&
        (flags & GuestKernelContext::HandleProtectFromClose)) return static_cast<LONG>(0xc0000235u);
    return NativeStatus(error);
}

struct GuestObjectHandleFlags
{
    BOOLEAN inherit;
    BOOLEAN protectFromClose;
};
static_assert(sizeof(GuestObjectHandleFlags) == 2, "OBJECT_HANDLE_FLAG_INFORMATION ABI");

constexpr ULONG GuestObjectBasicInformation = 0;
constexpr ULONG GuestObjectNameInformation = 1;
constexpr ULONG GuestObjectTypeInformation = 2;
constexpr ULONG GuestObjectHandleFlagInformation = 4;

LONG WriteGuestObjectInformation(void* output, ULONG length, ULONG* returned,
    const void* information, ULONG required)
{
    if (returned && !CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
    if (length < required) return NtLengthMismatch;
    return output && CopyConsoleBytes(output, information, required) ? 0 : NtAccessViolation;
}

LONG WriteGuestObjectString(void* output, ULONG length, ULONG* returned, const std::wstring& name, bool type)
{
    struct ObjectTypeHeader { GuestUnicodeString name; ULONG reserved[22]; };
    static_assert(sizeof(ObjectTypeHeader) == 104, "OBJECT_TYPE_INFORMATION x64 ABI");
    const ULONG prefix = static_cast<ULONG>(type ? sizeof(ObjectTypeHeader) : sizeof(GuestUnicodeString));
    const size_t bytes = name.size() * sizeof(wchar_t);
    if (bytes > USHRT_MAX - sizeof(wchar_t)) return NtObjectNameInvalid;
    const auto stringSpace = name.empty() ? 0u : static_cast<ULONG>(bytes + sizeof(wchar_t));
    const ULONG required = prefix + stringSpace;
    if (returned && !CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
    if (length < required) return NtLengthMismatch;
    if (!output) return NtAccessViolation;
    ObjectTypeHeader info{};
    auto* buffer = static_cast<BYTE*>(output) + prefix;
    if (stringSpace) info.name = {static_cast<USHORT>(bytes), static_cast<USHORT>(stringSpace),
        reinterpret_cast<wchar_t*>(buffer)};
    if (!CopyConsoleBytes(output, &info, prefix) ||
        (stringSpace && !CopyConsoleBytes(buffer, name.c_str(), stringSpace))) return NtAccessViolation;
    return 0;
}

LONG NTAPI GuestNtQueryObject(HANDLE handle, ULONG kind, void* output, ULONG length, ULONG* returned)
{
    const PreserveNativeLastError preserve;
    if (kind != GuestObjectHandleFlagInformation && kind != GuestObjectBasicInformation &&
        kind != GuestObjectTypeInformation && kind != GuestObjectNameInformation) return NtInvalidInfoClass;
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel) return NtInvalidHandle;
    DWORD flags = 0;
    const bool process = handle == BridgeGetCurrentProcess();
    const bool thread = handle == BridgeGetCurrentThread();
    if (!process && !thread && !BridgeGetHandleInformation(handle, &flags))
        return NativeStatus(BridgeGetLastError());
    if (kind == GuestObjectHandleFlagInformation)
    {
        const GuestObjectHandleFlags info{static_cast<BOOLEAN>((flags & GuestKernelContext::HandleInherit) != 0),
            static_cast<BOOLEAN>((flags & GuestKernelContext::HandleProtectFromClose) != 0)};
        return WriteGuestObjectInformation(output, length, returned, &info, sizeof(info));
    }

    try
    {
        LPCWSTR type = nullptr;
        DWORD access = 0, count = 0;
        const auto storage = CurrentGuestStorageContext();
        const bool file = storage && storage->GetFileGrantedAccess(handle, &access, nullptr, &count);
        if (file) type = L"File";
        else if (process || thread)
        {
            type = process ? L"Process" : L"Thread";
            access = process ? PROCESS_ALL_ACCESS : THREAD_ALL_ACCESS;
        }
        else if (const DWORD pipeAccess = kernel->Pipes().DataAccess(handle))
        {
            type = L"File";
            access = pipeAccess == GENERIC_READ ? FILE_GENERIC_READ : FILE_GENERIC_WRITE;
        }
        else if (kernel->Console().Owns(handle)) type = L"File";
        else if (!kernel->DescribeHandle(handle, type, access, count)) return NtInvalidHandle;

        if (kind == GuestObjectTypeInformation) return WriteGuestObjectString(output, length, returned, type, true);
        if (kind == GuestObjectNameInformation)
        {
            if (!file) return NtNotSupported;
            std::wstring path;
            DWORD error = ERROR_SUCCESS;
            if (!storage->GetFilePath(handle, &path, &error)) return NativeStatus(error);
            FormatGuestVolumeDevicePath(path);
            return WriteGuestObjectString(output, length, returned, path, false);
        }
        // Pool charges and pointer references are host implementation details.
        struct BasicObject { ULONG attributes, access, handles, references, reserved[10]; };
        static_assert(sizeof(BasicObject) == 56, "OBJECT_BASIC_INFORMATION x64 ABI");
        const ULONG attributes = ((flags & GuestKernelContext::HandleInherit) ? 2u : 0u) |
            ((flags & GuestKernelContext::HandleProtectFromClose) ? 1u : 0u);
        const BasicObject info{attributes, access, count, 0, {}};
        return WriteGuestObjectInformation(output, length, returned, &info, sizeof(info));
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtSetInformationObject(HANDLE handle, ULONG kind, const void* input, ULONG length)
{
    const PreserveNativeLastError preserve;
    if (kind != GuestObjectHandleFlagInformation) return NtInvalidInfoClass;
    if (length != sizeof(GuestObjectHandleFlags)) return NtLengthMismatch;
    GuestObjectHandleFlags flags{};
    if (!input || !CopyConsoleBytes(&flags, input, sizeof(flags))) return NtAccessViolation;
    constexpr DWORD Mask = GuestKernelContext::HandleInherit | GuestKernelContext::HandleProtectFromClose;
    const DWORD value = (flags.inherit ? GuestKernelContext::HandleInherit : 0) |
        (flags.protectFromClose ? GuestKernelContext::HandleProtectFromClose : 0);
    return BridgeSetHandleInformation(handle, Mask, value) ? 0 : NativeStatus(BridgeGetLastError());
}

LONG NTAPI GuestNtDuplicateObject(HANDLE sourceProcess, HANDLE source, HANDLE targetProcess, HANDLE* output,
    DWORD access, ULONG attributes, ULONG options)
{
    const PreserveNativeLastError preserve;
    constexpr ULONG CloseSource = 1, SameAccess = 2, SameAttributes = 4, Inherit = 2;
    if ((options & ~(CloseSource | SameAccess | SameAttributes)) || (attributes & ~Inherit))
        return NtInvalidParameter;
    const auto kernel = CurrentGuestKernelContext();
    if (!kernel || !kernel->IsCurrentProcessHandle(sourceProcess, PROCESS_DUP_HANDLE)) return NtInvalidHandle;
    if (!targetProcess && (options & CloseSource)) return GuestNtClose(source);
    if (!output || !ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    if (!kernel->IsCurrentProcessHandle(targetProcess, PROCESS_DUP_HANDLE)) return NtNotSupported;
    DWORD flags = (attributes & Inherit) ? GuestKernelContext::HandleInherit : 0;
    if ((options & SameAttributes) && source != BridgeGetCurrentProcess() && source != BridgeGetCurrentThread() &&
        !BridgeGetHandleInformation(source, &flags)) return NativeStatus(BridgeGetLastError());
    if (!(options & SameAccess) && kernel->LookupFileMappingHandle(source, nullptr))
        access = NativeSectionHandleAccess(access);
    HANDLE duplicate = nullptr;
    if (!BridgeDuplicateHandle(sourceProcess, source, targetProcess, &duplicate, access,
        (flags & GuestKernelContext::HandleInherit) != 0, options & (CloseSource | SameAccess)))
        return NativeStatus(BridgeGetLastError());
    if ((flags & GuestKernelContext::HandleProtectFromClose) &&
        !BridgeSetHandleInformation(duplicate, GuestKernelContext::HandleProtectFromClose, flags))
    {
        const DWORD error = BridgeGetLastError();
        BridgeCloseHandle(duplicate);
        return NativeStatus(error);
    }
    if (CopyConsoleBytes(output, &duplicate, sizeof(duplicate))) return 0;
    BridgeSetHandleInformation(duplicate, GuestKernelContext::HandleProtectFromClose, 0);
    BridgeCloseHandle(duplicate);
    return NtAccessViolation;
}

LONG NativeRegistryStatus(DWORD error)
{
    if (error == ERROR_KEY_DELETED) return static_cast<LONG>(0xc000017cu);
    if (error == ERROR_NO_MORE_ITEMS) return static_cast<LONG>(0x8000001au);
    return NativeStatus(error);
}

LONG CaptureRegistryString(const GuestUnicodeString* input, std::wstring& value)
{
    if (!input) return NtInvalidParameter;
    GuestUnicodeString name{};
    if (!CopyConsoleBytes(&name, input, sizeof(name))) return NtAccessViolation;
    if (name.length > name.maximumLength || name.length % sizeof(wchar_t)) return NtInvalidParameter;
    value.resize(name.length / sizeof(wchar_t));
    if (name.length && (!name.buffer || !CopyConsoleBytes(&value[0], name.buffer, name.length)))
        return NtAccessViolation;
    return value.find(L'\0') == std::wstring::npos ? 0 : NtObjectNameInvalid;
}

LONG CaptureRegistryKey(const GuestObjectAttributes* attributes, HKEY& parent, std::wstring& path, bool create)
{
    if (!attributes) return NtInvalidParameter;
    GuestObjectAttributes captured{};
    if (!CopyConsoleBytes(&captured, attributes, sizeof(captured))) return NtAccessViolation;
    if (captured.length != sizeof(captured)) return NtInvalidParameter;
    if (create && captured.security) return NtNotSupported;
    const LONG status = CaptureRegistryString(captured.name, path);
    if (status) return status;
    if (captured.root)
    {
        if (!path.empty() && path.front() == L'\\') return NtObjectPathSyntaxBad;
        parent = reinterpret_cast<HKEY>(captured.root);
        return 0;
    }
    struct Root { LPCWSTR prefix; HKEY key; };
    const Root roots[] = {{L"\\Registry\\Machine", HKEY_LOCAL_MACHINE}, {L"\\Registry\\User", HKEY_USERS}};
    for (const auto& root : roots)
    {
        const size_t prefixLength = std::wcslen(root.prefix);
        if (_wcsnicmp(path.c_str(), root.prefix, prefixLength) != 0) continue;
        if (path.size() > prefixLength && path[prefixLength] != L'\\') continue;
        parent = root.key;
        path.erase(0, (std::min)(path.size(), prefixLength + 1));
        return 0;
    }
    return NtObjectPathSyntaxBad;
}

LONG OpenNativeRegistryKey(HANDLE* output, REGSAM access, const GuestObjectAttributes* attributes,
    bool create, ULONG* disposition)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    if (!output) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output)) ||
        (disposition && !ProbeNativeOutput(disposition, sizeof(*disposition)))) return NtAccessViolation;
    try
    {
        HKEY parent = nullptr;
        std::wstring path;
        const LONG status = CaptureRegistryKey(attributes, parent, path, create);
        if (status) return status;
        HKEY key = nullptr;
        DWORD error = ERROR_SUCCESS;
        DWORD created = 0;
        const bool opened = create
            ? registry->CreateKey(parent, path.c_str(), access, &key, &created, &error, true)
            : registry->OpenKey(parent, path.c_str(), access, &key, &error, true);
        if (!opened) return NativeRegistryStatus(error);
        if ((!disposition || CopyConsoleBytes(disposition, &created, sizeof(created))) &&
            CopyConsoleBytes(output, &key, sizeof(key))) return 0;
        registry->CloseKey(key, nullptr);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtNotifyChangeMultipleKeys(HANDLE handle, ULONG count, const GuestObjectAttributes* secondary,
    HANDLE event, GuestNativeIoApc apc, void* context, GuestIoStatus* io, ULONG filter, BOOLEAN subtree,
    void*, ULONG, BOOLEAN asynchronous)
{
    constexpr ULONG changes = REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_ATTRIBUTES |
        REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_SECURITY;
    constexpr ULONG threadAgnostic = 0x10000000u;
    static constexpr LONG pending = 0x103;
    static constexpr LONG notifyCleanup = 0x10b;
    static constexpr LONG notifyEnumDir = 0x10c;
    const bool independent = (filter & threadAgnostic) != 0;
    if (count > 1 || (count && !secondary) || (filter & ~(changes | threadAgnostic)) ||
        (independent && (!asynchronous || !event || apc)))
        return NtInvalidParameter;
    if (!ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;

    const auto registry = CurrentGuestRegistryContext();
    const auto kernel = CurrentGuestKernelContext();
    if (!registry || !kernel) return NtInvalidHandle;

    struct TemporaryHandles
    {
        GuestKernelContext& kernel;
        GuestRegistryContext& registry;
        HANDLE event = nullptr;
        HKEY key = nullptr;
        ~TemporaryHandles()
        {
            if (key) registry.CloseKey(key, nullptr);
            if (event) kernel.CloseHandle(event, nullptr);
        }
    } temporary{*kernel, *registry};

    try
    {
        if (count)
        {
            HANDLE opened = nullptr;
            const LONG status = OpenNativeRegistryKey(&opened, KEY_NOTIFY, secondary, false, nullptr);
            if (status) return status;
            temporary.key = static_cast<HKEY>(opened);
        }
        DWORD error = ERROR_SUCCESS;
        if (!asynchronous)
        {
            temporary.event = kernel->CreateEvent(true, false, nullptr, &error);
            if (!temporary.event) return NativeStatus(error);
            event = temporary.event;
        }
        GuestKernelContext::IoEvent signal;
        if (event && !kernel->CaptureIoEvent(event, signal, &error)) return NativeStatus(error);

        LONG syncStatus = notifyCleanup;
        LONG* syncResult = asynchronous ? nullptr : &syncStatus;
        const DWORD guestThread = BridgeGetCurrentThreadId();
        const DWORD ownerThread = independent ? 0 : ::GetCurrentThreadId();
        ULONGLONG registration = 0;
        if (!registry->NotifyChange(static_cast<HKEY>(handle), subtree != FALSE, filter & changes, signal,
            BridgeGetCurrentProcessId(), ownerThread, registration, &error,
            [io, apc, context, guestThread, syncResult, independent](GuestRegistryContext::NotificationResult state)
            {
                using Result = GuestRegistryContext::NotificationResult;
                if (independent) return;
                if (state == Result::Pending)
                {
                    if (!syncResult) NativeIoResult(io, pending);
                    return;
                }
                const LONG status = state == Result::Cleanup ? notifyCleanup : notifyEnumDir;
                const GuestIoStatus result{status, 0};
                if (syncResult) *syncResult = status;
                if (!CopyConsoleBytes(io, &result, sizeof(result)) || syncResult || !apc) return;
                GuestIoCompletion completion{};
                completion.nativeProcedure = apc;
                completion.nativeContext = context;
                completion.statusBlock = io;
                QueueGuestIoCompletion(guestThread, completion);
            }, temporary.key)) return NativeRegistryStatus(error);

        if (asynchronous) return registration ? pending : 0;
        struct PendingWatch
        {
            GuestRegistryContext& registry;
            ULONGLONG id;
            ~PendingWatch() { if (id) registry.CancelNotification(id); }
        } watch{*registry, registration};
        const DWORD wait = kernel->WaitForSingleObject(event, INFINITE, &error);
        return wait == WAIT_OBJECT_0 ? syncStatus :
            (error == ERROR_OPERATION_ABORTED ? static_cast<LONG>(0xc0000120u) : NativeStatus(error));
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtNotifyChangeKey(HANDLE key, HANDLE event, GuestNativeIoApc apc, void* context,
    GuestIoStatus* io, ULONG filter, BOOLEAN subtree, void* buffer, ULONG size, BOOLEAN asynchronous)
{
    return GuestNtNotifyChangeMultipleKeys(key, 0, nullptr, event, apc, context, io,
        filter, subtree, buffer, size, asynchronous);
}

LONG NTAPI GuestNtOpenKeyEx(HANDLE* output, REGSAM access, const GuestObjectAttributes* attributes, ULONG options)
{
    if (options) return NtNotSupported;
    return OpenNativeRegistryKey(output, access, attributes, false, nullptr);
}

LONG NTAPI GuestNtOpenKey(HANDLE* output, REGSAM access, const GuestObjectAttributes* attributes)
{
    return GuestNtOpenKeyEx(output, access, attributes, 0);
}

LONG NTAPI GuestNtCreateKey(HANDLE* output, REGSAM access, const GuestObjectAttributes* attributes,
    ULONG, const GuestUnicodeString* keyClass, ULONG options, ULONG* disposition)
{
    if (options != REG_OPTION_NON_VOLATILE) return NtNotSupported;
    if (keyClass)
    {
        GuestUnicodeString captured{};
        if (!CopyConsoleBytes(&captured, keyClass, sizeof(captured))) return NtAccessViolation;
        if (captured.length) return NtNotSupported;
    }
    return OpenNativeRegistryKey(output, access, attributes, true, disposition);
}

LONG NTAPI GuestNtDeleteKey(HKEY key)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        DWORD error = ERROR_SUCCESS;
        return registry->DeleteOpenKey(key, &error) ? 0 : NativeRegistryStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtFlushKey(HKEY key)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        DWORD error = ERROR_SUCCESS;
        return registry->FlushKey(key, &error) ? 0 : NativeRegistryStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtRenameKey(HKEY key, const GuestUnicodeString* newName)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        std::wstring name;
        const LONG captured = CaptureRegistryString(newName, name);
        if (captured) return captured;
        DWORD error = ERROR_SUCCESS;
        if (registry->RenameKey(key, nullptr, name.c_str(), &error)) return 0;
        if (error == ERROR_ALREADY_EXISTS) return NtObjectNameCollision;
        return NativeRegistryStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtSetValueKey(HKEY key, const GuestUnicodeString* name, ULONG, ULONG type,
    const void* data, ULONG bytes)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    if (bytes > GuestRegistryContext::MaximumValueBytes) return NtInvalidParameter;
    try
    {
        std::wstring value;
        const LONG status = CaptureRegistryString(name, value);
        if (status) return status;
        std::vector<BYTE> captured(bytes);
        if (bytes && (!data || !CopyConsoleBytes(captured.data(), data, bytes))) return NtAccessViolation;
        DWORD error = ERROR_SUCCESS;
        return registry->SetValue(key, value.c_str(), type, captured.data(), bytes, &error)
            ? 0 : NativeRegistryStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtDeleteValueKey(HKEY key, const GuestUnicodeString* name)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        std::wstring value;
        const LONG status = CaptureRegistryString(name, value);
        if (status) return status;
        DWORD error = ERROR_SUCCESS;
        return registry->DeleteValue(key, value.c_str(), &error) ? 0 : NativeRegistryStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG WriteNativeRegistryValue(const std::wstring& name, ULONG type, const std::vector<BYTE>& data,
    ULONG kind, void* output, ULONG length, ULONG* returned)
{
    constexpr ULONG Basic = 0, Full = 1, Partial = 2, FullAligned = 3, PartialAligned = 4;
    if (kind > PartialAligned || !returned) return NtInvalidParameter;
    if ((kind == FullAligned || kind == PartialAligned) && (reinterpret_cast<ULONG_PTR>(output) & 7))
        return static_cast<LONG>(0x80000002u);

    ULONG header[5]{};
    ULONG headerSize = 0;
    ULONG nameBytes = 0;
    ULONG dataOffset = 0;
    const ULONG dataBytes = kind == Basic ? 0 : static_cast<ULONG>(data.size());
    if (kind == Basic || kind == Full || kind == FullAligned)
        nameBytes = static_cast<ULONG>(name.size() * sizeof(wchar_t));
    switch (kind)
    {
    case Basic:
        header[1] = type;
        header[2] = nameBytes;
        headerSize = 3 * sizeof(ULONG);
        dataOffset = headerSize + nameBytes;
        break;
    case Full:
    case FullAligned:
    {
        headerSize = sizeof(header);
        const ULONG alignment = kind == FullAligned ? 8 : 4;
        dataOffset = (headerSize + nameBytes + alignment - 1) & ~(alignment - 1);
        header[1] = type;
        header[2] = dataBytes ? dataOffset : MAXDWORD;
        header[3] = dataBytes;
        header[4] = nameBytes;
        break;
    }
    case Partial:
        header[1] = type;
        header[2] = dataBytes;
        headerSize = dataOffset = 3 * sizeof(ULONG);
        break;
    case PartialAligned:
        header[0] = type;
        header[1] = dataBytes;
        headerSize = dataOffset = 2 * sizeof(ULONG);
        break;
    }

    const ULONG required = dataBytes ? dataOffset + dataBytes : headerSize + nameBytes;
    if (!CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
    if (length < headerSize) return static_cast<LONG>(0xc0000023u);
    if (!output) return NtAccessViolation;
    auto* buffer = static_cast<BYTE*>(output);
    const ULONG copied = (std::min)(length, required);
    const ULONG copiedName = (std::min)(nameBytes, copied - headerSize);
    if (!CopyConsoleBytes(buffer, header, headerSize) ||
        (copiedName && !CopyConsoleBytes(buffer + headerSize, name.data(), copiedName)))
        return NtAccessViolation;
    const ULONG endOfName = headerSize + copiedName;
    const ULONG endOfPadding = (std::min)(copied, dataOffset);
    const ULONGLONG padding = 0;
    if (endOfPadding > endOfName &&
        !CopyConsoleBytes(buffer + endOfName, &padding, endOfPadding - endOfName)) return NtAccessViolation;
    if (copied > dataOffset && !CopyConsoleBytes(buffer + dataOffset, data.data(), copied - dataOffset))
        return NtAccessViolation;
    return length < required ? static_cast<LONG>(0x80000005u) : 0;
}

LONG NTAPI GuestNtQueryValueKey(HKEY key, const GuestUnicodeString* name, ULONG kind,
    void* output, ULONG length, ULONG* returned)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        std::wstring value;
        const LONG status = CaptureRegistryString(name, value);
        if (status) return status;
        std::vector<BYTE> data;
        DWORD type = REG_NONE, error = ERROR_SUCCESS;
        if (!registry->ReadValue(key, value.c_str(), type, data, &error)) return NativeRegistryStatus(error);
        return WriteNativeRegistryValue(value, type, data, kind, output, length, returned);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtEnumerateValueKey(HKEY key, ULONG index, ULONG kind, void* output, ULONG length, ULONG* returned)
{
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        std::wstring name;
        std::vector<BYTE> data;
        DWORD type = REG_NONE, error = ERROR_SUCCESS;
        if (!registry->ReadValueAt(key, index, name, type, data, &error)) return NativeRegistryStatus(error);
        return WriteNativeRegistryValue(name, type, data, kind, output, length, returned);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

struct GuestRegistryValueEntry
{
    GuestUnicodeString* name;
    ULONG length;
    ULONG offset;
    ULONG type;
};
static_assert(sizeof(GuestRegistryValueEntry) == 24, "KEY_VALUE_ENTRY x64 ABI");

LONG NTAPI GuestNtQueryMultipleValueKey(HKEY key, GuestRegistryValueEntry* entries, ULONG count,
    void* buffer, ULONG* bufferLength, ULONG* requiredLength)
{
    if (!count || !entries || !bufferLength || count > MAXDWORD / sizeof(*entries))
        return NtInvalidParameter;
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    ULONG capacity = 0;
    if (!CopyConsoleBytes(&capacity, bufferLength, sizeof(capacity)) ||
        !ProbeNativeOutput(bufferLength, sizeof(*bufferLength)) ||
        (requiredLength && !ProbeNativeOutput(requiredLength, sizeof(*requiredLength))) ||
        !ProbeNativeOutput(entries, static_cast<size_t>(count) * sizeof(*entries)) ||
        (capacity && !ProbeNativeOutput(buffer, capacity))) return NtAccessViolation;
    try
    {
        std::vector<GuestRegistryValueEntry> result(count);
        if (!CopyConsoleBytes(result.data(), entries, result.size() * sizeof(*entries))) return NtAccessViolation;
        std::vector<std::wstring> names(count);
        for (ULONG index = 0; index < count; ++index)
        {
            const LONG status = CaptureRegistryString(result[index].name, names[index]);
            if (status) return status;
        }
        std::vector<GuestRegistryContext::ValueData> values;
        DWORD error = ERROR_SUCCESS;
        if (!registry->ReadValues(key, names, MAXDWORD, values, &error))
            return error == ERROR_MORE_DATA ? static_cast<LONG>(0xc0000095u) : NativeRegistryStatus(error);

        ULONGLONG total = 0;
        for (ULONG index = 0; index < count; ++index)
        {
            auto& entry = result[index];
            const auto& value = values[index];
            const auto offset = (total + 7u) & ~7ull;
            total = offset + value.bytes.size();
            if (total > MAXDWORD) return static_cast<LONG>(0xc0000095u);
            entry.offset = static_cast<ULONG>(offset);
            entry.length = static_cast<ULONG>(value.bytes.size());
            entry.type = value.type;
        }

        const ULONG required = static_cast<ULONG>(total);
        auto* output = static_cast<BYTE*>(buffer);
        for (ULONG index = 0; index < count; ++index)
        {
            const auto& entry = result[index];
            if (entry.length && entry.offset <= capacity && entry.length <= capacity - entry.offset &&
                !CopyConsoleBytes(output + entry.offset, values[index].bytes.data(), entry.length))
                return NtAccessViolation;
        }
        const ULONG used = (std::min)(capacity, required);
        if (!CopyConsoleBytes(entries, result.data(), result.size() * sizeof(*entries)) ||
            !CopyConsoleBytes(bufferLength, &used, sizeof(used)) ||
            (requiredLength && !CopyConsoleBytes(requiredLength, &required, sizeof(required))))
            return NtAccessViolation;
        return capacity < required ? static_cast<LONG>(0x80000005u) : 0;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestRtlFormatCurrentUserKeyPath(GuestUnicodeString* output)
{
    if (!output) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    if (!CurrentGuestRegistryContext()) return NtInvalidHandle;
    const PreserveNativeLastError preserve;
    constexpr auto& path = GuestRegistryContext::NativeCurrentUserPath;
    auto* copy = static_cast<wchar_t*>(BridgeHeapAlloc(BridgeGetProcessHeap(), 0, sizeof(path)));
    if (!copy) return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    memcpy(copy, path, sizeof(path));
    const GuestUnicodeString name{static_cast<USHORT>(sizeof(path) - sizeof(wchar_t)),
        static_cast<USHORT>(sizeof(path)), copy};
    if (CopyConsoleBytes(output, &name, sizeof(name))) return 0;
    BridgeHeapFree(BridgeGetProcessHeap(), 0, copy);
    return NtAccessViolation;
}

LONG NTAPI GuestRtlOpenCurrentUser(REGSAM access, PHKEY output)
{
    const PreserveNativeLastError preserve;
    if (!output) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    try
    {
        HKEY key = nullptr;
        const LSTATUS status = BridgeRegOpenCurrentUser(access, &key);
        if (status) return NativeRegistryStatus(status);
        if (CopyConsoleBytes(output, &key, sizeof(key))) return 0;
        BridgeRegCloseKey(key);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

enum class NativeRegistryKeyInfo : ULONG
{
    Basic,
    Node,
    Full,
    Name,
    Cached,
};

LONG WriteNativeRegistryKey(const GuestRegistryContext::KeyInfo& key, NativeRegistryKeyInfo kind,
    void* output, ULONG length, ULONG* returned)
{
    // The zero words cover LastWriteTime and TitleIndex where present.
    ULONG header[11]{};
    ULONG words = 0;
    ULONG nameBytes = static_cast<ULONG>(key.name.size() * sizeof(wchar_t));
    switch (kind)
    {
    case NativeRegistryKeyInfo::Basic:
        words = 4;
        header[3] = nameBytes;
        break;
    case NativeRegistryKeyInfo::Node:
        words = 6;
        header[3] = MAXDWORD; // No class string.
        header[5] = nameBytes;
        break;
    case NativeRegistryKeyInfo::Full:
        words = 11;
        nameBytes = 0;
        header[3] = MAXDWORD;
        header[5] = key.subKeyCount;
        header[6] = key.maximumSubKeyLength * sizeof(wchar_t);
        header[8] = key.valueCount;
        header[9] = key.maximumValueNameLength * sizeof(wchar_t);
        header[10] = key.maximumValueDataLength;
        break;
    case NativeRegistryKeyInfo::Name:
        words = 1;
        header[0] = nameBytes;
        break;
    case NativeRegistryKeyInfo::Cached:
        words = 10; // Includes tail padding after NameLength in the x64 structure.
        header[3] = key.subKeyCount;
        header[4] = key.maximumSubKeyLength * sizeof(wchar_t);
        header[5] = key.valueCount;
        header[6] = key.maximumValueNameLength * sizeof(wchar_t);
        header[7] = key.maximumValueDataLength;
        header[8] = nameBytes;
        nameBytes = 0;
        break;
    }

    const ULONG headerSize = words * sizeof(ULONG);
    const ULONG required = headerSize + nameBytes;
    if (!CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
    if (length < headerSize) return static_cast<LONG>(0xc0000023u);
    if (!output || !CopyConsoleBytes(output, header, headerSize)) return NtAccessViolation;
    const ULONG copied = (std::min)(length - headerSize, nameBytes);
    if (copied && !CopyConsoleBytes(static_cast<BYTE*>(output) + headerSize, key.name.data(), copied))
        return NtAccessViolation;
    return length < required ? static_cast<LONG>(0x80000005u) : 0;
}

LONG NTAPI GuestNtQueryKey(HKEY handle, NativeRegistryKeyInfo kind, void* output, ULONG length, ULONG* returned)
{
    if (!returned) return NtInvalidParameter;
    if (kind > NativeRegistryKeyInfo::Cached) return NtNotSupported;
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        GuestRegistryContext::KeyInfo key;
        DWORD error = ERROR_SUCCESS;
        const bool statistics = kind == NativeRegistryKeyInfo::Full || kind == NativeRegistryKeyInfo::Cached;
        if (!registry->ReadKeyInfo(handle, kind == NativeRegistryKeyInfo::Name, statistics, key, &error))
            return NativeRegistryStatus(error);
        return WriteNativeRegistryKey(key, kind, output, length, returned);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtEnumerateKey(HKEY handle, ULONG index, NativeRegistryKeyInfo kind,
    void* output, ULONG length, ULONG* returned)
{
    if (!returned || kind > NativeRegistryKeyInfo::Full) return NtInvalidParameter;
    const auto registry = CurrentGuestRegistryContext();
    if (!registry) return NtInvalidHandle;
    try
    {
        GuestRegistryContext::KeyInfo key;
        DWORD error = ERROR_SUCCESS;
        if (!registry->ReadSubKeyInfo(handle, index, kind == NativeRegistryKeyInfo::Full, key, &error))
            return NativeRegistryStatus(error);
        return WriteNativeRegistryKey(key, kind, output, length, returned);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}
LONG WINAPI GuestNtOpenProcessToken(HANDLE process,DWORD access,HANDLE* output){
    if(output)*output=nullptr;if(process!=BridgeGetCurrentProcess())return NtInvalidHandle;
    return BridgeOpenProcessToken(process,access,output)?0:NativeStatus(BridgeGetLastError());
}
LONG WINAPI GuestNtOpenThreadToken(HANDLE,DWORD,BOOLEAN,HANDLE* output){if(!output)return NtInvalidParameter;*output=nullptr;return static_cast<LONG>(0xc000007cu);} // Guest has no impersonation token.
LONG WINAPI GuestNtQueryInformationToken(HANDLE token,DWORD kind,void* buffer,ULONG length,ULONG* returned){return BridgeGetTokenInformation(token,static_cast<TOKEN_INFORMATION_CLASS>(kind),buffer,length,returned)?0:NativeStatus(BridgeGetLastError());}
ULONG WINAPI GuestRtlNtStatusToDosError(LONG status){
    if(!status)return 0;
    if((static_cast<ULONG>(status)&0xffff0000u)==0xc0070000u)return static_cast<ULONG>(status)&0xffffu;
    switch(static_cast<ULONG>(status)){
    case 0x00000102u:return ERROR_TIMEOUT;case 0x00000103u:return ERROR_IO_PENDING;
    case 0x40000000u:return ERROR_OBJECT_NAME_EXISTS;case 0x40000025u:return ERROR_TIMER_RESUME_IGNORED;
    case 0x80000005u:return ERROR_MORE_DATA;
    case 0x80000006u:return ERROR_NO_MORE_FILES;case 0x8000001au:return ERROR_NO_MORE_ITEMS;
    case 0xc0000010u:return ERROR_INVALID_FUNCTION;case 0xc0000011u:return ERROR_HANDLE_EOF;
    case 0xc0000033u:return ERROR_INVALID_NAME;
    case 0xc000000fu:return ERROR_FILE_NOT_FOUND;
    case 0xc000017cu:return ERROR_KEY_DELETED;
    case 0xc0000100u:return ERROR_ENVVAR_NOT_FOUND;
    case 0xc0000095u:return ERROR_ARITHMETIC_OVERFLOW;
    case 0xc00000bau:return ERROR_ACCESS_DENIED;case 0xc0000103u:return ERROR_DIRECTORY;
    case 0xc00000d4u:return ERROR_NOT_SAME_DEVICE;case 0xc0000101u:return ERROR_DIR_NOT_EMPTY;
    case 0xc0000106u:return ERROR_FILENAME_EXCED_RANGE;
    case 0xc0000135u:return ERROR_MOD_NOT_FOUND;case 0xc0000139u:return ERROR_PROC_NOT_FOUND;
    case 0xc000007bu:return ERROR_BAD_EXE_FORMAT;case 0xc0000138u:return ERROR_INVALID_ORDINAL;
    case 0xc0000142u:return ERROR_DLL_INIT_FAILED;
    case 0xc0000275u:return ERROR_NOT_A_REPARSE_POINT;
    case 0xc0000002u:return ERROR_INVALID_FUNCTION;case 0xc0000003u:return ERROR_INVALID_PARAMETER;
    case 0xc0000004u:return ERROR_BAD_LENGTH;case 0xc0000023u:return ERROR_INSUFFICIENT_BUFFER;case 0xc0000008u:return ERROR_INVALID_HANDLE;
    case 0xc0000005u:case 0x80000002u:return ERROR_NOACCESS;
    case 0xc000000du:return ERROR_INVALID_PARAMETER;case 0xc0000017u:return ERROR_NOT_ENOUGH_MEMORY;
    case 0xc0000022u:return ERROR_ACCESS_DENIED;case 0xc0000034u:return ERROR_FILE_NOT_FOUND;
    case 0xc0000024u:return ERROR_INVALID_HANDLE;case 0xc0000030u:return ERROR_INVALID_PARAMETER;
    case 0xc0000046u:return ERROR_NOT_OWNER;case 0xc0000047u:return ERROR_TOO_MANY_POSTS;
    case 0xc0000054u:case 0xc0000055u:return ERROR_LOCK_VIOLATION;
    case 0xc000007eu:return ERROR_NOT_LOCKED;
    case 0xc0000001u:return ERROR_GEN_FAILURE;
    case 0xc00000efu:case 0xc00000f0u:case 0xc00000f1u:case 0xc00000f2u:case 0xc00000f4u:return ERROR_INVALID_PARAMETER;
    case 0xc0000035u:return ERROR_ALREADY_EXISTS;case 0xc000003bu:return ERROR_BAD_PATHNAME;
    case 0xc000011fu:return ERROR_TOO_MANY_OPEN_FILES;
    case 0xc000003au:return ERROR_PATH_NOT_FOUND;case 0xc0000043u:return ERROR_SHARING_VIOLATION;
    case 0xc000007cu:return ERROR_NO_TOKEN;case 0xc00000bbu:return ERROR_NOT_SUPPORTED;
    case 0xc0000120u:return ERROR_OPERATION_ABORTED;case 0xc0000225u:return ERROR_NOT_FOUND;
    default:return ERROR_MR_MID_NOT_FOUND;}
}
// Counted conversions include the terminator in the allocation, never in Length.
// Embedded NULs are payload. Use the guest code page rather than the host ACP.
constexpr LONG NtStringOverflow = static_cast<LONG>(0x80000005u);
constexpr LONG NtStringNoMemory = static_cast<LONG>(0xc0000017u);
constexpr LONG NtStringTooLong = static_cast<LONG>(0xc00000f0u);

ULONG NTAPI GuestAnsiToUnicodeSize(const GuestAnsiString* input)
{
    if (!input || (input->length && !input->buffer)) return 0;
    if (!input->length) return sizeof(wchar_t);
    const int n = ::MultiByteToWideChar(GuestAnsiCodePage, 0, input->buffer, input->length, nullptr, 0);
    return n ? static_cast<ULONG>((n + 1) * sizeof(wchar_t)) : 0;
}

ULONG NTAPI GuestUnicodeToAnsiSize(const GuestUnicodeString* input)
{
    if (!input || (input->length & 1) || (input->length && !input->buffer)) return 0;
    if (!input->length) return 1;
    const int n = ::WideCharToMultiByte(GuestAnsiCodePage, 0, input->buffer, input->length / 2,
        nullptr, 0, nullptr, nullptr);
    return n ? n + 1 : 0;
}

LONG NTAPI GuestAnsiToUnicode(GuestUnicodeString* out, const GuestAnsiString* input, BOOLEAN allocate)
{
    const PreserveNativeLastError preserve;
    const ULONG size = GuestAnsiToUnicodeSize(input);
    if (!out || !size) return NtInvalidParameter;
    if (size > 65535) return NtStringTooLong;
    out->length = static_cast<USHORT>(size - 2);
    if (allocate)
    {
        out->maximumLength = static_cast<USHORT>(size);
        out->buffer = static_cast<wchar_t*>(BridgeHeapAlloc(BridgeGetProcessHeap(), 0, size));
        if (!out->buffer) return NtStringNoMemory;
    }
    if (size > out->maximumLength) return NtStringOverflow;
    if (!out->buffer) return NtInvalidParameter;
    if (input->length && !::MultiByteToWideChar(GuestAnsiCodePage, 0, input->buffer,
        input->length, out->buffer, out->length / 2))
    {
        if (allocate) { BridgeHeapFree(BridgeGetProcessHeap(), 0, out->buffer); *out = {}; }
        return NtInvalidParameter;
    }
    out->buffer[out->length / 2] = 0;
    return 0;
}

void NTAPI GuestFreeAnsi(GuestAnsiString* text)
{
    const PreserveNativeLastError preserve;
    if (!text) return;
    if (text->buffer) BridgeHeapFree(BridgeGetProcessHeap(), 0, const_cast<char*>(text->buffer));
    *text = {};
}

LONG NTAPI GuestUnicodeToAnsi(GuestAnsiString* out, const GuestUnicodeString* input, BOOLEAN allocate)
{
    const PreserveNativeLastError preserve;
    const ULONG size = GuestUnicodeToAnsiSize(input);
    if (!out || !size) return NtInvalidParameter;
    if (size > 65535) return NtStringTooLong;
    out->length = static_cast<USHORT>(size - 1);
    if (allocate)
    {
        out->maximumLength = static_cast<USHORT>(size);
        out->buffer = static_cast<char*>(BridgeHeapAlloc(BridgeGetProcessHeap(), 0, size));
        if (!out->buffer) return NtStringNoMemory;
    }
    if (!out->maximumLength) return NtStringOverflow;
    auto buffer = const_cast<char*>(out->buffer);
    if (!buffer) return NtInvalidParameter;
    int units = input->length / 2;
    if (size > out->maximumLength)
    {
        // Find the longest complete prefix that still leaves room for NUL.
        int low = 0, high = units;
        while (low < high)
        {
            const int mid = (low + high + 1) / 2;
            const int bytes = ::WideCharToMultiByte(GuestAnsiCodePage, 0, input->buffer, mid,
                nullptr, 0, nullptr, nullptr);
            if (bytes && bytes < out->maximumLength) low = mid;
            else high = mid - 1;
        }
        units = low;
        if (units && IS_HIGH_SURROGATE(input->buffer[units - 1]) &&
            units < input->length / 2 && IS_LOW_SURROGATE(input->buffer[units])) --units;
    }
    const int n = units ? ::WideCharToMultiByte(GuestAnsiCodePage, 0, input->buffer,
        units, buffer, out->maximumLength - 1, nullptr, nullptr) : 0;
    if (units && !n)
    {
        if (allocate) GuestFreeAnsi(out);
        return NtInvalidParameter;
    }
    buffer[n] = 0;
    out->length = static_cast<USHORT>(n);
    return size > out->maximumLength ? NtStringOverflow : 0;
}

LONG NTAPI GuestDuplicateUnicode(ULONG flags, const GuestUnicodeString* input, GuestUnicodeString* out)
{
    const PreserveNativeLastError preserve;
    if (!input || !out || flags == 2 || flags > 3 || (input->length & 1) ||
        input->length > input->maximumLength || (input->maximumLength && !input->buffer))
        return NtInvalidParameter;
    if (!input->length && flags != 3) { *out = {}; return 0; }
    const ULONG size = input->length + ((flags & 1) ? 2u : 0u);
    if (size > 65535) return NtStringTooLong;
    auto copy = static_cast<wchar_t*>(BridgeHeapAlloc(BridgeGetProcessHeap(), 0, size));
    if (!copy) return NtStringNoMemory;
    if (input->length) memcpy(copy, input->buffer, input->length);
    if (flags & 1) copy[input->length / 2] = 0;
    *out = {input->length, static_cast<USHORT>(size), copy};
    return 0;
}

BOOLEAN NTAPI GuestCreateUnicode(GuestUnicodeString* out, const wchar_t* source)
{
    GuestUnicodeString input{};
    return source && !GuestInitCountedEx(&input, source) && !GuestDuplicateUnicode(3, &input, out);
}

BOOLEAN WINAPI GuestRtlCreateUnicodeStringFromAsciiz(GuestUnicodeString* output,const char* text){
    if(!output||!text)return FALSE;*output={};const int length=BridgeMultiByteToWideChar(CP_ACP,0,text,-1,nullptr,0);
    if(length<=0||length>32767)return FALSE;
    auto buffer=static_cast<wchar_t*>(BridgeHeapAlloc(BridgeGetProcessHeap(),0,length*sizeof(wchar_t)));if(!buffer)return FALSE;
    if(!BridgeMultiByteToWideChar(CP_ACP,0,text,-1,buffer,length)){BridgeHeapFree(BridgeGetProcessHeap(),0,buffer);return FALSE;}
    *output={static_cast<USHORT>((length-1)*2),static_cast<USHORT>(length*2),buffer};return TRUE;
}
void WINAPI GuestRtlFreeUnicodeString(GuestUnicodeString* text)
{
    const PreserveNativeLastError preserve;
    if (!text) return;
    if (text->buffer) BridgeHeapFree(BridgeGetProcessHeap(), 0, text->buffer);
    *text = {};
}
LONG CaptureNativeDosPath(const wchar_t* input, std::wstring& path, bool allowEmpty = false)
{
    if (!input) return NtInvalidParameter;
    for (size_t index = 0; index < 32767; ++index)
    {
        wchar_t character = 0;
        if (!CopyConsoleBytes(&character, input + index, sizeof(character))) return NtAccessViolation;
        if (!character) return path.empty() && !allowEmpty ? NtObjectNameInvalid : 0;
        path.push_back(character);
    }
    return static_cast<LONG>(0xc0000106u);
}

ULONG NativeDosDeviceName(std::wstring_view path)
{
    const auto kind = ClassifyDosPath(path);
    if (kind == GuestDosPathType::LocalDevice)
        return path.size() == 7 && _wcsnicmp(path.data(), L"\\\\.\\CON", 7) == 0 ? (8u << 16) | 6u : 0;
    if (kind == GuestDosPathType::UncAbsolute || kind == GuestDosPathType::RootLocalDevice) return 0;
    if (!path.empty() && path.back() == L':') path.remove_suffix(1);
    while (!path.empty() && (path.back() == L'.' || path.back() == L' ')) path.remove_suffix(1);
    const size_t slash = path.find_last_of(L"/\\");
    const size_t offset = slash != std::wstring_view::npos ? slash + 1 :
        kind == GuestDosPathType::DriveRelative ? 2 : 0;
    if (offset >= path.size()) return 0;
    auto leaf = path.substr(offset);
    leaf = leaf.substr(0, leaf.find_first_of(L".:"));
    while (!leaf.empty() && leaf.back() == L' ') leaf.remove_suffix(1);
    const auto match = [&](std::wstring_view text)
    {
        return leaf.size() == text.size() &&
            _wcsnicmp(leaf.data(), text.data(), leaf.size()) == 0;
    };
    const bool port = leaf.size() == 4 && leaf[3] >= L'1' && leaf[3] <= L'9' &&
        (_wcsnicmp(leaf.data(), L"COM", 3) == 0 || _wcsnicmp(leaf.data(), L"LPT", 3) == 0);
    if (!port && !match(L"CON") && !match(L"PRN") && !match(L"AUX") && !match(L"NUL") &&
        !match(L"CONIN$") && !match(L"CONOUT$")) return 0;
    return static_cast<ULONG>(((offset * sizeof(wchar_t)) << 16) | (leaf.size() * sizeof(wchar_t)));
}

ULONG NTAPI GuestRtlIsDosDeviceNameU(const wchar_t* input)
{
    try
    {
        std::wstring path;
        return CaptureNativeDosPath(input, path) ? 0 : NativeDosDeviceName(path);
    }
    catch (const std::bad_alloc&) { return 0; }
}

LONG AllocateNativePathString(const std::wstring& path, GuestUnicodeString& result)
{
    const size_t bytes = path.size() * sizeof(wchar_t);
    if (bytes > USHRT_MAX - sizeof(wchar_t)) return static_cast<LONG>(0xc0000106u);
    const auto buffer = static_cast<wchar_t*>(BridgeHeapAlloc(BridgeGetProcessHeap(), 0, bytes + sizeof(wchar_t)));
    if (!buffer) return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    memcpy(buffer, path.c_str(), bytes + sizeof(wchar_t));
    result = {static_cast<USHORT>(bytes), static_cast<USHORT>(bytes + sizeof(wchar_t)), buffer};
    return 0;
}

LONG NTAPI GuestRtlDosPathNameToNtPathNameStatus(const wchar_t* input, GuestUnicodeString* output,
    wchar_t** filePart, GuestRelativeName* relative)
{
    const PreserveNativeLastError preserve;
    if (!ProbeNativeOutput(output, sizeof(*output)) || (filePart && !ProbeNativeOutput(filePart, sizeof(*filePart))) ||
        (relative && !ProbeNativeOutput(relative, sizeof(*relative)))) return NtAccessViolation;
    try
    {
        std::wstring path;
        const LONG captured = CaptureNativeDosPath(input, path);
        if (captured) return captured;
        std::wstring nt = L"\\??\\";
        size_t part = std::wstring::npos;
        if (const ULONG device = NativeDosDeviceName(path))
            nt.append(path, (device >> 16) / sizeof(wchar_t), (device & 0xffffu) / sizeof(wchar_t));
        else
        {
            std::wstring absolute;
            if (!BuildGuestFullPath(path.c_str(), absolute, part)) return NtObjectNameInvalid;
            const auto kind = ClassifyDosPath(absolute);
            size_t skipped = 0;
            if (kind == GuestDosPathType::LocalDevice)
                skipped = 4;
            else if (kind == GuestDosPathType::UncAbsolute)
            {
                nt.append(L"UNC\\");
                skipped = 2;
            }
            if (part != std::wstring::npos) part = nt.size() + part - skipped;
            nt.append(absolute, skipped, std::wstring::npos);
        }
        GuestUnicodeString converted{};
        const LONG status = AllocateNativePathString(nt, converted);
        if (status) return status;
        wchar_t* const leaf = part == std::wstring::npos ? nullptr : converted.buffer + part;
        const GuestRelativeName empty{};
        if ((!relative || CopyConsoleBytes(relative, &empty, sizeof(empty))) &&
            (!filePart || CopyConsoleBytes(filePart, &leaf, sizeof(leaf))) &&
            CopyConsoleBytes(output, &converted, sizeof(converted))) return 0;
        BridgeHeapFree(BridgeGetProcessHeap(), 0, converted.buffer);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

BOOLEAN NTAPI GuestRtlDosPathNameToNtPathName_U(const wchar_t* path, GuestUnicodeString* output,
    wchar_t** filePart, GuestRelativeName* relative)
{
    return GuestRtlDosPathNameToNtPathNameStatus(path, output, filePart, relative) == 0;
}

BOOLEAN NTAPI GuestRtlDoesFileExistsU(const wchar_t* input)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return FALSE;
    try
    {
        std::wstring path;
        if (CaptureNativeDosPath(input, path)) return FALSE;
        DWORD error = ERROR_SUCCESS;
        return storage->GetGuestFileAttributes(path.c_str(), &error) != INVALID_FILE_ATTRIBUTES ||
            error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED;
    }
    catch (const std::bad_alloc&) { return FALSE; }
}

LONG WriteNativeFullPath(const std::wstring& path, size_t part, ULONG capacity,
    wchar_t* output, wchar_t** filePart, ULONG* bytes)
{
    const ULONG written = static_cast<ULONG>(path.size() * sizeof(wchar_t));
    const ULONG required = written + sizeof(wchar_t);
    const bool fits = output && capacity >= required;
    wchar_t* const leaf = fits && part != std::wstring::npos ? output + part : nullptr;
    const ULONG result = fits ? written : required;
    if ((fits && !CopyConsoleBytes(output, path.c_str(), required)) ||
        (filePart && !CopyConsoleBytes(filePart, &leaf, sizeof(leaf))) ||
        (bytes && !CopyConsoleBytes(bytes, &result, sizeof(result)))) return NtAccessViolation;
    return 0;
}

LONG NTAPI GuestRtlGetFullPathNameUEx(const wchar_t* input, ULONG capacity, wchar_t* output,
    wchar_t** filePart, ULONG* bytes)
{
    const PreserveNativeLastError preserve;
    try
    {
        std::wstring path, full;
        const LONG status = CaptureNativeDosPath(input, path);
        if (status) return status;
        size_t part = std::wstring::npos;
        if (!BuildGuestFullPath(path.c_str(), full, part)) return NtObjectNameInvalid;
        return WriteNativeFullPath(full, part, capacity, output, filePart, bytes);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG WriteNativeFullPathStrings(const std::wstring& full, size_t part, GuestUnicodeString* staticString,
    GuestUnicodeString* dynamicString, GuestUnicodeString** used, SIZE_T* filePart, SIZE_T* needed)
{
    if (staticString && dynamicString && !used) return NtInvalidParameter;
    GuestUnicodeString result{};
    if (staticString && !CopyConsoleBytes(&result, staticString, sizeof(result))) return NtAccessViolation;
    const SIZE_T required = (full.size() + 1) * sizeof(wchar_t);
    const bool fits = staticString && result.buffer && result.maximumLength >= required;
    if (!fits && !dynamicString)
    {
        if (needed && !CopyConsoleBytes(needed, &required, sizeof(required))) return NtAccessViolation;
        return NtBufferTooSmall;
    }
    GuestUnicodeString* selected = fits ? staticString : dynamicString;
    if (fits)
    {
        result.length = static_cast<USHORT>(required - sizeof(wchar_t));
        if (!CopyConsoleBytes(result.buffer, full.c_str(), required)) return NtAccessViolation;
    }
    else
    {
        const LONG status = AllocateNativePathString(full, result);
        if (status) return status;
    }
    const SIZE_T partCharacters = part == std::wstring::npos ? 0 : part;
    const SIZE_T sufficient = 0;
    if ((!used || CopyConsoleBytes(used, &selected, sizeof(selected))) &&
        (!filePart || CopyConsoleBytes(filePart, &partCharacters, sizeof(partCharacters))) &&
        (!needed || CopyConsoleBytes(needed, &sufficient, sizeof(sufficient))) &&
        CopyConsoleBytes(selected, &result, sizeof(result))) return 0;
    if (!fits) BridgeHeapFree(BridgeGetProcessHeap(), 0, result.buffer);
    return NtAccessViolation;
}

LONG NTAPI GuestRtlGetFullPathNameUstrEx(const GuestUnicodeString* input, GuestUnicodeString* staticString,
    GuestUnicodeString* dynamicString, GuestUnicodeString** used, SIZE_T* filePart, BOOLEAN* invalid,
    ULONG* pathType, SIZE_T* needed)
{
    const PreserveNativeLastError preserve;
    try
    {
        std::wstring path, full;
        const LONG status = CaptureNativeWideText(input, path);
        if (status) return status;
        const auto type = static_cast<ULONG>(ClassifyDosPath(path));
        size_t part = std::wstring::npos;
        const bool valid = path.find(L'\0') == std::wstring::npos && BuildGuestFullPath(path.c_str(), full, part);
        const BOOLEAN nameInvalid = !valid;
        if ((invalid && !CopyConsoleBytes(invalid, &nameInvalid, sizeof(nameInvalid))) ||
            (pathType && !CopyConsoleBytes(pathType, &type, sizeof(type)))) return NtAccessViolation;
        if (!valid) return NtObjectNameInvalid;
        return WriteNativeFullPathStrings(full, part, staticString, dynamicString, used, filePart, needed);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

bool FindNativeDosPath(const std::wstring& paths, const std::wstring& name, const std::wstring& extension,
    bool retryFullName, bool forceExtension, std::wstring& full, size_t& filePart)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage || name.empty()) return false;
    const auto tryCandidate = [&](const std::wstring& candidate)
    {
        if (!BuildGuestFullPath(candidate.c_str(), full, filePart)) return false;
        DWORD error = ERROR_SUCCESS;
        return storage->GetGuestFileAttributes(full.c_str(), &error) != INVALID_FILE_ATTRIBUTES ||
            error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED;
    };
    const auto leafOffset = name.find_last_of(L"/\\");
    const bool hasExtension = name.find(L'.', leafOffset == std::wstring::npos ? 0 : leafOffset + 1) != std::wstring::npos;
    if (ClassifyDosPath(name) != GuestDosPathType::Relative)
        return tryCandidate(name) || (retryFullName && !extension.empty() &&
            (forceExtension || !hasExtension) && tryCandidate(name + extension));

    const std::wstring relative = hasExtension ? name : name + extension;
    size_t offset = 0;
    do
    {
        const size_t separator = paths.find(L';', offset);
        std::wstring directory = paths.substr(offset, separator - offset);
        if (!directory.empty() && !IsDosSeparator(directory.back())) directory.push_back(L'\\');
        if (tryCandidate(directory + relative)) return true;
        if (separator == std::wstring::npos) break;
        offset = separator + 1;
    } while (offset <= paths.size());
    return false;
}

ULONG NTAPI GuestRtlDosSearchPathU(const wchar_t* paths, const wchar_t* name, const wchar_t* extension,
    ULONG capacity, wchar_t* output, wchar_t** filePart)
{
    const PreserveNativeLastError preserve;
    try
    {
        std::wstring search, file, suffix, full;
        if (paths && CaptureNativeDosPath(paths, search, true)) return 0;
        if (CaptureNativeDosPath(name, file) ||
            (extension && CaptureNativeDosPath(extension, suffix, true))) return 0;
        size_t part = std::wstring::npos;
        ULONG bytes = 0;
        if (!FindNativeDosPath(search, file, suffix, false, false, full, part)) return 0;
        return WriteNativeFullPath(full, part, capacity, output, filePart, &bytes) ? 0 : bytes;
    }
    catch (const std::bad_alloc&) { return 0; }
}

LONG NTAPI GuestRtlDosSearchPathUstr(ULONG flags, const GuestUnicodeString* paths, const GuestUnicodeString* name,
    const GuestUnicodeString* extension, GuestUnicodeString* staticString, GuestUnicodeString* dynamicString,
    GuestUnicodeString** used, SIZE_T* filePart, SIZE_T* needed)
{
    const PreserveNativeLastError preserve;
    if (flags & 1u) return NtNotSupported; // SxS redirection is owned by the guest loader.
    if (flags & ~6u) return NtInvalidParameter;
    try
    {
        std::wstring search, file, suffix, full;
        LONG status = CaptureNativeWideText(paths, search);
        if (!status) status = CaptureNativeWideText(name, file);
        if (!status && extension) status = CaptureNativeWideText(extension, suffix);
        if (status) return status;
        if (search.find(L'\0') != std::wstring::npos || file.find(L'\0') != std::wstring::npos ||
            suffix.find(L'\0') != std::wstring::npos) return NtObjectNameInvalid;
        if ((flags & 2u) && (file.compare(0, 2, L".\\") == 0 || file.compare(0, 3, L"..\\") == 0 ||
            file.compare(0, 2, L"./") == 0 || file.compare(0, 3, L"../") == 0))
            return static_cast<LONG>(0xc000000fu);
        size_t part = std::wstring::npos;
        if (!FindNativeDosPath(search, file, suffix, true, (flags & 4u) != 0, full, part))
            return static_cast<LONG>(0xc000000fu);
        return WriteNativeFullPathStrings(full, part, staticString, dynamicString, used, filePart, needed);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

void WINAPI GuestRtlReleaseRelativeName(GuestRelativeName* relative){if(relative)*relative={};} // Absolute conversion does not acquire a directory reference.
CHAR WINAPI GuestRtlFindLeastSignificantBit(ULONGLONG value){if(!value)return -1;CHAR bit=0;while(!(value&1)){value>>=1;++bit;}return bit;}
PVOID NTAPI GuestRtlCreateHeap(ULONG flags, PVOID base, SIZE_T reserve, SIZE_T commit,
    PVOID lock, PVOID parameters)
{
    const PreserveNativeLastError preserve;
    constexpr ULONG Supported = HEAP_GROWABLE | HEAP_GENERATE_EXCEPTIONS |
        HEAP_NO_SERIALIZE | HEAP_CREATE_ENABLE_EXECUTE;
    if (base || lock || parameters || (flags & ~Supported)) return nullptr;
    return BridgeHeapCreate(flags & ~HEAP_GROWABLE, commit,
        (flags & HEAP_GROWABLE) ? 0 : reserve);
}

PVOID NTAPI GuestRtlDestroyHeap(PVOID heap)
{
    const PreserveNativeLastError preserve;
    return BridgeHeapDestroy(heap) ? nullptr : heap;
}

ULONG NTAPI GuestRtlGetProcessHeaps(ULONG capacity, PVOID* heaps)
{
    const PreserveNativeLastError preserve;
    return BridgeGetProcessHeaps(capacity, heaps);
}

PVOID NTAPI GuestRtlAllocateHeap(PVOID heap, ULONG flags, SIZE_T size)
{
    const PreserveNativeLastError preserve;
    return BridgeHeapAlloc(heap, flags, size);
}

PVOID NTAPI GuestRtlReAllocateHeap(PVOID heap, ULONG flags, PVOID memory, SIZE_T size)
{
    const PreserveNativeLastError preserve;
    return BridgeHeapReAlloc(heap, flags, memory, size);
}

SIZE_T NTAPI GuestRtlSizeHeap(PVOID heap, ULONG flags, PVOID memory)
{
    const PreserveNativeLastError preserve;
    return BridgeHeapSize(heap, flags, memory);
}

BOOLEAN NTAPI GuestRtlFreeHeap(PVOID heap, ULONG flags, PVOID memory)
{
    const PreserveNativeLastError preserve;
    return BridgeHeapFree(heap, flags, memory) ? TRUE : FALSE;
}

SIZE_T NTAPI GuestRtlCompactHeap(PVOID heap, ULONG flags)
{
    const PreserveNativeLastError preserve;
    return BridgeHeapCompact(heap, flags);
}
struct GuestFileNetworkOpenInfo
{
    LARGE_INTEGER creationTime;
    LARGE_INTEGER lastAccessTime;
    LARGE_INTEGER lastWriteTime;
    LARGE_INTEGER changeTime;
    LARGE_INTEGER allocationSize;
    LARGE_INTEGER endOfFile;
    ULONG attributes;
};
static_assert(sizeof(GuestFileNetworkOpenInfo) == 56, "FILE_NETWORK_OPEN_INFORMATION x64 ABI");

LONG CaptureNativeFileQueryPath(const GuestObjectAttributes* attributes, GuestStorageContext& storage,
    std::wstring& path, GuestObjectAttributes* captured = nullptr)
{
    if (!attributes) return NtInvalidParameter;
    GuestObjectAttributes object{};
    if (!CopyConsoleBytes(&object, attributes, sizeof(object))) return NtAccessViolation;
    if (object.length != sizeof(object) || !object.name) return NtInvalidParameter;
    if (captured) *captured = object;
    GuestUnicodeString name{};
    if (!CopyConsoleBytes(&name, object.name, sizeof(name))) return NtAccessViolation;
    if (!name.length || name.length > name.maximumLength || name.length % sizeof(wchar_t))
        return NtObjectNameInvalid;
    path.resize(name.length / sizeof(wchar_t));
    if (!name.buffer || !CopyConsoleBytes(&path[0], name.buffer, name.length)) return NtAccessViolation;
    if (path.find(L'\0') != std::wstring::npos) return NtObjectNameInvalid;
    if (object.root)
    {
        if (path.front() == L'\\' || path.front() == L'/' || path.find(L':') != std::wstring::npos)
            return NtObjectPathSyntaxBad;
        DWORD error = ERROR_SUCCESS;
        std::wstring directory;
        if (!storage.IsDirectoryHandle(object.root, &error) || !storage.GetFilePath(object.root, &directory, &error))
            return NativeStatus(error ? error : ERROR_INVALID_HANDLE);
        path = directory + L"\\" + path;
    }
    else if (path.compare(0, 4, L"\\??\\") == 0)
    {
        path.erase(0, 4);
        if (_wcsnicmp(path.c_str(), L"UNC\\", 4) == 0) path.replace(0, 4, L"\\\\");
    }
    if (path.empty() || path.find_first_of(L"*?") != std::wstring::npos) return NtObjectNameInvalid;
    return 0;
}

LONG NTAPI GuestNtCreateFile(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes,
    GuestIoStatus* io, const LARGE_INTEGER* allocationSize, ULONG fileAttributes,
    ULONG share, ULONG disposition, ULONG options, const void*, ULONG eaLength)
{
    const PreserveNativeLastError preserve;
    if (!output || !io) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output)) || !ProbeNativeOutput(io, sizeof(*io)))
        return NtAccessViolation;

    constexpr ULONG Supersede = 0, Open = 1, Create = 2, OpenIf = 3, Overwrite = 4, OverwriteIf = 5;
    constexpr ULONG Synchronous = GuestNtFileSynchronousIoAlert | GuestNtFileSynchronousIoNonalert;
    constexpr ULONG Sequential = 0x4, RandomAccess = 0x800;
    constexpr ULONG Supported = GuestNtFileDirectoryFile | GuestNtFileNonDirectoryFile | Synchronous |
        GuestNtFileOpenForBackupIntent | GuestNtFileOpenReparsePoint | GuestNtFileDeleteOnClose |
        Sequential | RandomAccess;
    if (disposition > OverwriteIf || (options & Synchronous) == Synchronous ||
        ((options & GuestNtFileDirectoryFile) && (options & GuestNtFileNonDirectoryFile)) ||
        (options & Synchronous && !(access & (SYNCHRONIZE | GENERIC_READ | GENERIC_WRITE |
            GENERIC_EXECUTE | GENERIC_ALL | MAXIMUM_ALLOWED))) ||
        (fileAttributes & 0xffff0000u)) return NtInvalidParameter;
    if (disposition == Supersede || eaLength || (options & ~Supported)) return NtNotSupported;
    if ((options & GuestNtFileDirectoryFile) && (disposition == Overwrite || disposition == OverwriteIf))
        return NtInvalidParameter;
    if ((options & GuestNtFileDeleteOnClose) && !(access & (DELETE | GENERIC_ALL | MAXIMUM_ALLOWED)))
        return static_cast<LONG>(0xc0000022u);
    if (allocationSize)
    {
        LARGE_INTEGER size{};
        if (!CopyConsoleBytes(&size, allocationSize, sizeof(size))) return NtAccessViolation;
        if (size.QuadPart < 0) return NtInvalidParameter;
        if (size.QuadPart && disposition != Open) return NtNotSupported;
    }

    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    try
    {
        std::wstring path;
        GuestObjectAttributes object{};
        const LONG captured = CaptureNativeFileQueryPath(attributes, *storage, path, &object);
        if (captured) return captured;
        // Security descriptors must never be applied to the host filesystem.
        if (object.security && disposition != Open) return NtNotSupported;
        const DWORD mode = disposition == Open ? OPEN_EXISTING : disposition == Create ? CREATE_NEW :
            disposition == OpenIf ? OPEN_ALWAYS : disposition == Overwrite ? TRUNCATE_EXISTING : CREATE_ALWAYS;
        DWORD flags = fileAttributes | FILE_FLAG_BACKUP_SEMANTICS;
        if (!(options & Synchronous)) flags |= FILE_FLAG_OVERLAPPED;
        if (options & GuestNtFileOpenReparsePoint) flags |= FILE_FLAG_OPEN_REPARSE_POINT;
        if (options & GuestNtFileDeleteOnClose) flags |= FILE_FLAG_DELETE_ON_CLOSE;

        using Type = GuestStorageContext::FileObjectType;
        bool cannotDelete = false;
        const GuestStorageContext::NativeFileOpen native{
            (options & GuestNtFileDirectoryFile) ? Type::Directory :
            (options & GuestNtFileNonDirectoryFile) ? Type::RegularFile : Type::Any, &cannotDelete};
        HANDLE handle = INVALID_HANDLE_VALUE;
        DWORD error = ERROR_SUCCESS;
        if (!storage->CreateFile(path.c_str(), access, share, mode, flags, nullptr, &handle, &error, &native))
        {
            LONG status = NativeStatus(error);
            ULONG_PTR information = 0;
            if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
            { status = NtObjectNameCollision; information = 4; } // FILE_EXISTS
            else if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                information = 5; // FILE_DOES_NOT_EXIST
            else if (error == ERROR_DIRECTORY_NOT_SUPPORTED) status = static_cast<LONG>(0xc00000bau);
            else if (error == ERROR_DIRECTORY) status = static_cast<LONG>(0xc0000103u);
            else if (error == ERROR_INVALID_NAME) status = NtObjectNameInvalid;
            else if (cannotDelete) status = static_cast<LONG>(0xc0000121u); // STATUS_CANNOT_DELETE
            NativeIoResult(io, status, information);
            return status;
        }
        const bool existing = error == ERROR_ALREADY_EXISTS;
        constexpr ULONG_PTR Opened = 1, Created = 2, Overwritten = 3;
        ULONG_PTR information = Created;
        if (disposition == Open || (disposition == OpenIf && existing)) information = Opened;
        else if (disposition == Overwrite || (disposition == OverwriteIf && existing)) information = Overwritten;
        if (object.attributes & 2) // OBJ_INHERIT
        {
            DWORD inherit = GuestKernelContext::HandleInherit;
            storage->FileHandleFlags(handle, &inherit, inherit, true, nullptr);
        }
        const GuestIoStatus result{0, information};
        if (CopyConsoleBytes(output, &handle, sizeof(handle)) && CopyConsoleBytes(io, &result, sizeof(result)))
            return 0;
        storage->CloseFile(handle, nullptr);
        return NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtOpenFile(HANDLE* output, DWORD access, const GuestObjectAttributes* attributes,
    GuestIoStatus* io, ULONG share, ULONG options)
{
    constexpr ULONG FileOpen = 1;
    return GuestNtCreateFile(output, access, attributes, io, nullptr, 0, share, FileOpen,
        options, nullptr, 0);
}

LONG ReadNativeFileAttributes(GuestStorageContext& storage, HANDLE file, void* output, bool full)
{
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER change{};
    DWORD error = ERROR_SUCCESS;
    if (!storage.GetFileInformation(file, &info, &error, &change)) return NativeStatus(error);
    const auto time = [](const FILETIME& value)
    {
        LARGE_INTEGER result{};
        result.LowPart = value.dwLowDateTime;
        result.HighPart = static_cast<LONG>(value.dwHighDateTime);
        return result;
    };
    if (!full)
    {
        const FILE_BASIC_INFO result{time(info.ftCreationTime), time(info.ftLastAccessTime),
            time(info.ftLastWriteTime), change, info.dwFileAttributes};
        return CopyConsoleBytes(output, &result, sizeof(result)) ? 0 : NtAccessViolation;
    }
    FILE_STANDARD_INFO standard{};
    if (!storage.GetFileStandardInfo(file, &standard, &error)) return NativeStatus(error);
    const GuestFileNetworkOpenInfo result{time(info.ftCreationTime), time(info.ftLastAccessTime),
        time(info.ftLastWriteTime), change, standard.AllocationSize, standard.EndOfFile, info.dwFileAttributes};
    return CopyConsoleBytes(output, &result, sizeof(result)) ? 0 : NtAccessViolation;
}

LONG QueryNativeFileAttributes(const GuestObjectAttributes* attributes, void* output, bool full)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    if (!ProbeNativeOutput(output, full ? sizeof(GuestFileNetworkOpenInfo) : sizeof(FILE_BASIC_INFO)))
        return NtAccessViolation;
    struct MetadataFile
    {
        GuestStorageContext& storage;
        HANDLE handle = INVALID_HANDLE_VALUE;
        ~MetadataFile() { if (handle != INVALID_HANDLE_VALUE) storage.CloseFile(handle, nullptr); }
    } file{*storage};
    try
    {
        std::wstring path;
        const LONG status = CaptureNativeFileQueryPath(attributes, *storage, path);
        if (status) return status;
        DWORD error = ERROR_SUCCESS;
        if (!storage->CreateFile(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr, &file.handle, &error)) return NativeStatus(error);
        return ReadNativeFileAttributes(*storage, file.handle, output, full);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtQueryAttributesFile(const GuestObjectAttributes* attributes, FILE_BASIC_INFO* output)
{
    return QueryNativeFileAttributes(attributes, output, false);
}

LONG NTAPI GuestNtQueryFullAttributesFile(const GuestObjectAttributes* attributes, GuestFileNetworkOpenInfo* output)
{
    return QueryNativeFileAttributes(attributes, output, true);
}

enum class GuestDirectoryInfoClass : ULONG
{
    Directory = 1, Full, Both, Names = 12, IdBoth = 37, IdFull, IdExtended = 60
};

bool IncludesDirectoryEntryIds(GuestDirectoryInfoClass kind)
{
    return kind == GuestDirectoryInfoClass::IdBoth || kind == GuestDirectoryInfoClass::IdFull ||
        kind == GuestDirectoryInfoClass::IdExtended;
}

ULONG DirectoryNameOffset(GuestDirectoryInfoClass kind)
{
    // Offsets of FileName in the corresponding NT x64 ABI structures.
    switch (kind)
    {
    case GuestDirectoryInfoClass::Directory: return 64;
    case GuestDirectoryInfoClass::Full: return offsetof(FILE_FULL_DIR_INFO, FileName);
    case GuestDirectoryInfoClass::Both: return 94;
    case GuestDirectoryInfoClass::Names: return 12;
    case GuestDirectoryInfoClass::IdBoth: return offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
    case GuestDirectoryInfoClass::IdFull: return 80;
    case GuestDirectoryInfoClass::IdExtended: return offsetof(FILE_ID_EXTD_DIR_INFO, FileName);
    }
    return 0;
}

struct GuestDirectoryHeader
{
    ULONG nextEntryOffset;
    ULONG fileIndex;
    FILETIME creationTime, accessTime, writeTime, changeTime;
    ULONGLONG endOfFile, allocationSize;
    ULONG attributes, nameBytes;
};
static_assert(sizeof(GuestDirectoryHeader) == 64, "FILE_DIRECTORY_INFORMATION header x64 ABI");

void WriteGuestDirectoryHeader(BYTE* output, GuestDirectoryInfoClass kind, const WIN32_FIND_DATAW& item,
    ULONG nameBytes, ULONGLONG fileId)
{
    if (kind == GuestDirectoryInfoClass::Names)
    {
        const ULONG namesHeader[]{0, 0, nameBytes};
        memcpy(output, namesHeader, sizeof(namesHeader));
        return;
    }
    const ULONGLONG size = (static_cast<ULONGLONG>(item.nFileSizeHigh) << 32) | item.nFileSizeLow;
    const GuestDirectoryHeader header{0, 0, item.ftCreationTime, item.ftLastAccessTime,
        item.ftLastWriteTime, item.ftLastWriteTime, size, size, item.dwFileAttributes, nameBytes};
    memcpy(output, &header, sizeof(header));
    if (kind == GuestDirectoryInfoClass::Both || kind == GuestDirectoryInfoClass::IdBoth)
    {
        const auto shortBytes = static_cast<BYTE>((std::min)(std::wcslen(item.cAlternateFileName), size_t{12})
            * sizeof(wchar_t));
        output[68] = shortBytes;
        memcpy(output + 70, item.cAlternateFileName, shortBytes);
    }
    if (kind == GuestDirectoryInfoClass::IdBoth)
        memcpy(output + offsetof(FILE_ID_BOTH_DIR_INFO, FileId), &fileId, sizeof(fileId));
    else if (kind == GuestDirectoryInfoClass::IdExtended)
        memcpy(output + offsetof(FILE_ID_EXTD_DIR_INFO, FileId), &fileId, sizeof(fileId));
    else if (kind == GuestDirectoryInfoClass::IdFull)
        memcpy(output + 72, &fileId, sizeof(fileId));
}

LONG WriteGuestDirectoryEntries(const std::vector<WIN32_FIND_DATAW>& entries, size_t& next, bool first,
    GuestStorageContext& storage, const std::wstring& directoryPath, GuestDirectoryInfoClass kind,
    ULONG nameOffset, bool single, void* output, ULONG length, GuestIoStatus* io)
{
    constexpr LONG NoSuchFile = static_cast<LONG>(0xc000000fu);
    constexpr LONG NoMoreFiles = static_cast<LONG>(0x80000006u);
    constexpr LONG Overflow = static_cast<LONG>(0x80000005u);
    const ULONG alignment = kind == GuestDirectoryInfoClass::Names ? 4 : 8;
    std::vector<BYTE> packed;
    size_t cursor = next;
    ULONG offset = 0, previousOffset = 0;
    LONG status = cursor == entries.size() ? (first ? NoSuchFile : NoMoreFiles) : 0;
    while (cursor < entries.size())
    {
        const auto& item = entries[cursor];
        const ULONG nameBytes = static_cast<ULONG>(std::wcslen(item.cFileName) * sizeof(wchar_t));
        const ULONG entrySize = nameOffset + nameBytes;
        const ULONG remaining = (length - offset) & ~ULONG{1};
        if (remaining < nameOffset || (entrySize > remaining && cursor != next)) break;
        const ULONG bytes = (std::min)(entrySize, remaining);
        packed.resize(static_cast<size_t>(offset) + bytes, 0);
        if (offset)
        {
            const ULONG stride = offset - previousOffset;
            memcpy(packed.data() + previousOffset, &stride, sizeof(stride));
        }
        const ULONGLONG fileId = directoryPath.empty() ? 0 :
            storage.GetDirectoryEntryId(directoryPath, item.cFileName);
        WriteGuestDirectoryHeader(packed.data() + offset, kind, item, nameBytes, fileId);
        memcpy(packed.data() + offset + nameOffset, item.cFileName, bytes - nameOffset);
        if (bytes < entrySize) { status = Overflow; break; }
        ++cursor;
        if (single) break;
        const auto aligned = (static_cast<ULONGLONG>(offset) + entrySize + alignment - 1) & ~(ULONGLONG{alignment} - 1);
        if (aligned >= length) break;
        previousOffset = offset;
        offset = static_cast<ULONG>(aligned);
    }
    if (!packed.empty() && !CopyConsoleBytes(output, packed.data(), packed.size())) return NtAccessViolation;
    const GuestIoStatus result{status, packed.size()};
    if (!CopyConsoleBytes(io, &result, sizeof(result))) return NtAccessViolation;
    next = cursor;
    return status;
}

LONG NTAPI GuestNtQueryDirectoryFile(HANDLE handle, HANDLE event, GuestNativeIoApc apc, void* context,
    GuestIoStatus* io, void* output, ULONG length, GuestDirectoryInfoClass kind,
    BOOLEAN single, const GuestUnicodeString* filter, BOOLEAN restart)
{
    const PreserveNativeLastError preserve;
    const ULONG nameOffset = DirectoryNameOffset(kind);
    if (!nameOffset) return NtInvalidInfoClass;
    const ULONG alignment = kind == GuestDirectoryInfoClass::Names ? 4 : 8;
    const ULONG minimum = (nameOffset + static_cast<ULONG>(sizeof(wchar_t)) + alignment - 1) & ~(alignment - 1);
    if (length < minimum) return NtLengthMismatch;
    const auto storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    if (!storage || !kernel) return NtInvalidHandle;
    const auto file = storage->CaptureDiskFile(handle);
    if (!file.Identity()) return NtInvalidHandle;
    if (apc || storage->IoCompletionBinding(handle).port) return NtNotSupported;
    if (context || (event && !file.IsOverlapped())) return NtInvalidParameter;
    if (!ProbeNativeOutput(io, sizeof(*io)) || !ProbeNativeOutput(output, length)) return NtAccessViolation;
    try
    {
        DWORD error = ERROR_SUCCESS;
        GuestKernelContext::IoEvent completion;
        if (event && !kernel->CaptureIoEvent(event, completion, &error)) return NativeObjectStatus(error);
        std::wstring directoryPath;
        if (IncludesDirectoryEntryIds(kind) && !storage->GetFilePath(handle, &directoryPath, &error))
            return NativeObjectStatus(error);
        LONG status = 0;
        const auto capture = [&](std::wstring& pattern, DWORD* captureError)
        {
            if (filter) status = CaptureRegistryString(filter, pattern);
            if (!status && pattern.find_first_of(L"\\/:") != std::wstring::npos) status = NtObjectNameInvalid;
            if (status) { *captureError = ERROR_INVALID_NAME; return false; }
            if (pattern.empty()) pattern = L"*";
            return true;
        };
        const auto read = [&](const std::vector<WIN32_FIND_DATAW>& entries, size_t& next, bool first)
        {
            status = WriteGuestDirectoryEntries(entries, next, first, *storage, directoryPath, kind,
                nameOffset, single != FALSE, output, length, io);
        };
        if (!storage->QueryDirectory(handle, restart != FALSE, capture, read, &error) && !status)
            status = error == ERROR_DIRECTORY ? static_cast<LONG>(0xc0000103u) : NativeObjectStatus(error);
        completion.Set(true);
        return status;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

DWORD QueryWin32GuestDirectory(HANDLE directory, FILE_INFO_BY_HANDLE_CLASS kind, void* output, DWORD capacity)
{
    const bool restart = kind == FileFullDirectoryRestartInfo || kind == FileIdBothDirectoryRestartInfo ||
        kind == FileIdExtdDirectoryRestartInfo;
    auto nativeClass = GuestDirectoryInfoClass::Full;
    if (kind == FileIdBothDirectoryInfo || kind == FileIdBothDirectoryRestartInfo)
        nativeClass = GuestDirectoryInfoClass::IdBoth;
    else if (kind == FileIdExtdDirectoryInfo || kind == FileIdExtdDirectoryRestartInfo)
        nativeClass = GuestDirectoryInfoClass::IdExtended;

    GuestIoStatus io{};
    switch (GuestNtQueryDirectoryFile(directory, nullptr, nullptr, nullptr,
        &io, output, capacity, nativeClass, FALSE, nullptr, static_cast<BOOLEAN>(restart)))
    {
    case 0: return ERROR_SUCCESS;
    case NtLengthMismatch: return ERROR_BAD_LENGTH;
    case NtAccessViolation: return ERROR_NOACCESS;
    case NtInvalidHandle: return ERROR_INVALID_HANDLE;
    case NtInvalidParameter: return ERROR_INVALID_PARAMETER;
    case static_cast<LONG>(0x80000005u): return ERROR_MORE_DATA;
    case static_cast<LONG>(0x80000006u): return ERROR_NO_MORE_FILES;
    case static_cast<LONG>(0xc000000fu):
    case static_cast<LONG>(0xc0000034u): return ERROR_FILE_NOT_FOUND;
    case static_cast<LONG>(0xc000003au): return ERROR_PATH_NOT_FOUND;
    case static_cast<LONG>(0xc0000022u): return ERROR_ACCESS_DENIED;
    case static_cast<LONG>(0xc0000017u): return ERROR_NOT_ENOUGH_MEMORY;
    case static_cast<LONG>(0xc0000103u): return ERROR_DIRECTORY;
    default: return ERROR_NOT_SUPPORTED;
    }
}

constexpr ULONG GuestFileCompletionInformation = 30;
constexpr ULONG GuestFileIoCompletionNotificationInformation = 41;
constexpr ULONG GuestFileBasicInformation = 4;
constexpr ULONG GuestFileStandardInformation = 5;
constexpr ULONG GuestFileInternalInformation = 6;
constexpr ULONG GuestFileEaInformation = 7;
constexpr ULONG GuestFileAccessInformation = 8;
constexpr ULONG GuestFileNameInformation = 9;
constexpr ULONG GuestFileRenameInformation = 10;
constexpr ULONG GuestFileDispositionInformation = 13;
constexpr ULONG GuestFilePositionInformation = 14;
constexpr ULONG GuestFileAlignmentInformation = 17;
constexpr ULONG GuestFileAllocationInformation = 19;
constexpr ULONG GuestFileEndOfFileInformation = 20;
constexpr ULONG GuestFileNetworkOpenInformation = 34;
constexpr ULONG GuestFileAttributeTagInformation = 35;
constexpr ULONG GuestFileNormalizedNameInformation = 48;
constexpr ULONG GuestFileIdInformation = 59;
constexpr ULONG GuestFileDispositionInformationEx = 64;
constexpr ULONG GuestFileRenameInformationEx = 65;
static_assert(sizeof(FILE_STANDARD_INFO) == 24, "FILE_STANDARD_INFORMATION x64 ABI");
struct GuestFileCompletion
{
    HANDLE port;
    ULONG_PTR key;
};
static_assert(sizeof(GuestFileCompletion) == 16, "FILE_COMPLETION_INFORMATION x64 ABI");

LONG TransferNativeFile(HANDLE handle, HANDLE event, GuestNativeIoApc apc, void* context, GuestIoStatus* io,
    void* buffer, ULONG length, const LARGE_INTEGER* byteOffset, const ULONG* key, bool writing)
{
    const auto storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    if (!storage || !kernel) return NtInvalidHandle;
    const auto file = storage->CaptureDiskFile(handle);
    if (!file.Identity()) return NtInvalidHandle;
    if (!ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;

    constexpr LONGLONG UseFilePointer = -2;
    constexpr LONGLONG WriteToEnd = -1;
    LARGE_INTEGER start{};
    start.QuadPart = UseFilePointer;
    ULONG lockKey = 0;
    if ((byteOffset && !CopyConsoleBytes(&start, byteOffset, sizeof(start))) ||
        (key && !CopyConsoleBytes(&lockKey, key, sizeof(lockKey)))) return NtAccessViolation;
    const bool allowsFilePointer = !file.IsOverlapped() || (byteOffset && writing && file.IsAppendOnly());
    if (start.QuadPart < 0 &&
        !(start.QuadPart == UseFilePointer && allowsFilePointer) &&
        !(start.QuadPart == WriteToEnd && writing)) return NtInvalidParameter;
    if (length > GuestStorageContext::MaximumTransferSize()) return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    if (length && (!buffer || (!writing && !ProbeNativeOutput(buffer, length)))) return NtAccessViolation;
    const DWORD access = file.ValidateAccess(writing);
    if (access == ERROR_INVALID_FUNCTION) return static_cast<LONG>(0xc0000010u);
    if (access) return NativeObjectStatus(access);

    // Native event handles can carry tag bits. ApcContext alone determines
    // whether an IOCP receives this request's completion.
    const HANDLE waitEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(event) & ~ULONG_PTR{3});
    const ULONGLONG offset = static_cast<ULONGLONG>(start.QuadPart);
    if (file.IsOverlapped())
    {
        const GuestDiskCompletionTarget target{io, context, waitEvent, nullptr, apc, false};
        const DWORD result = QueueGuestDiskRequest(*storage, handle, file, writing, buffer, length, offset, target, lockKey);
        if (result == ERROR_IO_PENDING) return 0x103L;
        if (result == ERROR_NOACCESS) return NtAccessViolation;
        return NativeObjectStatus(result);
    }

    try
    {
        GuestKernelContext::IoEvent completionEvent;
        DWORD error = ERROR_SUCCESS;
        if (waitEvent && !kernel->CaptureIoEvent(waitEvent, completionEvent, &error)) return NativeObjectStatus(error);
        std::vector<BYTE> staging(length);
        if (writing && length && !CopyConsoleBytes(staging.data(), buffer, length)) return NtAccessViolation;
        const auto signal = storage->LookupFileSignal(handle);
        signal.Begin();
        completionEvent.Set(false);
        DWORD transferred = 0;
        error = GuestStorageContext::TransferDiskFile(file, writing, offset, staging.data(), length,
            transferred, Concurrency::cancellation_token::none(), true, lockKey);
        if (!writing && !error && transferred && !CopyConsoleBytes(buffer, staging.data(), transferred))
        {
            error = ERROR_NOACCESS;
            transferred = 0;
        }
        const ULONG status = static_cast<ULONG>(GuestNtStatusForIoError(error));
        const bool published = WriteGuestIoStatus(io, status, transferred);
        completionEvent.Set(true);
        signal.Complete();
        return published ? static_cast<LONG>(status) : NtAccessViolation;
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG WINAPI GuestNtReadFile(HANDLE handle, HANDLE event, GuestNativeIoApc apc, void* context, GuestIoStatus* io,
    void* buffer, ULONG length, const LARGE_INTEGER* byteOffset, const ULONG* key)
{
    return TransferNativeFile(handle, event, apc, context, io, buffer, length, byteOffset, key, false);
}

LONG WINAPI GuestNtWriteFile(HANDLE handle, HANDLE event, GuestNativeIoApc apc, void* context, GuestIoStatus* io,
    const void* buffer, ULONG length, const LARGE_INTEGER* byteOffset, const ULONG* key)
{
    return TransferNativeFile(handle, event, apc, context, io, const_cast<void*>(buffer), length, byteOffset, key, true);
}

LONG WINAPI GuestNtLockFile(HANDLE handle, HANDLE event, GuestNativeIoApc apc, void* context,
    GuestIoStatus* io, const LARGE_INTEGER* byteOffset, const LARGE_INTEGER* length,
    ULONG key, BOOLEAN failImmediately, BOOLEAN exclusive)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    LARGE_INTEGER start{}, extent{};
    if (!ProbeNativeOutput(io, sizeof(*io)) || !byteOffset || !length ||
        !CopyConsoleBytes(&start, byteOffset, sizeof(start)) ||
        !CopyConsoleBytes(&extent, length, sizeof(extent))) return NtAccessViolation;
    const HANDLE waitEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(event) & ~ULONG_PTR{3});
    const GuestDiskCompletionTarget target{io, context, waitEvent, nullptr, apc, false};
    const DWORD error = RequestGuestRangeLock(*storage, handle, static_cast<ULONGLONG>(start.QuadPart),
        static_cast<ULONGLONG>(extent.QuadPart), exclusive != FALSE, failImmediately != FALSE, key, target);
    if (error == ERROR_OPERATION_ABORTED) ExitGuestThreadOnShutdown();
    if (error == ERROR_LOCK_VIOLATION) return static_cast<LONG>(0xc0000055u);
    return static_cast<LONG>(GuestNtStatusForIoError(error));
}

LONG WINAPI GuestNtUnlockFile(HANDLE handle, GuestIoStatus* io, const LARGE_INTEGER* byteOffset,
    const LARGE_INTEGER* length, ULONG key)
{
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    LARGE_INTEGER start{}, extent{};
    if (!ProbeNativeOutput(io, sizeof(*io)) || !byteOffset || !length ||
        !CopyConsoleBytes(&start, byteOffset, sizeof(start)) ||
        !CopyConsoleBytes(&extent, length, sizeof(extent))) return NtAccessViolation;
    DWORD error = ERROR_SUCCESS;
    storage->UnlockFileRange(handle, static_cast<ULONGLONG>(start.QuadPart),
        static_cast<ULONGLONG>(extent.QuadPart), &error, key);
    const auto status = GuestNtStatusForIoError(error);
    return WriteGuestIoStatus(io, status, 0) ? static_cast<LONG>(status) : NtAccessViolation;
}

LONG CancelNativeFileIo(HANDLE file, const GuestIoStatus* request, GuestIoStatus* output, bool allThreads)
{
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    const auto storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    const auto description = storage ? storage->RetainFileDescription(file) : nullptr;
    if (!kernel || !description) return NtInvalidHandle;
    const auto filter = reinterpret_cast<LPOVERLAPPED>(const_cast<GuestIoStatus*>(request));
    const bool matched = CancelGuestFileRequests(description.get(), kernel,
        allThreads ? 0 : BridgeGetCurrentThreadId(), filter);
    const ULONG status = allThreads && !matched ? 0xc0000225u : 0; // STATUS_NOT_FOUND
    return WriteGuestIoStatus(output, status, 0) ? static_cast<LONG>(status) : NtAccessViolation;
}

LONG WINAPI GuestNtCancelIoFile(HANDLE file, GuestIoStatus* output)
{
    return CancelNativeFileIo(file, nullptr, output, false);
}

LONG WINAPI GuestNtCancelIoFileEx(HANDLE file, const GuestIoStatus* request, GuestIoStatus* output)
{
    return CancelNativeFileIo(file, request, output, true);
}

LONG SetNativeFileCompletion(HANDLE handle, GuestIoStatus* io, const void* information, ULONG length, ULONG kind)
{
    const bool association = kind == GuestFileCompletionInformation;
    const size_t required = association ? sizeof(GuestFileCompletion) : sizeof(ULONG);
    if (length < required) return NtLengthMismatch;
    if (!information || !ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;
    const auto storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    if (!storage || !kernel) return NtInvalidHandle;
    const auto file = storage->CaptureDiskFile(handle);
    if (!file.Identity()) return NtInvalidHandle;
    if (!file.IsOverlapped()) return NtInvalidParameter;

    DWORD error = ERROR_SUCCESS;
    if (association)
    {
        GuestFileCompletion binding{};
        if (!CopyConsoleBytes(&binding, information, sizeof(binding))) return NtAccessViolation;
        const auto port = kernel->LookupIoPort(binding.port, &error, GuestKernelContext::IoCompletionModify, true);
        if (!port || !storage->BindIoCompletionPort(handle, port, binding.key, &error))
            return NativeObjectStatus(error);
    }
    else
    {
        ULONG flags = 0;
        if (!CopyConsoleBytes(&flags, information, sizeof(flags))) return NtAccessViolation;
        // Native FileIoCompletionNotificationInformation also records the
        // fast-I/O user-event bit. Guest files use the regular completion path.
        constexpr ULONG SkipFastIoEvent = 0x4;
        constexpr ULONG Available = FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE | SkipFastIoEvent;
        if (!storage->SetIoCompletionModes(handle, static_cast<UCHAR>(flags & Available), &error))
            return NativeObjectStatus(error);
    }
    const GuestIoStatus result{};
    return CopyConsoleBytes(io, &result, sizeof(result)) ? 0 : NtAccessViolation;
}

LONG QueryNativeFileName(GuestStorageContext& storage, HANDLE handle, GuestIoStatus* io,
    void* information, ULONG length)
{
    if (length < sizeof(FILE_NAME_INFO)) return NtLengthMismatch;
    if (!ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;
    DWORD written = 0;
    const DWORD error = QueryGuestFileNameInfo(storage, handle, information, length, written);
    if (error != ERROR_SUCCESS && error != ERROR_MORE_DATA)
        return error == ERROR_NOACCESS ? NtAccessViolation : NativeStatus(error);
    const LONG status = error == ERROR_MORE_DATA ? static_cast<LONG>(0x80000005u) : 0;
    const GuestIoStatus result{status, written};
    return CopyConsoleBytes(io, &result, sizeof(result)) ? status : NtAccessViolation;
}

LONG WINAPI GuestNtQueryInformationFile(HANDLE handle, GuestIoStatus* io, void* information, ULONG length, ULONG kind)
{
    const auto storage = CurrentGuestStorageContext();
    if (kind == GuestFileNameInformation || kind == GuestFileNormalizedNameInformation)
        return storage ? QueryNativeFileName(*storage, handle, io, information, length) : NtInvalidHandle;
    size_t required = 0;
    switch (kind)
    {
    case GuestFileBasicInformation: required = sizeof(FILE_BASIC_INFO); break;
    case GuestFileNetworkOpenInformation: required = sizeof(GuestFileNetworkOpenInfo); break;
    case GuestFileStandardInformation: required = sizeof(FILE_STANDARD_INFO); break;
    case GuestFileInternalInformation: required = sizeof(LARGE_INTEGER); break;
    case GuestFileIdInformation: required = sizeof(FILE_ID_INFO); break;
    case GuestFileAttributeTagInformation: required = sizeof(FILE_ATTRIBUTE_TAG_INFO); break;
    case GuestFileEaInformation:
    case GuestFileAccessInformation: required = sizeof(ULONG); break;
    case GuestFilePositionInformation: required = sizeof(LARGE_INTEGER); break;
    case GuestFileAlignmentInformation: required = sizeof(FILE_ALIGNMENT_INFO); break;
    case GuestFileIoCompletionNotificationInformation: required = sizeof(ULONG); break;
    default: return NtInvalidInfoClass;
    }
    if (length < required) return NtLengthMismatch;
    if (!ProbeNativeOutput(information, required) || !ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;
    if (kind == GuestFileAlignmentInformation)
    {
        FILE_ALIGNMENT_INFO alignment{};
        const DWORD error = QueryGuestFileAlignment(handle, alignment);
        if (error) return NativeStatus(error);
        if (!CopyConsoleBytes(information, &alignment, required)) return NtAccessViolation;
        const GuestIoStatus result{0, required};
        return CopyConsoleBytes(io, &result, sizeof(result)) ? 0 : NtAccessViolation;
    }
    if (!storage || !storage->OwnsFile(handle)) return NtInvalidHandle;
    DWORD error = ERROR_SUCCESS;
    if (kind == GuestFileBasicInformation || kind == GuestFileNetworkOpenInformation)
    {
        const LONG status = ReadNativeFileAttributes(*storage, handle, information, kind == GuestFileNetworkOpenInformation);
        if (status) return status;
    }
    else if (kind == GuestFileStandardInformation)
    {
        FILE_STANDARD_INFO standard{};
        if (!storage->GetFileStandardInfo(handle, &standard, &error)) return NativeStatus(error);
        if (!CopyConsoleBytes(information, &standard, required)) return NtAccessViolation;
    }
    else if (kind == GuestFileInternalInformation || kind == GuestFileIdInformation)
    {
        FILE_ID_INFO identity{};
        if (!storage->GetFileId(handle, identity, &error)) return NativeStatus(error);
        const void* source = kind == GuestFileIdInformation ? static_cast<const void*>(&identity) :
            static_cast<const void*>(identity.FileId.Identifier);
        if (!CopyConsoleBytes(information, source, required)) return NtAccessViolation;
    }
    else if (kind == GuestFileAttributeTagInformation)
    {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!storage->GetFileInformation(handle, &info, &error)) return NativeStatus(error);
        const FILE_ATTRIBUTE_TAG_INFO result{info.dwFileAttributes, 0};
        if (!CopyConsoleBytes(information, &result, required)) return NtAccessViolation;
    }
    else if (kind == GuestFilePositionInformation)
    {
        LARGE_INTEGER position{};
        if (!storage->SetFilePointer(handle, {}, &position, FILE_CURRENT, &error)) return NativeStatus(error);
        if (!CopyConsoleBytes(information, &position, required)) return NtAccessViolation;
    }
    else
    {
        DWORD value = 0; // The virtual filesystem has no extended attribute data.
        if (kind == GuestFileIoCompletionNotificationInformation) value = storage->IoCompletionBinding(handle).modes;
        else if (kind == GuestFileAccessInformation && !storage->GetFileGrantedAccess(handle, &value, &error))
            return NativeStatus(error);
        if (!CopyConsoleBytes(information, &value, required)) return NtAccessViolation;
    }
    const GuestIoStatus result{0, required};
    return CopyConsoleBytes(io, &result, sizeof(result)) ? 0 : NtAccessViolation;
}

LONG NativeFileUpdateStatus(DWORD error)
{
    switch (error)
    {
    case ERROR_NOACCESS: return NtAccessViolation;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return static_cast<LONG>(0xc000007fu); // STATUS_DISK_FULL
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return static_cast<LONG>(0xc0000035u);
    case ERROR_INVALID_NAME: return static_cast<LONG>(0xc0000033u);
    case ERROR_NOT_SAME_DEVICE: return static_cast<LONG>(0xc00000d4u);
    case ERROR_DIR_NOT_EMPTY: return static_cast<LONG>(0xc0000101u);
    case ERROR_FILENAME_EXCED_RANGE: return static_cast<LONG>(0xc0000106u);
    default: return NativeStatus(error);
    }
}

LONG NTAPI GuestNtDeleteFile(const GuestObjectAttributes* attributes)
{
    const PreserveNativeLastError preserve;
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    try
    {
        std::wstring path;
        const LONG status = CaptureNativeFileQueryPath(attributes, *storage, path);
        if (status) return status;
        DWORD error = ERROR_SUCCESS;
        return storage->DeleteGuestFile(path.c_str(), &error, true) ? 0 : NativeFileUpdateStatus(error);
    }
    catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
}

LONG NTAPI GuestNtFlushBuffersFile(HANDLE handle, GuestIoStatus* io)
{
    const PreserveNativeLastError preserve;
    const auto storage = CurrentGuestStorageContext();
    if (!storage) return NtInvalidHandle;
    if (!ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;
    DWORD access = 0, error = ERROR_SUCCESS;
    if (!storage->GetFileGrantedAccess(handle, &access, &error)) return NativeStatus(error);
    if (!(access & (FILE_WRITE_DATA | FILE_APPEND_DATA)))
        return static_cast<LONG>(0xc0000022u);
    const auto signal = storage->LookupFileSignal(handle);
    signal.Begin();
    const bool flushed = storage->FlushFile(handle, &error);
    const LONG status = flushed ? 0 : static_cast<LONG>(GuestNtStatusForIoError(error));
    const GuestIoStatus result{status, 0};
    const bool wrote = CopyConsoleBytes(io, &result, sizeof(result));
    signal.Complete();
    return wrote ? status : NtAccessViolation;
}

LONG WINAPI GuestNtSetInformationFile(HANDLE handle, GuestIoStatus* io, void* buffer, ULONG length, ULONG kind)
{
    if (kind == GuestFileCompletionInformation || kind == GuestFileIoCompletionNotificationInformation)
        return SetNativeFileCompletion(handle, io, buffer, length, kind);
    if (!ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;
    DWORD error = ERROR_SUCCESS;
    if (kind == GuestFilePositionInformation)
    {
        LARGE_INTEGER position{};
        if (length < sizeof(position)) return NtLengthMismatch;
        if (!buffer || !CopyConsoleBytes(&position, buffer, sizeof(position))) return NtAccessViolation;
        if (position.QuadPart < 0) return NtInvalidParameter;
        const auto storage = CurrentGuestStorageContext();
        if (!storage) return NtInvalidHandle;
        storage->SetFilePointer(handle, position, nullptr, FILE_BEGIN, &error);
    }
    else
    {
        FILE_INFO_BY_HANDLE_CLASS update;
        switch (kind)
        {
        case GuestFileBasicInformation: update = FileBasicInfo; break;
        case GuestFileRenameInformation: update = FileRenameInfo; break;
        case GuestFileDispositionInformation: update = FileDispositionInfo; break;
        case GuestFileAllocationInformation: update = FileAllocationInfo; break;
        case GuestFileEndOfFileInformation: update = FileEndOfFileInfo; break;
        case GuestFileDispositionInformationEx: update = FileDispositionInfoEx; break;
        case GuestFileRenameInformationEx: update = FileRenameInfoEx; break;
        default: return NtNotSupported;
        }
        error = SetGuestFileInformation(handle, update, buffer, length, true);
    }
    const LONG status = NativeFileUpdateStatus(error);
    const GuestIoStatus result{status, 0};
    return CopyConsoleBytes(io, &result, sizeof(result)) ? status : NtAccessViolation;
}
LONG WINAPI GuestNtFsControlFile(HANDLE,HANDLE,void*,void*,GuestIoStatus* io,ULONG code,void*,ULONG,void*,ULONG){
    // The virtual drive has no reparse points; other FSCTLs are explicitly unsupported.
    LONG status=code==0x000900a8u?static_cast<LONG>(0xc0000275u):static_cast<LONG>(0xc0000010u);NativeIoResult(io,status);return status;
}
LONG WINAPI GuestNtCancelSynchronousIoFile(HANDLE,GuestIoStatus*,GuestIoStatus* result){NativeIoResult(result,NtNotSupported);return NtNotSupported;}
enum class GuestFsInformationClass : ULONG
{
    Volume = 1, Size = 3, Device = 4, Attributes = 5, FullSize = 7, SectorSize = 11
};

struct GuestFsVolumeInfo
{
    LARGE_INTEGER created;
    ULONG serial, nameBytes;
    BOOLEAN supportsObjects;
    BYTE reserved;
    WCHAR name[1];
};
static_assert(sizeof(GuestFsVolumeInfo) == 24 && offsetof(GuestFsVolumeInfo, name) == 18);

struct GuestFsAttributeInfo
{
    ULONG flags;
    LONG maxComponent;
    ULONG nameBytes;
    WCHAR name[1];
};
static_assert(sizeof(GuestFsAttributeInfo) == 16 && offsetof(GuestFsAttributeInfo, name) == 12);

struct GuestFsSizeInfo
{
    LONGLONG totalUnits, callerFreeUnits;
    ULONG sectorsPerUnit, bytesPerSector;
};

struct GuestFsFullSizeInfo
{
    LONGLONG totalUnits, callerFreeUnits, actualFreeUnits;
    ULONG sectorsPerUnit, bytesPerSector;
};
static_assert(sizeof(GuestFsSizeInfo) == 24 && sizeof(GuestFsFullSizeInfo) == 32);

LONG WriteGuestVolumeInfo(GuestIoStatus* io, void* output, const void* data, size_t bytes,
    const wchar_t* name = nullptr, size_t nameBytes = 0, LONG status = 0)
{
    if (!output || !CopyConsoleBytes(output, data, bytes) ||
        (nameBytes && !CopyConsoleBytes(static_cast<BYTE*>(output) + bytes, name, nameBytes)))
        return NtAccessViolation;
    const GuestIoStatus result{status, bytes + nameBytes};
    return CopyConsoleBytes(io, &result, sizeof(result)) ? status : NtAccessViolation;
}

LONG NTAPI GuestNtQueryVolumeInformationFile(HANDLE handle, GuestIoStatus* io, void* output,
    ULONG length, GuestFsInformationClass kind) try
{
    const PreserveNativeLastError preserve;
    size_t minimum = 0;
    switch (kind)
    {
    case GuestFsInformationClass::Volume: minimum = sizeof(GuestFsVolumeInfo); break;
    case GuestFsInformationClass::Size: minimum = sizeof(GuestFsSizeInfo); break;
    case GuestFsInformationClass::Device: minimum = 2 * sizeof(ULONG); break;
    case GuestFsInformationClass::Attributes: minimum = sizeof(GuestFsAttributeInfo); break;
    case GuestFsInformationClass::FullSize: minimum = sizeof(GuestFsFullSizeInfo); break;
    case GuestFsInformationClass::SectorSize: minimum = sizeof(FILE_STORAGE_INFO); break;
    default: return NtInvalidInfoClass;
    }
    if (length < minimum) return NtLengthMismatch;
    if (!ProbeNativeOutput(io, sizeof(*io))) return NtAccessViolation;
    const auto storage = CurrentGuestStorageContext();
    const auto kernel = CurrentGuestKernelContext();
    const bool disk = storage && storage->OwnsFile(handle);
    const bool pipe = !disk && kernel && kernel->Pipes().Owns(handle);
    if (!disk && !pipe) return NtInvalidHandle;

    constexpr LONG overflow = static_cast<LONG>(0x80000005u);
    switch (kind)
    {
    case GuestFsInformationClass::Volume:
    {
        const wchar_t* label = disk ? GuestVolumeLabel : L"NamedPipe";
        GuestFsVolumeInfo data{};
        data.serial = disk ? GuestStorageContext::VolumeSerialNumber() : 0;
        data.nameBytes = static_cast<ULONG>(wcslen(label) * sizeof(wchar_t));
        constexpr ULONG header = offsetof(GuestFsVolumeInfo, name);
        const ULONG copied = (std::min)(data.nameBytes, length - header);
        return WriteGuestVolumeInfo(io, output, &data, header, label, copied, copied < data.nameBytes ? overflow : 0);
    }
    case GuestFsInformationClass::Attributes:
    {
        const wchar_t* fileSystem = disk ? GuestFileSystemName : L"NPFS";
        const ULONG nameBytes = static_cast<ULONG>(wcslen(fileSystem) * sizeof(wchar_t));
        constexpr ULONG header = offsetof(GuestFsAttributeInfo, name);
        const ULONG copied = (std::min)(nameBytes, length - header);
        const GuestFsAttributeInfo data{disk ? GuestFileSystemFlags : FILE_CASE_PRESERVED_NAMES,
            disk ? static_cast<LONG>(GuestMaximumFileComponent) : -1L, disk ? copied : nameBytes, {}};
        return WriteGuestVolumeInfo(io, output, &data, header, fileSystem, copied, copied < nameBytes ? overflow : 0);
    }
    case GuestFsInformationClass::Device:
    {
        const ULONG data[]{disk ? 0x7u : 0x11u, disk ? 0x20u : 0u}; // Disk, named pipe, mounted.
        return WriteGuestVolumeInfo(io, output, data, sizeof(data));
    }
    case GuestFsInformationClass::SectorSize:
    {
        if (pipe) return NtNotSupported;
        return WriteGuestVolumeInfo(io, output, &GuestStorageGeometry, sizeof(GuestStorageGeometry));
    }
    case GuestFsInformationClass::Size:
    case GuestFsInformationClass::FullSize:
    {
        ULARGE_INTEGER available{}, total{}, freeBytes{};
        DWORD error = ERROR_SUCCESS;
        if (disk && !storage->QueryDiskSpace(L"C:\\", available, total, freeBytes, &error)) return NativeStatus(error);
        const auto units = [](ULONGLONG bytes) { return static_cast<LONGLONG>(bytes / GuestClusterSize); };
        if (kind == GuestFsInformationClass::Size)
        {
            const GuestFsSizeInfo data{units(total.QuadPart), units(available.QuadPart),
                disk ? GuestSectorsPerCluster : 1u, disk ? GuestSectorSize : 1u};
            return WriteGuestVolumeInfo(io, output, &data, sizeof(data));
        }
        const GuestFsFullSizeInfo data{units(total.QuadPart), units(available.QuadPart),
            units(freeBytes.QuadPart), disk ? GuestSectorsPerCluster : 0u, disk ? GuestSectorSize : 0u};
        return WriteGuestVolumeInfo(io, output, &data, sizeof(data));
    }
    default: return NtInvalidInfoClass;
    }
}
catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
enum class GuestProcessInformationClass : ULONG
{
    Times = 4,
    DebugPort = 7,
    DefaultHardErrorMode = 12,
    Wow64Information = 26,
    ImageFileName = 27,
    BreakOnTermination = 29,
    DebugObjectHandle = 30,
    DebugFlags = 31,
    ImageFileNameWin32 = 43,
    CommandLine = 60,
    ProtectionInformation = 61,
    SubsystemInformation = 75
};

LONG QueryNativeGuestProcessString(HANDLE process, GuestProcessInformationClass kind, void* output,
    ULONG length, ULONG* returned)
{
    const PreserveNativeLastError preserve;
    try
    {
        std::wstring path;
        if (kind == GuestProcessInformationClass::CommandLine)
        {
            const auto kernel = CurrentGuestKernelContext();
            DWORD error = ERROR_INVALID_HANDLE;
            if (!kernel || !kernel->GetProcessCommandLine(process, path, &error)) return NativeStatus(error);
        }
        else if (!GetGuestProcessImagePath(process, kind == GuestProcessInformationClass::ImageFileName, path))
            return NativeStatus(BridgeGetLastError());
        if (path.size() > (0xffffu / sizeof(wchar_t)) - 1) return NtLengthMismatch;
        const auto textBytes = static_cast<USHORT>(path.size() * sizeof(wchar_t));
        const auto capacity = static_cast<USHORT>(textBytes + sizeof(wchar_t));
        const ULONG required = sizeof(GuestUnicodeString) + capacity;
        if (returned && !CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
        if (length < required) return NtLengthMismatch;
        if (!output) return NtAccessViolation;

        auto buffer = reinterpret_cast<wchar_t*>(static_cast<BYTE*>(output) + sizeof(GuestUnicodeString));
        GuestUnicodeString result{};
        result.length = textBytes;
        result.maximumLength = capacity;
        result.buffer = buffer;
        if (!CopyConsoleBytes(buffer, path.c_str(), capacity) ||
            !CopyConsoleBytes(output, &result, sizeof(result))) return NtAccessViolation;
        return 0;
    }
    catch (const std::bad_alloc&)
    {
        return NativeStatus(ERROR_NOT_ENOUGH_MEMORY);
    }
}

LONG NativeWaitRegistrationStatus(DWORD error)
{
    if (error == ERROR_IO_PENDING) return 0x103L; // STATUS_PENDING
    if (error == ERROR_NOACCESS) return NtAccessViolation;
    if (error == ERROR_OPERATION_ABORTED) return static_cast<LONG>(0xc0000120u);
    if (error == ERROR_POSSIBLE_DEADLOCK) return static_cast<LONG>(0xc0000194u);
    return NativeStatus(error);
}

LONG NTAPI GuestRtlRegisterWait(PHANDLE output, HANDLE target, WAITORTIMERCALLBACK callback,
    void* context, ULONG milliseconds, ULONG flags)
{
    const PreserveNativeLastError preserve;
    return BridgeRegisterWaitForSingleObject(output, target, callback, context, milliseconds, flags)
        ? 0 : NativeWaitRegistrationStatus(BridgeGetLastError());
}

LONG NTAPI GuestRtlDeregisterWaitEx(HANDLE wait, HANDLE completion)
{
    const PreserveNativeLastError preserve;
    return BridgeUnregisterWaitEx(wait, completion) ? 0 : NativeWaitRegistrationStatus(BridgeGetLastError());
}

LONG NTAPI GuestRtlDeregisterWait(HANDLE wait)
{
    return GuestRtlDeregisterWaitEx(wait, nullptr);
}

LONG NTAPI GuestTpAllocTimer(PTP_TIMER* output, PTP_TIMER_CALLBACK callback,
    void* context, PTP_CALLBACK_ENVIRON environment)
{
    const PreserveNativeLastError preserve;
    if (!output) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    const PTP_TIMER timer = BridgeCreateThreadpoolTimer(callback, context, environment);
    if (!timer) return NativeWaitRegistrationStatus(BridgeGetLastError());
    if (CopyConsoleBytes(output, &timer, sizeof(timer))) return 0;
    BridgeCloseThreadpoolTimer(timer);
    return NtAccessViolation;
}

void NTAPI GuestTpSetTimer(PTP_TIMER timer, const LARGE_INTEGER* due, LONG period, LONG window)
{
    const PreserveNativeLastError preserve;
    LARGE_INTEGER time{};
    if (due && !CopyConsoleBytes(&time, due, sizeof(time))) return;
    FILETIME value{time.LowPart, static_cast<DWORD>(time.HighPart)};
    BridgeSetThreadpoolTimer(timer, due ? &value : nullptr, static_cast<DWORD>(period), static_cast<DWORD>(window));
}

BOOL NTAPI GuestTpIsTimerSet(PTP_TIMER timer)
{
    const PreserveNativeLastError preserve;
    return BridgeIsThreadpoolTimerSet(timer);
}

void NTAPI GuestTpWaitForTimer(PTP_TIMER timer, BOOL cancel)
{
    const PreserveNativeLastError preserve;
    BridgeWaitForThreadpoolTimerCallbacks(timer, cancel);
}

void NTAPI GuestTpReleaseTimer(PTP_TIMER timer)
{
    const PreserveNativeLastError preserve;
    BridgeCloseThreadpoolTimer(timer);
}

LONG NTAPI GuestTpAllocWork(PTP_WORK* output, PTP_WORK_CALLBACK callback,
    void* context, PTP_CALLBACK_ENVIRON environment)
{
    const PreserveNativeLastError preserve;
    if (!output) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    const PTP_WORK work = BridgeCreateThreadpoolWork(callback, context, environment);
    if (!work) return NativeWaitRegistrationStatus(BridgeGetLastError());
    if (CopyConsoleBytes(output, &work, sizeof(work))) return 0;
    BridgeCloseThreadpoolWork(work);
    return NtAccessViolation;
}

void NTAPI GuestTpPostWork(PTP_WORK work)
{
    const PreserveNativeLastError preserve;
    BridgeSubmitThreadpoolWork(work);
}

void NTAPI GuestTpReleaseWork(PTP_WORK work)
{
    const PreserveNativeLastError preserve;
    BridgeCloseThreadpoolWork(work);
}

void NTAPI GuestTpWaitForWork(PTP_WORK work, BOOL cancel)
{
    const PreserveNativeLastError preserve;
    BridgeWaitForThreadpoolWorkCallbacks(work, cancel);
}

LONG NTAPI GuestTpSimpleTryPost(PTP_SIMPLE_CALLBACK callback, void* context,
    PTP_CALLBACK_ENVIRON environment)
{
    const PreserveNativeLastError preserve;
    return BridgeTrySubmitThreadpoolCallback(callback, context, environment)
        ? 0 : NativeWaitRegistrationStatus(BridgeGetLastError());
}

LONG NTAPI GuestRtlQueueWorkItem(LPTHREAD_START_ROUTINE callback, void* context, ULONG flags)
{
    const PreserveNativeLastError preserve;
    return BridgeQueueUserWorkItem(callback, context, flags)
        ? 0 : NativeWaitRegistrationStatus(BridgeGetLastError());
}

LONG NTAPI GuestTpAllocWait(PTP_WAIT* output, PTP_WAIT_CALLBACK callback,
    void* context, PTP_CALLBACK_ENVIRON environment)
{
    const PreserveNativeLastError preserve;
    if (!output) return NtInvalidParameter;
    if (!ProbeNativeOutput(output, sizeof(*output))) return NtAccessViolation;
    const PTP_WAIT wait = BridgeCreateThreadpoolWait(callback, context, environment);
    if (!wait) return NativeWaitRegistrationStatus(BridgeGetLastError());
    if (CopyConsoleBytes(output, &wait, sizeof(wait))) return 0;
    BridgeCloseThreadpoolWait(wait);
    return NtAccessViolation;
}

void NTAPI GuestTpSetWait(PTP_WAIT wait, HANDLE target, const LARGE_INTEGER* due)
{
    const PreserveNativeLastError preserve;
    LARGE_INTEGER value{};
    if (target && due && !CopyConsoleBytes(&value, due, sizeof(value))) return;
    FILETIME time{value.LowPart, static_cast<DWORD>(value.HighPart)};
    BridgeSetThreadpoolWait(wait, target, target && due ? &time : nullptr);
}

void NTAPI GuestTpReleaseWait(PTP_WAIT wait)
{
    const PreserveNativeLastError preserve;
    BridgeCloseThreadpoolWait(wait);
}

void NTAPI GuestTpWaitForWait(PTP_WAIT wait, BOOL cancel)
{
    const PreserveNativeLastError preserve;
    BridgeWaitForThreadpoolWaitCallbacks(wait, cancel);
}

LONG QueryNativeGuestCompletionTimes(HANDLE handle, bool process, void* output, ULONG length, ULONG* returned)
{
    struct NativeTimes
    {
        FILETIME creation;
        FILETIME exit;
        ULONGLONG kernel;
        ULONGLONG user;
    };
    static_assert(sizeof(NativeTimes) == 32, "KERNEL_USER_TIMES x64 ABI");
    constexpr ULONG required = sizeof(NativeTimes);
    if (length != required) return NtLengthMismatch;
    GuestKernelContext::CompletionTimes times;
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->GetCompletionTimes(handle, process, times, &error))
        return NativeStatus(error);
    const NativeTimes result{times.creation, times.exit, times.kernelTicks, times.userTicks};
    if (!output || !CopyConsoleBytes(output, &result, sizeof(result)) ||
        (returned && !CopyConsoleBytes(returned, &required, sizeof(required)))) return NtAccessViolation;
    return 0;
}

// NT 6.1 system information class numbers and the Win32 topology records
// have the same x64 layout as the corresponding NT query results.
constexpr ULONG GuestSystemLogicalProcessorInformation = 73;
constexpr ULONG GuestSystemLogicalProcessorAndGroupInformation = 107;

LONG QueryNativeProcessorTopology(bool extended, LOGICAL_PROCESSOR_RELATIONSHIP relationship,
    void* output, ULONG length, ULONG* returned)
{
    const PreserveNativeLastError preserve;
    DWORD required = length;
    const BOOL succeeded = extended
        ? ::GetLogicalProcessorInformationEx(relationship,
            static_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(output), &required)
        : ::GetLogicalProcessorInformation(
            static_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION>(output), &required);
    const DWORD error = succeeded ? ERROR_SUCCESS : ::GetLastError();
    if (error == ERROR_SUCCESS || error == ERROR_INSUFFICIENT_BUFFER)
    {
        if (returned && !CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
        if (!output && length >= required) return NtAccessViolation;
        return succeeded ? 0 : NtLengthMismatch;
    }
    if (error == ERROR_NOACCESS) return NtAccessViolation;
    return NativeStatus(error);
}

LONG NTAPI GuestNtQuerySystemInformation(ULONG kind, void* output, ULONG length, ULONG* returned)
{
    if (kind != GuestSystemLogicalProcessorInformation) return NtInvalidInfoClass;
    return QueryNativeProcessorTopology(false, RelationAll, output, length, returned);
}

LONG NTAPI GuestNtQuerySystemInformationEx(ULONG kind, const void* input, ULONG inputLength,
    void* output, ULONG length, ULONG* returned)
{
    if (kind != GuestSystemLogicalProcessorAndGroupInformation) return NtInvalidInfoClass;
    if (!input || inputLength < sizeof(LOGICAL_PROCESSOR_RELATIONSHIP)) return NtInvalidParameter;
    LOGICAL_PROCESSOR_RELATIONSHIP relationship{};
    if (!CopyConsoleBytes(&relationship, input, sizeof(relationship))) return NtAccessViolation;
    return QueryNativeProcessorTopology(true, relationship, output, length, returned);
}

BOOLEAN NTAPI GuestRtlIsProcessorFeaturePresent(ULONG feature)
{
    return ::IsProcessorFeaturePresent(feature) != FALSE;
}

template<typename T>
LONG ReturnNativeFixedInformation(const T& value, void* output, ULONG length, ULONG* returned)
{
    constexpr ULONG required = sizeof(T);
    if (length != required) return NtLengthMismatch;
    if (!output || !CopyConsoleBytes(output, &value, required) ||
        (returned && !CopyConsoleBytes(returned, &required, sizeof(required)))) return NtAccessViolation;
    return 0;
}

enum class GuestThreadInformationClass : ULONG
{
    Times = 1,
    Win32StartAddress = 9,
    PriorityBoost = 14,
    IsTerminated = 20,
    SuspendCount = 35,
    Name = 38,
    SubsystemInformation = 45
};

LONG QueryNativeGuestThreadName(HANDLE thread, void* output, ULONG length, ULONG* returned)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    std::wstring description;
    if (!kernel || !kernel->ThreadDescription(thread, description, false, &error)) return NativeStatus(error);

    const auto bytes = static_cast<USHORT>(description.size() * sizeof(wchar_t));
    const ULONG required = sizeof(GuestUnicodeString) + bytes;
    if (returned && !CopyConsoleBytes(returned, &required, sizeof(required))) return NtAccessViolation;
    if (length < required) return NtBufferTooSmall;
    if (!output) return NtAccessViolation;
    auto buffer = reinterpret_cast<wchar_t*>(static_cast<BYTE*>(output) + sizeof(GuestUnicodeString));
    const GuestUnicodeString name{bytes, bytes, buffer};
    if ((bytes && !CopyConsoleBytes(buffer, description.data(), bytes)) ||
        !CopyConsoleBytes(output, &name, sizeof(name))) return NtAccessViolation;
    return 0;
}

LONG NTAPI GuestNtQueryInformationThread(HANDLE thread, ULONG kind, void* output, ULONG length, ULONG* returned)
{
    using Class = GuestThreadInformationClass;
    const auto type = static_cast<Class>(kind);
    if (type == Class::Times) return QueryNativeGuestCompletionTimes(thread, false, output, length, returned);
    if (type == Class::Name) return QueryNativeGuestThreadName(thread, output, length, returned);

    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (type == Class::PriorityBoost)
    {
        if (length != sizeof(ULONG)) return NtLengthMismatch;
        BOOL disabled = FALSE;
        if (!kernel || !kernel->ThreadPriorityBoost(thread, disabled, false, &error)) return NativeStatus(error);
        return ReturnNativeFixedInformation<ULONG>(disabled != FALSE, output, length, returned);
    }
    if (type != Class::Win32StartAddress && type != Class::IsTerminated &&
        type != Class::SuspendCount && type != Class::SubsystemInformation) return NtInvalidInfoClass;

    const bool entryPoint = type == Class::Win32StartAddress;
    if (length != (entryPoint ? sizeof(ULONG_PTR) : sizeof(ULONG))) return NtLengthMismatch;
    GuestKernelContext::ThreadExecutionInfo info{};
    const DWORD access = entryPoint ? THREAD_QUERY_INFORMATION : THREAD_QUERY_LIMITED_INFORMATION;
    if (!kernel || !kernel->GetThreadExecutionInfo(thread, access, info, &error)) return NativeStatus(error);
    if (entryPoint)
        return info.startAddress ? ReturnNativeFixedInformation(info.startAddress, output, length, returned)
                                 : NtNotSupported;
    if (type == Class::SuspendCount)
        return ReturnNativeFixedInformation<ULONG>(info.suspendCount, output, length, returned);
    if (type == Class::IsTerminated)
        return ReturnNativeFixedInformation<ULONG>(info.terminated, output, length, returned);
    return ReturnNativeFixedInformation<ULONG>(0, output, length, returned); // Win32 subsystem
}

LONG NTAPI GuestNtSetInformationThread(HANDLE thread, ULONG kind, const void* input, ULONG length)
{
    if (kind == static_cast<ULONG>(GuestThreadInformationClass::Name))
    {
        if (length != sizeof(GuestUnicodeString)) return NtLengthMismatch;
        if (!input) return NtAccessViolation;
        try
        {
            std::wstring description;
            const LONG status = CaptureNativeWideText(static_cast<const GuestUnicodeString*>(input), description);
            if (status) return status;
            const auto kernel = CurrentGuestKernelContext();
            DWORD error = ERROR_INVALID_HANDLE;
            return kernel && kernel->ThreadDescription(thread, description, true, &error) ? 0 : NativeStatus(error);
        }
        catch (const std::bad_alloc&) { return NativeStatus(ERROR_NOT_ENOUGH_MEMORY); }
    }
    if (kind != static_cast<ULONG>(GuestThreadInformationClass::PriorityBoost)) return NtInvalidInfoClass;
    ULONG value = 0;
    if (length != sizeof(value)) return NtLengthMismatch;
    if (!input || !CopyConsoleBytes(&value, input, sizeof(value))) return NtAccessViolation;
    BOOL disabled = value != 0;
    DWORD error = ERROR_INVALID_HANDLE;
    const auto kernel = CurrentGuestKernelContext();
    return kernel && kernel->ThreadPriorityBoost(thread, disabled, true, &error) ? 0 : NativeStatus(error);
}

LONG NTAPI GuestNtQueryInformationProcess(HANDLE process, ULONG kind, void* output, ULONG length, ULONG* returned)
{
    using Class = GuestProcessInformationClass;
    const auto type = static_cast<Class>(kind);
    if (type == Class::Times) return QueryNativeGuestCompletionTimes(process, true, output, length, returned);
    if (type == Class::ImageFileName || type == Class::ImageFileNameWin32 || type == Class::CommandLine)
        return QueryNativeGuestProcessString(process, type, output, length, returned);

    DWORD access = PROCESS_QUERY_LIMITED_INFORMATION;
    switch (type)
    {
    case Class::DebugPort:
    case Class::DebugObjectHandle:
    case Class::DebugFlags:
    case Class::BreakOnTermination:
    case Class::DefaultHardErrorMode:
        access = PROCESS_QUERY_INFORMATION;
        break;
    case Class::Wow64Information:
    case Class::ProtectionInformation:
    case Class::SubsystemInformation:
        break;
    default: return NtInvalidInfoClass;
    }
    const auto kernel = CurrentGuestKernelContext();
    DWORD id = 0, error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->GetCompletionId(process, true, &id, &error, access)) return NativeStatus(error);

    // The guest is a native x64 Win32 process without an attached debugger or a protection level.
    switch (type)
    {
    case Class::DefaultHardErrorMode:
        if (id != BridgeGetCurrentProcessId()) return NtNotSupported;
        // At the native layer bit zero enables hard errors rather than suppressing them.
        return ReturnNativeFixedInformation<ULONG>(kernel->ProcessErrorMode() ^ 1u, output, length, returned);
    case Class::DebugObjectHandle:
    {
        const LONG status = ReturnNativeFixedInformation<ULONG_PTR>(0, output, length, returned);
        return status ? status : static_cast<LONG>(0xc0000353u); // STATUS_PORT_NOT_SET
    }
    case Class::DebugPort:
    case Class::Wow64Information:
        return ReturnNativeFixedInformation<ULONG_PTR>(0, output, length, returned);
    case Class::ProtectionInformation:
        return ReturnNativeFixedInformation<BYTE>(0, output, length, returned);
    case Class::DebugFlags:
        return ReturnNativeFixedInformation<ULONG>(1, output, length, returned);
    default:
        return ReturnNativeFixedInformation<ULONG>(0, output, length, returned);
    }
}

LONG NTAPI GuestNtSetInformationProcess(HANDLE process, ULONG kind, const void* input, ULONG length)
{
    using Class = GuestProcessInformationClass;
    const auto type = static_cast<Class>(kind);
    if (type != Class::BreakOnTermination && type != Class::DefaultHardErrorMode) return NtInvalidInfoClass;
    ULONG value = 0;
    if (length != sizeof(value)) return NtLengthMismatch;
    const auto kernel = CurrentGuestKernelContext();
    DWORD id = 0, error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->GetCompletionId(process, true, &id, &error, PROCESS_SET_INFORMATION))
        return NativeStatus(error);
    if (!input || !CopyConsoleBytes(&value, input, sizeof(value))) return NtAccessViolation;
    if (type == Class::DefaultHardErrorMode)
    {
        if (id != BridgeGetCurrentProcessId()) return NtNotSupported;
        kernel->SetProcessErrorMode(value ^ 1u, false);
        return 0;
    }
    return value ? NativeStatus(ERROR_ACCESS_DENIED) : 0;
}
}
ImportResolution ResolveNativeGuestImport(const ImportedSymbol& symbol){
    ImportResolution result{ImportDisposition::Unsupported,L"No NT guest implementation.",0};
    if(symbol.importedByOrdinal)return result;
    if(_wcsicmp(symbol.library.c_str(),L"advapi32.dll")==0) {
        if(symbol.name==L"EventRegister")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventRegister);
        else if(symbol.name==L"RegisterTraceGuidsW")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestRegisterTrace);
        else if(symbol.name==L"RegisterTraceGuidsA")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestRegisterTrace);
        else if(symbol.name==L"UnregisterTraceGuids")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventUnregister);
        else if(symbol.name==L"GetTraceLoggerHandle")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestTraceLogger);
        else if(symbol.name==L"GetTraceEnableLevel")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestTraceLevel);
        else if(symbol.name==L"GetTraceEnableFlags")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestTraceFlags);
        else if(symbol.name==L"TraceMessage")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestTraceMessage);
        else if(symbol.name==L"TraceMessageVa")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestTraceMessageVa);
        else if(symbol.name==L"EventActivityIdControl")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventActivity);
        else if(symbol.name==L"EventEnabled")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventEnabled);
        else if(symbol.name==L"EventProviderEnabled")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestProviderEnabled);
        else if(symbol.name==L"EventWrite")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventWrite);
        else if(symbol.name==L"EventWriteString")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventString);
        else if(symbol.name==L"EventWriteEx")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventWriteEx);
        else if(symbol.name==L"EventUnregister")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventUnregister);
        else if(symbol.name==L"EventWriteTransfer")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventWriteTransfer);
        else if(symbol.name==L"EventSetInformation")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestEventSetInformation);
        else if(symbol.name==L"RevertToSelf")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestRevertToSelf);
        else if(symbol.name==L"GetSecurityDescriptorOwner")result.targetAddress=reinterpret_cast<ULONGLONG>(&GuestGetSecurityDescriptorOwner);
        if(result.targetAddress){result.disposition=ImportDisposition::NeedsBridge;result.note=L"Isolated guest identity and ETW providers with no enabled tracing sessions.";}
        return result;
    }
    if(_wcsicmp(symbol.library.c_str(),L"ntdll.dll"))return result;
    static const struct { const wchar_t* name; ULONGLONG address; } exports[] = {
#define NATIVE_EXPORT(exportName,function) {L##exportName, reinterpret_cast<ULONGLONG>(&function)},
    NATIVE_EXPORT("DbgPrint",GuestDbgPrint)
    NATIVE_EXPORT("EtwRegisterTraceGuidsW",GuestRegisterTrace)
    NATIVE_EXPORT("EtwRegisterTraceGuidsA",GuestRegisterTrace)
    NATIVE_EXPORT("EtwUnregisterTraceGuids",GuestEventUnregister)
    NATIVE_EXPORT("EtwGetTraceLoggerHandle",GuestTraceLogger)
    NATIVE_EXPORT("EtwGetTraceEnableLevel",GuestTraceLevel)
    NATIVE_EXPORT("EtwGetTraceEnableFlags",GuestTraceFlags)
    NATIVE_EXPORT("EtwTraceMessage",GuestTraceMessage)
    NATIVE_EXPORT("EtwTraceMessageVa",GuestTraceMessageVa)
    NATIVE_EXPORT("EtwEventActivityIdControl",GuestEventActivity)
    NATIVE_EXPORT("EtwEventEnabled",GuestEventEnabled)
    NATIVE_EXPORT("EtwEventProviderEnabled",GuestProviderEnabled)
    NATIVE_EXPORT("EtwEventWrite",GuestEventWrite)
    NATIVE_EXPORT("EtwEventWriteString",GuestEventString)
    NATIVE_EXPORT("EtwEventWriteEx",GuestEventWriteEx)
    NATIVE_EXPORT("EtwEventRegister",GuestEventRegister)
    NATIVE_EXPORT("EtwEventUnregister",GuestEventUnregister)
    NATIVE_EXPORT("EtwEventWriteTransfer",GuestEventWriteTransfer)
    NATIVE_EXPORT("EtwEventSetInformation",GuestEventSetInformation)
    NATIVE_EXPORT("RtlDetermineDosPathNameType_U",GuestRtlDetermineDosPathNameTypeU)
    NATIVE_EXPORT("RtlGetFullPathName_U",GuestRtlGetFullPathNameU)
    NATIVE_EXPORT("RtlGetFullPathName_UEx",GuestRtlGetFullPathNameUEx)
    NATIVE_EXPORT("RtlGetFullPathName_UstrEx",GuestRtlGetFullPathNameUstrEx)
    NATIVE_EXPORT("RtlIsDosDeviceName_U",GuestRtlIsDosDeviceNameU)
    NATIVE_EXPORT("RtlDoesFileExists_U",GuestRtlDoesFileExistsU)
    NATIVE_EXPORT("RtlDosSearchPath_U",GuestRtlDosSearchPathU)
    NATIVE_EXPORT("RtlDosSearchPath_Ustr",GuestRtlDosSearchPathUstr)
    NATIVE_EXPORT("NtClose",GuestNtClose)
    NATIVE_EXPORT("ZwClose",GuestNtClose)
    NATIVE_EXPORT("NtQuerySystemInformation",GuestNtQuerySystemInformation)
    NATIVE_EXPORT("ZwQuerySystemInformation",GuestNtQuerySystemInformation)
    NATIVE_EXPORT("NtQuerySystemInformationEx",GuestNtQuerySystemInformationEx)
    NATIVE_EXPORT("ZwQuerySystemInformationEx",GuestNtQuerySystemInformationEx)
    NATIVE_EXPORT("NtGetCurrentProcessorNumber",::GetCurrentProcessorNumber)
    NATIVE_EXPORT("ZwGetCurrentProcessorNumber",::GetCurrentProcessorNumber)
    NATIVE_EXPORT("RtlGetCurrentProcessorNumber",::GetCurrentProcessorNumber)
    NATIVE_EXPORT("RtlGetCurrentProcessorNumberEx",::GetCurrentProcessorNumberEx)
    NATIVE_EXPORT("RtlIsProcessorFeaturePresent",GuestRtlIsProcessorFeaturePresent)
    NATIVE_EXPORT("NtQueryObject",GuestNtQueryObject)
    NATIVE_EXPORT("ZwQueryObject",GuestNtQueryObject)
    NATIVE_EXPORT("NtSetInformationObject",GuestNtSetInformationObject)
    NATIVE_EXPORT("ZwSetInformationObject",GuestNtSetInformationObject)
    NATIVE_EXPORT("NtDuplicateObject",GuestNtDuplicateObject)
    NATIVE_EXPORT("ZwDuplicateObject",GuestNtDuplicateObject)
    NATIVE_EXPORT("NtCreateSection",GuestNtCreateSection)
    NATIVE_EXPORT("ZwCreateSection",GuestNtCreateSection)
    NATIVE_EXPORT("NtOpenSection",GuestNtOpenSection)
    NATIVE_EXPORT("ZwOpenSection",GuestNtOpenSection)
    NATIVE_EXPORT("NtMapViewOfSection",GuestNtMapViewOfSection)
    NATIVE_EXPORT("ZwMapViewOfSection",GuestNtMapViewOfSection)
    NATIVE_EXPORT("NtUnmapViewOfSection",GuestNtUnmapViewOfSection)
    NATIVE_EXPORT("ZwUnmapViewOfSection",GuestNtUnmapViewOfSection)
    NATIVE_EXPORT("NtQuerySection",GuestNtQuerySection)
    NATIVE_EXPORT("ZwQuerySection",GuestNtQuerySection)
    NATIVE_EXPORT("NtAllocateVirtualMemory",GuestNtAllocateVirtualMemory)
    NATIVE_EXPORT("ZwAllocateVirtualMemory",GuestNtAllocateVirtualMemory)
    NATIVE_EXPORT("NtFreeVirtualMemory",GuestNtFreeVirtualMemory)
    NATIVE_EXPORT("ZwFreeVirtualMemory",GuestNtFreeVirtualMemory)
    NATIVE_EXPORT("NtProtectVirtualMemory",GuestNtProtectVirtualMemory)
    NATIVE_EXPORT("ZwProtectVirtualMemory",GuestNtProtectVirtualMemory)
    NATIVE_EXPORT("NtQueryVirtualMemory",GuestNtQueryVirtualMemory)
    NATIVE_EXPORT("ZwQueryVirtualMemory",GuestNtQueryVirtualMemory)
    NATIVE_EXPORT("NtOpenKey",GuestNtOpenKey)
    NATIVE_EXPORT("ZwOpenKey",GuestNtOpenKey)
    NATIVE_EXPORT("NtOpenKeyEx",GuestNtOpenKeyEx)
    NATIVE_EXPORT("ZwOpenKeyEx",GuestNtOpenKeyEx)
    NATIVE_EXPORT("NtCreateKey",GuestNtCreateKey)
    NATIVE_EXPORT("ZwCreateKey",GuestNtCreateKey)
    NATIVE_EXPORT("NtDeleteKey",GuestNtDeleteKey)
    NATIVE_EXPORT("ZwDeleteKey",GuestNtDeleteKey)
    NATIVE_EXPORT("NtRenameKey",GuestNtRenameKey)
    NATIVE_EXPORT("ZwRenameKey",GuestNtRenameKey)
    NATIVE_EXPORT("NtFlushKey",GuestNtFlushKey)
    NATIVE_EXPORT("ZwFlushKey",GuestNtFlushKey)
    NATIVE_EXPORT("NtQueryValueKey",GuestNtQueryValueKey)
    NATIVE_EXPORT("ZwQueryValueKey",GuestNtQueryValueKey)
    NATIVE_EXPORT("NtSetValueKey",GuestNtSetValueKey)
    NATIVE_EXPORT("ZwSetValueKey",GuestNtSetValueKey)
    NATIVE_EXPORT("NtDeleteValueKey",GuestNtDeleteValueKey)
    NATIVE_EXPORT("ZwDeleteValueKey",GuestNtDeleteValueKey)
    NATIVE_EXPORT("NtEnumerateValueKey",GuestNtEnumerateValueKey)
    NATIVE_EXPORT("ZwEnumerateValueKey",GuestNtEnumerateValueKey)
    NATIVE_EXPORT("NtQueryKey",GuestNtQueryKey)
    NATIVE_EXPORT("ZwQueryKey",GuestNtQueryKey)
    NATIVE_EXPORT("NtNotifyChangeKey",GuestNtNotifyChangeKey)
    NATIVE_EXPORT("ZwNotifyChangeKey",GuestNtNotifyChangeKey)
    NATIVE_EXPORT("NtNotifyChangeMultipleKeys",GuestNtNotifyChangeMultipleKeys)
    NATIVE_EXPORT("ZwNotifyChangeMultipleKeys",GuestNtNotifyChangeMultipleKeys)
    NATIVE_EXPORT("NtEnumerateKey",GuestNtEnumerateKey)
    NATIVE_EXPORT("ZwEnumerateKey",GuestNtEnumerateKey)
    NATIVE_EXPORT("NtQueryMultipleValueKey",GuestNtQueryMultipleValueKey)
    NATIVE_EXPORT("ZwQueryMultipleValueKey",GuestNtQueryMultipleValueKey)
    NATIVE_EXPORT("RtlFormatCurrentUserKeyPath",GuestRtlFormatCurrentUserKeyPath)
    NATIVE_EXPORT("RtlOpenCurrentUser",GuestRtlOpenCurrentUser)
    NATIVE_EXPORT("NtWaitForSingleObject",GuestNtWaitForSingleObject)
    NATIVE_EXPORT("ZwWaitForSingleObject",GuestNtWaitForSingleObject)
    NATIVE_EXPORT("NtWaitForMultipleObjects",GuestNtWaitForMultipleObjects)
    NATIVE_EXPORT("ZwWaitForMultipleObjects",GuestNtWaitForMultipleObjects)
    NATIVE_EXPORT("NtSignalAndWaitForSingleObject",GuestNtSignalAndWaitForSingleObject)
    NATIVE_EXPORT("ZwSignalAndWaitForSingleObject",GuestNtSignalAndWaitForSingleObject)
    NATIVE_EXPORT("NtResumeThread",GuestNtResumeThread)
    NATIVE_EXPORT("ZwResumeThread",GuestNtResumeThread)
    NATIVE_EXPORT("NtCreateThreadEx",GuestNtCreateThreadEx)
    NATIVE_EXPORT("ZwCreateThreadEx",GuestNtCreateThreadEx)
    NATIVE_EXPORT("NtSuspendThread",GuestNtSuspendThread)
    NATIVE_EXPORT("ZwSuspendThread",GuestNtSuspendThread)
    NATIVE_EXPORT("NtTerminateThread",GuestNtTerminateThread)
    NATIVE_EXPORT("ZwTerminateThread",GuestNtTerminateThread)
    NATIVE_EXPORT("RtlCreateUserThread",GuestRtlCreateUserThread)
    NATIVE_EXPORT("RtlExitUserThread",GuestRtlExitUserThread)
    NATIVE_EXPORT("RtlCreateEnvironment",GuestRtlCreateEnvironment)
    NATIVE_EXPORT("RtlCreateEnvironmentEx",GuestRtlCreateEnvironmentEx)
    NATIVE_EXPORT("RtlDestroyEnvironment",GuestRtlDestroyEnvironment)
    NATIVE_EXPORT("RtlQueryEnvironmentVariable",GuestRtlQueryEnvironmentVariable)
    NATIVE_EXPORT("RtlQueryEnvironmentVariable_U",GuestRtlQueryEnvironmentVariableU)
    NATIVE_EXPORT("RtlSetEnvironmentVariable",GuestRtlSetEnvironmentVariable)
    NATIVE_EXPORT("RtlSetEnvironmentVar",GuestRtlSetEnvironmentVar)
    NATIVE_EXPORT("RtlSetEnvironmentStrings",GuestRtlSetEnvironmentStrings)
    NATIVE_EXPORT("RtlExpandEnvironmentStrings",GuestRtlExpandEnvironmentStrings)
    NATIVE_EXPORT("RtlExpandEnvironmentStrings_U",GuestRtlExpandEnvironmentStringsU)
    NATIVE_EXPORT("RtlGetCurrentDirectory_U",GuestRtlGetCurrentDirectoryU)
    NATIVE_EXPORT("RtlSetCurrentDirectory_U",GuestRtlSetCurrentDirectoryU)
    NATIVE_EXPORT("NtOpenProcess",GuestNtOpenProcess)
    NATIVE_EXPORT("ZwOpenProcess",GuestNtOpenProcess)
    NATIVE_EXPORT("NtOpenThread",GuestNtOpenThread)
    NATIVE_EXPORT("ZwOpenThread",GuestNtOpenThread)
    NATIVE_EXPORT("NtCreateTimer",GuestNtCreateTimer)
    NATIVE_EXPORT("ZwCreateTimer",GuestNtCreateTimer)
    NATIVE_EXPORT("NtOpenTimer",GuestNtOpenTimer)
    NATIVE_EXPORT("ZwOpenTimer",GuestNtOpenTimer)
    NATIVE_EXPORT("NtSetTimer",GuestNtSetTimer)
    NATIVE_EXPORT("ZwSetTimer",GuestNtSetTimer)
    NATIVE_EXPORT("NtSetTimerEx",GuestNtSetTimerEx)
    NATIVE_EXPORT("ZwSetTimerEx",GuestNtSetTimerEx)
    NATIVE_EXPORT("NtCancelTimer",GuestNtCancelTimer)
    NATIVE_EXPORT("ZwCancelTimer",GuestNtCancelTimer)
    NATIVE_EXPORT("NtQueryTimer",GuestNtQueryTimer)
    NATIVE_EXPORT("ZwQueryTimer",GuestNtQueryTimer)
    NATIVE_EXPORT("NtQueryPerformanceCounter",GuestNtQueryPerformanceCounter)
    NATIVE_EXPORT("ZwQueryPerformanceCounter",GuestNtQueryPerformanceCounter)
    NATIVE_EXPORT("RtlQueryPerformanceCounter",GuestRtlQueryPerformanceCounter)
    NATIVE_EXPORT("RtlQueryPerformanceFrequency",GuestRtlQueryPerformanceFrequency)
    NATIVE_EXPORT("NtQuerySystemTime",GuestNtQuerySystemTime)
    NATIVE_EXPORT("ZwQuerySystemTime",GuestNtQuerySystemTime)
    NATIVE_EXPORT("NtCreateIoCompletion",GuestNtCreateIoCompletion)
    NATIVE_EXPORT("ZwCreateIoCompletion",GuestNtCreateIoCompletion)
    NATIVE_EXPORT("NtOpenIoCompletion",GuestNtOpenIoCompletion)
    NATIVE_EXPORT("ZwOpenIoCompletion",GuestNtOpenIoCompletion)
    NATIVE_EXPORT("NtQueryIoCompletion",GuestNtQueryIoCompletion)
    NATIVE_EXPORT("ZwQueryIoCompletion",GuestNtQueryIoCompletion)
    NATIVE_EXPORT("NtSetIoCompletion",GuestNtSetIoCompletion)
    NATIVE_EXPORT("ZwSetIoCompletion",GuestNtSetIoCompletion)
    NATIVE_EXPORT("NtRemoveIoCompletion",GuestNtRemoveIoCompletion)
    NATIVE_EXPORT("ZwRemoveIoCompletion",GuestNtRemoveIoCompletion)
    NATIVE_EXPORT("NtRemoveIoCompletionEx",GuestNtRemoveIoCompletionEx)
    NATIVE_EXPORT("ZwRemoveIoCompletionEx",GuestNtRemoveIoCompletionEx)
    NATIVE_EXPORT("RtlWaitOnAddress",GuestRtlWaitOnAddress)
    NATIVE_EXPORT("RtlGetThreadErrorMode",GuestRtlGetThreadErrorMode)
    NATIVE_EXPORT("RtlSetThreadErrorMode",GuestRtlSetThreadErrorMode)
    NATIVE_EXPORT("RtlWakeAddressSingle",BridgeWakeByAddressSingle)
    NATIVE_EXPORT("RtlWakeAddressAll",BridgeWakeByAddressAll)
    NATIVE_EXPORT("RtlInitializeSRWLock",BridgeInitializeSRWLock)
    NATIVE_EXPORT("RtlAcquireSRWLockExclusive",BridgeAcquireSRWLockExclusive)
    NATIVE_EXPORT("RtlReleaseSRWLockExclusive",BridgeReleaseSRWLockExclusive)
    NATIVE_EXPORT("RtlTryAcquireSRWLockExclusive",BridgeTryAcquireSRWLockExclusive)
    NATIVE_EXPORT("RtlAcquireSRWLockShared",BridgeAcquireSRWLockShared)
    NATIVE_EXPORT("RtlReleaseSRWLockShared",BridgeReleaseSRWLockShared)
    NATIVE_EXPORT("RtlTryAcquireSRWLockShared",BridgeTryAcquireSRWLockShared)
    NATIVE_EXPORT("RtlInitializeConditionVariable",BridgeInitializeConditionVariable)
    NATIVE_EXPORT("RtlWakeConditionVariable",BridgeWakeConditionVariable)
    NATIVE_EXPORT("RtlWakeAllConditionVariable",BridgeWakeAllConditionVariable)
    NATIVE_EXPORT("RtlSleepConditionVariableCS",GuestRtlSleepConditionVariableCS)
    NATIVE_EXPORT("RtlSleepConditionVariableSRW",GuestRtlSleepConditionVariableSRW)
    NATIVE_EXPORT("RtlGetVersion",GuestRtlGetVersion)
    NATIVE_EXPORT("RtlGetNtVersionNumbers",GuestRtlGetNtVersionNumbers)
    NATIVE_EXPORT("RtlVerifyVersionInfo",GuestRtlVerifyVersionInfo)
    NATIVE_EXPORT("VerSetConditionMask",GuestVerSetConditionMask)
    NATIVE_EXPORT("RtlInitializeSListHead",BridgeInitializeSListHead)
    NATIVE_EXPORT("RtlInterlockedFlushSList",BridgeInterlockedFlushSList)
    NATIVE_EXPORT("RtlInterlockedPopEntrySList",InterlockedPopEntrySList)
    NATIVE_EXPORT("RtlInterlockedPushEntrySList",InterlockedPushEntrySList)
    NATIVE_EXPORT("RtlInterlockedPushListSList",InterlockedPushListSListEx)
    NATIVE_EXPORT("RtlInterlockedPushListSListEx",InterlockedPushListSListEx)
    NATIVE_EXPORT("RtlQueryDepthSList",QueryDepthSList)
    NATIVE_EXPORT("RtlInitializeCriticalSection",GuestRtlInitializeCriticalSection)
    NATIVE_EXPORT("RtlInitializeCriticalSectionAndSpinCount",GuestRtlInitializeCriticalSectionAndSpinCount)
    NATIVE_EXPORT("RtlInitializeCriticalSectionEx",GuestRtlInitializeCriticalSectionEx)
    NATIVE_EXPORT("RtlEnterCriticalSection",GuestRtlEnterCriticalSection)
    NATIVE_EXPORT("RtlLeaveCriticalSection",GuestRtlLeaveCriticalSection)
    NATIVE_EXPORT("RtlDeleteCriticalSection",GuestRtlDeleteCriticalSection)
    NATIVE_EXPORT("RtlTryEnterCriticalSection",GuestRtlTryEnterCriticalSection)
    NATIVE_EXPORT("RtlSetCriticalSectionSpinCount",BridgeSetCriticalSectionSpinCount)
    NATIVE_EXPORT("RtlRunOnceInitialize",BridgeInitOnceInitialize)
    NATIVE_EXPORT("RtlRunOnceBeginInitialize",GuestRtlRunOnceBeginInitialize)
    NATIVE_EXPORT("RtlRunOnceComplete",GuestRtlRunOnceComplete)
    NATIVE_EXPORT("RtlRunOnceExecuteOnce",GuestRtlRunOnceExecuteOnce)
    NATIVE_EXPORT("NtOpenProcessToken",GuestNtOpenProcessToken)
    NATIVE_EXPORT("NtOpenThreadToken",GuestNtOpenThreadToken)
    NATIVE_EXPORT("NtQueryInformationToken",GuestNtQueryInformationToken)
    NATIVE_EXPORT("RtlNtStatusToDosError",GuestRtlNtStatusToDosError)
    NATIVE_EXPORT("LdrLoadDll",GuestLdrLoadDll)
    NATIVE_EXPORT("LdrGetDllHandle",GuestLdrGetDllHandle)
    NATIVE_EXPORT("LdrGetDllHandleEx",GuestLdrGetDllHandleEx)
    NATIVE_EXPORT("LdrAddRefDll",GuestLdrAddRefDll)
    NATIVE_EXPORT("LdrUnloadDll",GuestLdrUnloadDll)
    NATIVE_EXPORT("LdrDisableThreadCalloutsForDll",GuestLdrDisableThreadCalloutsForDll)
    NATIVE_EXPORT("LdrGetProcedureAddress",GuestLdrGetProcedureAddress)
    NATIVE_EXPORT("RtlInitString",GuestInitAnsi)
    NATIVE_EXPORT("RtlInitAnsiString",GuestInitAnsi)
    NATIVE_EXPORT("RtlInitAnsiStringEx",(GuestInitCountedEx<GuestAnsiString, char>))
    NATIVE_EXPORT("RtlInitUnicodeStringEx",(GuestInitCountedEx<GuestUnicodeString, wchar_t>))
    NATIVE_EXPORT("RtlCopyString",GuestCopyCounted<GuestAnsiString>)
    NATIVE_EXPORT("RtlCopyUnicodeString",GuestCopyCounted<GuestUnicodeString>)
    NATIVE_EXPORT("RtlAppendStringToString",GuestAppendCounted<GuestAnsiString>)
    NATIVE_EXPORT("RtlAppendUnicodeStringToString",GuestAppendCounted<GuestUnicodeString>)
    NATIVE_EXPORT("RtlAppendAsciizToString",(GuestAppendTerminated<GuestAnsiString, char>))
    NATIVE_EXPORT("RtlAppendUnicodeToString",(GuestAppendTerminated<GuestUnicodeString, wchar_t>))
    NATIVE_EXPORT("RtlAnsiStringToUnicodeSize",GuestAnsiToUnicodeSize)
    NATIVE_EXPORT("RtlxAnsiStringToUnicodeSize",GuestAnsiToUnicodeSize)
    NATIVE_EXPORT("RtlUnicodeStringToAnsiSize",GuestUnicodeToAnsiSize)
    NATIVE_EXPORT("RtlxUnicodeStringToAnsiSize",GuestUnicodeToAnsiSize)
    NATIVE_EXPORT("RtlAnsiStringToUnicodeString",GuestAnsiToUnicode)
    NATIVE_EXPORT("RtlUnicodeStringToAnsiString",GuestUnicodeToAnsi)
    NATIVE_EXPORT("RtlFreeAnsiString",GuestFreeAnsi)
    NATIVE_EXPORT("RtlDuplicateUnicodeString",GuestDuplicateUnicode)
    NATIVE_EXPORT("RtlCreateUnicodeString",GuestCreateUnicode)
    NATIVE_EXPORT("RtlCreateUnicodeStringFromAsciiz",GuestRtlCreateUnicodeStringFromAsciiz)
    NATIVE_EXPORT("RtlFreeUnicodeString",GuestRtlFreeUnicodeString)
    NATIVE_EXPORT("RtlDosPathNameToNtPathName_U",GuestRtlDosPathNameToNtPathName_U)
    NATIVE_EXPORT("RtlDosPathNameToNtPathName_U_WithStatus",GuestRtlDosPathNameToNtPathNameStatus)
    NATIVE_EXPORT("RtlDosPathNameToRelativeNtPathName_U",GuestRtlDosPathNameToNtPathName_U)
    NATIVE_EXPORT("RtlDosPathNameToRelativeNtPathName_U_WithStatus",GuestRtlDosPathNameToNtPathNameStatus)
    NATIVE_EXPORT("RtlReleaseRelativeName",GuestRtlReleaseRelativeName)
    NATIVE_EXPORT("RtlFindLeastSignificantBit",GuestRtlFindLeastSignificantBit)
    NATIVE_EXPORT("RtlCreateHeap",GuestRtlCreateHeap)
    NATIVE_EXPORT("RtlDestroyHeap",GuestRtlDestroyHeap)
    NATIVE_EXPORT("RtlGetProcessHeaps",GuestRtlGetProcessHeaps)
    NATIVE_EXPORT("RtlAllocateHeap",GuestRtlAllocateHeap)
    NATIVE_EXPORT("RtlReAllocateHeap",GuestRtlReAllocateHeap)
    NATIVE_EXPORT("RtlSizeHeap",GuestRtlSizeHeap)
    NATIVE_EXPORT("RtlFreeHeap",GuestRtlFreeHeap)
    NATIVE_EXPORT("RtlCompactHeap",GuestRtlCompactHeap)
    NATIVE_EXPORT("RtlRegisterWait",GuestRtlRegisterWait)
    NATIVE_EXPORT("RtlDeregisterWait",GuestRtlDeregisterWait)
    NATIVE_EXPORT("RtlDeregisterWaitEx",GuestRtlDeregisterWaitEx)
    NATIVE_EXPORT("TpAllocTimer",GuestTpAllocTimer)
    NATIVE_EXPORT("TpSetTimer",GuestTpSetTimer)
    NATIVE_EXPORT("TpIsTimerSet",GuestTpIsTimerSet)
    NATIVE_EXPORT("TpWaitForTimer",GuestTpWaitForTimer)
    NATIVE_EXPORT("TpReleaseTimer",GuestTpReleaseTimer)
    NATIVE_EXPORT("TpAllocWork",GuestTpAllocWork)
    NATIVE_EXPORT("TpPostWork",GuestTpPostWork)
    NATIVE_EXPORT("TpReleaseWork",GuestTpReleaseWork)
    NATIVE_EXPORT("TpWaitForWork",GuestTpWaitForWork)
    NATIVE_EXPORT("TpSimpleTryPost",GuestTpSimpleTryPost)
    NATIVE_EXPORT("RtlQueueWorkItem",GuestRtlQueueWorkItem)
    NATIVE_EXPORT("TpAllocWait",GuestTpAllocWait)
    NATIVE_EXPORT("TpSetWait",GuestTpSetWait)
    NATIVE_EXPORT("TpReleaseWait",GuestTpReleaseWait)
    NATIVE_EXPORT("TpWaitForWait",GuestTpWaitForWait)
    NATIVE_EXPORT("NtOpenFile",GuestNtOpenFile)
    NATIVE_EXPORT("ZwOpenFile",GuestNtOpenFile)
    NATIVE_EXPORT("NtCreateFile",GuestNtCreateFile)
    NATIVE_EXPORT("ZwCreateFile",GuestNtCreateFile)
    NATIVE_EXPORT("NtDeleteFile",GuestNtDeleteFile)
    NATIVE_EXPORT("ZwDeleteFile",GuestNtDeleteFile)
    NATIVE_EXPORT("NtFlushBuffersFile",GuestNtFlushBuffersFile)
    NATIVE_EXPORT("ZwFlushBuffersFile",GuestNtFlushBuffersFile)
    NATIVE_EXPORT("NtQueryAttributesFile",GuestNtQueryAttributesFile)
    NATIVE_EXPORT("ZwQueryAttributesFile",GuestNtQueryAttributesFile)
    NATIVE_EXPORT("NtQueryFullAttributesFile",GuestNtQueryFullAttributesFile)
    NATIVE_EXPORT("ZwQueryFullAttributesFile",GuestNtQueryFullAttributesFile)
    NATIVE_EXPORT("NtQueryDirectoryFile",GuestNtQueryDirectoryFile)
    NATIVE_EXPORT("ZwQueryDirectoryFile",GuestNtQueryDirectoryFile)
    NATIVE_EXPORT("NtReadFile",GuestNtReadFile)
    NATIVE_EXPORT("ZwReadFile",GuestNtReadFile)
    NATIVE_EXPORT("NtWriteFile",GuestNtWriteFile)
    NATIVE_EXPORT("ZwWriteFile",GuestNtWriteFile)
    NATIVE_EXPORT("NtLockFile",GuestNtLockFile)
    NATIVE_EXPORT("ZwLockFile",GuestNtLockFile)
    NATIVE_EXPORT("NtUnlockFile",GuestNtUnlockFile)
    NATIVE_EXPORT("ZwUnlockFile",GuestNtUnlockFile)
    NATIVE_EXPORT("NtCancelIoFile",GuestNtCancelIoFile)
    NATIVE_EXPORT("ZwCancelIoFile",GuestNtCancelIoFile)
    NATIVE_EXPORT("NtCancelIoFileEx",GuestNtCancelIoFileEx)
    NATIVE_EXPORT("ZwCancelIoFileEx",GuestNtCancelIoFileEx)
    NATIVE_EXPORT("NtSetInformationFile",GuestNtSetInformationFile)
    NATIVE_EXPORT("ZwSetInformationFile",GuestNtSetInformationFile)
    NATIVE_EXPORT("NtQueryInformationFile",GuestNtQueryInformationFile)
    NATIVE_EXPORT("ZwQueryInformationFile",GuestNtQueryInformationFile)
    NATIVE_EXPORT("NtFsControlFile",GuestNtFsControlFile)
    NATIVE_EXPORT("NtCancelSynchronousIoFile",GuestNtCancelSynchronousIoFile)
    NATIVE_EXPORT("NtQueryVolumeInformationFile",GuestNtQueryVolumeInformationFile)
    NATIVE_EXPORT("ZwQueryVolumeInformationFile",GuestNtQueryVolumeInformationFile)
    NATIVE_EXPORT("NtQueryInformationProcess",GuestNtQueryInformationProcess)
    NATIVE_EXPORT("ZwQueryInformationProcess",GuestNtQueryInformationProcess)
    NATIVE_EXPORT("NtQueryInformationThread",GuestNtQueryInformationThread)
    NATIVE_EXPORT("ZwQueryInformationThread",GuestNtQueryInformationThread)
    NATIVE_EXPORT("NtSetInformationProcess",GuestNtSetInformationProcess)
    NATIVE_EXPORT("ZwSetInformationProcess",GuestNtSetInformationProcess)
    NATIVE_EXPORT("NtSetInformationThread",GuestNtSetInformationThread)
    NATIVE_EXPORT("ZwSetInformationThread",GuestNtSetInformationThread)
#undef NATIVE_EXPORT
    };
    for (const auto& entry : exports)
    {
        if (symbol.name != entry.name) continue;
        result.targetAddress = entry.address;
        break;
    }
    if(result.targetAddress){result.disposition=ImportDisposition::NeedsBridge;result.note=L"Guest NT adapter; unsupported classes/operations return explicit NTSTATUS failures.";}return result;
}
} }
