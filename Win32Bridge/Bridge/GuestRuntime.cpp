#include "Bridge\\GuestRuntime.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge/ActivationContext.h"
#include "Bridge/CommonControlsShims.h"
#include "Bridge/DialogResources.h"
#include "Bridge/DirectX/AudioShims.h"
#include "Bridge/X86/GuestX86.h"
#include "Bridge\\GuestKernel.h"
#include "Bridge\\GuestModule.h"
#include "Bridge/GuestRegistry.h"
#include "Bridge/GuestResources.h"
#include "Bridge\\GuestWindow.h"
#include "Bridge/Kernel32Shims.h"
#include "Bridge/OleShims.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge/User32Shims.h"
#include "Bridge/Win32Shims.h"

#include <atomic>
#include <algorithm>
#include <csetjmp>
#include <cwchar>
#include <fileapifromapp.h>
#include <limits>
#include <roapi.h>
#include <system_error>
#include <thread>

using namespace Win32Bridge::Bridge;

Win32Bridge::Bridge::I386::Gui*& Win32Bridge::Bridge::I386::CurrentGui()
{
    static thread_local Gui* current = nullptr;
    return current;
}

namespace
{
    // Observe modules already present in this process without loading guest dependencies.
    void RecordHostLibraries()
    {
        struct LastErrorScope
        {
            DWORD value = ::GetLastError();
            ~LastErrorScope() { ::SetLastError(value); }
        } preserveError;
        if (!RuntimeDiagnostics::Enabled()) return;
        struct Probe
        {
            LPCWSTR module;
            const char* exports[3];
        };
        static constexpr Probe probes[] = {
            {L"ucrtbase.dll", {"memcpy", "wcslen", "sqrt"}},
            {L"ucrtbase_app.dll", {"memcpy", "wcslen", "sqrt"}},
            {L"vcruntime140_app.dll", {"__CxxFrameHandler3", "__CxxFrameHandler4"}},
            {L"bcrypt.dll", {"BCryptGenRandom", "BCryptOpenAlgorithmProvider"}},
            {L"xmllite.dll", {"CreateXmlReader", "CreateXmlWriter"}},
            {L"shlwapi.dll", {"PathCombineW", "StrCmpIW"}},
            {L"comctl32.dll", {"InitCommonControlsEx", "ImageList_Create"}},
            {L"user32.dll", {"CreateWindowExW", "GetSystemMetrics"}},
            {L"gdi32.dll", {"CreateCompatibleDC", "GetTextMetricsW"}},
            {L"windowscodecs.dll", {"WICCreateImagingFactory_Proxy"}},
            {L"dwrite.dll", {"DWriteCreateFactory"}},
            {L"d2d1.dll", {"D2D1CreateFactory"}},
            {L"dxgi.dll", {"CreateDXGIFactory2"}},
            {L"d3d11.dll", {"D3D11CreateDevice"}},
            {L"d3d12.dll", {"D3D12CreateDevice"}}
        };
        for (const auto& probe : probes)
        {
            std::wstring line = std::wstring(L"HOST INVENTORY: ") + probe.module;
            HMODULE module = ::GetModuleHandleW(probe.module);
            if (!module) line += L" not observed";
            else for (const auto* name : probe.exports)
            {
                if (!name) break;
                line += ::GetProcAddress(module, name) ? L" +" : L" -";
                while (*name) line += static_cast<wchar_t>(*name++);
            }
            RuntimeDiagnostics::Record(line);
        }
    }

    constexpr DWORD GuestStartupUsesSize = 0x00000002u;
    constexpr DWORD GuestStartupUsesPosition = 0x00000004u;
    constexpr DWORD GuestStartupWindowFlags =
        GuestStartupUsesShowWindow | GuestStartupUsesSize | GuestStartupUsesPosition;

    class GuestWinRtApartment final
    {
    public:
        GuestWinRtApartment() : status(RoInitialize(RO_INIT_MULTITHREADED)) {}
        ~GuestWinRtApartment() { if (SUCCEEDED(status)) RoUninitialize(); }
        GuestWinRtApartment(const GuestWinRtApartment&) = delete;
        GuestWinRtApartment& operator=(const GuestWinRtApartment&) = delete;

        const HRESULT status;
    };

    struct RunningGuestProcess
    {
        const GuestRuntime* runtime;
        const GuestWindowManager* windows;
        DWORD id;
        std::wstring path;
        std::weak_ptr<GuestModuleLoader> modules;
        HMODULE image;
        DWORD imageSize;
        DWORD entryPointRva;
    };
    std::mutex g_guestProcessesLock;
    std::vector<RunningGuestProcess> g_guestProcesses;

    class GuestProcessRegistration final
    {
    public:
        explicit GuestProcessRegistration(RunningGuestProcess process) : m_runtime(process.runtime)
        {
            std::lock_guard<std::mutex> guard(g_guestProcessesLock);
            g_guestProcesses.push_back(std::move(process));
        }

        ~GuestProcessRegistration()
        {
            std::lock_guard<std::mutex> guard(g_guestProcessesLock);
            const auto entry = std::find_if(g_guestProcesses.begin(), g_guestProcesses.end(),
                [this](const RunningGuestProcess& process) { return process.runtime == m_runtime; });
            if (entry != g_guestProcesses.end()) g_guestProcesses.erase(entry);
        }

        GuestProcessRegistration(const GuestProcessRegistration&) = delete;
        GuestProcessRegistration& operator=(const GuestProcessRegistration&) = delete;

    private:
        const GuestRuntime* m_runtime;
    };

    constexpr DWORD GuestExitException = 0xE0424242u;
    thread_local GuestRuntime* g_currentGuestRuntime = nullptr;
    thread_local std::jmp_buf* g_guestExitTarget = nullptr;
    thread_local DWORD g_guestExitCode = 0;
    thread_local bool g_guestThreadExit = false;
    std::atomic<unsigned> g_activeGuestRuntimeScopes{ 0 };
    std::atomic<DWORD> g_nextGuestProcessId{ 1000 };
    std::atomic<HANDLE> g_nativeExceptionLog{ INVALID_HANDLE_VALUE };

    LONG CALLBACK TraceEscapedNativeException(EXCEPTION_POINTERS* information)
    {
        if (!information || !information->ExceptionRecord)
            return EXCEPTION_CONTINUE_SEARCH;
        const EXCEPTION_RECORD* record = information->ExceptionRecord;
        switch (record->ExceptionCode)
        {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_STACK_OVERFLOW:
        case STATUS_HEAP_CORRUPTION:
        case STATUS_STACK_BUFFER_OVERRUN:
            break;
        default:
            return EXCEPTION_CONTINUE_SEARCH;
        }

        ULONG_PTR operation = static_cast<ULONG_PTR>(-1);
        ULONG_PTR target = 0;
        if ((record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
             record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
            record->NumberParameters >= 2)
        {
            operation = record->ExceptionInformation[0];
            target = record->ExceptionInformation[1];
        }
        ULONG_PTR instruction = reinterpret_cast<ULONG_PTR>(record->ExceptionAddress);
        ULONG_PTR stack = 0;
        ULONG_PTR argument1 = 0;
        ULONG_PTR argument2 = 0;
        ULONG_PTR argument3 = 0;
        ULONG_PTR argument4 = 0;
        ULONG_PTR allocationBase = 0;
#if defined(_M_X64)
        if (information->ContextRecord)
        {
            instruction = static_cast<ULONG_PTR>(information->ContextRecord->Rip);
            stack = static_cast<ULONG_PTR>(information->ContextRecord->Rsp);
            argument1 = static_cast<ULONG_PTR>(information->ContextRecord->Rcx);
            argument2 = static_cast<ULONG_PTR>(information->ContextRecord->Rdx);
            argument3 = static_cast<ULONG_PTR>(information->ContextRecord->R8);
            argument4 = static_cast<ULONG_PTR>(information->ContextRecord->R9);
        }
#endif
        MEMORY_BASIC_INFORMATION memory{};
        if (::VirtualQuery(reinterpret_cast<const void*>(instruction),
            &memory, sizeof(memory)) == sizeof(memory))
        {
            allocationBase = reinterpret_cast<ULONG_PTR>(memory.AllocationBase);
        }
        wchar_t message[640]{};
        swprintf_s(message,
            L"WIN32BRIDGE NATIVE EXCEPTION: code=0x%08lX thread=%lu RIP=0x%llX moduleBase=0x%llX moduleOffset=0x%llX RSP=0x%llX operation=%llu target=0x%llX RCX=0x%llX RDX=0x%llX R8=0x%llX R9=0x%llX\r\n",
            static_cast<unsigned long>(record->ExceptionCode),
            static_cast<unsigned long>(::GetCurrentThreadId()),
            static_cast<unsigned long long>(instruction),
            static_cast<unsigned long long>(allocationBase),
            static_cast<unsigned long long>(
                allocationBase && instruction >= allocationBase
                    ? instruction - allocationBase : 0),
            static_cast<unsigned long long>(stack),
            static_cast<unsigned long long>(operation),
            static_cast<unsigned long long>(target),
            static_cast<unsigned long long>(argument1),
            static_cast<unsigned long long>(argument2),
            static_cast<unsigned long long>(argument3),
            static_cast<unsigned long long>(argument4));
        if (!RuntimeDiagnostics::Enabled()) return EXCEPTION_CONTINUE_SEARCH;
        ::OutputDebugStringW(message);
        const HANDLE log = g_nativeExceptionLog.load();
        if (log != INVALID_HANDLE_VALUE && log != nullptr)
        {
            DWORD written = 0;
            const DWORD bytes = static_cast<DWORD>(wcslen(message) * sizeof(wchar_t));
            ::WriteFile(log, message, bytes, &written, nullptr);
            ::FlushFileBuffers(log);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    struct NativeExceptionTraceScope final
    {
        explicit NativeExceptionTraceScope(const std::wstring& logPath)
        {
            if (!RuntimeDiagnostics::Enabled()) return;
            if (!logPath.empty())
            {
                CREATEFILE2_EXTENDED_PARAMETERS parameters{};
                parameters.dwSize = sizeof(parameters);
                parameters.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
                log = ::CreateFile2FromAppW(
                    logPath.c_str(), GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    CREATE_ALWAYS, &parameters);
                if (log != INVALID_HANDLE_VALUE)
                {
                    const wchar_t bom = 0xfeff;
                    DWORD written = 0;
                    ::WriteFile(log, &bom, sizeof(bom), &written, nullptr);
                    g_nativeExceptionLog.store(log);
                }
            }
            using AddHandler = PVOID (WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
            using RemoveHandler = ULONG (WINAPI*)(PVOID);
            // The UWP import surface varies by SDK/runtime generation.  Some
            // packages expose the public APIs from KernelBase rather than the
            // kernel32 forwarding facade; ntdll provides the underlying Rtl
            // pair.  Resolve all three without a static desktop-only import so
            // first-chance guest faults are still captured on Xbox/UWP.
            const struct Candidate
            {
                LPCWSTR module;
                const char* addName;
                const char* removeName;
            } candidates[] =
            {
                { L"kernel32.dll", "AddVectoredExceptionHandler", "RemoveVectoredExceptionHandler" },
                { L"KernelBase.dll", "AddVectoredExceptionHandler", "RemoveVectoredExceptionHandler" },
                { L"ntdll.dll", "RtlAddVectoredExceptionHandler", "RtlRemoveVectoredExceptionHandler" }
            };
            for (const Candidate& candidate : candidates)
            {
                HMODULE module = ::GetModuleHandleW(candidate.module);
                if (!module) continue;
                AddHandler candidateAdd = reinterpret_cast<AddHandler>(
                    ::GetProcAddress(module, candidate.addName));
                RemoveHandler candidateRemove = reinterpret_cast<RemoveHandler>(
                    ::GetProcAddress(module, candidate.removeName));
                if (candidateAdd && candidateRemove)
                {
                    add = candidateAdd;
                    remove = candidateRemove;
                    break;
                }
            }
            if (add && remove)
                handle = add(1, &TraceEscapedNativeException);
            if (!handle && log != INVALID_HANDLE_VALUE)
            {
                static const wchar_t unavailable[] =
                    L"WIN32BRIDGE NATIVE EXCEPTION TRACE UNAVAILABLE\r\n";
                DWORD written = 0;
                ::WriteFile(log, unavailable,
                    static_cast<DWORD>((_countof(unavailable) - 1) * sizeof(wchar_t)),
                    &written, nullptr);
                ::FlushFileBuffers(log);
            }
        }
        ~NativeExceptionTraceScope()
        {
            if (handle && remove) remove(handle);
            g_nativeExceptionLog.store(INVALID_HANDLE_VALUE);
            if (log != INVALID_HANDLE_VALUE) ::CloseHandle(log);
        }
        using AddHandler = PVOID (WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
        using RemoveHandler = ULONG (WINAPI*)(PVOID);
        AddHandler add = nullptr;
        RemoveHandler remove = nullptr;
        PVOID handle = nullptr;
        HANDLE log = INVALID_HANDLE_VALUE;
    };

    struct GuestExceptionDetails final
    {
        DWORD code = ERROR_SUCCESS;
        ULONG_PTR address = 0;
        ULONG_PTR instructionPointer = 0;
        ULONG_PTR stackPointer = 0;
        ULONG_PTR accessOperation = static_cast<ULONG_PTR>(-1);
        ULONG_PTR faultAddress = 0;
        bool requestedExit = false;
        bool threadExit = false;
        DWORD requestedExitCode = 0;
    };

    struct CurrentGuestRuntimeScope final
    {
        explicit CurrentGuestRuntimeScope(GuestRuntime* runtime)
            : previous(g_currentGuestRuntime)
        {
            g_currentGuestRuntime = runtime;
        }
        ~CurrentGuestRuntimeScope() { g_currentGuestRuntime = previous; }
        GuestRuntime* previous;
    };

    struct GuestResourceHandleScope final
    {
        GuestResourceHandleScope()
        {
            if (g_activeGuestRuntimeScopes.fetch_add(1) == 0)
            {
                ResetGuestResourceHandles();
                ResetGuestUser32State();
                ResetGuestCommonControlState();
                ResetGuestDialogState();
                ResetGuestOleState();
            }
        }
        ~GuestResourceHandleScope()
        {
            if (g_activeGuestRuntimeScopes.fetch_sub(1) == 1)
            {
                ResetGuestOleState();
                ResetGuestDialogState();
                ResetGuestCommonControlState();
                ResetGuestUser32State();
                ResetGuestResourceHandles();
            }
        }
    };

    void SetError(std::wstring* error, const std::wstring& message)
    {
        if (error)
        {
            *error = message;
        }
    }

    int CaptureGuestException(EXCEPTION_POINTERS* information, GuestExceptionDetails* details)
    {
        if (!details) return EXCEPTION_EXECUTE_HANDLER;
        *details = GuestExceptionDetails{};
        if (!information) return EXCEPTION_EXECUTE_HANDLER;

        if (information->ExceptionRecord)
        {
            const EXCEPTION_RECORD* record = information->ExceptionRecord;
            details->code = record->ExceptionCode;
            details->address = reinterpret_cast<ULONG_PTR>(record->ExceptionAddress);
            if (record->ExceptionCode == GuestExitException && record->NumberParameters >= 1)
            {
                details->requestedExit = true;
                details->requestedExitCode = static_cast<DWORD>(record->ExceptionInformation[0]);
                details->threadExit = record->NumberParameters >= 2 &&
                    record->ExceptionInformation[1] != 0;
            }
            if ((record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
                 record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
                record->NumberParameters >= 2)
            {
                details->accessOperation = record->ExceptionInformation[0];
                details->faultAddress = record->ExceptionInformation[1];
            }
        }
#if defined(_M_X64)
        if (information->ContextRecord)
        {
            details->instructionPointer = static_cast<ULONG_PTR>(information->ContextRecord->Rip);
            details->stackPointer = static_cast<ULONG_PTR>(information->ContextRecord->Rsp);
        }
#endif
        return EXCEPTION_EXECUTE_HANDLER;
    }

    std::wstring HexAddress(ULONG_PTR value)
    {
        wchar_t buffer[32]{};
        swprintf_s(buffer, L"0x%llX", static_cast<unsigned long long>(value));
        return buffer;
    }

    std::wstring DescribeGuestException(
        const GuestExceptionDetails& details,
        const BYTE* mainImageBase,
        size_t mainImageSize,
        const std::wstring& mainImageName,
        const GuestModuleLoader* modules)
    {
        std::wstring location;
        const ULONG_PTR imageBase = reinterpret_cast<ULONG_PTR>(mainImageBase);
        if (mainImageBase && details.address >= imageBase &&
            details.address - imageBase < mainImageSize)
        {
            location = mainImageName.empty() ? L"main image" : mainImageName;
            location += L"+" + HexAddress(details.address - imageBase);
        }
        else if (modules)
        {
            modules->DescribeAddress(details.address, &location);
        }

        std::wstring result = L"code " + std::to_wstring(details.code) +
            L" at " + HexAddress(details.address);
        if (!location.empty()) result += L" (" + location + L")";
        if (details.accessOperation != static_cast<ULONG_PTR>(-1))
        {
            const wchar_t* operation = details.accessOperation == 0 ? L"read" :
                details.accessOperation == 1 ? L"write" :
                details.accessOperation == 8 ? L"execute" : L"access";
            result += L", " + std::wstring(operation) + L" " + HexAddress(details.faultAddress);
        }
        if (details.instructionPointer && details.instructionPointer != details.address)
            result += L", RIP " + HexAddress(details.instructionPointer);
        if (details.stackPointer)
            result += L", RSP " + HexAddress(details.stackPointer);
        return result;
    }

    // These are intentionally small SEH boundaries. A guest PE shares our process,
    // and an SEH failure in its message loop would otherwise terminate the
    // CoreShell host before RuntimeSession can persist diagnostics.
    bool InvokeGuestEntryPoint(
        int(WINAPI* entryPoint)(),
        int* exitCode,
        GuestExceptionDetails* exception)
    {
        if (exception) *exception = GuestExceptionDetails{};

        std::jmp_buf exitTarget;
        std::jmp_buf* previousTarget = g_guestExitTarget;
        const DWORD previousExitCode = g_guestExitCode;
        const bool previousThreadExit = g_guestThreadExit;
        g_guestExitTarget = &exitTarget;
        if (setjmp(exitTarget) != 0)
        {
            if (exitCode) *exitCode = static_cast<int>(g_guestExitCode);
            if (exception)
            {
                exception->code = GuestExitException;
                exception->requestedExit = true;
                exception->threadExit = g_guestThreadExit;
                exception->requestedExitCode = g_guestExitCode;
            }
            g_guestExitTarget = previousTarget;
            g_guestExitCode = previousExitCode;
            g_guestThreadExit = previousThreadExit;
            return false;
        }

        bool completed = false;
        __try
        {
            completed = InvokeCrtFunction(exitCode, entryPoint);
            if (!completed) ::RaiseException(CrtGuestTerminationCode, EXCEPTION_NONCONTINUABLE, 0, nullptr);
        }
        __except (CaptureGuestException(GetExceptionInformation(), exception)) {}
        g_guestExitTarget = previousTarget;
        g_guestExitCode = previousExitCode;
        g_guestThreadExit = previousThreadExit;
        return completed;
    }

    bool InvokeGuestThreadEntry(
        LPTHREAD_START_ROUTINE startAddress,
        LPVOID parameter,
        DWORD* exitCode,
        GuestExceptionDetails* exception)
    {
        if (exception) *exception = GuestExceptionDetails{};
        std::jmp_buf exitTarget;
        std::jmp_buf* previousTarget = g_guestExitTarget;
        const DWORD previousExitCode = g_guestExitCode;
        const bool previousThreadExit = g_guestThreadExit;
        g_guestExitTarget = &exitTarget;
        if (setjmp(exitTarget) != 0)
        {
            if (exitCode) *exitCode = g_guestExitCode;
            if (exception)
            {
                exception->code = GuestExitException;
                exception->requestedExit = true;
                exception->threadExit = g_guestThreadExit;
                exception->requestedExitCode = g_guestExitCode;
            }
            g_guestExitTarget = previousTarget;
            g_guestExitCode = previousExitCode;
            g_guestThreadExit = previousThreadExit;
            return false;
        }

        bool completed = false;
        __try
        {
            completed = InvokeCrtFunction(exitCode, startAddress, parameter);
            if (!completed) ::RaiseException(CrtGuestTerminationCode, EXCEPTION_NONCONTINUABLE, 0, nullptr);
        }
        __except (CaptureGuestException(GetExceptionInformation(), exception)) {}
        g_guestExitTarget = previousTarget;
        g_guestExitCode = previousExitCode;
        g_guestThreadExit = previousThreadExit;
        return completed;
    }
}

struct GuestRuntime::WorkerLease final
{
    WorkerLease(GuestRuntime* owner, DWORD threadId) : runtime(owner), id(threadId) {}

    ~WorkerLease() { Unregister(nullptr, 0); }

    void Unregister(const GuestKernelContext::Completion* completion, DWORD exitCode)
    {
        if (!registered) return;
        runtime->m_windows->InterruptGuestThreadMessages(id, true);
        std::lock_guard<std::mutex> guard(runtime->m_threadLock);
        if (callbackWorker) --runtime->m_callbackWorkers;
        if (completion && !callbackWorker)
        {
            if (runtime->m_processExitRequested) exitCode = runtime->m_processExitCode;
            runtime->m_lastWorkerExitCode = exitCode;
        }
        runtime->m_workerThreads.erase(id);
        registered = false;
        if (completion) completion->Finish(exitCode);
        runtime->m_threadsChanged.notify_all();
    }

    GuestRuntime* runtime;
    DWORD id;
    bool callbackWorker = false;
    bool registered = false;
};

bool Win32Bridge::Bridge::RequestGuestExit(DWORD exitCode, bool threadExit)
{
    if (!g_guestExitTarget)
        return false;

    if (!threadExit && g_currentGuestRuntime)
        g_currentGuestRuntime->RequestProcessExit(exitCode);
    g_guestExitCode = exitCode;
    g_guestThreadExit = threadExit;
    longjmp(*g_guestExitTarget, 1);
    return true;
}

void Win32Bridge::Bridge::ExitGuestThreadOnShutdown()
{
    const auto kernel = CurrentGuestKernelContext();
    if (kernel && kernel->IsStopping()) RequestGuestExit(ERROR_OPERATION_ABORTED, true);
}

bool GuestRuntime::SetResourceSatellite(
    const BYTE* fileBytes,
    size_t fileSize,
    std::wstring* error)
{
    m_resourceSatellite = MappedPeImage{};
    if (!fileBytes || fileSize == 0) return true;
    if (!PeMapper::Materialize(fileBytes, fileSize, &m_resourceSatellite, error))
    {
        RuntimeDiagnostics::Record(L"MUI: companion image could not be materialized.");
        return false;
    }
    RuntimeDiagnostics::Record(L"MUI: attached resource satellite (" +
        std::to_wstring(fileSize) + L" bytes).");
    return true;
}

bool GuestRuntime::CopyExecutableIcon(int size, MiniGdi::Surface* destination) const
{
    if (m_mapped.bytes.empty()) return false;
    GuestResourceScope resources(m_mapped.bytes.data(), m_mapped.bytes.size(),
        m_resourceSatellite.bytes.empty() ? nullptr : m_resourceSatellite.bytes.data(),
        m_resourceSatellite.bytes.size());
    return CopyGuestExecutableIconPixels(size, destination);
}

bool GuestRuntime::Prepare(const BYTE* fileBytes, size_t fileSize, const ImportResolver& resolver, std::wstring* error)
{
    RuntimeDiagnostics::Record(L"PREPARE: inspecting main PE (" + std::to_wstring(fileSize) + L" bytes).");
    m_ready = false;
    m_stopRequested.store(false);
    {
        std::lock_guard<std::mutex> guard(m_threadLock);
        m_threadsMayRun = false;
        m_processExitRequested = false;
        m_processExitCode = 0;
        m_lastWorkerExitCode = 0;
    }
    m_runtime.Release();
    m_metadata = PeImageInfo{};
    m_mapped = MappedPeImage{};
    m_x86Modules.reset();
    m_bindings = BindingReport{};
    std::atomic_store(&m_consoleTransport, std::shared_ptr<GuestKernelContext>{});
    m_kernel.reset();
    m_sessionKernel.reset();
    m_initialKernel.reset();
    m_initialThread = {};
    m_hasInitialStandardHandles = false;
    SetStartupInfo(nullptr);
    m_startupCrtData.clear();
    m_detachedConsole = m_createConsole = false;
    m_modules.reset();
    m_registry.reset();
    m_resolver = resolver;

    if (!PeImage::Inspect(fileBytes, fileSize, &m_metadata))
    {
        SetError(error, m_metadata.error);
        RuntimeDiagnostics::Record(L"PREPARE FAILED: PE inspection: " + m_metadata.error);
        return false;
    }
    if (m_metadata.characteristics & IMAGE_FILE_DLL)
    {
        SetError(error, L"A PE DLL cannot be started as an executable process.");
        RuntimeDiagnostics::Record(L"PREPARE FAILED: the main PE image is a DLL.");
        return false;
    }
    if (m_metadata.machine == IMAGE_FILE_MACHINE_AMD64) RecordHostLibraries();
    if (!PeMapper::Materialize(fileBytes, fileSize, &m_mapped, error))
    {
        RuntimeDiagnostics::Record(L"PREPARE FAILED: PE materialization.");
        return false;
    }
    if (m_metadata.machine == IMAGE_FILE_MACHINE_I386)
    {
        m_x86Modules = std::make_shared<I386::Modules>();
        const auto read = [this](const std::wstring& leaf, std::vector<BYTE>& bytes) {
            if (!m_storage) return false;
            const auto& path = m_storage->ModulePath();
            const auto slash = path.find_last_of(L"\\/");
            DWORD status = ERROR_FILE_NOT_FOUND;
            if (slash != std::wstring::npos &&
                m_storage->ReadAllBytes((path.substr(0, slash + 1) + leaf).c_str(), &bytes, &status)) return true;
            if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) return false;
            return m_storage->ReadAllBytes((L"C:\\Windows\\SysWOW64\\" + leaf).c_str(), &bytes, &status);
        };
        m_ready = PrepareX86(m_mapped, m_metadata, *m_x86Modules, read, m_bindings, error);
        return m_ready;
    }
    if (!RuntimeImage::Reserve(m_mapped.bytes.size(), m_mapped.preferredImageBase, &m_runtime, error))
    {
        RuntimeDiagnostics::Record(L"PREPARE FAILED: executable image reservation.");
        return false;
    }
    if (!PeMapper::ApplyBaseRelocations(&m_mapped, reinterpret_cast<ULONGLONG>(m_runtime.Base()), error))
    {
        RuntimeDiagnostics::Record(L"PREPARE FAILED: base relocations.");
        return false;
    }
    if (!ImportBinder::Bind(&m_mapped, m_metadata, resolver, &m_bindings, error))
    {
        RuntimeDiagnostics::Record(L"PREPARE FAILED: import binding.");
        return false;
    }
    // Keep a writable materialization until Run establishes guest scopes and
    // the DLL loader. Imports that are not bridge APIs are resolved there from
    // actual guest DLLs, including ordinal imports. Delay-load entries retain
    // their linker thunks and are resolved on first use by the PE's delay
    // helper, as on Windows.
    if (!m_runtime.CopyFrom(m_mapped, error))
    {
        RuntimeDiagnostics::Record(L"PREPARE FAILED: initial image copy.");
        return false;
    }

    m_ready = true;
    RuntimeDiagnostics::Record(
        L"PREPARE OK: main image reserved; " + std::to_wstring(m_bindings.bound) +
        L" bridge imports bound, " + std::to_wstring(m_bindings.unresolved) +
        L" imports deferred to the guest DLL loader, " +
        std::to_wstring(m_bindings.deferred) + L" delay imports retained; entry RVA " +
        std::to_wstring(m_mapped.entryPointRva) + L".");
    return true;
}

bool GuestRuntime::Run(int* exitCode, std::wstring* error, const std::function<void()>& bindingObserver)
{
    if (!m_ready || !exitCode)
    {
        SetError(error, L"The guest has not been fully prepared for execution.");
        RuntimeDiagnostics::Record(L"RUN FAILED: called before a successful prepare.");
        return false;
    }
    *exitCode = ERROR_PROCESS_ABORTED;
    if (m_mapped.entryPointRva == 0 ||
        m_mapped.entryPointRva >= ImageSize())
    {
        SetError(error, L"The main PE image has no valid executable entry point.");
        RuntimeDiagnostics::Record(L"RUN FAILED: invalid main-image entry point.");
        return false;
    }

    std::wstring nativeExceptionLogPath;
    if (m_storage)
    {
        Windows::Storage::StorageFolder^ localFolder = m_storage->LocalFolder();
        if (localFolder && localFolder->Path)
            nativeExceptionLogPath = std::wstring(localFolder->Path->Data()) +
                L"\\Win32Bridge-crash.log";
    }
    NativeExceptionTraceScope nativeExceptionTrace(nativeExceptionLogPath);

    // Kernel objects are per invocation, just like the current guest storage
    // and window scopes.  They must not survive a later run of the same image.
    try
    {
        m_kernel = m_initialKernel ? std::move(m_initialKernel) : std::make_shared<GuestKernelContext>();
        if (!m_detachedConsole && !m_kernel->Console().IsAttached() &&
            (m_createConsole || m_metadata.subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI))
        {
            DWORD consoleError = ERROR_SUCCESS;
            if (!m_kernel->Console().Allocate(BridgeGetOEMCP(), &consoleError))
            { if (error) *error = L"Could not allocate guest console: " + std::to_wstring(consoleError); return false; }
        }
        if (m_hasInitialStandardHandles)
            for (size_t index = 0; index < m_initialStandardHandles.size(); ++index)
            {
                DWORD ignored = ERROR_SUCCESS;
                m_kernel->Console().SetStandard(static_cast<DWORD>(-10 - static_cast<int>(index)), m_initialStandardHandles[index], &ignored);
            }
    }
    catch (const std::bad_alloc&)
    { if (error) *error = L"Not enough memory for guest console/stdio."; return false; }

    m_kernel->Console().SetSize(m_consoleColumns.load(), m_consoleRows.load());
    std::atomic_store(&m_consoleTransport, m_kernel);
    if (m_stopRequested.load()) { m_kernel->BeginShutdown(); SetError(error,L"Guest startup was canceled."); return false; }
    try
    {
        auto inherited = DecodeCrtStartupFiles(m_startupCrtData);
        for (auto& file : inherited)
        {
            if (!file.IsInheritable()) continue;
            DWORD flags = 0, status = ERROR_SUCCESS;
            BYTE type = 0;
            bool owns = m_kernel->Pipes().Flags(file.handle, &flags, 0, false, &status);
            if (owns) type = CrtStartupFile::Pipe;
            else if ((owns = m_kernel->Console().Flags(file.handle, &flags, 0, false, &status)))
                type = CrtStartupFile::Device;
            else if (m_storage)
                owns = m_storage->FileHandleFlags(file.handle, &flags, 0, false, &status);
            if (!owns || !(flags & 1u)) file = {};
            else file.flags = static_cast<BYTE>((file.flags & (CrtStartupFile::Open | CrtStartupFile::Text |
                CrtStartupFile::Append | CrtStartupFile::Eof)) | type);
        }
        m_startupCrtData = EncodeCrtStartupFiles(inherited);
        m_modules = std::make_shared<GuestModuleLoader>(m_storage, m_resolver, m_kernel, inherited, &m_metadata);
    }
    catch (const std::bad_alloc&)
    { SetError(error, L"Not enough memory for guest CRT startup files."); return false; }
    if (!m_registry)
    {
        m_registry = std::make_shared<GuestRegistryContext>(m_storage);
    }
    GuestKernelScope kernelScope(m_kernel.get());
    GuestModuleScope moduleScope(m_modules.get(), true);
    GuestRegistryScope registryScope(m_registry.get());
    GuestResourceHandleScope resourceHandleScope;
    GuestResourceScope resourceScope(
        ImageBase(), ImageSize(),
        m_resourceSatellite.bytes.empty() ? nullptr : m_resourceSatellite.bytes.data(),
        m_resourceSatellite.bytes.size());
    GuestStorageScope storageScope(m_storage.get());
    GuestActivationContextScope activationContextScope;
    GuestWindowScope windowScope(m_windows.get(), !m_sharedWindowManager);
    CurrentGuestRuntimeScope runtimeScope(this);
    GuestCommandLineScope commandLineScope(
        m_commandLine.empty() && m_storage
            ? L"\"" + m_storage->ModulePath() + L"\""
            : m_commandLine,
        m_processId,
        m_mainThreadId ? m_mainThreadId : g_nextGuestProcessId.fetch_add(1));
    DWORD mainThreadError = 0;
    const DWORD mainThreadId = BridgeGetCurrentThreadId();
    GuestKernelContext::Completion mainThread = std::move(m_initialThread);
    GuestKernelContext::Completion rootProcess;
    const std::wstring imagePath = m_storage ? m_storage->ModulePath() : std::wstring();
    if (!mainThread)
    {
        if (!m_kernel->CreateCompletionObject(m_processId, true, &rootProcess, nullptr, &mainThreadError) ||
            !m_kernel->CreateCompletionObject(mainThreadId, false, &mainThread, nullptr, &mainThreadError,
                false, m_processId))
        { SetError(error, L"Could not register the guest process and its main thread."); return false; }
        rootProcess.SetProcessDetails(mainThread, imagePath, BridgeGetCommandLineW());
    }
    const bool x86Guest = m_metadata.machine == IMAGE_FILE_MACHINE_I386;
    mainThread.SetThreadStartAddress(x86Guest ? static_cast<ULONG_PTR>(m_mapped.preferredImageBase + m_mapped.entryPointRva)
        : reinterpret_cast<ULONG_PTR>(m_runtime.Base() + m_mapped.entryPointRva));
    mainThread.BindHostThread();
    const GuestProcessRegistration process({ this, m_windows.get(), m_processId, imagePath, m_modules,
        x86Guest ? reinterpret_cast<HMODULE>(m_mapped.preferredImageBase) : reinterpret_cast<HMODULE>(m_runtime.Base()),
        static_cast<DWORD>(ImageSize()), m_metadata.entryPointRva });
    {
        std::lock_guard<std::mutex> guard(m_threadLock);
        m_runningMainThreadId = mainThreadId;
        m_threadsMayRun = false;
    }
    DWORD mainThreadExitCode = ERROR_PROCESS_ABORTED;
    bool mainTlsAttached = false;
    bool cleaned = false;
    const auto cleanupGuest = [&]()
    {
        if (cleaned) return;
        RequestStop();
        // The main thread may have left a synchronous window call while
        // exiting. Its callers must be released before we drain the workers.
        if (m_windows) m_windows->InterruptGuestThreadMessages(mainThreadId, true);
        m_kernel->StopThreadpoolCallbacks();
        WaitForWorkers();
        StopGuestAudio(m_modules.get());
        cleaned = true;
        {
            std::lock_guard<std::mutex> guard(m_threadLock);
            m_runningMainThreadId = 0;
            if (m_processExitRequested)
            {
                mainThreadExitCode = m_processExitCode;
                *exitCode = static_cast<int>(m_processExitCode);
            }
        }
        // TLS and DLL detach callbacks may still perform file or kernel I/O.
        // Release code before closing the resources those callbacks can use.
        if (mainTlsAttached)
        {
            std::wstring ignored;
            if (!m_runtime.NotifyTls(DLL_PROCESS_DETACH, &ignored) && !ignored.empty())
                RuntimeDiagnostics::Record(L"TLS: main-image process detach failed: " + ignored);
            mainTlsAttached = false;
        }
        // Process exit does not send page callbacks into an already departing
        // EXE/DLL. Release page references while its memory/activation data is
        // still mapped. Keep the copied PSP data alive through DLL detach, so
        // a DLL can still destroy its modeless window during teardown.
        ReleaseGuestPropertySheetPages(m_modules.get(), false);
        m_modules->ReleaseAll();
        ResetGuestPropertySheetsForCurrentProcess();
        m_modules->Stdio().CloseAll(true, !m_modules->CrtState().suppressStdioFlush.load());
        m_modules->CrtFiles().CloseAll();
        ReleaseGuestFileMappingViews();
        ReleaseGuestVirtualMemory();
        if (m_storage) m_storage->CloseAll();
        kernelScope.AbandonOwnedMutexes();
        m_registry->EndNotificationProcess(m_processId);
        mainThread.Finish(mainThreadExitCode);
        m_kernel->CloseAll();
        rootProcess.Finish(static_cast<DWORD>(*exitCode));
    };
    try
    {
        if (m_stopRequested.load())
        {
            cleanupGuest();
            SetError(error, L"Guest startup was canceled.");
            return false;
        }
        try
        {
            m_modules->Environment().Initialize(m_hasInitialEnvironment ? m_initialEnvironment : GetGuestInitialEnvironment());
            m_modules->CrtState().Initialize(BridgeGetCommandLineW(), m_modules->Environment().Snapshot(),
                m_storage ? m_storage->ModulePath() : std::wstring());
        }
        catch (const std::bad_alloc&)
        {
            cleanupGuest();
            SetError(error, L"Could not allocate the guest CRT startup state.");
            RuntimeDiagnostics::Record(L"RUN FAILED: guest CRT startup allocation.");
            return false;
        }
        if (m_storage && !m_storage->EnsureLayout(error))
        {
            cleanupGuest();
            RuntimeDiagnostics::Record(L"RUN FAILED: virtual drive layout could not be ensured.");
            return false;
        }
        DWORD registryError = ERROR_SUCCESS;
        if (!m_registry->Initialize(&registryError))
        {
            cleanupGuest();
            SetError(error, L"Could not initialize the guest registry (" +
                std::to_wstring(registryError) + L").");
            RuntimeDiagnostics::Record(L"RUN FAILED: guest registry initialization error " +
                std::to_wstring(registryError) + L".");
            return false;
        }
        if (m_storage)
        {
            DWORD storageError = ERROR_SUCCESS;
            if (!m_storage->ResetCurrentDirectory(&storageError))
            {
                cleanupGuest();
                SetError(error, L"Could not reset the guest current directory (" + std::to_wstring(storageError) + L").");
                RuntimeDiagnostics::Record(L"RUN FAILED: guest current-directory reset error " + std::to_wstring(storageError) + L".");
                return false;
            }
            if (!m_initialCurrentDirectory.empty() &&
                !m_storage->SetCurrentDirectory(m_initialCurrentDirectory.c_str(), &storageError))
            {
                cleanupGuest();
                SetError(error, L"Could not set the child current directory (" +
                    std::to_wstring(storageError) + L").");
                RuntimeDiagnostics::Record(L"RUN FAILED: child current-directory error " +
                    std::to_wstring(storageError) + L".");
                return false;
            }
        }

        if (x86Guest)
        {
            try { if (bindingObserver) bindingObserver(); } catch (...) { }
            const bool completed = RunX86(m_mapped, m_metadata, *m_x86Modules, m_stopRequested, exitCode, error);
            mainThreadExitCode = static_cast<DWORD>(*exitCode);
            cleanupGuest();
            return completed;
        }
        const ImportResolver fullResolver = [this](const ImportedSymbol& symbol)
        {
            return m_modules->ResolveStaticImport(symbol);
        };
        BindingReport finalBindings;
        std::wstring bindingError;
        if (!ImportBinder::Bind(
                &m_mapped, m_metadata, fullResolver, &finalBindings, &bindingError) ||
            finalBindings.unresolved != 0)
        {
            cleanupGuest();
            m_bindings = std::move(finalBindings);
            // Diagnostics must not change guest loading or exception behavior.
            try { if (bindingObserver) bindingObserver(); } catch (...) { }
            SetError(error, bindingError.empty()
                ? std::to_wstring(m_bindings.unresolved) +
                    L" guest imports remain unresolved after DLL loading."
                : bindingError);
            RuntimeDiagnostics::Record(
                L"RUN FAILED: final import binding left " +
                std::to_wstring(m_bindings.unresolved) + L" unresolved imports.");
            return false;
        }
        m_bindings = std::move(finalBindings);
        // Diagnostics must not change guest loading or exception behavior.
        try { if (bindingObserver) bindingObserver(); } catch (...) { }
        if (!m_runtime.CopyFrom(m_mapped, &bindingError) ||
            !m_runtime.FinalizeProtections(m_mapped, &bindingError))
        {
            cleanupGuest();
            SetError(error, bindingError);
            RuntimeDiagnostics::Record(
                L"RUN FAILED: final image copy or page protections: " + bindingError);
            return false;
        }
        RuntimeDiagnostics::Record(
            L"RUN: final import binding completed; " +
            std::to_wstring(m_bindings.bound) + L" regular imports bound, " +
            std::to_wstring(m_bindings.deferred) + L" delay imports retained.");

        std::wstring tlsError;
        if (!m_runtime.NotifyTls(DLL_PROCESS_ATTACH, &tlsError))
        {
            cleanupGuest();
            SetError(error, L"The main image TLS process-attach notification failed: " + tlsError);
            RuntimeDiagnostics::Record(L"RUN FAILED: main-image TLS process attach: " + tlsError);
            return false;
        }
        mainTlsAttached = true;
        {
            std::lock_guard<std::mutex> guard(m_threadLock);
            m_threadsMayRun = true;
            m_threadsChanged.notify_all();
        }

        using GuestEntryPoint = int(WINAPI*)();
        const auto entryPoint = reinterpret_cast<GuestEntryPoint>(m_runtime.Base() + m_mapped.entryPointRva);
        RuntimeDiagnostics::Record(L"RUN: entering guest entry point.");
        GuestExceptionDetails guestException;
        const bool entered = !m_stopRequested.load();
        if (!entered)
            *exitCode = ERROR_OPERATION_ABORTED;
        else if (!InvokeGuestEntryPoint(entryPoint, exitCode, &guestException))
        {
            if (guestException.requestedExit)
            {
                *exitCode = static_cast<int>(guestException.requestedExitCode);
            }
            else
            {
                mainThreadExitCode = guestException.code;
                *exitCode = static_cast<int>(mainThreadExitCode);
                const std::wstring exceptionDescription = DescribeGuestException(
                    guestException,
                    m_runtime.Base(),
                    m_runtime.Size(),
                    m_storage ? m_storage->ModulePath() : std::wstring(),
                    m_modules.get());
                cleanupGuest();

                SetError(error, L"The guest raised a structured exception: " +
                    exceptionDescription + L".");
                RuntimeDiagnostics::Record(L"RUN FAILED: guest structured exception " +
                    exceptionDescription + L".");
                return false;
            }
        }
        if (!guestException.threadExit || !m_stopRequested.load())
            InvokeGuestFlsCallbacksForCurrentThread();
        mainThreadExitCode = static_cast<DWORD>(*exitCode);
        if (guestException.threadExit && !m_stopRequested.load())
        {
            std::unique_lock<std::mutex> guard(m_threadLock);
            if (m_workerThreads.size() > m_callbackWorkers && !m_processExitRequested)
            {
                m_runningMainThreadId = 0;
                if (m_windows) m_windows->InterruptGuestThreadMessages(mainThreadId, true);
                kernelScope.AbandonOwnedMutexes();
                mainThread.Finish(mainThreadExitCode);
                // Internal callback workers are drained in cleanupGuest. They
                // cannot keep a process alive after its last application thread.
                m_threadsChanged.wait(guard, [&]() { return m_workerThreads.size() == m_callbackWorkers; });
                *exitCode = static_cast<int>(m_lastWorkerExitCode);
            }
        }
        cleanupGuest();
        RuntimeDiagnostics::Record(L"RUN: guest returned exit code " + std::to_wstring(*exitCode) + L".");
        return true;
    }
    catch (Platform::Exception^ exception)
    {
        *exitCode = exception->HResult;
        mainThreadExitCode = static_cast<DWORD>(*exitCode);
        cleanupGuest();

        SetError(error, L"The guest raised an unhandled WinRT exception.");
        RuntimeDiagnostics::Record(L"RUN FAILED: guest raised a WinRT exception; HRESULT " +
            std::to_wstring(static_cast<unsigned long>(exception->HResult)) + L".");
        return false;
    }
    catch (...)
    {
        *exitCode = ERROR_PROCESS_ABORTED;
        mainThreadExitCode = ERROR_PROCESS_ABORTED;
        cleanupGuest();

        SetError(error, L"The guest raised an unhandled C++ exception.");
        RuntimeDiagnostics::Record(L"RUN FAILED: guest raised an unhandled C++ exception.");
        return false;
    }
}

void GuestRuntime::SetStartupInfo(const STARTUPINFOW* startupInfo)
{
    m_startupInfo = startupInfo ? *startupInfo : STARTUPINFOW{};
    m_startupInfo.cb = sizeof(m_startupInfo);
    if (!startupInfo) m_startupInfo.wShowWindow = SW_SHOWNORMAL;
    m_pendingStartupWindowFlags.store(m_startupInfo.dwFlags & GuestStartupWindowFlags);

    const std::array<LPWSTR*, 3> fields{ &m_startupInfo.lpReserved, &m_startupInfo.lpDesktop, &m_startupInfo.lpTitle };
    for (size_t index = 0; index < fields.size(); ++index)
    {
        if (*fields[index])
        {
            m_wideStartupText[index] = *fields[index];
            m_ansiStartupText[index] = CrtNarrowString(m_wideStartupText[index]);
            *fields[index] = const_cast<LPWSTR>(m_wideStartupText[index].c_str());
        }
        else
        {
            m_wideStartupText[index].clear();
            m_ansiStartupText[index].clear();
        }
    }
    m_startupInfo.cbReserved2 = 0;
    m_startupInfo.lpReserved2 = nullptr;
    m_startupInfo.hStdInput = m_startupInfo.hStdOutput = m_startupInfo.hStdError = nullptr;
}

void GuestRuntime::GetStartupInfo(STARTUPINFOW& startupInfo)
{
    startupInfo = m_startupInfo;
    startupInfo.cbReserved2 = static_cast<WORD>(m_startupCrtData.size());
    startupInfo.lpReserved2 = m_startupCrtData.empty() ? nullptr : m_startupCrtData.data();
    if (m_kernel && (startupInfo.dwFlags & GuestStartupUsesStandardHandles))
    {
        DWORD ignored = ERROR_SUCCESS;
        startupInfo.hStdInput = m_kernel->Console().GetStandard(STD_INPUT_HANDLE, &ignored);
        startupInfo.hStdOutput = m_kernel->Console().GetStandard(STD_OUTPUT_HANDLE, &ignored);
        startupInfo.hStdError = m_kernel->Console().GetStandard(STD_ERROR_HANDLE, &ignored);
    }
}

void GuestRuntime::GetStartupInfo(STARTUPINFOA& startupInfo)
{
    STARTUPINFOW wide{};
    GetStartupInfo(wide);
    startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    CopyStartupInfoFields(startupInfo, wide);
    startupInfo.lpReserved = wide.lpReserved ? const_cast<LPSTR>(m_ansiStartupText[0].c_str()) : nullptr;
    startupInfo.lpDesktop = wide.lpDesktop ? const_cast<LPSTR>(m_ansiStartupText[1].c_str()) : nullptr;
    startupInfo.lpTitle = wide.lpTitle ? const_cast<LPSTR>(m_ansiStartupText[2].c_str()) : nullptr;
}

void GuestRuntime::ApplyStartupWindowGeometry(bool defaultPosition, bool defaultSize,
    int& x, int& y, int& width, int& height)
{
    const DWORD requested = (defaultPosition ? GuestStartupUsesPosition : 0) |
        (defaultSize ? GuestStartupUsesSize : 0);
    if (!requested) return;

    const DWORD available = m_pendingStartupWindowFlags.fetch_and(~requested) & requested;
    if (available & GuestStartupUsesPosition)
    {
        x = static_cast<LONG>(m_startupInfo.dwX);
        y = static_cast<LONG>(m_startupInfo.dwY);
    }
    if (available & GuestStartupUsesSize)
    {
        constexpr DWORD MaxExtent = static_cast<DWORD>((std::numeric_limits<int>::max)());
        width = static_cast<int>((std::min)(m_startupInfo.dwXSize, MaxExtent));
        height = static_cast<int>((std::min)(m_startupInfo.dwYSize, MaxExtent));
    }
}

int GuestRuntime::StartupShowCommand(int command, bool firstMainWindowCandidate)
{
    const bool useDefault = command == SW_SHOWDEFAULT;
    if ((firstMainWindowCandidate || useDefault) &&
        (m_pendingStartupWindowFlags.load() & GuestStartupUsesShowWindow))
    {
        const bool pendingShow = (m_pendingStartupWindowFlags.fetch_and(~GuestStartupWindowFlags) &
            GuestStartupUsesShowWindow) != 0;
        if (pendingShow && (useDefault || command == SW_SHOW || command == SW_SHOWNORMAL))
        {
            const int requested = m_startupInfo.wShowWindow;
            return requested == SW_SHOWDEFAULT ? SW_SHOWNORMAL : requested;
        }
    }
    return useDefault ? SW_SHOWNORMAL : command;
}

bool GuestRuntime::LaunchChildProcess(
    LPCWSTR executableName,
    ExecutableLookup lookup,
    LPCWSTR commandLine,
    LPCWSTR currentDirectory,
    LPPROCESS_INFORMATION processInformation,
    DWORD* win32Error,
    const std::vector<std::wstring>* environment, DWORD creationFlags, bool inheritHandles,
    const STARTUPINFOW* startupInfo, const std::vector<BYTE>& startupCrtData,
    bool inheritProcessHandle, bool inheritThreadHandle, const std::unordered_set<ULONG_PTR>* inheritedHandleList)
{
    if (!processInformation || !executableName || !*executableName ||
        !m_modules || !m_kernel || !m_storage || !m_windows)
    {
        if (win32Error) *win32Error = ERROR_INVALID_PARAMETER;
        return false;
    }
    ZeroMemory(processInformation, sizeof(*processInformation));
    const bool shareConsole = !(creationFlags & (0x00000008u | 0x00000010u | 0x08000000u));
    std::array<HANDLE, 3> configuredStandard{};
    if (startupInfo)
        configuredStandard = { startupInfo->hStdInput, startupInfo->hStdOutput, startupInfo->hStdError };
    const HANDLE* standardHandles = startupInfo && (startupInfo->dwFlags & GuestStartupUsesStandardHandles)
        ? configuredStandard.data() : nullptr;
    std::array<HANDLE,3> inheritedStandard{};
    bool useStandard = standardHandles != nullptr;
    for (size_t index = 0; index < inheritedStandard.size(); ++index)
    {
        DWORD status = ERROR_SUCCESS;
        inheritedStandard[index] = standardHandles ? standardHandles[index] :
            shareConsole ? m_kernel->Console().GetStandard(static_cast<DWORD>(-10 - static_cast<int>(index)), &status) : nullptr;
        const HANDLE value = inheritedStandard[index];
        if (!value || value == INVALID_HANDLE_VALUE) continue;
        if (inheritedHandleList && !inheritedHandleList->count(reinterpret_cast<ULONG_PTR>(value)))
        {
            if (standardHandles) { if (win32Error) *win32Error = ERROR_INVALID_HANDLE; return false; }
            inheritedStandard[index] = nullptr;
            continue;
        }
        useStandard = true;
        // An implicit std slot may contain a value that wasn't inherited.
        // Only explicitly supplied STARTF_USESTDHANDLES are validated here.
        if (!standardHandles) continue;
        DWORD flags = 0;
        if (m_kernel->Pipes().Owns(value))
        {
            m_kernel->Pipes().Flags(value, &flags, 0, false, &status);
            if (!inheritHandles || !(flags & 1u)) { if (win32Error) *win32Error = ERROR_INVALID_HANDLE; return false; }
        }
        else if (m_kernel->Console().Owns(value))
        {
            m_kernel->Console().Flags(value, &flags, 0, false, &status);
            if (!shareConsole || !inheritHandles || !(flags & 1u))
            { if (win32Error) *win32Error = ERROR_NOT_SUPPORTED; return false; }
        }
        else
        {
            if (!m_storage->FileHandleFlags(value, &flags, 0, false, &status) || !inheritHandles || !(flags & 1u))
            { if (win32Error) *win32Error = status != ERROR_SUCCESS ? status : ERROR_INVALID_HANDLE; return false; }
        }
    }

    std::vector<BYTE> bytes;
    std::wstring logicalPath;
    DWORD errorCode = ERROR_SUCCESS;
    if (!m_modules->ReadExecutableBytes(
        executableName, lookup, &bytes, &logicalPath, &errorCode))
    {
        if (win32Error) *win32Error = errorCode;
        RuntimeDiagnostics::Record(
            L"PROCESS FAILED: unable to open executable " + std::wstring(executableName) +
            L"; Win32 error " + std::to_wstring(errorCode) + L".");
        return false;
    }

    std::shared_ptr<GuestStorageContext> childStorage;
    std::shared_ptr<GuestRuntime> child;
    try
    {
        childStorage = m_storage->CreateChildContext(logicalPath);
        child = std::make_shared<GuestRuntime>();
    }
    catch (const std::bad_alloc&)
    {
        if (win32Error) *win32Error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
    if (inheritHandles && !childStorage->InheritFiles(*m_storage, &errorCode, inheritedHandleList))
    { if (win32Error) *win32Error = errorCode; return false; }
    child->SetStorageContext(childStorage);
    // The registry is machine/user state, not process-private state. Sharing
    // one synchronized logical context also prevents two cooperative guests
    // from overwriting each other's persisted hive snapshots.
    child->SetWindowManager(m_windows);
    child->SetCommandLine(commandLine ? commandLine : executableName);
    child->SetInitialCurrentDirectory(currentDirectory ? std::wstring(currentDirectory) : m_storage->CurrentDirectory());
    child->SetSharedWindowManager(true);

    std::wstring prepareError;
    if (!child->Prepare(bytes.data(), bytes.size(), m_resolver, &prepareError))
    {
        if (win32Error) *win32Error = ERROR_BAD_EXE_FORMAT;
        RuntimeDiagnostics::Record(
            L"PROCESS FAILED: child preparation failed for " + logicalPath + L": " + prepareError);
        return false;
    }
    try
    {
        child->SetStartupInfo(startupInfo);
        child->SetInitialEnvironment(environment ? *environment : m_modules->Environment().Snapshot());
        child->m_initialKernel = std::make_shared<GuestKernelContext>(m_kernel.get());
        constexpr DWORD createDefaultErrorMode = 0x04000000;
        if (!(creationFlags & createDefaultErrorMode))
            child->m_initialKernel->SetProcessErrorMode(m_kernel->ProcessErrorMode(), false);
        if (inheritHandles)
        {
            child->m_startupCrtData = startupCrtData;
            if (!child->m_initialKernel->InheritHandles(*m_kernel, &errorCode, inheritedHandleList))
            { if (win32Error) *win32Error = errorCode; return false; }
            child->m_initialKernel->Pipes().Inherit(m_kernel->Pipes(), inheritedHandleList);
        }
        child->m_initialStandardHandles = inheritedStandard;
        child->m_hasInitialStandardHandles = useStandard;
        child->m_detachedConsole = (creationFlags & 0x00000008u) != 0; // DETACHED_PROCESS
        child->m_createConsole = (creationFlags & 0x00000010u) != 0; // CREATE_NEW_CONSOLE
        if (shareConsole)
            child->m_initialKernel->Console().Inherit(m_kernel->Console(), inheritHandles, inheritedHandleList);
        if (inheritedHandleList)
        {
            for (const ULONG_PTR token : *inheritedHandleList)
            {
                const HANDLE handle = reinterpret_cast<HANDLE>(token);
                const auto& kernel = child->m_initialKernel;
                if (!kernel->Owns(handle) && !kernel->Pipes().Owns(handle) && !kernel->Console().Owns(handle) &&
                    !childStorage->OwnsFile(handle))
                { if (win32Error) *win32Error = ERROR_INVALID_HANDLE; return false; }
            }
        }
    }
    catch (const std::bad_alloc&)
    {
        if (win32Error) *win32Error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }

    const std::shared_ptr<GuestKernelContext> completionKernel = m_kernel;
    const DWORD processId = g_nextGuestProcessId.fetch_add(1);
    const DWORD threadId = g_nextGuestProcessId.fetch_add(1);
    const bool startSuspended = (creationFlags & CREATE_SUSPENDED) != 0;
    GuestKernelContext::Completion processCompletion, threadCompletion;
    HANDLE processHandle = nullptr;
    if (!completionKernel->CreateCompletionObject(processId, true, &processCompletion, &processHandle,
        &errorCode, inheritProcessHandle, m_processId))
    {
        if (win32Error) *win32Error = errorCode;
        return false;
    }
    HANDLE threadHandle = nullptr;
    if (!completionKernel->CreateCompletionObject(threadId, false, &threadCompletion, &threadHandle,
        &errorCode, inheritThreadHandle, processId, startSuspended))
    {
        completionKernel->CloseHandle(processHandle, nullptr);
        if (win32Error) *win32Error = errorCode;
        return false;
    }
    child->SetProcessId(processId);
    child->m_sessionKernel = m_sessionKernel ? m_sessionKernel : completionKernel;
    child->SetMainThreadId(threadId);
    processInformation->hProcess = processHandle;
    processInformation->hThread = threadHandle;
    processInformation->dwProcessId = processId;
    processInformation->dwThreadId = threadId;

    const std::shared_ptr<GuestWindowManager> childWindows = m_windows;
    const HWND previousForeground = childWindows->GetGuestForegroundWindow();
    DWORD activationError = ERROR_SUCCESS;
    const HWND previousFocus = childWindows->GetGuestFocus(&activationError);
    try
    {
        RuntimeDiagnostics::Record(L"PROCESS: created cooperative child for " + logicalPath +
            (startSuspended ? L" with its primary thread suspended." : L"."));
        processCompletion.SetProcessDetails(threadCompletion, logicalPath,
            child->m_commandLine.empty() ? L"\"" + logicalPath + L"\"" : child->m_commandLine);
        child->m_initialThread = threadCompletion;
        std::thread([child, childWindows, processCompletion, threadCompletion,
            processId, logicalPath, previousForeground, previousFocus, startSuspended]() mutable
        {
            int exitCode = static_cast<int>(ERROR_PROCESS_ABORTED);
            std::wstring childError;
            bool completed = false;
            DWORD cancellationCode = ERROR_OPERATION_ABORTED;
            const bool admitted = !startSuspended ||
                threadCompletion.WaitForStart(*child->m_sessionKernel, &cancellationCode);
            const GuestWinRtApartment apartment;
            if (!admitted)
            {
                exitCode = static_cast<int>(cancellationCode);
                childError = L"suspended startup was canceled";
                child.reset();
            }
            else if (SUCCEEDED(apartment.status))
            {
                try { completed = child->Run(&exitCode, &childError); }
                catch (Platform::Exception^ exception)
                {
                    exitCode = exception->HResult;
                    childError = L"WinRT exception during guest startup";
                }
                catch (...) { childError = L"C++ exception during guest startup"; }
                try { childWindows->DestroyGuestWindowsForProcess(processId, previousForeground, previousFocus); }
                catch (...) { }
                ReleaseGuestProcessThemeHandles(processId);
            }
            else
            {
                exitCode = apartment.status;
                childError = L"could not initialize WinRT on the child thread";
            }
            const DWORD reportedExitCode = static_cast<DWORD>(exitCode);
            try
            {
                RuntimeDiagnostics::Record(
                    (completed ? L"PROCESS: child returned from " : L"PROCESS FAILED: child stopped in ") +
                        logicalPath + L" (PID " + std::to_wstring(processId) + L") with exit code " +
                        std::to_wstring(reportedExitCode) + (childError.empty() ? L"." : L": " + childError));
            }
            catch (...) { }
            threadCompletion.Finish(reportedExitCode);
            processCompletion.Finish(reportedExitCode);
        }).detach();
    }
    catch (const std::exception&)
    {
        threadCompletion.Finish(ERROR_NOT_ENOUGH_MEMORY);
        processCompletion.Finish(ERROR_NOT_ENOUGH_MEMORY);
        completionKernel->CloseHandle(threadHandle, nullptr);
        completionKernel->CloseHandle(processHandle, nullptr);
        ZeroMemory(processInformation, sizeof(*processInformation));
        if (win32Error) *win32Error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
    if (win32Error) *win32Error = ERROR_SUCCESS;
    return true;
}

HANDLE GuestRuntime::LaunchThread(
    SIZE_T,
    LPTHREAD_START_ROUTINE startAddress,
    LPVOID parameter,
    DWORD creationFlags,
    LPDWORD threadId,
    DWORD* win32Error, bool inheritHandle, DWORD handleAccess, std::shared_ptr<void> callbackLifetime)
{
    if (threadId) *threadId = 0;
    if (!startAddress || !m_kernel || !m_modules || !m_registry ||
        !m_storage || !m_windows)
    {
        if (win32Error) *win32Error = ERROR_INVALID_PARAMETER;
        return nullptr;
    }
    if ((creationFlags & ~(static_cast<DWORD>(STACK_SIZE_PARAM_IS_A_RESERVATION) | CREATE_SUSPENDED)) != 0)
    {
        if (win32Error) *win32Error = ERROR_NOT_SUPPORTED;
        return nullptr;
    }
    const bool startSuspended = (creationFlags & CREATE_SUSPENDED) != 0;

    const DWORD assignedThreadId = g_nextGuestProcessId.fetch_add(1);
    DWORD errorCode = ERROR_SUCCESS;
    GuestKernelContext::Completion threadCompletion;
    HANDLE completion = nullptr;
    try
    {
        const auto lease = std::make_shared<WorkerLease>(this, assignedThreadId);
        {
            std::lock_guard<std::mutex> guard(m_threadLock);
            if ((!m_runningMainThreadId && m_workerThreads.empty()) || m_stopRequested.load())
            {
                if (win32Error) *win32Error = ERROR_OPERATION_ABORTED;
                return nullptr;
            }
            m_workerThreads.insert(assignedThreadId);
            lease->callbackWorker = !!callbackLifetime;
            if (lease->callbackWorker) ++m_callbackWorkers;
            lease->registered = true;
        }
        if (!m_kernel->CreateCompletionObject(assignedThreadId, false, &threadCompletion, &completion,
            &errorCode, inheritHandle, m_processId, startSuspended, handleAccess))
        {
            if (win32Error) *win32Error = errorCode;
            return nullptr;
        }
        threadCompletion.SetThreadStartAddress(reinterpret_cast<ULONG_PTR>(startAddress));

        const auto kernel = m_kernel;
        const auto modules = m_modules;
        const auto registry = m_registry;
        const auto storage = m_storage;
        const auto windows = m_windows;
        const BYTE* imageBase = m_runtime.Base();
        const size_t imageSize = m_runtime.Size();
        const BYTE* resourceSatelliteBase = m_resourceSatellite.bytes.empty()
            ? nullptr : m_resourceSatellite.bytes.data();
        const size_t resourceSatelliteSize = m_resourceSatellite.bytes.size();
        const std::wstring commandLine = m_commandLine.empty() && storage
            ? L"\"" + storage->ModulePath() + L"\""
            : m_commandLine;
        const DWORD processId = m_processId;
        GuestRuntime* const runtime = this;

        std::thread([
            lease, kernel, modules, registry, storage, windows,
            imageBase, imageSize, resourceSatelliteBase, resourceSatelliteSize,
            commandLine, processId, assignedThreadId, runtime,
            threadCompletion, startAddress, parameter, startSuspended, callbackLifetime]() mutable
        {
            threadCompletion.BindHostThread();
            bool canRun;
            {
                std::unique_lock<std::mutex> guard(runtime->m_threadLock);
                runtime->m_threadsChanged.wait(guard, [&]()
                {
                    return runtime->m_threadsMayRun || runtime->m_stopRequested.load();
                });
                canRun = !runtime->m_stopRequested.load();
            }
            DWORD exitCode = ERROR_OPERATION_ABORTED;
            if (canRun && startSuspended)
                canRun = threadCompletion.WaitForStart(*kernel, &exitCode) && !kernel->IsStopping();
            if (canRun)
            {
                const GuestWinRtApartment apartment;
                if (FAILED(apartment.status))
                {
                    lease->Unregister(&threadCompletion, static_cast<DWORD>(apartment.status));
                    return;
                }
                try
                {
                    exitCode = ERROR_PROCESS_ABORTED;
                    GuestKernelScope kernelScope(kernel.get());
                    GuestModuleScope moduleScope(modules.get(), true);
                    GuestRegistryScope registryScope(registry.get());
                    GuestResourceScope resourceScope(
                        imageBase, imageSize, resourceSatelliteBase, resourceSatelliteSize);
                    GuestStorageScope storageScope(storage.get());
                    GuestActivationContextScope activationContextScope;
                    GuestWindowScope windowScope(windows.get(), false);
                    CurrentGuestRuntimeScope runtimeScope(runtime);
                    GuestCommandLineScope commandLineScope(commandLine, processId, assignedThreadId);
                    GuestExceptionDetails exception;
                    std::wstring tlsError;
                    bool modulesThreadAttached =
                        modules->NotifyThread(DLL_THREAD_ATTACH, &tlsError);
                    bool mainThreadAttached = modulesThreadAttached &&
                        runtime->m_runtime.NotifyTls(DLL_THREAD_ATTACH, &tlsError);
                    if (kernel->IsStopping())
                        exitCode = ERROR_OPERATION_ABORTED;
                    else if (!mainThreadAttached)
                    {
                        exitCode = ERROR_DLL_INIT_FAILED;
                        RuntimeDiagnostics::Record(
                            L"THREAD FAILED: TLS/DLL thread attach notification: " + tlsError);
                    }
                    else if (!InvokeGuestThreadEntry(
                        startAddress, parameter, &exitCode, &exception))
                    {
                        if (exception.requestedExit)
                        {
                            exitCode = exception.requestedExitCode;
                        }
                        else
                        {
                            exitCode = ERROR_PROCESS_ABORTED;
                            const std::wstring exceptionDescription = DescribeGuestException(
                                exception,
                                imageBase,
                                imageSize,
                                storage ? storage->ModulePath() : std::wstring(),
                                modules.get());
                            RuntimeDiagnostics::Record(
                                L"THREAD FAILED: guest structured exception " +
                                exceptionDescription + L".");
                        }
                    }
                    // Wake any host caller even when guest code raised or
                    // exited before returning from the callback loop.
                    callbackLifetime.reset();
                    if (!kernel->IsStopping())
                    {
                        InvokeGuestFlsCallbacksForCurrentThread();
                        if (modulesThreadAttached)
                        {
                            std::wstring detachError;
                            if (!modules->NotifyThread(DLL_THREAD_DETACH, &detachError) && !detachError.empty())
                                RuntimeDiagnostics::Record(L"THREAD: DLL thread detach failed: " + detachError);
                        }
                        if (mainThreadAttached)
                        {
                            std::wstring detachError;
                            if (!runtime->m_runtime.NotifyTls(DLL_THREAD_DETACH, &detachError) && !detachError.empty())
                                RuntimeDiagnostics::Record(L"THREAD: main-image TLS thread detach failed: " + detachError);
                        }
                    }
                }
                catch (...)
                {
                    exitCode = ERROR_PROCESS_ABORTED;
                }
                // Release allocated TLS even if process shutdown suppressed the
                // callbacks or a notification failed partway through.
                modules->ReleaseThreadTls();
                runtime->m_runtime.ReleaseThreadTls();
            }
            lease->Unregister(&threadCompletion, exitCode);
        }).detach();
    }
    catch (const std::bad_alloc&)
    {
        errorCode = ERROR_NOT_ENOUGH_MEMORY;
    }
    catch (const std::system_error&)
    {
        errorCode = ERROR_NOT_ENOUGH_MEMORY;
    }
    if (errorCode != ERROR_SUCCESS)
    {
        threadCompletion.Finish(errorCode);
        if (completion) m_kernel->CloseHandle(completion, nullptr);
        if (win32Error) *win32Error = errorCode;
        return nullptr;
    }

    if (threadId) *threadId = assignedThreadId;
    if (win32Error) *win32Error = ERROR_SUCCESS;
    RuntimeDiagnostics::Record(
        L"THREAD: launched guest thread " + std::to_wstring(assignedThreadId) + L".");
    return completion;
}

bool GuestRuntime::CaptureToolhelpModules(GuestToolhelpSnapshot& snapshot, DWORD processId, bool nativeModules) const
{
    std::shared_ptr<GuestModuleLoader> modules;
    {
        std::lock_guard<std::mutex> guard(g_guestProcessesLock);
        const auto process = std::find_if(g_guestProcesses.begin(), g_guestProcesses.end(),
            [this, processId](const RunningGuestProcess& candidate)
            {
                return candidate.windows == m_windows.get() && candidate.id == processId;
            });
        if (process == g_guestProcesses.end()) return false;
        snapshot.processId = process->id;
        if (!nativeModules) return true;
        modules = process->modules.lock();
        if (!modules) return false;
        snapshot.modules.push_back({ process->image, process->imageSize, process->path, process->entryPointRva });
    }
    modules->AppendModuleSnapshot(snapshot.modules);
    return true;
}

GuestRuntime* Win32Bridge::Bridge::CurrentGuestRuntime()
{
    return g_currentGuestRuntime;
}

bool Win32Bridge::Bridge::GuestRuntime::FeedConsoleInput(const std::wstring& text, bool eof)
{ auto kernel = std::atomic_load(&m_consoleTransport); return kernel && kernel->Console().FeedInput(text, eof); }
std::wstring Win32Bridge::Bridge::GuestRuntime::DrainConsoleOutput()
{ auto kernel = std::atomic_load(&m_consoleTransport); return kernel ? kernel->Console().DrainOutput() : std::wstring(); }
unsigned Win32Bridge::Bridge::GuestRuntime::ConsoleInputMode()
{
    auto kernel = std::atomic_load(&m_consoleTransport); if (!kernel) return 7;
    DWORD error = 0, mode = 7;
    const HANDLE input = kernel->Console().GetStandard(static_cast<DWORD>(-10), &error);
    kernel->Console().Mode(input, &mode, false, &error); return mode;
}

void Win32Bridge::Bridge::GuestRuntime::SetConsoleSize(unsigned columns, unsigned rows)
{
    if (!columns || !rows || columns > 32767 || rows > 32767) return;
    m_consoleColumns.store(columns); m_consoleRows.store(rows);
    auto kernel = std::atomic_load(&m_consoleTransport);
    if (kernel) kernel->Console().SetSize(columns, rows);
}

void GuestRuntime::RequestProcessExit(DWORD exitCode)
{
    {
        std::lock_guard<std::mutex> guard(m_threadLock);
        if (!m_processExitRequested)
        {
            m_processExitRequested = true;
            m_processExitCode = exitCode;
        }
    }
    RequestStop();
}

void GuestRuntime::RequestStop()
{
    m_stopRequested.store(true);
    if (const auto kernel = std::atomic_load(&m_consoleTransport)) kernel->BeginShutdown();
    WakeGuestAlertableWaits();
    std::lock_guard<std::mutex> guard(m_threadLock);
    m_threadsChanged.notify_all();
    if (!m_windows) return;
    if (m_runningMainThreadId) m_windows->InterruptGuestThreadMessages(m_runningMainThreadId, false);
    for (const DWORD threadId : m_workerThreads) m_windows->InterruptGuestThreadMessages(threadId, false);
}

void GuestRuntime::WaitForWorkers()
{
    std::unique_lock<std::mutex> guard(m_threadLock);
    m_threadsChanged.wait(guard, [&]() { return m_workerThreads.empty(); });
}
