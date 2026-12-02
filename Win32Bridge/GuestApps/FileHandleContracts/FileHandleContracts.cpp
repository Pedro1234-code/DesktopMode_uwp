// Integration PE: run unchanged on desktop Windows or through Win32Bridge.
// Zero exit means all checks passed; a nonzero exit identifies the failing line.
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <array>
#include <string>
#include <string_view>
#include <vector>
#include <cwchar>
#include <cstdio>
#include <cstring>
#pragma comment(lib, "synchronization.lib")

extern "C" __declspec(dllexport) int WINAPI BridgeLoaderContractExport()
{
    return 42;
}

#ifdef BRIDGE_VALIDATION_SUITE
#include "../Validation/Log.h"
#endif

namespace {
struct Handle
{
    HANDLE value = nullptr;
    ~Handle() { Reset(); }
    void Reset(HANDLE next = nullptr)
    { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = next; }
};
struct TemporaryFile
{
    wchar_t path[MAX_PATH]{};
    ~TemporaryFile() { if (*path) DeleteFileW(path); }
};
struct View
{
    char* bytes = nullptr;
    ~View() { if (bytes) UnmapViewOfFile(bytes); }
};
#define REQUIRE(expression) do { if (!(expression)) return __LINE__; } while (false)

#ifdef BRIDGE_VALIDATION_SUITE
Validation::Log* processLog = nullptr;
#endif

bool CheckChildExitCode(HANDLE handle, bool process, DWORD expected, const wchar_t* scenario)
{
    DWORD observed = 0;
    const BOOL queried = process ? GetExitCodeProcess(handle, &observed) : GetExitCodeThread(handle, &observed);
#ifdef BRIDGE_VALIDATION_SUITE
    if (processLog)
    {
        if (!queried) processLog->Write(L"EXIT QUERY FAILED", scenario, GetLastError());
        else processLog->Write(L"EXIT CODE", scenario, observed);
    }
#else
    (void)scenario;
#endif
    return queried && observed == expected;
}

constexpr DWORD WriterStartupFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW |
    STARTF_USEPOSITION | STARTF_USESIZE | STARTF_USECOUNTCHARS | STARTF_USEFILLATTRIBUTE;

int CheckWriterStartupInfo(HANDLE output)
{
    STARTUPINFOW wide{};
    STARTUPINFOA ansi{};
    GetStartupInfoW(&wide);
    GetStartupInfoA(&ansi);
    REQUIRE(wide.cb == sizeof(wide) && ansi.cb == sizeof(ansi));
    REQUIRE((wide.dwFlags & WriterStartupFlags) == WriterStartupFlags && ansi.dwFlags == wide.dwFlags);
    REQUIRE(wide.lpTitle && std::wcscmp(wide.lpTitle, L"File handle contract") == 0);
    REQUIRE(ansi.lpTitle && std::strcmp(ansi.lpTitle, "File handle contract") == 0);
    REQUIRE(wide.dwX == 30 && wide.dwY == 40 && wide.dwXSize == 420 && wide.dwYSize == 270);
    REQUIRE(ansi.dwX == wide.dwX && ansi.dwY == wide.dwY &&
        ansi.dwXSize == wide.dwXSize && ansi.dwYSize == wide.dwYSize);
    REQUIRE(wide.dwXCountChars == 91 && wide.dwYCountChars == 28 && wide.dwFillAttribute == 7);
    REQUIRE(ansi.dwXCountChars == wide.dwXCountChars && ansi.dwYCountChars == wide.dwYCountChars &&
        ansi.dwFillAttribute == wide.dwFillAttribute);
    REQUIRE(wide.wShowWindow == SW_HIDE && ansi.wShowWindow == SW_HIDE);
    REQUIRE(wide.hStdOutput == output && ansi.hStdOutput == output);
    REQUIRE(SetStdHandle(STD_OUTPUT_HANDLE, nullptr));
    GetStartupInfoW(&wide);
    REQUIRE(SetStdHandle(STD_OUTPUT_HANDLE, output));
    REQUIRE(wide.hStdOutput == nullptr);

    const HWND window = CreateWindowExW(0, L"Static", L"Startup visibility", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    REQUIRE(window);
    RECT bounds{};
    const bool correctBounds = GetWindowRect(window, &bounds) && bounds.left == 30 && bounds.top == 40 &&
        bounds.right - bounds.left == 420 && bounds.bottom - bounds.top == 270;
    ShowWindow(window, SW_SHOW);
    const bool initiallyHidden = !IsWindowVisible(window);
    ShowWindow(window, SW_SHOW);
    const bool visibleOnSecondShow = IsWindowVisible(window) != FALSE;
    ShowWindow(window, SW_SHOWDEFAULT);
    const bool remainsVisible = IsWindowVisible(window) != FALSE;

    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    SendMessageW(window, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
    const bool maximized = IsZoomed(window) && !IsIconic(window) &&
        GetWindowPlacement(window, &placement) && placement.showCmd == SW_SHOWMAXIMIZED;
    const RECT normalPosition = placement.rcNormalPosition;
    ShowWindow(window, SW_MINIMIZE);
    const bool minimized = IsIconic(window) && !IsZoomed(window) && IsWindowVisible(window) &&
        GetWindowPlacement(window, &placement) && placement.showCmd == SW_SHOWMINIMIZED;
    ShowWindow(window, SW_RESTORE);
    const bool restoredToMaximized = IsZoomed(window) && !IsIconic(window);
    ShowWindow(window, SW_SHOWNORMAL);
    const bool restoredToNormal = !IsZoomed(window) && !IsIconic(window) &&
        GetWindowPlacement(window, &placement) && placement.showCmd == SW_SHOWNORMAL &&
        EqualRect(&normalPosition, &placement.rcNormalPosition);

    ShowWindow(window, SW_SHOWMAXIMIZED);
    const RECT changedPosition = { normalPosition.left + 12, normalPosition.top + 8,
        normalPosition.right + 12, normalPosition.bottom + 8 };
    placement.showCmd = SW_SHOWMAXIMIZED;
    placement.rcNormalPosition = changedPosition;
    const bool placementApplied = SetWindowPlacement(window, &placement) && IsZoomed(window);
    SendMessageW(window, WM_SYSCOMMAND, SC_RESTORE, 0);
    const bool restoredToChangedPosition = !IsZoomed(window) && GetWindowPlacement(window, &placement) &&
        EqualRect(&changedPosition, &placement.rcNormalPosition);
    DestroyWindow(window);
    REQUIRE(correctBounds && initiallyHidden && visibleOnSecondShow && remainsVisible);
    REQUIRE(maximized && minimized && restoredToMaximized && restoredToNormal);
    REQUIRE(placementApplied && restoredToChangedPosition);
    return 0;
}

int ChildWriter(HANDLE ready)
{
    DWORD flags = 0;
    REQUIRE(GetHandleInformation(ready, &flags) && (flags & HANDLE_FLAG_INHERIT));
    REQUIRE(WaitForSingleObject(ready, 15000) == WAIT_OBJECT_0);
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    wchar_t path[MAX_PATH]{};
    REQUIRE(output && output != INVALID_HANDLE_VALUE);
    if (const int startup = CheckWriterStartupInfo(output)) return startup;
    REQUIRE(GetFileType(output) == FILE_TYPE_DISK);
    REQUIRE(GetFinalPathNameByHandleW(output, path, MAX_PATH, 0) > 0);
    Handle peer;
    peer.value = CreateFileW(path, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    const DWORD openError = GetLastError();
    REQUIRE(peer.value == INVALID_HANDLE_VALUE && openError == ERROR_SHARING_VIOLATION);
    DWORD done = 0;
    REQUIRE(WriteFile(output, "child", 5, &done, nullptr) && done == 5);
    return 0;
}

DWORD WINAPI SuspendedThreadEntry(void* gate)
{
    REQUIRE(WaitForSingleObject(static_cast<HANDLE>(gate), 10000) == WAIT_OBJECT_0);
    return 62;
}

int CheckSuspendedThread()
{
    Handle gate, thread, observer;
    gate.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(gate.value);
    DWORD id = 0;
    thread.value = CreateThread(nullptr, 0, SuspendedThreadEntry, gate.value, CREATE_SUSPENDED, &id);
    REQUIRE(thread.value && id);

    const int result = [&]() -> int
    {
        REQUIRE(WaitForSingleObject(thread.value, 0) == WAIT_TIMEOUT);
        REQUIRE(CheckChildExitCode(thread.value, false, STILL_ACTIVE, L"Thread created suspended"));
        observer.value = OpenThread(SYNCHRONIZE, FALSE, id);
        REQUIRE(observer.value);
        DWORD exitCode = 0;
        REQUIRE(!GetExitCodeThread(observer.value, &exitCode) && GetLastError() == ERROR_ACCESS_DENIED);
        REQUIRE(ResumeThread(observer.value) == MAXDWORD && GetLastError() == ERROR_ACCESS_DENIED);
        using NtResumeThread = LONG (WINAPI*)(HANDLE, ULONG*);
        const auto nativeResume = reinterpret_cast<NtResumeThread>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtResumeThread"));
        ULONG count = 0;
        REQUIRE(nativeResume && nativeResume(thread.value, &count) == 0 && count == 1);
        REQUIRE(ResumeThread(thread.value) == 0);
        return 0;
    }();

    if (result) ResumeThread(thread.value);
    REQUIRE(SetEvent(gate.value));
    REQUIRE(WaitForSingleObject(thread.value, 15000) == WAIT_OBJECT_0);
    if (result) return result;
    REQUIRE(CheckChildExitCode(thread.value, false, 62, L"Thread resumed after creation"));

    using NativeCreate = LONG (NTAPI*)(HANDLE*, DWORD, const void*, HANDLE, LPTHREAD_START_ROUTINE,
        void*, ULONG, SIZE_T, SIZE_T, SIZE_T, const void*);
    using NativeSuspend = LONG (NTAPI*)(HANDLE, ULONG*);
    using NativeTerminate = LONG (NTAPI*)(HANDLE, LONG);
    struct ClientId { HANDLE process, thread; };
    using RtlCreate = LONG (NTAPI*)(HANDLE, void*, BOOLEAN, ULONG, SIZE_T, SIZE_T,
        LPTHREAD_START_ROUTINE, void*, HANDLE*, ClientId*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto create = reinterpret_cast<NativeCreate>(GetProcAddress(ntdll, "NtCreateThreadEx"));
    const auto suspend = reinterpret_cast<NativeSuspend>(GetProcAddress(ntdll, "ZwSuspendThread"));
    const auto terminate = reinterpret_cast<NativeTerminate>(GetProcAddress(ntdll, "NtTerminateThread"));
    const auto createUser = reinterpret_cast<RtlCreate>(GetProcAddress(ntdll, "RtlCreateUserThread"));
    REQUIRE(create && suspend && terminate && createUser);
    struct ClientIdAttribute
    {
        SIZE_T total;
        ULONG_PTR kind;
        SIZE_T size;
        void* value;
        SIZE_T* returned;
    };
    ClientId client{};
    const ClientIdAttribute attribute{sizeof(ClientIdAttribute), 0x10003, sizeof(client), &client, nullptr};
    const HANDLE process = GetCurrentProcess();
    Handle created;
    REQUIRE(create(&created.value, THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION | THREAD_TERMINATE |
        SYNCHRONIZE, nullptr, process, SuspendedThreadEntry, gate.value, 1, 0, 0, 0, &attribute) == 0);
    const bool identity = reinterpret_cast<ULONG_PTR>(client.process) == GetCurrentProcessId() &&
        reinterpret_cast<ULONG_PTR>(client.thread) == GetThreadId(created.value);
    ULONG previous = 0;
    const bool suspended = suspend(created.value, &previous) == 0 && previous == 1;
    const DWORD firstResume = ResumeThread(created.value);
    if (firstResume == 2) REQUIRE(ResumeThread(created.value) == 1);
    REQUIRE(WaitForSingleObject(created.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(identity && suspended && firstResume == 2 &&
        CheckChildExitCode(created.value, false, 62, L"Native thread resumed after creation"));

    created.Reset();
    REQUIRE(createUser(process, nullptr, TRUE, 0, 0, 0, SuspendedThreadEntry, gate.value, &created.value, &client) == 0);
    constexpr LONG Canceled = 73;
    const LONG canceled = terminate(created.value, Canceled);
    if (canceled) ResumeThread(created.value);
    REQUIRE(WaitForSingleObject(created.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(!canceled && CheckChildExitCode(created.value, false, Canceled, L"Native thread canceled before entry"));
    return 0;
}

constexpr wchar_t InspectProcessArgument[] = L"--inspect-process ";
constexpr wchar_t CheckInheritedHandlesArgument[] = L"--check-inherited-handles ";

int CheckInheritedHandles(const wchar_t* arguments)
{
    std::array<HANDLE, 4> handles{};
    for (auto& handle : handles)
    {
        wchar_t* end = nullptr;
        const auto token = std::wcstoull(arguments, &end, 10);
        REQUIRE(end != arguments && token);
        handle = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(token));
        arguments = end;
    }
    const HANDLE event = handles[0], mapping = handles[1], excludedPipe = handles[2], excludedMapping = handles[3];
    REQUIRE(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
    View shared;
    shared.bytes = static_cast<char*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0));
    REQUIRE(shared.bytes && shared.bytes[0] == 'p');
    REQUIRE(!MapViewOfFile(excludedMapping, FILE_MAP_READ, 0, 0, 0) && GetLastError() == ERROR_INVALID_HANDLE);
    DWORD handleFlags = 0;
    REQUIRE(!GetHandleInformation(excludedPipe, &handleFlags) && GetLastError() == ERROR_INVALID_HANDLE);
    shared.bytes[0] = 'c';
    DWORD written = 0;
    REQUIRE(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), "ok", 2, &written, nullptr) && written == 2);
    return 0;
}

int CheckSelectiveInheritance(const wchar_t* executable)
{
    SECURITY_ATTRIBUTES inherit{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    Handle event, mapping, excludedMapping, pipeRead, pipeWrite, ignoredRead, ignoredWrite;
    event.value = CreateEventW(&inherit, TRUE, TRUE, nullptr);
    mapping.value = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, 4096, nullptr);
    excludedMapping.value = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, 4096, nullptr);
    REQUIRE(event.value && mapping.value && excludedMapping.value);
    REQUIRE(CreatePipe(&pipeRead.value, &pipeWrite.value, &inherit, 0));
    REQUIRE(CreatePipe(&ignoredRead.value, &ignoredWrite.value, &inherit, 0));
    View shared;
    shared.bytes = static_cast<char*>(MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, 0));
    REQUIRE(shared.bytes);
    shared.bytes[0] = 'p';

    SIZE_T size = 0;
    REQUIRE(!InitializeProcThreadAttributeList(nullptr, 1, 0, &size) && GetLastError() == ERROR_INSUFFICIENT_BUFFER && size);
    std::vector<ULONG_PTR> buffer((size + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR));
    struct Attributes
    {
        LPPROC_THREAD_ATTRIBUTE_LIST value;
        bool initialized = false;
        ~Attributes() { if (initialized) DeleteProcThreadAttributeList(value); }
    } attributes{ reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data()) };
    attributes.initialized = InitializeProcThreadAttributeList(attributes.value, 1, 0, &size) != FALSE;
    REQUIRE(attributes.initialized);
    HANDLE selected[] = { event.value, mapping.value, pipeWrite.value };
    REQUIRE(UpdateProcThreadAttribute(attributes.value, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        selected, sizeof(selected), nullptr, nullptr));

    std::wstring command = L"\"" + std::wstring(executable) + L"\" " + CheckInheritedHandlesArgument;
    for (const HANDLE value : { event.value, mapping.value, ignoredRead.value, excludedMapping.value })
        command += std::to_wstring(reinterpret_cast<ULONG_PTR>(value)) + L" ";
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = pipeWrite.value;
    startup.lpAttributeList = attributes.value;
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(executable, &command[0], nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, nullptr, &startup.StartupInfo, &process));
    Handle thread, child;
    thread.value = process.hThread;
    child.value = process.hProcess;
    pipeWrite.Reset();
    mapping.Reset();
    if (ResumeThread(thread.value) != 1)
    {
        TerminateProcess(child.value, ERROR_OPERATION_ABORTED);
        return __LINE__;
    }
    REQUIRE(WaitForSingleObject(child.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(child.value, true, 0, L"Selective handle inheritance"));
    REQUIRE(shared.bytes[0] == 'c');
    char bytes[2]{};
    DWORD read = 0;
    REQUIRE(ReadFile(pipeRead.value, bytes, sizeof(bytes), &read, nullptr) && read == sizeof(bytes) &&
        !std::memcmp(bytes, "ok", sizeof(bytes)));
    return 0;
}

int InspectProcessHandles(DWORD processId, DWORD threadId)
{
    Handle process, thread, self;
    process.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    thread.value = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
    REQUIRE(process.value && GetProcessId(process.value) == processId);
    REQUIRE(thread.value && GetThreadId(thread.value) == threadId && GetProcessIdOfThread(thread.value) == processId);
    REQUIRE(CheckChildExitCode(process.value, true, STILL_ACTIVE, L"Sibling process opened by ID"));
    REQUIRE(CheckChildExitCode(thread.value, false, STILL_ACTIVE, L"Sibling thread opened by ID"));
    self.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, TRUE, GetCurrentProcessId());
    DWORD flags = 0;
    REQUIRE(self.value && self.value != GetCurrentProcess());
    REQUIRE(GetHandleInformation(self.value, &flags) && (flags & HANDLE_FLAG_INHERIT));
    const HANDLE currentThread = GetCurrentThread();
    REQUIRE(GetThreadId(currentThread) == GetCurrentThreadId());
    Handle currentThreadCopy;
    REQUIRE(DuplicateHandle(GetCurrentProcess(), currentThread, GetCurrentProcess(), &currentThreadCopy.value,
        THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0));
    REQUIRE(GetThreadId(currentThreadCopy.value) == GetCurrentThreadId());

    struct NativeAttributes
    {
        ULONG length;
        HANDLE root;
        void* name;
        ULONG attributes;
        void* security;
        void* qos;
    } attributes{ sizeof(NativeAttributes) };
    struct NativeId { HANDLE process, thread; } id{
        reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(processId)),
        reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(threadId))
    };
    using NtOpen = LONG (WINAPI*)(HANDLE*, DWORD, const NativeAttributes*, const NativeId*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto ntOpenProcess = reinterpret_cast<NtOpen>(GetProcAddress(ntdll, "NtOpenProcess"));
    const auto ntOpenThread = reinterpret_cast<NtOpen>(GetProcAddress(ntdll, "NtOpenThread"));
    Handle nativeProcess, nativeThread;
    REQUIRE(ntOpenProcess && ntOpenThread);
    const NativeId processOnly{ id.process, nullptr };
    REQUIRE(ntOpenProcess(&nativeProcess.value, PROCESS_QUERY_LIMITED_INFORMATION, &attributes, &processOnly) == 0);
    REQUIRE(ntOpenThread(&nativeThread.value, THREAD_QUERY_LIMITED_INFORMATION, &attributes, &id) == 0);
    REQUIRE(GetProcessId(nativeProcess.value) == processId && GetThreadId(nativeThread.value) == threadId);
    return 0;
}

int CheckSiblingInspection(const wchar_t* executable, DWORD targetProcess, DWORD targetThread)
{
    std::wstring command = L"\"" + std::wstring(executable) + L"\" " + InspectProcessArgument +
        std::to_wstring(targetProcess) + L" " + std::to_wstring(targetThread);
    STARTUPINFOW startup{ sizeof(STARTUPINFOW) };
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(executable, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process));
    Handle processHandle, thread;
    processHandle.value = process.hProcess;
    thread.value = process.hThread;
    REQUIRE(WaitForSingleObject(processHandle.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(processHandle.value, true, 0, L"Sibling process and thread inspection"));
    return 0;
}

int CheckSuspendedProcess(const wchar_t* executable, bool cancel)
{
    std::wstring command = L"\"" + std::wstring(executable) + L"\" --exit-worker";
    STARTUPINFOW startup{ sizeof(STARTUPINFOW) };
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(executable, &command[0], nullptr, nullptr, FALSE, CREATE_SUSPENDED,
        nullptr, nullptr, &startup, &process));
    Handle primaryThread, processHandle;
    primaryThread.value = process.hThread;
    processHandle.value = process.hProcess;
    const int result = [&]() -> int
    {
        REQUIRE(WaitForSingleObject(processHandle.value, 0) == WAIT_TIMEOUT);
        REQUIRE(WaitForSingleObject(primaryThread.value, 0) == WAIT_TIMEOUT);
        REQUIRE(CheckChildExitCode(primaryThread.value, false, STILL_ACTIVE, L"Primary thread created suspended"));
        wchar_t path[MAX_PATH]{};
        DWORD size = ARRAYSIZE(path);
        REQUIRE(QueryFullProcessImageNameW(processHandle.value, 0, path, &size) &&
            size == std::wcslen(path) && _wcsicmp(path, executable) == 0);
        if (cancel)
        {
            Handle snapshot;
            snapshot.value = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD, 0);
            REQUIRE(snapshot.value != INVALID_HANDLE_VALUE);
            PROCESSENTRY32W entry{ sizeof(PROCESSENTRY32W) };
            BOOL found = Process32FirstW(snapshot.value, &entry);
            while (found && entry.th32ProcessID != process.dwProcessId) found = Process32NextW(snapshot.value, &entry);
            REQUIRE(found && entry.th32ParentProcessID == GetCurrentProcessId() && entry.cntThreads == 1);
            THREADENTRY32 threadEntry{ sizeof(THREADENTRY32) };
            found = Thread32First(snapshot.value, &threadEntry);
            while (found && threadEntry.th32ThreadID != process.dwThreadId) found = Thread32Next(snapshot.value, &threadEntry);
            REQUIRE(found && threadEntry.th32OwnerProcessID == process.dwProcessId);
            if (const int inspection = CheckSiblingInspection(executable, process.dwProcessId, process.dwThreadId))
                return inspection;
            REQUIRE(TerminateProcess(processHandle.value, 91));
        }
        else REQUIRE(ResumeThread(primaryThread.value) == 1);
        REQUIRE(WaitForSingleObject(processHandle.value, 15000) == WAIT_OBJECT_0);
        REQUIRE(WaitForSingleObject(primaryThread.value, 0) == WAIT_OBJECT_0);
        REQUIRE(CheckChildExitCode(processHandle.value, true, cancel ? 91u : 73u,
            cancel ? L"Process canceled before startup" : L"Process resumed after creation"));
        return 0;
    }();
    if (result && TerminateProcess(processHandle.value, 91))
        WaitForSingleObject(processHandle.value, 15000);
    return result;
}

int CheckSuspendedStartup(const wchar_t* executable)
{
    if (const int result = CheckSuspendedThread()) return result;
    if (const int result = CheckSuspendedProcess(executable, false)) return result;
    return CheckSuspendedProcess(executable, true);
}

constexpr wchar_t CheckChildDirectoryArgument[] = L"--check-child-directory ";

int CheckChildDirectory(const wchar_t* expected)
{
    wchar_t directory[MAX_PATH]{};
    REQUIRE(GetCommandLineW()[0] == L'\"');
    REQUIRE(GetCurrentDirectoryW(ARRAYSIZE(directory), directory));
    REQUIRE(_wcsicmp(directory, expected) == 0);
    return 0;
}

int CheckExecutableSearch(const wchar_t* temporaryPath)
{
    wchar_t executable[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable)));
    TemporaryFile slot;
    REQUIRE(GetTempFileNameW(temporaryPath, L"pcs", 0, slot.path) && DeleteFileW(slot.path));
    struct Directory
    {
        std::wstring path;
        ~Directory() { RemoveDirectoryW(path.c_str()); }
    } root{slot.path}, pathEntries{root.path + L"\\path entries"};
    REQUIRE(CreateDirectoryW(root.path.c_str(), nullptr) && CreateDirectoryW(pathEntries.path.c_str(), nullptr));
    const auto leaf = std::wcsrchr(slot.path, L'\\');
    const auto extension = leaf ? std::wcsrchr(leaf + 1, L'.') : nullptr;
    REQUIRE(extension);
    const std::wstring base(leaf + 1, static_cast<size_t>(extension - leaf - 1));
    const std::wstring name = base + L".exe";
    TemporaryFile currentImage, pathImage, extensionless;
    REQUIRE(swprintf_s(currentImage.path, L"%ls\\%ls", root.path.c_str(), name.c_str()) > 0);
    REQUIRE(swprintf_s(pathImage.path, L"%ls\\%ls", pathEntries.path.c_str(), name.c_str()) > 0);
    REQUIRE(swprintf_s(extensionless.path, L"%ls\\%ls", root.path.c_str(), base.c_str()) > 0);
    REQUIRE(CopyFileW(executable, pathImage.path, TRUE));

    struct Variable
    {
        const wchar_t* name;
        wchar_t value[32768]{};
        bool present = false;
        explicit Variable(const wchar_t* name) : name(name)
        {
            SetLastError(ERROR_SUCCESS);
            present = GetEnvironmentVariableW(name, value, ARRAYSIZE(value)) != 0 || GetLastError() == ERROR_SUCCESS;
        }
        ~Variable() { SetEnvironmentVariableW(name, present ? value : nullptr); }
    } path(L"PATH"), currentDirectoryOptOut(L"NoDefaultCurrentDirectoryInExePath");
    struct CurrentDirectory
    {
        wchar_t path[MAX_PATH]{};
        ~CurrentDirectory() { if (*path) SetCurrentDirectoryW(path); }
    } previous;
    REQUIRE(GetCurrentDirectoryW(ARRAYSIZE(previous.path), previous.path));
    REQUIRE(SetCurrentDirectoryW(root.path.c_str()));
    REQUIRE(SetEnvironmentVariableW(L"PATH", pathEntries.path.c_str()));
    REQUIRE(!currentDirectoryOptOut.present || SetEnvironmentVariableW(currentDirectoryOptOut.name, nullptr));

    const auto probe = [](LPCWSTR app, const std::wstring& command, LPCWSTR expected)
    {
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');
        STARTUPINFOW startup{sizeof(STARTUPINFOW)};
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(app, command.empty() ? nullptr : mutableCommand.data(), nullptr, nullptr,
                FALSE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &process))
            return !expected && GetLastError() == ERROR_FILE_NOT_FOUND;
        Handle child, thread;
        child.value = process.hProcess;
        thread.value = process.hThread;
        wchar_t image[MAX_PATH]{};
        DWORD size = ARRAYSIZE(image);
        const bool matches = expected && QueryFullProcessImageNameW(child.value, 0, image, &size) &&
            _wcsicmp(image, expected) == 0;
        const bool ended = TerminateProcess(child.value, 0) && WaitForSingleObject(child.value, 15000) == WAIT_OBJECT_0;
        return matches && ended;
    };
    REQUIRE(probe(name.c_str(), L"", nullptr));
    REQUIRE(probe(nullptr, L".\\" + base, nullptr));
    REQUIRE(probe(nullptr, base, pathImage.path));
    REQUIRE(CopyFileW(executable, currentImage.path, TRUE) && CopyFileW(executable, extensionless.path, TRUE));
    REQUIRE(probe(base.c_str(), L"", extensionless.path));
    REQUIRE(probe(nullptr, base, currentImage.path));
    REQUIRE(SetEnvironmentVariableW(currentDirectoryOptOut.name, L"1"));
    REQUIRE(probe(nullptr, base, pathImage.path));
    REQUIRE(probe(nullptr, L".\\" + base, currentImage.path));

    // This command begins with an unquoted image path that contains a space.
    // The child should receive a quoted argv[0] and a CWD relative to the parent.
    std::wstring command = std::wstring(pathImage.path) + L" " + CheckChildDirectoryArgument + pathEntries.path;
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr,
        L"path entries", &startup, &process));
    Handle child, thread;
    child.value = process.hProcess;
    thread.value = process.hThread;
    REQUIRE(WaitForSingleObject(child.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(child.value, true, 0, L"Executable path and child working directory"));
    return 0;
}

DWORD WINAPI ExitFromWorker(void*)
{
    Sleep(30);
    ExitProcess(73);
    return __LINE__;
}

struct ThreadExitInputs { HANDLE mainThread; HANDLE gate; };
ThreadExitInputs exitInputs{};

DWORD WINAPI ThreadStartedAfterPrimaryExit(void*) { return 62; }

DWORD WINAPI OutliveMainThread(void* parameter)
{
    const auto& inputs = *static_cast<ThreadExitInputs*>(parameter);
    Handle mainThread;
    mainThread.value = inputs.mainThread;
    REQUIRE(WaitForSingleObject(mainThread.value, 10000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(inputs.gate, 10000) == WAIT_OBJECT_0);
    Handle thread;
    thread.value = CreateThread(nullptr, 0, ThreadStartedAfterPrimaryExit, nullptr, 0, nullptr);
    REQUIRE(thread.value && WaitForSingleObject(thread.value, 10000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(thread.value, false, 62, L"Thread started after primary exit"));
    return 54;
}

int CheckThreadShutdown(const wchar_t* executable, bool exitMainThread)
{
    SECURITY_ATTRIBUTES security{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    Handle gate;
    std::wstring command = L"\"" + std::wstring(executable) + L"\"";
    if (exitMainThread)
    {
        gate.value = CreateEventW(&security, TRUE, FALSE, nullptr);
        REQUIRE(gate.value);
        command += L" --exit-main-thread " + std::to_wstring(reinterpret_cast<ULONG_PTR>(gate.value));
    }
    else command += L" --exit-worker";

    STARTUPINFOW startup{ sizeof(STARTUPINFOW) };
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(executable, &command[0], nullptr, nullptr, exitMainThread, 0, nullptr, nullptr, &startup, &process));
    Handle primaryThread, processHandle;
    primaryThread.value = process.hThread;
    processHandle.value = process.hProcess;
    Handle childModules;
    bool remotePsapiVerified = false;
    if (exitMainThread)
    {
        REQUIRE(WaitForSingleObject(primaryThread.value, 15000) == WAIT_OBJECT_0);
        REQUIRE(CheckChildExitCode(primaryThread.value, false, 13, L"ExitThread primary thread"));
        REQUIRE(CheckChildExitCode(processHandle.value, true, STILL_ACTIVE, L"Process after primary thread exit"));
        childModules.value = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, process.dwProcessId);
        using EnumModules = BOOL (WINAPI*)(HANDLE, HMODULE*, DWORD, DWORD*);
        using ModulePath = DWORD (WINAPI*)(HANDLE, HMODULE, LPWSTR, DWORD);
        using ModuleInfo = BOOL (WINAPI*)(HANDLE, HMODULE, MODULEINFO*, DWORD);
        const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        const auto enumerate = reinterpret_cast<EnumModules>(GetProcAddress(kernel32, "K32EnumProcessModules"));
        const auto getPath = reinterpret_cast<ModulePath>(GetProcAddress(kernel32, "K32GetModuleFileNameExW"));
        const auto getInfo = reinterpret_cast<ModuleInfo>(GetProcAddress(kernel32, "K32GetModuleInformation"));
        Handle limited;
        limited.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.dwProcessId);
        HMODULE mainModule = nullptr;
        DWORD needed = 0;
        MODULEINFO info{};
        wchar_t path[MAX_PATH]{};
        wchar_t queriedImage[MAX_PATH]{};
        DWORD imageLength = ARRAYSIZE(queriedImage);
        char ansiImage[MAX_PATH]{};
        DWORD ansiLength = ARRAYSIZE(ansiImage);
        remotePsapiVerified = enumerate && getPath && getInfo && limited.value &&
            QueryFullProcessImageNameW(limited.value, 0, queriedImage, &imageLength) &&
            imageLength == std::wcslen(queriedImage) && _wcsicmp(queriedImage, executable) == 0 &&
            QueryFullProcessImageNameA(limited.value, 0, ansiImage, &ansiLength) &&
            ansiLength > 0 && ansiLength == std::strlen(ansiImage) &&
            !enumerate(limited.value, &mainModule, sizeof(mainModule), &needed) &&
            GetLastError() == ERROR_ACCESS_DENIED &&
            getPath(limited.value, nullptr, path, ARRAYSIZE(path)) != 0 && _wcsicmp(path, executable) == 0 &&
            enumerate(processHandle.value, &mainModule, sizeof(mainModule), &needed) &&
            mainModule && needed >= sizeof(mainModule) &&
            getInfo(processHandle.value, mainModule, &info, sizeof(info)) &&
            info.lpBaseOfDll == mainModule && info.SizeOfImage > 0;
        REQUIRE(SetEvent(gate.value));
    }
    REQUIRE(WaitForSingleObject(processHandle.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(processHandle.value, true, exitMainThread ? 54u : 73u,
        exitMainThread ? L"Process after last worker exit" : L"ExitProcess from worker"));
    if (exitMainThread)
    {
        REQUIRE(remotePsapiVerified);
        REQUIRE(childModules.value != INVALID_HANDLE_VALUE);
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        REQUIRE(Module32FirstW(childModules.value, &entry) && entry.th32ProcessID == process.dwProcessId);
        const auto separator = std::wcsrchr(executable, L'\\');
        REQUIRE(entry.modBaseSize > 0 && _wcsicmp(entry.szModule, separator ? separator + 1 : executable) == 0);
    }
    return 0;
}

DWORD WINAPI OwnMutexAndExit(void* mutex)
{
    return WaitForSingleObject(mutex, 5000) == WAIT_OBJECT_0 ? 0 : __LINE__;
}

struct AlertableWaitInputs { HANDLE ready; HANDLE first; HANDLE second; bool apcRan; };
AlertableWaitInputs alertableInputs{};

void CALLBACK MarkWaitApc(ULONG_PTR argument)
{
    reinterpret_cast<AlertableWaitInputs*>(argument)->apcRan = true;
}

DWORD WINAPI WaitForApc(void* argument)
{
    auto& inputs = *static_cast<AlertableWaitInputs*>(argument);
    const HANDLE objects[] = { inputs.first, inputs.second };
    REQUIRE(SetEvent(inputs.ready));
    REQUIRE(WaitForMultipleObjectsEx(2, objects, TRUE, 5000, TRUE) == WAIT_IO_COMPLETION);
    return inputs.apcRan ? 0 : __LINE__;
}

int CheckSynchronizationAccess()
{
    constexpr DWORD modify = 2;
    wchar_t eventName[100]{}, localName[100]{}, mismatchedEvent[100]{}, mutexName[100]{}, semaphoreName[100]{};
    char ansiEventName[100]{};
    const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
    swprintf_s(eventName, L"Win32BridgeSync%luEvent", pid);
    swprintf_s(localName, L"Local\\Win32BridgeSync%luEvent", pid);
    swprintf_s(mismatchedEvent, L"Win32BridgeSync%luevent", pid);
    swprintf_s(mutexName, L"Win32BridgeSync%luMutex", pid);
    swprintf_s(semaphoreName, L"Win32BridgeSync%luSemaphore", pid);
    sprintf_s(ansiEventName, "Win32BridgeSync%luEvent", pid);

    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    Handle event, setter, alias, duplicate, sameAccess;
    event.value = CreateEventExW(&inheritable, eventName, CREATE_EVENT_MANUAL_RESET, SYNCHRONIZE);
    REQUIRE(event.value);
    DWORD flags = 0;
    REQUIRE(GetHandleInformation(event.value, &flags) && (flags & HANDLE_FLAG_INHERIT));
    REQUIRE(!SetEvent(event.value) && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(!OpenEventW(SYNCHRONIZE, FALSE, mismatchedEvent) && GetLastError() == ERROR_FILE_NOT_FOUND);
    setter.value = OpenEventA(GENERIC_WRITE, FALSE, ansiEventName);
    alias.value = OpenEventW(GENERIC_EXECUTE, FALSE, localName);
    REQUIRE(setter.value && alias.value && SetEvent(setter.value));
    REQUIRE(WaitForSingleObject(setter.value, 0) == WAIT_FAILED && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(WaitForSingleObject(alias.value, 0) == WAIT_OBJECT_0);
    REQUIRE(!ResetEvent(alias.value) && GetLastError() == ERROR_ACCESS_DENIED);

    const HANDLE process = GetCurrentProcess();
    REQUIRE(DuplicateHandle(process, alias.value, process, &sameAccess.value, modify, FALSE, DUPLICATE_SAME_ACCESS));
    REQUIRE(!ResetEvent(sameAccess.value) && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(DuplicateHandle(process, alias.value, process, &duplicate.value, modify, FALSE, 0));
    REQUIRE(ResetEvent(duplicate.value) && WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);

    Handle mutex, mutexAlias, semaphore, releaser;
    mutex.value = CreateMutexExW(nullptr, mutexName, 1, SYNCHRONIZE);
    mutexAlias.value = OpenMutexW(SYNCHRONIZE, FALSE, mutexName);
    REQUIRE(mutex.value && mutexAlias.value && ReleaseMutex(mutexAlias.value));
    REQUIRE(WaitForSingleObject(mutex.value, 0) == WAIT_OBJECT_0 && ReleaseMutex(mutex.value));
    semaphore.value = CreateSemaphoreExW(nullptr, 0, 1, semaphoreName, 0, SYNCHRONIZE);
    releaser.value = OpenSemaphoreW(modify, FALSE, semaphoreName);
    REQUIRE(semaphore.value && releaser.value);
    REQUIRE(!ReleaseSemaphore(semaphore.value, 1, nullptr) && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(ReleaseSemaphore(releaser.value, 1, nullptr) && WaitForSingleObject(semaphore.value, 0) == WAIT_OBJECT_0);
    return 0;
}

struct TimerCallbackResult
{
    DWORD thread = 0;
    ULONGLONG time = 0;
};

void CALLBACK MarkTimerApc(void* parameter, DWORD low, DWORD high)
{
    const auto result = static_cast<TimerCallbackResult*>(parameter);
    if (!result) return;
    result->thread = GetCurrentThreadId();
    result->time = (static_cast<ULONGLONG>(high) << 32) | low;
}

DWORD WINAPI ArmTimerAndExit(void* parameter)
{
    LARGE_INTEGER due{};
    due.QuadPart = -10'000'000; // One second.
    return SetWaitableTimer(parameter, &due, 0, MarkTimerApc, nullptr, FALSE) ? 0 : GetLastError();
}

int CheckWaitableTimers()
{
    Handle manual, automatic, restricted, modifyOnly, event, worker;
    const char* name = "Local\\Win32BridgeFileHandleContractsTimer";
    manual.value = CreateWaitableTimerA(nullptr, TRUE, name);
    REQUIRE(manual.value && GetLastError() == ERROR_SUCCESS);
    restricted.value = OpenWaitableTimerW(SYNCHRONIZE, TRUE, L"Win32BridgeFileHandleContractsTimer");
    REQUIRE(restricted.value);
    DWORD handleFlags = 0;
    REQUIRE(GetHandleInformation(restricted.value, &handleFlags) && (handleFlags & HANDLE_FLAG_INHERIT));
    modifyOnly.value = OpenWaitableTimerA(TIMER_MODIFY_STATE, FALSE, name);
    REQUIRE(modifyOnly.value);
    automatic.value = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    event.value = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    REQUIRE(automatic.value && event.value);

    LARGE_INTEGER expired{}, soon{}, later{};
    expired.QuadPart = 1;
    soon.QuadPart = -200'000; // Twenty milliseconds.
    later.QuadPart = -30'000'000;
    REQUIRE(WaitForSingleObject(manual.value, 0) == WAIT_TIMEOUT);
    REQUIRE(!SetWaitableTimer(restricted.value, &expired, 0, nullptr, nullptr, FALSE) &&
        GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(!CancelWaitableTimer(restricted.value) && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(WaitForSingleObject(modifyOnly.value, 0) == WAIT_FAILED && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(!SetWaitableTimer(modifyOnly.value, &expired, -1, nullptr, nullptr, FALSE) &&
        GetLastError() == ERROR_INVALID_PARAMETER);
    REQUIRE(SetWaitableTimer(modifyOnly.value, &expired, 0, nullptr, nullptr, FALSE));
    REQUIRE(WaitForSingleObject(restricted.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(CancelWaitableTimer(manual.value) && WaitForSingleObject(manual.value, 0) == WAIT_OBJECT_0);
    REQUIRE(SetWaitableTimer(manual.value, &later, 0, nullptr, nullptr, FALSE));
    REQUIRE(WaitForSingleObject(manual.value, 0) == WAIT_TIMEOUT && CancelWaitableTimer(manual.value));

    const HANDLE set[] = {event.value, automatic.value};
    REQUIRE(SetWaitableTimerEx(automatic.value, &soon, 0, nullptr, nullptr, nullptr, 0));
    REQUIRE(WaitForMultipleObjects(2, set, TRUE, 5000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(automatic.value, 0) == WAIT_TIMEOUT);
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
    REQUIRE(SetWaitableTimer(automatic.value, &soon, 30, nullptr, nullptr, FALSE));
    REQUIRE(WaitForSingleObject(automatic.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(automatic.value, 5000) == WAIT_OBJECT_0 && CancelWaitableTimer(automatic.value));

    TimerCallbackResult callback;
    REQUIRE(SetWaitableTimer(manual.value, &soon, 0, MarkTimerApc, &callback, FALSE));
    REQUIRE(WaitForSingleObject(manual.value, 5000) == WAIT_OBJECT_0 && callback.thread == 0);
    REQUIRE(CancelWaitableTimer(manual.value) && SleepEx(0, TRUE) == 0);
    REQUIRE(SetWaitableTimer(manual.value, &soon, 0, MarkTimerApc, &callback, FALSE));
    REQUIRE(SleepEx(5000, TRUE) == WAIT_IO_COMPLETION);
    REQUIRE(callback.thread == GetCurrentThreadId() && callback.time != 0);
    REQUIRE(WaitForSingleObject(manual.value, 0) == WAIT_OBJECT_0);

    worker.value = CreateThread(nullptr, 0, ArmTimerAndExit, automatic.value, 0, nullptr);
    REQUIRE(worker.value && WaitForSingleObject(worker.value, 5000) == WAIT_OBJECT_0);
    DWORD workerStatus = MAXDWORD;
    REQUIRE(GetExitCodeThread(worker.value, &workerStatus) && workerStatus == 0);
    REQUIRE(WaitForSingleObject(automatic.value, 1200) == WAIT_TIMEOUT);
    return 0;
}

int CheckNativeWaitableTimers()
{
    struct UnicodeString { USHORT length, maxLength; LPCWSTR buffer; };
    struct ObjectAttributes
    {
        ULONG length;
        HANDLE root;
        UnicodeString* name;
        ULONG flags;
        void* security;
        void* qos;
    };
    struct TimerInfo { LARGE_INTEGER remaining; BOOLEAN signaled; };
    using TimerCallback = void (CALLBACK*)(void*, DWORD, DWORD);
    struct TimerCoalescingInfo
    {
        LARGE_INTEGER due;
        TimerCallback callback;
        void* argument;
        void* wakeContext;
        ULONG period, tolerableDelay;
        BOOLEAN* previous;
    };
    static_assert(sizeof(ObjectAttributes) == 48 && sizeof(TimerInfo) == 16 &&
        sizeof(TimerCoalescingInfo) == 48, "NT x64 timer ABI");

    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using Create = LONG (WINAPI*)(HANDLE*, DWORD, const ObjectAttributes*, ULONG);
    using Open = LONG (WINAPI*)(HANDLE*, DWORD, const ObjectAttributes*);
    using Set = LONG (WINAPI*)(HANDLE, const LARGE_INTEGER*, TimerCallback, void*, BOOLEAN, LONG, BOOLEAN*);
    using SetEx = LONG (WINAPI*)(HANDLE, ULONG, const void*, ULONG);
    using Cancel = LONG (WINAPI*)(HANDLE, BOOLEAN*);
    using Query = LONG (WINAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
    const auto create = reinterpret_cast<Create>(GetProcAddress(ntdll, "NtCreateTimer"));
    const auto open = reinterpret_cast<Open>(GetProcAddress(ntdll, "ZwOpenTimer"));
    const auto set = reinterpret_cast<Set>(GetProcAddress(ntdll, "ZwSetTimer"));
    const auto setEx = reinterpret_cast<SetEx>(GetProcAddress(ntdll, "NtSetTimerEx"));
    const auto cancel = reinterpret_cast<Cancel>(GetProcAddress(ntdll, "ZwCancelTimer"));
    const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "NtQueryTimer"));
    REQUIRE(create && open && set && setEx && cancel && query);

    Handle timer, modifyOnly, event;
    REQUIRE(create(&timer.value, TIMER_ALL_ACCESS, nullptr, 0) == 0 && timer.value);
    SetLastError(ERROR_ALREADY_EXISTS);
    TimerInfo info{};
    ULONG returned = 99;
    REQUIRE(query(timer.value, 0, &info, sizeof(info) + 1, &returned) == static_cast<LONG>(0xc0000004u));
    REQUIRE(returned == 99);
    alignas(ULONG) BYTE misaligned[sizeof(info) + 1]{};
    REQUIRE(query(timer.value, 0, misaligned + 1, sizeof(info), &returned) == static_cast<LONG>(0x80000002u));
    REQUIRE(returned == 99);
    REQUIRE(query(timer.value, 0, &info, sizeof(info), &returned) == 0);
    REQUIRE(returned == sizeof(info) && !info.signaled && info.remaining.QuadPart <= 0);
    REQUIRE(GetLastError() == ERROR_ALREADY_EXISTS);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), timer.value, GetCurrentProcess(), &modifyOnly.value,
        TIMER_MODIFY_STATE, FALSE, 0));
    REQUIRE(query(modifyOnly.value, 0, &info, sizeof(info), &returned) == static_cast<LONG>(0xc0000022u));
    event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(event.value && cancel(event.value, nullptr) == static_cast<LONG>(0xc0000024u));

    LARGE_INTEGER overdue{}, later{};
    overdue.QuadPart = 1;
    later.QuadPart = -50'000'000;
    BOOLEAN previous = TRUE;
    REQUIRE(set(timer.value, &overdue, nullptr, nullptr, FALSE, -1, &previous) == static_cast<LONG>(0xc00000f4u));
    REQUIRE(previous);
    REQUIRE(set(modifyOnly.value, &overdue, nullptr, nullptr, FALSE, 0, &previous) == 0 && !previous);
    REQUIRE(WaitForSingleObject(timer.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(cancel(timer.value, &previous) == 0 && previous);
    auto invalidState = reinterpret_cast<BOOLEAN*>(static_cast<ULONG_PTR>(1));
    REQUIRE(cancel(timer.value, invalidState) == static_cast<LONG>(0xc0000005u));
    REQUIRE(query(timer.value, 0, &info, sizeof(info), nullptr) == 0 && info.signaled);
    REQUIRE(set(timer.value, &later, nullptr, nullptr, FALSE, 0, &previous) == 0 && previous);
    REQUIRE(query(timer.value, 0, &info, sizeof(info), nullptr) == 0 &&
        !info.signaled && info.remaining.QuadPart > 0);

    TimerCallbackResult result;
    TimerCoalescingInfo coalescing{};
    coalescing.due.QuadPart = -200'000;
    coalescing.callback = MarkTimerApc;
    coalescing.argument = &result;
    coalescing.tolerableDelay = 5;
    coalescing.previous = &previous;
    REQUIRE(setEx(timer.value, 1, &coalescing, sizeof(coalescing)) == static_cast<LONG>(0xc0000003u));
    REQUIRE(setEx(timer.value, 0, &coalescing, sizeof(coalescing) - 1) == static_cast<LONG>(0xc0000004u));
    REQUIRE(setEx(timer.value, 0, &coalescing, sizeof(coalescing)) == 0 && !previous);
    REQUIRE(SleepEx(5000, TRUE) == WAIT_IO_COMPLETION && result.thread == GetCurrentThreadId() && result.time);
    REQUIRE(set(timer.value, &later, nullptr, nullptr, FALSE, 0, invalidState) == 0);
    REQUIRE(WaitForSingleObject(timer.value, 0) == WAIT_TIMEOUT);

    const auto suffix = std::to_wstring(GetCurrentProcessId());
    const auto path = L"\\BaseNamedObjects\\Win32BridgeNativeTimer" + suffix;
    const auto byteLength = static_cast<USHORT>(path.size() * sizeof(wchar_t));
    UnicodeString name{byteLength, byteLength, path.c_str()};
    ObjectAttributes attributes{sizeof(ObjectAttributes), nullptr, &name, 0, nullptr, nullptr};
    Handle named, alias;
    const LONG namedStatus = create(&named.value, TIMER_ALL_ACCESS, &attributes, 0);
    // A native AppContainer may deny direct access to the global object directory.
    if (namedStatus == static_cast<LONG>(0xc0000022u)) return 0;
    REQUIRE(namedStatus == 0 && named.value);
    REQUIRE(create(&alias.value, TIMER_QUERY_STATE, &attributes, 1) == static_cast<LONG>(0xc0000035u) && !alias.value);
    attributes.flags = 0x80; // OBJ_OPENIF
    REQUIRE(create(&alias.value, TIMER_QUERY_STATE, &attributes, 1) == 0x40000000L && alias.value);
    alias.Reset();
    const auto mixedCase = L"\\BaseNamedObjects\\WIN32BRIDGENATIVETIMER" + suffix;
    name.buffer = mixedCase.c_str();
    REQUIRE(open(&alias.value, TIMER_QUERY_STATE, &attributes) == static_cast<LONG>(0xc0000034u) && !alias.value);
    attributes.flags = 0x42; // OBJ_CASE_INSENSITIVE | OBJ_INHERIT
    REQUIRE(open(&alias.value, TIMER_QUERY_STATE, &attributes) == 0 && alias.value);
    DWORD flags = 0;
    REQUIRE(GetHandleInformation(alias.value, &flags) && (flags & HANDLE_FLAG_INHERIT));
    REQUIRE(set(named.value, &overdue, nullptr, nullptr, FALSE, 0, nullptr) == 0);
    REQUIRE(WaitForSingleObject(named.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(query(alias.value, 0, &info, sizeof(info), nullptr) == 0 && info.signaled);
    return 0;
}

void CALLBACK MarkHandoffApc(ULONG_PTR parameter)
{
    *reinterpret_cast<bool*>(parameter) = true;
}

struct InitOnceTestState
{
    void* context;
    DWORD attempts = 0;
};

BOOL CALLBACK InitializeOnceTest(PINIT_ONCE, void* parameter, void** context)
{
    auto& state = *static_cast<InitOnceTestState*>(parameter);
    if (++state.attempts == 1)
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (context) *context = state.context;
    return TRUE;
}

struct AddressWaitTestState
{
    using Wait = LONG (WINAPI*)(volatile void*, const void*, SIZE_T, const LARGE_INTEGER*);
    Wait nativeWait;
    HANDLE entered;
    volatile LONG value = 0;
};

DWORD WINAPI WaitOnTestAddress(void* parameter)
{
    auto& state = *static_cast<AddressWaitTestState*>(parameter);
    LARGE_INTEGER timeout{};
    timeout.QuadPart = -30'000'000;
    const LONG expected = 0;
    if (!SetEvent(state.entered)) return GetLastError();
    while (InterlockedCompareExchange(&state.value, 0, 0) == expected)
    {
        const LONG status = state.nativeWait(&state.value, &expected, sizeof(expected), &timeout);
        if (status) return static_cast<DWORD>(status);
    }
    return 0;
}

int CheckThreadSynchronization()
{
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using Wake = void (WINAPI*)(void*);
    using TryShared = BOOLEAN (WINAPI*)(PSRWLOCK);
    using SleepSrw = LONG (WINAPI*)(PCONDITION_VARIABLE, PSRWLOCK, const LARGE_INTEGER*, ULONG);
    using InitCriticalSection = LONG (WINAPI*)(LPCRITICAL_SECTION);
    using Begin = LONG (WINAPI*)(PINIT_ONCE, ULONG, void**);
    using Execute = LONG (WINAPI*)(PINIT_ONCE, PINIT_ONCE_FN, void*, void**);
    const auto nativeWait = reinterpret_cast<AddressWaitTestState::Wait>(GetProcAddress(ntdll, "RtlWaitOnAddress"));
    const auto nativeWake = reinterpret_cast<Wake>(GetProcAddress(ntdll, "RtlWakeAddressAll"));
    const auto tryShared = reinterpret_cast<TryShared>(GetProcAddress(ntdll, "RtlTryAcquireSRWLockShared"));
    const auto sleepSrw = reinterpret_cast<SleepSrw>(GetProcAddress(ntdll, "RtlSleepConditionVariableSRW"));
    const auto initCriticalSection = reinterpret_cast<InitCriticalSection>(GetProcAddress(ntdll, "RtlInitializeCriticalSection"));
    const auto begin = reinterpret_cast<Begin>(GetProcAddress(ntdll, "RtlRunOnceBeginInitialize"));
    const auto exec = reinterpret_cast<Execute>(GetProcAddress(ntdll, "RtlRunOnceExecuteOnce"));
    REQUIRE(nativeWait && nativeWake && tryShared && sleepSrw && initCriticalSection && begin && exec);

    LARGE_INTEGER poll{};
    volatile LONG value = 1;
    LONG expectation = 0;
    SetLastError(ERROR_ALREADY_EXISTS);
    REQUIRE(WaitOnAddress(&value, &expectation, sizeof(expectation), 0));
    REQUIRE(GetLastError() == ERROR_ALREADY_EXISTS);
    REQUIRE(!WaitOnAddress(&value, &expectation, 3, 0) && GetLastError() == ERROR_INVALID_PARAMETER);
    expectation = value;
    REQUIRE(!WaitOnAddress(&value, &expectation, sizeof(expectation), 0) && GetLastError() == ERROR_TIMEOUT);
    REQUIRE(nativeWait(&value, &expectation, sizeof(expectation), &poll) == WAIT_TIMEOUT);
    REQUIRE(GetLastError() == ERROR_TIMEOUT);
    nativeWake(const_cast<LONG*>(&value));

    Handle entered, thread;
    entered.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(entered.value);
    AddressWaitTestState waiter{nativeWait, entered.value};
    DWORD workerId = 0;
    thread.value = CreateThread(nullptr, 0, WaitOnTestAddress, &waiter, 0, &workerId);
    REQUIRE(thread.value);
    const DWORD workerReady = WaitForSingleObject(entered.value, 5000);
    Handle beforeExit;
    beforeExit.value = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    InterlockedExchange(&waiter.value, 1);
    WakeByAddressSingle(const_cast<LONG*>(&waiter.value));
    REQUIRE(WaitForSingleObject(thread.value, 5000) == WAIT_OBJECT_0 && workerReady == WAIT_OBJECT_0);
    DWORD threadStatus = MAXDWORD;
    REQUIRE(GetExitCodeThread(thread.value, &threadStatus) && threadStatus == 0);
    thread.Reset();

    Handle afterExit;
    afterExit.value = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    REQUIRE(beforeExit.value != INVALID_HANDLE_VALUE && afterExit.value != INVALID_HANDLE_VALUE);
    const auto containsThread = [](HANDLE snapshot, DWORD id)
    {
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL valid = Thread32First(snapshot, &entry); valid; valid = Thread32Next(snapshot, &entry))
            if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID == id)
                return true;
        return false;
    };
    REQUIRE(containsThread(beforeExit.value, workerId));
    REQUIRE(containsThread(afterExit.value, GetCurrentThreadId()));
    REQUIRE(!containsThread(afterExit.value, workerId));

    CONDITION_VARIABLE condition;
    SRWLOCK lock;
    InitializeConditionVariable(&condition);
    InitializeSRWLock(&lock);
    REQUIRE(tryShared(&lock));
    const LONG srwStatus = sleepSrw(&condition, &lock, &poll, CONDITION_VARIABLE_LOCKMODE_SHARED);
    const BOOL acquiredUnexpectedly = TryAcquireSRWLockExclusive(&lock);
    if (acquiredUnexpectedly) ReleaseSRWLockExclusive(&lock);
    ReleaseSRWLockShared(&lock);
    REQUIRE(srwStatus == WAIT_TIMEOUT && !acquiredUnexpectedly);
    WakeConditionVariable(&condition);

    CRITICAL_SECTION section{};
    REQUIRE(initCriticalSection(&section) == 0);
    const BOOL enteredSection = TryEnterCriticalSection(&section);
    BOOL conditionResult = TRUE;
    DWORD conditionError = ERROR_SUCCESS;
    if (enteredSection)
    {
        conditionResult = SleepConditionVariableCS(&condition, &section, 0);
        conditionError = GetLastError();
        LeaveCriticalSection(&section);
    }
    DeleteCriticalSection(&section);
    REQUIRE(enteredSection && !conditionResult && conditionError == ERROR_TIMEOUT);

    INIT_ONCE once;
    InitOnceInitialize(&once);
    alignas(4) DWORD storedContext = 42;
    InitOnceTestState initialization{&storedContext};
    void* actualContext = nullptr;
    REQUIRE(begin(&once, INIT_ONCE_CHECK_ONLY, &actualContext) == static_cast<LONG>(0xc0000001u));
    REQUIRE(begin(&once, 0, &actualContext) == 0x103);
    REQUIRE(InitOnceComplete(&once, 0, &storedContext));
    REQUIRE(exec(&once, InitializeOnceTest, &initialization, &actualContext) == 0);
    REQUIRE(actualContext == &storedContext && initialization.attempts == 0);

    INIT_ONCE retry = INIT_ONCE_STATIC_INIT;
    REQUIRE(!InitOnceExecuteOnce(&retry, InitializeOnceTest, &initialization, &actualContext));
    REQUIRE(GetLastError() == ERROR_ACCESS_DENIED && initialization.attempts == 1);
    SetLastError(ERROR_ALREADY_EXISTS);
    REQUIRE(InitOnceExecuteOnce(&retry, InitializeOnceTest, &initialization, &actualContext));
    REQUIRE(GetLastError() == ERROR_ALREADY_EXISTS && initialization.attempts == 2);
    REQUIRE(actualContext == &storedContext);
    return 0;
}

struct FileApcTestResult
{
    DWORD error = MAXDWORD;
    DWORD bytes = 0;
    DWORD thread = 0;
};

void CALLBACK RecordFileApc(DWORD error, DWORD bytes, LPOVERLAPPED overlapped)
{
    const auto result = reinterpret_cast<FileApcTestResult*>(overlapped->hEvent);
    result->error = error;
    result->bytes = bytes;
    result->thread = GetCurrentThreadId();
}

int CheckOverlappedDiskIo(const wchar_t* temporaryPath)
{
    TemporaryFile scratch;
    REQUIRE(GetTempFileNameW(temporaryPath, L"bai", 0, scratch.path));
    Handle file;
    file.value = CreateFileW(scratch.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);

    FileApcTestResult completion;
    OVERLAPPED request{};
    request.hEvent = reinterpret_cast<HANDLE>(&completion); // ReadFileEx/WriteFileEx leave hEvent to the caller.
    REQUIRE(WriteFileEx(file.value, "abc", 3, &request, RecordFileApc));
    REQUIRE(completion.thread == 0 && SleepEx(5000, TRUE) == WAIT_IO_COMPLETION);
    REQUIRE(completion.error == 0 && completion.bytes == 3 && completion.thread == GetCurrentThreadId());

    completion = {};
    request.Offset = MAXDWORD;
    request.OffsetHigh = MAXDWORD;
    REQUIRE(WriteFileEx(file.value, "de", 2, &request, RecordFileApc));
    REQUIRE(SleepEx(5000, TRUE) == WAIT_IO_COMPLETION && completion.error == 0 && completion.bytes == 2);

    completion = {};
    request.Offset = 0;
    request.OffsetHigh = 0;
    char text[6]{};
    REQUIRE(ReadFileEx(file.value, text, 5, &request, RecordFileApc));
    REQUIRE(completion.thread == 0 && SleepEx(5000, TRUE) == WAIT_IO_COMPLETION);
    REQUIRE(completion.error == 0 && completion.bytes == 5 && memcmp(text, "abcde", 5) == 0);

    LARGE_INTEGER position{};
    position.QuadPart = 2;
    REQUIRE(SetFilePointerEx(file.value, position, nullptr, FILE_BEGIN));
    OVERLAPPED positioned{};
    positioned.Offset = 1;
    REQUIRE(ReadFile(file.value, text, 3, nullptr, &positioned) || GetLastError() == ERROR_IO_PENDING);
    DWORD bytes = 0;
    REQUIRE(GetOverlappedResultEx(file.value, &positioned, &bytes, 5000, FALSE) && bytes == 3);
    REQUIRE(memcmp(text, "bcd", 3) == 0);
    LARGE_INTEGER zero{};
    REQUIRE(SetFilePointerEx(file.value, zero, &position, FILE_CURRENT) && position.QuadPart == 2);

    OVERLAPPED eof{};
    eof.Offset = 99;
    REQUIRE(!ReadFile(file.value, text, 3, nullptr, &eof));
    if (GetLastError() == ERROR_IO_PENDING)
        REQUIRE(!GetOverlappedResultEx(file.value, &eof, &bytes, 5000, FALSE));
    REQUIRE(GetLastError() == ERROR_HANDLE_EOF);

    Handle event, eventAlias;
    event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(event.value && DuplicateHandle(GetCurrentProcess(), event.value, GetCurrentProcess(), &eventAlias.value,
        0, FALSE, DUPLICATE_SAME_ACCESS));
    OVERLAPPED signaled{};
    signaled.hEvent = event.value;
    REQUIRE(ReadFile(file.value, text, 5, nullptr, &signaled) || GetLastError() == ERROR_IO_PENDING);
    event.Reset();
    const BOOL canceled = CancelIoEx(file.value, &signaled);
    REQUIRE(canceled || GetLastError() == ERROR_NOT_FOUND);
    REQUIRE(WaitForSingleObject(eventAlias.value, 5000) == WAIT_OBJECT_0);
    const BOOL read = GetOverlappedResult(file.value, &signaled, &bytes, FALSE);
    REQUIRE((read && bytes == 5) || (canceled && GetLastError() == ERROR_OPERATION_ABORTED));
    return 0;
}

int CheckIoCompletionPorts(const wchar_t* temporaryPath)
{
    Handle port, alias, thread;
    port.value = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    REQUIRE(port.value);
    REQUIRE(WaitForSingleObject(port.value, 0) == WAIT_TIMEOUT);
    REQUIRE(!CreateIoCompletionPort(INVALID_HANDLE_VALUE, port.value, 0, 0) &&
        GetLastError() == ERROR_INVALID_PARAMETER);
    REQUIRE(PostQueuedCompletionStatus(port.value, 7, 101, nullptr));
    OVERLAPPED posted{};
    posted.Internal = 42;
    REQUIRE(PostQueuedCompletionStatus(port.value, 8, 202, &posted));
    REQUIRE(WaitForSingleObject(port.value, 0) == WAIT_OBJECT_0);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), port.value, GetCurrentProcess(), &alias.value, 0, FALSE,
        DUPLICATE_SAME_ACCESS));
    port.Reset();

    OVERLAPPED_ENTRY entries[2]{};
    ULONG count = 0;
    REQUIRE(GetQueuedCompletionStatusEx(alias.value, entries, 2, &count, 0, FALSE) && count == 2);
    REQUIRE(entries[0].dwNumberOfBytesTransferred == 7 && entries[0].lpCompletionKey == 101 && !entries[0].lpOverlapped);
    REQUIRE(entries[1].dwNumberOfBytesTransferred == 8 && entries[1].lpCompletionKey == 202 &&
        entries[1].lpOverlapped == &posted && posted.Internal == 42);
    REQUIRE(WaitForSingleObject(alias.value, 0) == WAIT_TIMEOUT);

    thread.value = OpenThread(THREAD_SET_CONTEXT, FALSE, GetCurrentThreadId());
    bool apcRan = false;
    REQUIRE(thread.value && QueueUserAPC(MarkHandoffApc, thread.value, reinterpret_cast<ULONG_PTR>(&apcRan)));
    REQUIRE(PostQueuedCompletionStatus(alias.value, 0, 404, nullptr));
    REQUIRE(GetQueuedCompletionStatusEx(alias.value, entries, 2, &count, 0, TRUE) &&
        count == 1 && entries[0].lpCompletionKey == 404 && !apcRan);
    REQUIRE(!GetQueuedCompletionStatusEx(alias.value, entries, 2, &count, 5000, TRUE) &&
        GetLastError() == WAIT_IO_COMPLETION && count == 0 && apcRan);

    TemporaryFile scratch;
    REQUIRE(GetTempFileNameW(temporaryPath, L"bcp", 0, scratch.path));
    Handle synchronous, file, fileAlias, event;
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    synchronous.value = CreateFileW(scratch.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(synchronous.value != INVALID_HANDLE_VALUE);
    REQUIRE(!CreateIoCompletionPort(synchronous.value, alias.value, 800, 0) && GetLastError() == ERROR_INVALID_PARAMETER);
    synchronous.Reset();
    file.value = CreateFileW(scratch.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), file.value, GetCurrentProcess(), &fileAlias.value, 0, FALSE,
        DUPLICATE_SAME_ACCESS));
    REQUIRE(CreateIoCompletionPort(file.value, alias.value, 800, 0) == alias.value);
    REQUIRE(!CreateIoCompletionPort(fileAlias.value, alias.value, 801, 0) && GetLastError() == ERROR_INVALID_PARAMETER);
    file.Reset();
    OVERLAPPED write{}, read{};
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED completed = nullptr;
    const char sample[] = "data";
    const DWORD length = sizeof(sample) - 1;
    const BOOL wroteImmediately = WriteFile(fileAlias.value, sample, length, &bytes, &write);
    REQUIRE(wroteImmediately || GetLastError() == ERROR_IO_PENDING);
    if (!wroteImmediately)
        REQUIRE(!GetOverlappedResultEx(fileAlias.value, &write, &bytes, 5, FALSE) && GetLastError() == WAIT_TIMEOUT);
    REQUIRE(GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 5000));
    REQUIRE(bytes == length && key == 800 && completed == &write && write.Internal == 0);

    event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(event.value && (reinterpret_cast<ULONG_PTR>(event.value) & 1u) == 0);
    read.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(event.value) | 1u);
    char copied[sizeof(sample)]{};
    const BOOL readImmediately = ReadFile(fileAlias.value, copied, length, &bytes, &read);
    REQUIRE(readImmediately || GetLastError() == ERROR_IO_PENDING);
    REQUIRE(WaitForSingleObject(event.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(GetOverlappedResultEx(fileAlias.value, &read, &bytes, 0, FALSE) && bytes == length);
    REQUIRE(memcmp(copied, sample, length) == 0);
    REQUIRE(!GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 0) &&
        GetLastError() == WAIT_TIMEOUT && !completed);

    REQUIRE(SetFileCompletionNotificationModes(fileAlias.value,
        FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE));
    OVERLAPPED skipped{};
    const BOOL skippedImmediately = WriteFile(fileAlias.value, sample, length, &bytes, &skipped);
    if (skippedImmediately)
    {
        REQUIRE(!GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 0) && GetLastError() == WAIT_TIMEOUT);
    }
    else
    {
        REQUIRE(GetLastError() == ERROR_IO_PENDING);
        REQUIRE(GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 5000) &&
            bytes == length && key == 800 && completed == &skipped);
    }

    TemporaryFile slot;
    REQUIRE(GetTempFileNameW(temporaryPath, L"bcn", 0, slot.path) && DeleteFileW(slot.path));
    struct DirectoryCleanup
    {
        std::wstring path;
        ~DirectoryCleanup() { RemoveDirectoryW(path.c_str()); }
    } watched{slot.path};
    slot.path[0] = L'\0';
    REQUIRE(CreateDirectoryW(watched.path.c_str(), nullptr));
    alignas(DWORD) BYTE changes[512]{};
    OVERLAPPED request{};
    Handle directory, duplicateDirectory;
    directory.value = CreateFileW(watched.path.c_str(), FILE_LIST_DIRECTORY, ShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    REQUIRE(directory.value != INVALID_HANDLE_VALUE);
    REQUIRE(WaitForSingleObject(directory.value, 0) == WAIT_OBJECT_0);
    REQUIRE(CreateIoCompletionPort(directory.value, alias.value, 900, 0) == alias.value);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), directory.value, GetCurrentProcess(), &duplicateDirectory.value, 0,
        FALSE, DUPLICATE_SAME_ACCESS));
    const HANDLE aliases[] = {directory.value, duplicateDirectory.value};
    REQUIRE(WaitForMultipleObjects(2, aliases, FALSE, 0) == WAIT_OBJECT_0);
    REQUIRE(WaitForMultipleObjects(2, aliases, TRUE, 0) == WAIT_FAILED && GetLastError() == ERROR_INVALID_PARAMETER);
    REQUIRE(ReadDirectoryChangesW(directory.value, changes, sizeof(changes), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME,
        nullptr, &request, nullptr));
    REQUIRE(WaitForSingleObject(duplicateDirectory.value, 0) == WAIT_TIMEOUT);
    directory.Reset();
    using CancelNative = LONG (NTAPI*)(HANDLE, const void*, void*);
    const auto cancelNative = reinterpret_cast<CancelNative>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCancelIoFileEx"));
    ULONG_PTR cancellation[2]{44, 55};
    REQUIRE(cancelNative && cancelNative(duplicateDirectory.value, &request, cancellation) == 0 &&
        cancellation[0] == 0 && cancellation[1] == 0);
    REQUIRE(WaitForSingleObject(alias.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(duplicateDirectory.value, 0) == WAIT_TIMEOUT);
    REQUIRE(!GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 5000));
    REQUIRE(GetLastError() == ERROR_OPERATION_ABORTED && bytes == 0 && key == 900 && completed == &request);
    REQUIRE(static_cast<DWORD>(request.Internal) == 0xc0000120u);
    REQUIRE(SetEvent(event.value));
    const HANDLE fileAndEvent[] = {duplicateDirectory.value, event.value};
    REQUIRE(WaitForMultipleObjects(2, fileAndEvent, TRUE, 0) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(duplicateDirectory.value, 0) == WAIT_OBJECT_0);
    REQUIRE(!CancelIoEx(duplicateDirectory.value, &request) && GetLastError() == ERROR_NOT_FOUND);

    // An explicit event makes status visible before dequeue and leaves the
    // file's implicit signal cleared, even when a packet is also requested.
    request = {};
    request.hEvent = event.value;
    REQUIRE(ReadDirectoryChangesW(duplicateDirectory.value, changes, sizeof(changes), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME, nullptr, &request, nullptr));
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
    REQUIRE(CancelIoEx(duplicateDirectory.value, &request));
    REQUIRE(WaitForSingleObject(event.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(!GetOverlappedResult(duplicateDirectory.value, &request, &bytes, FALSE) &&
        GetLastError() == ERROR_OPERATION_ABORTED);
    REQUIRE(!GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 5000) &&
        GetLastError() == ERROR_OPERATION_ABORTED && completed == &request);
    REQUIRE(WaitForSingleObject(duplicateDirectory.value, 0) == WAIT_TIMEOUT);

    REQUIRE(SetFileCompletionNotificationModes(duplicateDirectory.value, FILE_SKIP_SET_EVENT_ON_HANDLE));
    request = {};
    REQUIRE(ReadDirectoryChangesW(duplicateDirectory.value, changes, sizeof(changes), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME, nullptr, &request, nullptr));
    REQUIRE(CancelIoEx(duplicateDirectory.value, &request));
    REQUIRE(!GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 5000) &&
        GetLastError() == ERROR_OPERATION_ABORTED && completed == &request);
    REQUIRE(WaitForSingleObject(duplicateDirectory.value, 0) == WAIT_TIMEOUT);

    request = {};
    REQUIRE(ReadDirectoryChangesW(duplicateDirectory.value, changes, sizeof(changes), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME, nullptr, &request, nullptr));
    const std::wstring childPath = watched.path + L"\\notification.txt";
    Handle child;
    child.value = CreateFileW(childPath.c_str(), GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(child.value != INVALID_HANDLE_VALUE);
    child.Reset();
    const BOOL gotChange = GetQueuedCompletionStatus(alias.value, &bytes, &key, &completed, 5000);
    DeleteFileW(childPath.c_str());
    REQUIRE(gotChange && bytes > 0 && key == 900 && completed == &request && request.Internal == 0);
    REQUIRE(reinterpret_cast<FILE_NOTIFY_INFORMATION*>(changes)->Action == FILE_ACTION_ADDED);
    return 0;
}

struct NativeDiskStatus
{
    ULONG_PTR status = 0;
    ULONG_PTR information = 0;
};

struct NativeDiskApcResult
{
    NativeDiskStatus* received = nullptr;
    DWORD thread = 0;
    ULONG reserved = MAXDWORD;
};

void NTAPI RecordNativeDiskApc(void* context, NativeDiskStatus* status, ULONG reserved)
{
    const auto result = static_cast<NativeDiskApcResult*>(context);
    result->received = status;
    result->reserved = reserved;
    result->thread = GetCurrentThreadId();
}

int CheckNativeDiskIo(const wchar_t* temporaryPath)
{
    using Apc = void (NTAPI*)(void*, NativeDiskStatus*, ULONG);
    using Read = LONG (NTAPI*)(HANDLE, HANDLE, Apc, void*, NativeDiskStatus*,
        void*, ULONG, const LARGE_INTEGER*, const ULONG*);
    using Write = LONG (NTAPI*)(HANDLE, HANDLE, Apc, void*, NativeDiskStatus*,
        const void*, ULONG, const LARGE_INTEGER*, const ULONG*);
    using Cancel = LONG (NTAPI*)(HANDLE, NativeDiskStatus*);
    using CancelEx = LONG (NTAPI*)(HANDLE, const NativeDiskStatus*, NativeDiskStatus*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto read = reinterpret_cast<Read>(GetProcAddress(ntdll, "NtReadFile"));
    const auto write = reinterpret_cast<Write>(GetProcAddress(ntdll, "ZwWriteFile"));
    const auto cancel = reinterpret_cast<Cancel>(GetProcAddress(ntdll, "NtCancelIoFile"));
    const auto cancelEx = reinterpret_cast<CancelEx>(GetProcAddress(ntdll, "ZwCancelIoFileEx"));
    REQUIRE(read && write && cancel && cancelEx);

    constexpr LONG Pending = 0x103;
    constexpr LONG EndOfFile = static_cast<LONG>(0xc0000011u);
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TemporaryFile scratch;
    REQUIRE(GetTempFileNameW(temporaryPath, L"bnd", 0, scratch.path));
    Handle file, event, port;
    file.value = CreateFileW(scratch.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    NativeDiskStatus io{};
    SetLastError(ERROR_ALREADY_EXISTS);
    REQUIRE(write(file.value, nullptr, nullptr, nullptr, &io, "abcdef", 6, nullptr, nullptr) == 0);
    REQUIRE(io.status == 0 && io.information == 6 && GetLastError() == ERROR_ALREADY_EXISTS);
    LARGE_INTEGER position{}, offset{};
    offset.QuadPart = 2;
    char data[6]{};
    REQUIRE(read(file.value, nullptr, nullptr, nullptr, &io, data, 2, &offset, nullptr) == 0);
    REQUIRE(io.information == 2 && memcmp(data, "cd", 2) == 0);
    REQUIRE(SetFilePointerEx(file.value, {}, &position, FILE_CURRENT) && position.QuadPart == 4);
    REQUIRE(read(file.value, nullptr, nullptr, nullptr, &io, data, 2, nullptr, nullptr) == 0);
    REQUIRE(io.information == 2 && memcmp(data, "ef", 2) == 0);
    REQUIRE(read(file.value, nullptr, nullptr, nullptr, &io, data, 1, nullptr, nullptr) == EndOfFile);
    REQUIRE(static_cast<LONG>(io.status) == EndOfFile && !io.information);
    file.Reset();

    file.value = CreateFileW(scratch.path, FILE_APPEND_DATA, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    offset.QuadPart = 0;
    REQUIRE(write(file.value, nullptr, nullptr, nullptr, &io, "!", 1, &offset, nullptr) == 0 && io.information == 1);
    file.Reset();

    file.value = CreateFileW(scratch.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED, nullptr);
    event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE && event.value);
    REQUIRE(read(file.value, nullptr, nullptr, nullptr, &io, data, 1, nullptr, nullptr) == static_cast<LONG>(0xc000000du));
    NativeDiskApcResult apc;
    offset.QuadPart = 6;
    const LONG apcStatus = read(file.value, event.value, RecordNativeDiskApc, &apc, &io, data, 1, &offset, nullptr);
    REQUIRE(apcStatus == 0 || apcStatus == Pending);
    if (apcStatus == Pending)
    {
        REQUIRE(apc.received == nullptr && SleepEx(5000, TRUE) == WAIT_IO_COMPLETION);
        REQUIRE(apc.received == &io && apc.reserved == 0 && apc.thread == GetCurrentThreadId());
    }
    REQUIRE(WaitForSingleObject(event.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(io.status == 0 && io.information == 1 && data[0] == '!');

    port.value = CreateIoCompletionPort(file.value, nullptr, 444, 1);
    REQUIRE(port.value);
    ULONG_PTR opaqueContext = 0x1122334455667788ull;
    io = {0x12345678u, 0x87654321u};
    offset.QuadPart = 0;
    const LONG queued = read(file.value, nullptr, nullptr, &opaqueContext, &io, data, 2, &offset, nullptr);
    REQUIRE(queued == 0 || queued == Pending);
    REQUIRE(WaitForSingleObject(port.value, 5000) == WAIT_OBJECT_0);
    if (queued == Pending) REQUIRE(io.status == 0x12345678u && io.information == 0x87654321u);
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED context = nullptr;
    REQUIRE(GetQueuedCompletionStatus(port.value, &bytes, &key, &context, 5000));
    REQUIRE(key == 444 && bytes == 2 && static_cast<void*>(context) == &opaqueContext &&
        opaqueContext == 0x1122334455667788ull && io.status == 0 && io.information == 2);

    const HANDLE tagged = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(event.value) | 1);
    const LONG explicitEvent = read(file.value, tagged, nullptr, &opaqueContext, &io, data, 2, &offset, nullptr);
    REQUIRE(explicitEvent == 0 || explicitEvent == Pending);
    REQUIRE(WaitForSingleObject(event.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(io.status == 0 && io.information == 2);
    REQUIRE(GetQueuedCompletionStatus(port.value, &bytes, &key, &context, 5000) &&
        key == 444 && bytes == 2 && static_cast<void*>(context) == &opaqueContext);

    const LONG withoutContext = read(file.value, event.value, nullptr, nullptr, &io, data, 2, &offset, nullptr);
    REQUIRE(withoutContext == 0 || withoutContext == Pending);
    REQUIRE(WaitForSingleObject(event.value, 5000) == WAIT_OBJECT_0);
    REQUIRE(!GetQueuedCompletionStatus(port.value, &bytes, &key, &context, 0) && GetLastError() == WAIT_TIMEOUT);
    NativeDiskStatus cancelStatus{44, 55};
    REQUIRE(cancelEx(file.value, &io, &cancelStatus) == static_cast<LONG>(0xc0000225u));
    REQUIRE(static_cast<LONG>(cancelStatus.status) == static_cast<LONG>(0xc0000225u) && !cancelStatus.information);
    REQUIRE(cancel(file.value, &cancelStatus) == 0 && !cancelStatus.status && !cancelStatus.information);
    return 0;
}

int CheckByteRangeLocks(const wchar_t* temporaryPath)
{
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TemporaryFile scratch;
    REQUIRE(GetTempFileNameW(temporaryPath, L"lck", 0, scratch.path));
    const auto open = [&](DWORD flags)
    { return CreateFileW(scratch.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, OPEN_EXISTING, flags, nullptr); };
    Handle original, peer, alias;
    original.value = open(0);
    peer.value = open(0);
    REQUIRE(original.value != INVALID_HANDLE_VALUE && peer.value != INVALID_HANDLE_VALUE);
    DWORD count = 0;
    REQUIRE(WriteFile(original.value, "0123456789abcdef", 16, &count, nullptr) && count == 16);
    REQUIRE(LockFile(original.value, 2, 0, 4, 0));
    REQUIRE(DuplicateHandle(GetCurrentProcess(), original.value, GetCurrentProcess(), &alias.value,
        0, FALSE, DUPLICATE_SAME_ACCESS));
    LARGE_INTEGER offset{};
    offset.QuadPart = 2;
    char data[2]{};
    REQUIRE(SetFilePointerEx(alias.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(ReadFile(alias.value, data, 2, &count, nullptr) && count == 2 && memcmp(data, "23", 2) == 0);
    REQUIRE(SetFilePointerEx(alias.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(WriteFile(alias.value, "XY", 2, &count, nullptr) && count == 2);
    REQUIRE(SetFilePointerEx(peer.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(!ReadFile(peer.value, data, 2, &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);
    REQUIRE(ReadFile(peer.value, data, 0, &count, nullptr) && count == 0);
    REQUIRE(!LockFile(original.value, 2, 0, 4, 0) && GetLastError() == ERROR_LOCK_VIOLATION);
    original.Reset();
    REQUIRE(SetFilePointerEx(peer.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(!ReadFile(peer.value, data, 2, &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);
    REQUIRE(UnlockFile(alias.value, 2, 0, 4, 0));
    REQUIRE(ReadFile(peer.value, data, 2, &count, nullptr) && count == 2 && memcmp(data, "XY", 2) == 0);

    OVERLAPPED shared{};
    shared.Offset = 2;
    REQUIRE(LockFileEx(alias.value, LOCKFILE_FAIL_IMMEDIATELY, 0, 4, 0, &shared));
    REQUIRE(LockFileEx(peer.value, LOCKFILE_FAIL_IMMEDIATELY, 0, 4, 0, &shared));
    REQUIRE(SetFilePointerEx(peer.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(ReadFile(peer.value, data, 2, &count, nullptr) && count == 2);
    REQUIRE(SetFilePointerEx(alias.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(!WriteFile(alias.value, "23", 2, &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);
    REQUIRE(UnlockFile(alias.value, 2, 0, 4, 0) && UnlockFile(peer.value, 2, 0, 4, 0));

    using Apc = void (NTAPI*)(void*, NativeDiskStatus*, ULONG);
    using Lock = LONG (NTAPI*)(HANDLE, HANDLE, Apc, void*, NativeDiskStatus*,
        const LARGE_INTEGER*, const LARGE_INTEGER*, ULONG, BOOLEAN, BOOLEAN);
    using Unlock = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, const LARGE_INTEGER*, const LARGE_INTEGER*, ULONG);
    using Read = LONG (NTAPI*)(HANDLE, HANDLE, Apc, void*, NativeDiskStatus*,
        void*, ULONG, const LARGE_INTEGER*, const ULONG*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto lock = reinterpret_cast<Lock>(GetProcAddress(ntdll, "NtLockFile"));
    const auto unlock = reinterpret_cast<Unlock>(GetProcAddress(ntdll, "ZwUnlockFile"));
    const auto read = reinterpret_cast<Read>(GetProcAddress(ntdll, "NtReadFile"));
    REQUIRE(lock && unlock && read);
    NativeDiskStatus status{};
    LARGE_INTEGER length{};
    length.QuadPart = 4;
    constexpr ULONG Key = 17, WrongKey = 0;
    REQUIRE(lock(alias.value, nullptr, nullptr, nullptr, &status, &offset, &length, Key, TRUE, TRUE) == 0);
    REQUIRE(read(alias.value, nullptr, nullptr, nullptr, &status, data, 2, &offset, &WrongKey) ==
        static_cast<LONG>(0xc0000054u));
    REQUIRE(read(alias.value, nullptr, nullptr, nullptr, &status, data, 2, &offset, &Key) == 0);
    REQUIRE(unlock(alias.value, &status, &offset, &length, WrongKey) == static_cast<LONG>(0xc000007eu));
    REQUIRE(unlock(alias.value, &status, &offset, &length, Key) == 0);

    Handle asynchronous, event;
    asynchronous.value = open(FILE_FLAG_OVERLAPPED);
    event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(asynchronous.value != INVALID_HANDLE_VALUE && event.value);
    OVERLAPPED immediate{};
    immediate.Offset = 8;
    immediate.hEvent = event.value;
    REQUIRE(LockFileEx(asynchronous.value, LOCKFILE_EXCLUSIVE_LOCK, 0, 2, 0, &immediate));
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_OBJECT_0);
    REQUIRE(GetOverlappedResult(asynchronous.value, &immediate, &count, FALSE) && count == 0);
    REQUIRE(UnlockFileEx(asynchronous.value, 0, 2, 0, &immediate));
    for (const bool cancel : {false, true})
    {
        REQUIRE(LockFile(alias.value, 8, 0, 2, 0));
        OVERLAPPED pending{};
        pending.Offset = 8;
        pending.hEvent = event.value;
        REQUIRE(!LockFileEx(asynchronous.value, LOCKFILE_EXCLUSIVE_LOCK, 0, 2, 0, &pending) &&
            GetLastError() == ERROR_IO_PENDING);
        REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
        if (cancel) { REQUIRE(CancelIoEx(asynchronous.value, &pending)); }
        else { REQUIRE(UnlockFile(alias.value, 8, 0, 2, 0)); }
        REQUIRE(WaitForSingleObject(event.value, 5000) == WAIT_OBJECT_0);
        const BOOL completed = GetOverlappedResult(asynchronous.value, &pending, &count, FALSE);
        if (cancel)
        {
            REQUIRE(!completed && GetLastError() == ERROR_OPERATION_ABORTED);
            REQUIRE(UnlockFile(alias.value, 8, 0, 2, 0));
        }
        else
        {
            REQUIRE(completed && UnlockFile(asynchronous.value, 8, 0, 2, 0));
        }
    }
    REQUIRE(LockFile(alias.value, 2, 0, 4, 0));
    alias.Reset();
    REQUIRE(SetFilePointerEx(peer.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(ReadFile(peer.value, data, 2, &count, nullptr) && count == 2);

    Handle append;
    append.value = CreateFileW(scratch.path, FILE_APPEND_DATA, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(append.value != INVALID_HANDLE_VALUE);
    REQUIRE(SetFilePointerEx(append.value, offset, nullptr, FILE_BEGIN));
    REQUIRE(LockFile(peer.value, 16, 0, 1, 0));
    REQUIRE(!WriteFile(append.value, "!", 1, &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);
    REQUIRE(UnlockFile(peer.value, 16, 0, 1, 0));
    REQUIRE(WriteFile(append.value, "!", 1, &count, nullptr) && count == 1);
    LARGE_INTEGER position{};
    REQUIRE(SetFilePointerEx(append.value, {}, &position, FILE_CURRENT) && position.QuadPart == 17);
    position.QuadPart = 16;
    REQUIRE(SetFilePointerEx(peer.value, position, nullptr, FILE_BEGIN));
    REQUIRE(ReadFile(peer.value, data, 1, &count, nullptr) && count == 1 && data[0] == '!');
    return 0;
}

struct CopyProgressState
{
    bool started = false;
    LONGLONG transferred = 0;
    DWORD action = PROGRESS_CONTINUE;
};

DWORD CALLBACK ReportCopyProgress(LARGE_INTEGER, LARGE_INTEGER transferred,
    LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD reason, HANDLE, HANDLE, LPVOID context)
{
    auto& state = *static_cast<CopyProgressState*>(context);
    if (reason == CALLBACK_STREAM_SWITCH) state.started = true;
    state.transferred = transferred.QuadPart;
    return state.action == PROGRESS_STOP && reason == CALLBACK_STREAM_SWITCH
        ? PROGRESS_CONTINUE : state.action;
}

int CheckAnsiFileCopy(const wchar_t* temporaryPath)
{
    TemporaryFile source, destination;
    REQUIRE(GetTempFileNameW(temporaryPath, L"cps", 0, source.path));
    REQUIRE(GetTempFileNameW(temporaryPath, L"cpd", 0, destination.path));
    {
        Handle file;
        file.Reset(CreateFileW(source.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        REQUIRE(file.value != INVALID_HANDLE_VALUE);
        const char contents[] = "copy progress";
        DWORD written = 0;
        REQUIRE(WriteFile(file.value, contents, sizeof(contents), &written, nullptr) && written == sizeof(contents));
    }
    char from[MAX_PATH]{}, to[MAX_PATH]{};
    REQUIRE(WideCharToMultiByte(CP_ACP, 0, source.path, -1, from, ARRAYSIZE(from), nullptr, nullptr));
    REQUIRE(WideCharToMultiByte(CP_ACP, 0, destination.path, -1, to, ARRAYSIZE(to), nullptr, nullptr));

    CopyProgressState state{};
    REQUIRE(CopyFileExA(from, to, ReportCopyProgress, &state, nullptr, 0) && state.started && state.transferred > 0);
    state = {false, 0, PROGRESS_CANCEL};
    REQUIRE(!CopyFileExA(from, to, ReportCopyProgress, &state, nullptr, 0) &&
        GetLastError() == ERROR_REQUEST_ABORTED && state.started);
    REQUIRE(GetFileAttributesA(to) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);

    state = {false, 0, PROGRESS_STOP};
    REQUIRE(!CopyFileExA(from, to, ReportCopyProgress, &state, nullptr, 0) &&
        GetLastError() == ERROR_REQUEST_ABORTED && state.transferred > 0);
    REQUIRE(GetFileAttributesA(to) != INVALID_FILE_ATTRIBUTES);
    BOOL cancel = TRUE;
    REQUIRE(!CopyFileExA(from, to, nullptr, nullptr, &cancel, 0) &&
        GetLastError() == ERROR_REQUEST_ABORTED && cancel);
    REQUIRE(GetFileAttributesA(to) == INVALID_FILE_ATTRIBUTES);

    const std::wstring missingParent = std::wstring(destination.path) + L"\\child.bin";
    REQUIRE(!CopyFileW(source.path, missingParent.c_str(), FALSE) &&
        GetLastError() == ERROR_PATH_NOT_FOUND);
    REQUIRE(GetFileAttributesW(destination.path) == INVALID_FILE_ATTRIBUTES);

    FILETIME stamp{};
    REQUIRE(DosDateTimeToFileTime(((2004 - 1980) << 9) | (2 << 5) | 29, 0, &stamp));
    Handle file;
    file.Reset(CreateFileW(source.path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, 0, nullptr));
    REQUIRE(file.value != INVALID_HANDLE_VALUE && SetFileTime(file.value, nullptr, nullptr, &stamp));
    file.Reset();
    REQUIRE(SetFileAttributesW(source.path, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));
    REQUIRE(CopyFileW(source.path, destination.path, TRUE));
    const DWORD copiedAttributes = GetFileAttributesW(destination.path);
    REQUIRE(copiedAttributes != INVALID_FILE_ATTRIBUTES &&
        (copiedAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE)) ==
        (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));
    REQUIRE(CopyFileW(source.path, destination.path, FALSE));
    REQUIRE(!CopyFileW(source.path, destination.path, TRUE) && GetLastError() == ERROR_FILE_EXISTS);
    REQUIRE(SetFileAttributesW(source.path, FILE_ATTRIBUTE_ARCHIVE));
    REQUIRE(!CopyFileW(source.path, destination.path, FALSE) && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(SetFileAttributesW(destination.path, FILE_ATTRIBUTE_READONLY));
    const bool protectedReadOnly = !CopyFileW(source.path, destination.path, FALSE) &&
        GetLastError() == ERROR_ACCESS_DENIED;
    REQUIRE(SetFileAttributesW(destination.path, FILE_ATTRIBUTE_NORMAL) && protectedReadOnly);
    file.Reset(CreateFileW(destination.path, GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, 0, nullptr));
    FILETIME copied{};
    LARGE_INTEGER bytes{};
    REQUIRE(file.value != INVALID_HANDLE_VALUE &&
        GetFileTime(file.value, nullptr, nullptr, &copied) && CompareFileTime(&copied, &stamp) == 0 &&
        GetFileSizeEx(file.value, &bytes) && bytes.QuadPart == sizeof("copy progress"));
    return 0;
}

int CheckIniProfiles(const wchar_t* temporaryPath)
{
    TemporaryFile file;
    REQUIRE(GetTempFileNameW(temporaryPath, L"ini", 0, file.path));
    {
        Handle setup;
        setup.value = CreateFileW(file.path, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, 0, nullptr);
        REQUIRE(setup.value != INVALID_HANDLE_VALUE);
        constexpr wchar_t original[] = L"\ufeff; keep this comment\r\n[General]\r\nName=\"Ol\u00e1\"\r\n"
            L"Count=42\r\n[Outside]\r\nKeep=yes\r\n";
        DWORD written = 0;
        REQUIRE(WriteFile(setup.value, original, sizeof(original) - sizeof(wchar_t), &written, nullptr) &&
            written == sizeof(original) - sizeof(wchar_t));
    }

    wchar_t value[32]{};
    REQUIRE(GetPrivateProfileStringW(L"general", L"name", L"", value, ARRAYSIZE(value), file.path) == 3 &&
        std::wcscmp(value, L"Ol\u00e1") == 0);
    REQUIRE(GetPrivateProfileIntW(L"General", L"Count", -1, file.path) == 42);
    REQUIRE(GetPrivateProfileStringW(L"General", L"Missing", L"default  ", value, ARRAYSIZE(value), file.path) == 7 &&
        std::wcscmp(value, L"default") == 0);
    wchar_t shortNames[5]{L'x', L'x', L'x', L'x', L'x'};
    REQUIRE(GetPrivateProfileSectionNamesW(shortNames, ARRAYSIZE(shortNames), file.path) == 3 &&
        shortNames[3] == L'\0' && shortNames[4] == L'\0');
    REQUIRE(WritePrivateProfileStringW(L"General", L"Count", L"54", file.path));
    REQUIRE(GetPrivateProfileIntW(L"General", L"Count", -1, file.path) == 54);

    BYTE binary[]{0x80, 0x00, 0x11, 0xff}, readback[ARRAYSIZE(binary)]{};
    REQUIRE(WritePrivateProfileStructW(L"General", L"Blob", binary, sizeof(binary), file.path) &&
        GetPrivateProfileStructW(L"General", L"Blob", readback, sizeof(readback), file.path) &&
        memcmp(binary, readback, sizeof(binary)) == 0);
    REQUIRE(WritePrivateProfileStringW(L"General", L"Count", nullptr, file.path));
    REQUIRE(GetPrivateProfileIntW(L"General", L"Count", 7, file.path) == 7);
    REQUIRE(WritePrivateProfileSectionW(L"General", L"New=first\0Other=second\0", file.path));
    wchar_t entries[64]{};
    const DWORD count = GetPrivateProfileSectionW(L"General", entries, ARRAYSIZE(entries), file.path);
    REQUIRE(count > 0 && std::wcscmp(entries, L"New=first") == 0 &&
        std::wcscmp(entries + 10, L"Other=second") == 0 && entries[count] == L'\0');
    REQUIRE(GetPrivateProfileStringW(L"Outside", L"Keep", L"", value, ARRAYSIZE(value), file.path) == 3 &&
        std::wcscmp(value, L"yes") == 0);
    return 0;
}

int CheckCreateFile2(const wchar_t* temporaryPath)
{
    using Open = HANDLE (WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, const CREATEFILE2_EXTENDED_PARAMETERS*);
    const auto open = reinterpret_cast<Open>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateFile2"));
    REQUIRE(open);
    TemporaryFile path;
    REQUIRE(GetTempFileNameW(temporaryPath, L"cf2", 0, path.path) && DeleteFileW(path.path));
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    struct Parameters
    {
        CREATEFILE2_EXTENDED_PARAMETERS known;
        ULONG_PTR extension;
    } options{};
    options.known.dwSize = sizeof(options.known) - 1;
    Handle file;
    file.value = open(path.path, GENERIC_WRITE, 0, CREATE_NEW, &options.known);
    REQUIRE(file.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER);
    REQUIRE(GetFileAttributesW(path.path) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND);

    options.known.dwSize = sizeof(options);
    options.known.dwFileAttributes = FILE_ATTRIBUTE_HIDDEN;
    options.known.dwFileFlags = FILE_FLAG_OVERLAPPED;
    options.known.lpSecurityAttributes = &inherit;
    file.value = open(path.path, GENERIC_WRITE, 0, CREATE_NEW, &options.known);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    DWORD flags = 0;
    REQUIRE(GetHandleInformation(file.value, &flags) && (flags & HANDLE_FLAG_INHERIT));
    Handle event;
    event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(event.value);
    OVERLAPPED operation{};
    operation.hEvent = event.value;
    DWORD written = 0;
    const char marker = 'X';
    REQUIRE(WriteFile(file.value, &marker, 1, &written, &operation) ||
        GetLastError() == ERROR_IO_PENDING);
    REQUIRE(GetOverlappedResult(file.value, &operation, &written, TRUE) && written == 1);
    file.Reset();
    const DWORD attributes = GetFileAttributesW(path.path);
    REQUIRE(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_HIDDEN));
    file.value = open(path.path, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    char copy = 0;
    DWORD read = 0;
    REQUIRE(ReadFile(file.value, &copy, 1, &read, nullptr) && read == 1 && copy == marker);
    REQUIRE(GetHandleInformation(file.value, &flags) && !(flags & HANDLE_FLAG_INHERIT));
    return 0;
}

int CheckReopenFileAndVolume(const wchar_t* temporaryPath)
{
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TemporaryFile source;
    REQUIRE(GetTempFileNameW(temporaryPath, L"rop", 0, source.path));
    Handle original, reopened, rejected;
    original.value = CreateFileW(source.path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(original.value != INVALID_HANDLE_VALUE);
    DWORD count = 0;
    REQUIRE(WriteFile(original.value, "abcdef", 6, &count, nullptr) && count == 6);
    rejected.value = ReOpenFile(original.value, GENERIC_READ, FILE_SHARE_READ, 0);
    REQUIRE(rejected.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);
    rejected.value = ReOpenFile(original.value, GENERIC_WRITE, ShareAll, 0);
    REQUIRE(rejected.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);

    reopened.value = ReOpenFile(original.value, GENERIC_READ, ShareAll, 0);
    REQUIRE(reopened.value != INVALID_HANDLE_VALUE && reopened.value != original.value);
    LARGE_INTEGER unchanged{}, offset{};
    REQUIRE(SetFilePointerEx(original.value, offset, &unchanged, FILE_CURRENT) && unchanged.QuadPart == 6);
    char data[3]{};
    REQUIRE(ReadFile(reopened.value, data, sizeof(data), &count, nullptr) &&
        count == sizeof(data) && memcmp(data, "abc", sizeof(data)) == 0);
    REQUIRE(SetFilePointerEx(original.value, offset, &unchanged, FILE_CURRENT) && unchanged.QuadPart == 6);

    DWORD serial = 0, rootSerial = 0;
    wchar_t root[MAX_PATH]{};
    REQUIRE(GetVolumePathNameW(source.path, root, ARRAYSIZE(root)));
    REQUIRE(GetVolumeInformationW(root, nullptr, 0, &rootSerial, nullptr, nullptr, nullptr, 0));
    REQUIRE(GetVolumeInformationByHandleW(reopened.value, nullptr, 0, &serial, nullptr, nullptr, nullptr, 0));
    BY_HANDLE_FILE_INFORMATION info{};
    REQUIRE(GetFileInformationByHandle(reopened.value, &info) &&
        info.dwVolumeSerialNumber == serial && serial == rootSerial);
    ULARGE_INTEGER available{}, capacity{}, freeBytes{};
    REQUIRE(GetDiskFreeSpaceExW(temporaryPath, &available, &capacity, &freeBytes) &&
        capacity.QuadPart && available.QuadPart <= capacity.QuadPart && available.QuadPart <= freeBytes.QuadPart);

    using QueryVolume = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, void*, ULONG, ULONG);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto query = reinterpret_cast<QueryVolume>(GetProcAddress(ntdll, "NtQueryVolumeInformationFile"));
    const auto queryZw = reinterpret_cast<QueryVolume>(GetProcAddress(ntdll, "ZwQueryVolumeInformationFile"));
    REQUIRE(query && queryZw);
    NativeDiskStatus io{};
    struct VolumeInfo
    {
        LARGE_INTEGER created;
        DWORD serial, nameBytes;
        BOOLEAN supportsObjects;
        wchar_t name[MAX_PATH];
    } volume{};
    wchar_t label[MAX_PATH]{}, fileSystem[MAX_PATH]{};
    DWORD maxComponent = 0, flags = 0;
    REQUIRE(GetVolumeInformationByHandleW(reopened.value, label, ARRAYSIZE(label), &serial,
        &maxComponent, &flags, fileSystem, ARRAYSIZE(fileSystem)));
    constexpr LONG LengthMismatch = static_cast<LONG>(0xc0000004u);
    REQUIRE(query(reopened.value, &io, &volume, 23, 1) == LengthMismatch);
    REQUIRE(query(reopened.value, &io, &volume, sizeof(volume), 1) == 0 &&
        volume.serial == serial && volume.nameBytes == wcslen(label) * sizeof(wchar_t) &&
        io.information == offsetof(VolumeInfo, name) + volume.nameBytes &&
        wmemcmp(volume.name, label, volume.nameBytes / sizeof(wchar_t)) == 0);

    struct Attributes { ULONG flags; LONG maxComponent; ULONG nameBytes; wchar_t name[MAX_PATH]; } attributes{};
    REQUIRE(queryZw(reopened.value, &io, &attributes, sizeof(attributes), 5) == 0 &&
        attributes.flags == flags && static_cast<DWORD>(attributes.maxComponent) == maxComponent &&
        attributes.nameBytes == wcslen(fileSystem) * sizeof(wchar_t) &&
        io.information == offsetof(Attributes, name) + attributes.nameBytes &&
        wmemcmp(attributes.name, fileSystem, attributes.nameBytes / sizeof(wchar_t)) == 0);
    if (attributes.nameBytes > 4)
        REQUIRE(query(reopened.value, &io, &attributes, 16, 5) == static_cast<LONG>(0x80000005u) &&
            io.information == 16);

    struct SizeInfo { LONGLONG total, available; ULONG sectors, bytes; } sizeInfo{};
    struct FullSizeInfo { LONGLONG total, available, free; ULONG sectors, bytes; } fullSize{};
    REQUIRE(query(reopened.value, &io, &sizeInfo, sizeof(sizeInfo), 3) == 0 &&
        io.information == sizeof(sizeInfo) && sizeInfo.total > 0 &&
        sizeInfo.available >= 0 && sizeInfo.available <= sizeInfo.total);
    REQUIRE(query(reopened.value, &io, &fullSize, sizeof(fullSize), 7) == 0 &&
        io.information == sizeof(fullSize) && fullSize.total == sizeInfo.total &&
        fullSize.available >= 0 && fullSize.free >= fullSize.available &&
        fullSize.sectors == sizeInfo.sectors && fullSize.bytes == sizeInfo.bytes);
    REQUIRE(sizeInfo.sectors && sizeInfo.bytes &&
        static_cast<ULONGLONG>(fullSize.total) == capacity.QuadPart / sizeInfo.sectors / sizeInfo.bytes);
    ULONG sectors[7]{};
    REQUIRE(query(reopened.value, &io, sectors, sizeof(sectors), 11) == 0 &&
        io.information == sizeof(sectors) && sectors[0] == sizeInfo.bytes);
    FILE_STORAGE_INFO geometry{};
    REQUIRE(GetFileInformationByHandleEx(reopened.value, FileStorageInfo, &geometry, sizeof(geometry)) &&
        sizeof(geometry) == sizeof(sectors) && memcmp(&geometry, sectors, sizeof(sectors)) == 0);
    using QueryFile = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, void*, ULONG, ULONG);
    const auto queryFile = reinterpret_cast<QueryFile>(GetProcAddress(ntdll, "NtQueryInformationFile"));
    FILE_ALIGNMENT_INFO win32Alignment{}, ntAlignment{};
    REQUIRE(queryFile &&
        GetFileInformationByHandleEx(reopened.value, FileAlignmentInfo, &win32Alignment, sizeof(win32Alignment)) &&
        queryFile(reopened.value, &io, &ntAlignment, sizeof(ntAlignment), 17) == 0 &&
        io.information == sizeof(ntAlignment) &&
        win32Alignment.AlignmentRequirement == ntAlignment.AlignmentRequirement);
    Handle readPipe, writePipe;
    REQUIRE(CreatePipe(&readPipe.value, &writePipe.value, nullptr, 0));
    ULONG device[2]{};
    REQUIRE(query(readPipe.value, &io, device, sizeof(device), 4) == 0 &&
        io.information == sizeof(device) && device[0] == 0x11);
    REQUIRE(GetFileInformationByHandleEx(readPipe.value, FileAlignmentInfo, &win32Alignment,
        sizeof(win32Alignment)) && win32Alignment.AlignmentRequirement == 0);
    REQUIRE(!GetFileInformationByHandleEx(readPipe.value, FileStorageInfo, &geometry, sizeof(geometry)) &&
        GetLastError() == ERROR_NOT_SUPPORTED);
    return 0;
}

int CheckRenameOpenFile(const wchar_t* temporaryPath)
{
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TemporaryFile source, destination;
    REQUIRE(GetTempFileNameW(temporaryPath, L"rns", 0, source.path));
    REQUIRE(GetTempFileNameW(temporaryPath, L"rnd", 0, destination.path));
    Handle original, alias, replaced, reopened, oldName;
    original.value = CreateFileW(source.path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(original.value != INVALID_HANDLE_VALUE);
    DWORD count = 0;
    REQUIRE(WriteFile(original.value, "source", 6, &count, nullptr) && count == 6);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), original.value, GetCurrentProcess(), &alias.value,
        0, FALSE, DUPLICATE_SAME_ACCESS));
    REQUIRE(LockFile(original.value, 0, 0, 2, 0));

    BY_HANDLE_FILE_INFORMATION legacy{};
    FILE_ID_INFO originalId{}, aliasId{};
    REQUIRE(GetFileInformationByHandle(original.value, &legacy) &&
        (legacy.nFileIndexHigh || legacy.nFileIndexLow));
    REQUIRE(GetFileInformationByHandleEx(original.value, FileIdInfo, &originalId, sizeof(originalId)));
    REQUIRE(GetFileInformationByHandleEx(alias.value, FileIdInfo, &aliasId, sizeof(aliasId)) &&
        memcmp(&originalId, &aliasId, sizeof(originalId)) == 0);
    using NativeQuery = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, void*, ULONG, ULONG);
    const auto query = reinterpret_cast<NativeQuery>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
    NativeDiskStatus io{};
    LARGE_INTEGER internalId{};
    constexpr ULONG FileInternalInformation = 6, FileIdInformation = 59;
    REQUIRE(query && query(original.value, &io, &internalId, sizeof(internalId), FileInternalInformation) == 0 &&
        io.information == sizeof(internalId) && internalId.LowPart == legacy.nFileIndexLow &&
        static_cast<DWORD>(internalId.HighPart) == legacy.nFileIndexHigh);
    FILE_ID_INFO nativeId{};
    REQUIRE(query(original.value, &io, &nativeId, sizeof(nativeId), FileIdInformation) == 0 &&
        io.information == sizeof(nativeId) && memcmp(&originalId, &nativeId, sizeof(originalId)) == 0);

    replaced.value = CreateFileW(destination.path, 0, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(replaced.value != INVALID_HANDLE_VALUE);
    REQUIRE(!MoveFileExW(source.path, destination.path, MOVEFILE_REPLACE_EXISTING) &&
        GetLastError() == ERROR_ACCESS_DENIED);
    replaced.Reset();
    REQUIRE(MoveFileExW(source.path, destination.path, MOVEFILE_REPLACE_EXISTING));

    wchar_t finalPath[MAX_PATH]{};
    const DWORD pathLength = GetFinalPathNameByHandleW(alias.value, finalPath, MAX_PATH, 0);
    const wchar_t* finalName = wcsrchr(finalPath, L'\\');
    const wchar_t* destinationName = wcsrchr(destination.path, L'\\');
    REQUIRE(pathLength > 0 && pathLength < MAX_PATH && finalName && destinationName &&
        _wcsicmp(finalName, destinationName) == 0 && wcsncmp(finalPath, L"\\\\?\\", 4) == 0);
    REQUIRE(GetFinalPathNameByHandleW(alias.value, nullptr, 0, 0) == pathLength + 1);
    wchar_t volumeRelative[MAX_PATH]{}, openedPath[MAX_PATH]{}, devicePath[2 * MAX_PATH]{};
    constexpr DWORD VolumeNt = 0x2, VolumeNone = 0x4, NameOpened = 0x8;
    REQUIRE(GetFinalPathNameByHandleW(alias.value, openedPath, ARRAYSIZE(openedPath), NameOpened) == pathLength &&
        _wcsicmp(openedPath, finalPath) == 0);
    const DWORD relativeLength = GetFinalPathNameByHandleW(alias.value, volumeRelative,
        ARRAYSIZE(volumeRelative), VolumeNone);
    REQUIRE(relativeLength && relativeLength < ARRAYSIZE(volumeRelative) &&
        _wcsicmp(volumeRelative, finalPath + 6) == 0);
    const DWORD deviceLength = GetFinalPathNameByHandleW(alias.value, devicePath, ARRAYSIZE(devicePath), VolumeNt);
    REQUIRE(deviceLength > relativeLength && deviceLength < ARRAYSIZE(devicePath) &&
        wcsncmp(devicePath, L"\\Device\\", 8) == 0 &&
        _wcsicmp(devicePath + deviceLength - relativeLength, volumeRelative) == 0);
    using QueryObject = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
    const auto queryObject = reinterpret_cast<QueryObject>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
    struct ObjectName { USHORT length, capacity; const wchar_t* text; wchar_t buffer[2 * MAX_PATH]; } objectName{};
    REQUIRE(queryObject && queryObject(alias.value, 1, &objectName, sizeof(objectName), nullptr) == 0 &&
        objectName.text && objectName.length == deviceLength * sizeof(wchar_t) &&
        wmemcmp(objectName.text, devicePath, deviceLength) == 0);
    REQUIRE(!GetFinalPathNameByHandleW(alias.value, openedPath, ARRAYSIZE(openedPath), VolumeNone | VolumeNt) &&
        GetLastError() == ERROR_INVALID_PARAMETER);

    FILE_NAME_INFO shortName{};
    REQUIRE(!GetFileInformationByHandleEx(alias.value, FileNameInfo, &shortName, sizeof(shortName) - 1) &&
        GetLastError() == ERROR_BAD_LENGTH);
    REQUIRE(!GetFileInformationByHandleEx(alias.value, FileNameInfo, &shortName, sizeof(shortName)) &&
        GetLastError() == ERROR_MORE_DATA && shortName.FileNameLength == relativeLength * sizeof(wchar_t) &&
        shortName.FileName[0] == L'\\');
    struct FileNameBuffer { DWORD bytes; wchar_t name[MAX_PATH]; } name{};
    REQUIRE(GetFileInformationByHandleEx(alias.value, FileNameInfo, &name, sizeof(name)) &&
        name.bytes == shortName.FileNameLength &&
        wmemcmp(name.name, volumeRelative, relativeLength) == 0);
    REQUIRE(query(alias.value, &io, &shortName, sizeof(shortName), 9) == static_cast<LONG>(0x80000005u) &&
        io.information == sizeof(shortName) && shortName.FileNameLength == name.bytes);
    FILE_ATTRIBUTE_TAG_INFO tag{};
    REQUIRE(GetFileInformationByHandleEx(alias.value, FileAttributeTagInfo, &tag, sizeof(tag)) &&
        !(tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && tag.ReparseTag == 0);
    reopened.value = CreateFileW(destination.path, GENERIC_WRITE, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(reopened.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION);
    reopened.value = CreateFileW(destination.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(reopened.value != INVALID_HANDLE_VALUE);
    FILE_ID_INFO renamedId{};
    REQUIRE(GetFileInformationByHandleEx(reopened.value, FileIdInfo, &renamedId, sizeof(renamedId)) &&
        memcmp(&originalId, &renamedId, sizeof(originalId)) == 0);
    char data[2]{};
    REQUIRE(!ReadFile(reopened.value, data, sizeof(data), &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);

    oldName.value = CreateFileW(source.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(oldName.value != INVALID_HANDLE_VALUE);
    FILE_ID_INFO newId{};
    REQUIRE(GetFileInformationByHandleEx(oldName.value, FileIdInfo, &newId, sizeof(newId)) &&
        memcmp(&originalId, &newId, sizeof(originalId)) != 0);
    REQUIRE(WriteFile(oldName.value, "new", 3, &count, nullptr) && count == 3);
    REQUIRE(LockFile(oldName.value, 0, 0, 2, 0));
    REQUIRE(UnlockFile(oldName.value, 0, 0, 2, 0));
    REQUIRE(UnlockFile(alias.value, 0, 0, 2, 0));
    REQUIRE(ReadFile(reopened.value, data, sizeof(data), &count, nullptr) &&
        count == sizeof(data) && memcmp(data, "so", sizeof(data)) == 0);

    // CREATE_ALWAYS truncates the current file, so descriptions opened before
    // it still see the same file contents and locks.
    REQUIRE(LockFile(oldName.value, 0, 0, 2, 0));
    Handle truncate;
    truncate.value = CreateFileW(source.path, GENERIC_WRITE, ShareAll, nullptr, CREATE_ALWAYS, 0, nullptr);
    REQUIRE(truncate.value != INVALID_HANDLE_VALUE && GetLastError() == ERROR_ALREADY_EXISTS);
    LARGE_INTEGER size{};
    REQUIRE(GetFileSizeEx(oldName.value, &size) && size.QuadPart == 0);
    REQUIRE(!WriteFile(truncate.value, "n", 1, &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);
    REQUIRE(UnlockFile(oldName.value, 0, 0, 2, 0));
    REQUIRE(WriteFile(truncate.value, "n", 1, &count, nullptr) && count == 1);
    REQUIRE(GetFileSizeEx(oldName.value, &size) && size.QuadPart == 1);
    return 0;
}

int CheckFileMappings(const wchar_t* temporaryPath)
{
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TemporaryFile source, renamed;
    REQUIRE(GetTempFileNameW(temporaryPath, L"mps", 0, source.path));
    REQUIRE(GetTempFileNameW(temporaryPath, L"mpd", 0, renamed.path));
    REQUIRE(DeleteFileW(renamed.path));
    Handle file, section;
    file.value = CreateFileW(source.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    DWORD bytes = 0;
    REQUIRE(WriteFile(file.value, "01234567", 8, &bytes, nullptr) && bytes == 8);
    section.value = CreateFileMappingW(file.value, nullptr, PAGE_READWRITE, 0, 32, nullptr);
    REQUIRE(section.value);
    LARGE_INTEGER position{};
    REQUIRE(SetFilePointerEx(file.value, {}, &position, FILE_CURRENT) && position.QuadPart == 8);
    REQUIRE(GetFileSizeEx(file.value, &position) && position.QuadPart == 32);
    View read, write, privateCopy;
    read.bytes = static_cast<char*>(MapViewOfFile(section.value, FILE_MAP_READ, 0, 0, 0));
    write.bytes = static_cast<char*>(MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    privateCopy.bytes = static_cast<char*>(MapViewOfFile(section.value, FILE_MAP_COPY, 0, 0, 0));
    REQUIRE(read.bytes && write.bytes && privateCopy.bytes);
    REQUIRE(read.bytes != write.bytes && privateCopy.bytes != write.bytes);
    section.Reset();
    file.Reset();
    REQUIRE(MoveFileExW(source.path, renamed.path, 0));
    file.value = CreateFileW(source.path, GENERIC_READ | GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    REQUIRE(WriteFile(file.value, "new", 3, &bytes, nullptr) && bytes == 3);

    privateCopy.bytes[1] = 'X';
    REQUIRE(FlushViewOfFile(privateCopy.bytes + 1, 1) && read.bytes[1] == '1');
    write.bytes[3] = 'Z';
    REQUIRE(read.bytes[3] == 'Z' && FlushViewOfFile(write.bytes + 3, 1));
    char contents[8]{};
    Handle reader;
    reader.value = CreateFileW(renamed.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(reader.value != INVALID_HANDLE_VALUE);
    REQUIRE(ReadFile(reader.value, contents, sizeof(contents), &bytes, nullptr) && bytes == sizeof(contents));
    REQUIRE(memcmp(contents, "012Z4567", sizeof(contents)) == 0);
    REQUIRE(SetFilePointerEx(file.value, {}, nullptr, FILE_BEGIN));
    REQUIRE(ReadFile(file.value, contents, 3, &bytes, nullptr) && bytes == 3 && memcmp(contents, "new", 3) == 0);

    char sectionName[64]{};
    sprintf_s(sectionName, "Win32BridgeFileHandleContracts-%lu", GetCurrentProcessId());
    section.value = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, sectionName);
    REQUIRE(section.value && GetLastError() != ERROR_ALREADY_EXISTS);
    Handle readOnly, duplicate;
    readOnly.value = OpenFileMappingA(FILE_MAP_READ, FALSE, sectionName);
    REQUIRE(readOnly.value != nullptr);
    REQUIRE(!MapViewOfFile(readOnly.value, FILE_MAP_WRITE, 0, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), readOnly.value, GetCurrentProcess(), &duplicate.value,
        0, FALSE, DUPLICATE_SAME_ACCESS));
    readOnly.Reset();
    REQUIRE(!MapViewOfFile(duplicate.value, FILE_MAP_WRITE, 0, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED);
    View namedRead, namedWrite;
    namedRead.bytes = static_cast<char*>(MapViewOfFile(duplicate.value, FILE_MAP_READ, 0, 0, 0));
    namedWrite.bytes = static_cast<char*>(MapViewOfFile(section.value, FILE_MAP_WRITE, 0, 0, 0));
    REQUIRE(namedRead.bytes && namedWrite.bytes);
    namedWrite.bytes[9] = 'M';
    REQUIRE(namedRead.bytes[9] == 'M');

    using CreateSection = LONG (NTAPI*)(HANDLE*, DWORD, const void*, const LARGE_INTEGER*, ULONG, ULONG, HANDLE);
    using MapSection = LONG (NTAPI*)(HANDLE, HANDLE, void**, ULONG_PTR, SIZE_T, LARGE_INTEGER*, SIZE_T*, ULONG, ULONG, ULONG);
    using UnmapSection = LONG (NTAPI*)(HANDLE, void*);
    using QuerySection = LONG (NTAPI*)(HANDLE, ULONG, void*, SIZE_T, SIZE_T*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto createSection = reinterpret_cast<CreateSection>(GetProcAddress(ntdll, "NtCreateSection"));
    const auto mapSection = reinterpret_cast<MapSection>(GetProcAddress(ntdll, "ZwMapViewOfSection"));
    const auto unmapSection = reinterpret_cast<UnmapSection>(GetProcAddress(ntdll, "NtUnmapViewOfSection"));
    const auto querySection = reinterpret_cast<QuerySection>(GetProcAddress(ntdll, "NtQuerySection"));
    REQUIRE(createSection && mapSection && unmapSection && querySection);
    Handle native;
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    LARGE_INTEGER maximum{};
    maximum.QuadPart = system.dwPageSize;
    REQUIRE(createSection(&native.value, SECTION_MAP_READ | SECTION_MAP_WRITE | SECTION_QUERY,
        nullptr, &maximum, PAGE_READWRITE, SEC_COMMIT, nullptr) == 0 && native.value);
    struct SectionBasic { void* base; ULONG attributes; LARGE_INTEGER size; } info{};
    SIZE_T returned = 0;
    REQUIRE(querySection(native.value, 0, &info, sizeof(info), &returned) == 0 &&
        (info.attributes & SEC_COMMIT) && info.size.QuadPart == maximum.QuadPart);
    View win32View;
    win32View.bytes = static_cast<char*>(MapViewOfFile(native.value, FILE_MAP_READ, 0, 0, 0));
    REQUIRE(win32View.bytes);
    void* nativeAddress = nullptr;
    SIZE_T nativeExtent = 1;
    const HANDLE process = GetCurrentProcess();
    REQUIRE(mapSection(native.value, process, &nativeAddress, 0, 0, nullptr, &nativeExtent,
        2, 0, PAGE_READWRITE) == 0 && nativeAddress);
    const auto nativeBytes = static_cast<char*>(nativeAddress);
    nativeBytes[0] = 'N';
    const bool shared = win32View.bytes[0] == 'N';
    REQUIRE(unmapSection(process, nativeBytes + 1) == 0);
    REQUIRE(shared && nativeExtent == system.dwPageSize && win32View.bytes[0] == 'N');
    return 0;
}

int CheckReplaceFile(const wchar_t* temporaryPath)
{
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    for (const bool withBackup : {false, true})
    {
        TemporaryFile original, incoming, backup;
        REQUIRE(GetTempFileNameW(temporaryPath, L"rpo", 0, original.path));
        REQUIRE(GetTempFileNameW(temporaryPath, L"rpn", 0, incoming.path));
        REQUIRE(GetTempFileNameW(temporaryPath, L"rpb", 0, backup.path));
        const auto open = [&](const wchar_t* path, DWORD access)
        { return CreateFileW(path, access, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr); };
        Handle old, next, reader;
        old.value = open(original.path, GENERIC_READ | GENERIC_WRITE);
        next.value = open(incoming.path, GENERIC_READ | GENERIC_WRITE);
        REQUIRE(old.value != INVALID_HANDLE_VALUE && next.value != INVALID_HANDLE_VALUE);
        DWORD count = 0;
        REQUIRE(WriteFile(old.value, "old", 3, &count, nullptr) && count == 3);
        REQUIRE(WriteFile(next.value, "new", 3, &count, nullptr) && count == 3);
        REQUIRE(SetFileAttributesW(original.path, FILE_ATTRIBUTE_HIDDEN));
        const wchar_t* backupName = withBackup ? backup.path : nullptr;
        REQUIRE(!ReplaceFileW(original.path, incoming.path, backupName, 0, nullptr, nullptr) &&
            GetLastError() == ERROR_SHARING_VIOLATION);
        REQUIRE(GetFileAttributesW(incoming.path) != INVALID_FILE_ATTRIBUTES);
        next.Reset();
        REQUIRE(LockFile(old.value, 0, 0, 1, 0));
        REQUIRE(ReplaceFileW(original.path, incoming.path, backupName, 0, nullptr, nullptr));
        REQUIRE(GetFileAttributesW(incoming.path) == INVALID_FILE_ATTRIBUTES);
        const DWORD attributes = GetFileAttributesW(original.path);
        REQUIRE(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_HIDDEN));
        reader.value = open(original.path, GENERIC_READ);
        REQUIRE(reader.value != INVALID_HANDLE_VALUE);
        char data[3]{};
        REQUIRE(ReadFile(reader.value, data, sizeof(data), &count, nullptr) &&
            count == sizeof(data) && memcmp(data, "new", sizeof(data)) == 0);
        REQUIRE(SetFilePointerEx(old.value, {}, nullptr, FILE_BEGIN));
        REQUIRE(ReadFile(old.value, data, sizeof(data), &count, nullptr) &&
            count == sizeof(data) && memcmp(data, "old", sizeof(data)) == 0);
        if (withBackup)
        {
            reader.Reset(open(backup.path, GENERIC_READ));
            REQUIRE(reader.value != INVALID_HANDLE_VALUE);
            REQUIRE(!ReadFile(reader.value, data, sizeof(data), &count, nullptr) &&
                GetLastError() == ERROR_LOCK_VIOLATION);
            REQUIRE(UnlockFile(old.value, 0, 0, 1, 0));
            REQUIRE(ReadFile(reader.value, data, sizeof(data), &count, nullptr) &&
                count == sizeof(data) && memcmp(data, "old", sizeof(data)) == 0);
        }
        old.Reset();
        REQUIRE(GetFileAttributesW(original.path) != INVALID_FILE_ATTRIBUTES);
    }
    TemporaryFile missing, incoming;
    REQUIRE(GetTempFileNameW(temporaryPath, L"rpa", 0, missing.path));
    REQUIRE(GetTempFileNameW(temporaryPath, L"rpn", 0, incoming.path));
    REQUIRE(DeleteFileW(missing.path));
    REQUIRE(!ReplaceFileW(missing.path, incoming.path, nullptr, 0, nullptr, nullptr) &&
        GetLastError() == ERROR_FILE_NOT_FOUND);
    REQUIRE(GetFileAttributesW(incoming.path) != INVALID_FILE_ATTRIBUTES);
    Handle closedTarget;
    closedTarget.value = CreateFileW(missing.path, GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(closedTarget.value != INVALID_HANDLE_VALUE);
    closedTarget.Reset();
    REQUIRE(ReplaceFileW(missing.path, incoming.path, nullptr, 0, nullptr, nullptr));
    REQUIRE(GetFileAttributesW(missing.path) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(incoming.path) == INVALID_FILE_ATTRIBUTES);
    return 0;
}

int CheckNativeFileCreation(const wchar_t* temporaryPath)
{
    struct PathString { USHORT length, capacity; const wchar_t* text; };
    struct Attributes
    {
        ULONG length;
        HANDLE root;
        const PathString* name;
        ULONG flags;
        void* security;
        void* qos;
    };
    using NativeCreate = LONG (NTAPI*)(HANDLE*, DWORD, const Attributes*, NativeDiskStatus*,
        const LARGE_INTEGER*, ULONG, ULONG, ULONG, ULONG, const void*, ULONG);
    using NativeQuery = LONG (NTAPI*)(HANDLE, HANDLE, void*, void*, NativeDiskStatus*, void*, ULONG,
        ULONG, BOOLEAN, const PathString*, BOOLEAN);
    using NativeQueryFile = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, void*, ULONG, ULONG);
    using NativeFlush = LONG (NTAPI*)(HANDLE, NativeDiskStatus*);
    using NativeDelete = LONG (NTAPI*)(const Attributes*);
    using NativeOpen = LONG (NTAPI*)(HANDLE*, ULONG, const Attributes*, NativeDiskStatus*, ULONG, ULONG);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto create = reinterpret_cast<NativeCreate>(GetProcAddress(ntdll, "NtCreateFile"));
    const auto query = reinterpret_cast<NativeQuery>(GetProcAddress(ntdll, "ZwQueryDirectoryFile"));
    const auto queryFile = reinterpret_cast<NativeQueryFile>(GetProcAddress(ntdll, "NtQueryInformationFile"));
    const auto flush = reinterpret_cast<NativeFlush>(GetProcAddress(ntdll, "NtFlushBuffersFile"));
    const auto remove = reinterpret_cast<NativeDelete>(GetProcAddress(ntdll, "ZwDeleteFile"));
    const auto open = reinterpret_cast<NativeOpen>(GetProcAddress(ntdll, "NtOpenFile"));
    REQUIRE(create && query && queryFile && flush && remove && open);

    TemporaryFile unique;
    REQUIRE(GetTempFileNameW(temporaryPath, L"ncf", 0, unique.path));
    REQUIRE(DeleteFileW(unique.path));
    struct DirectoryCleanup
    {
        const wchar_t* path;
        std::wstring child;
        std::wstring second;
        ~DirectoryCleanup()
        {
            SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(child.c_str());
            DeleteFileW(second.c_str());
            RemoveDirectoryW(path);
        }
    } cleanup{unique.path, std::wstring(unique.path) + L"\\Child.bin", std::wstring(unique.path) + L"\\Second.bin"};

    constexpr ULONG FileCreate = 2, FileOpenIf = 3, FileOverwrite = 4;
    constexpr ULONG DirectoryFile = 1, NonDirectoryFile = 0x40, SynchronousNonAlert = 0x20;
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const std::wstring nativePath = std::wstring(L"\\??\\") + unique.path;
    const auto bytes = static_cast<USHORT>(nativePath.size() * sizeof(wchar_t));
    const PathString directoryName{bytes, bytes, nativePath.c_str()};
    const Attributes directoryAttributes{sizeof(Attributes), nullptr, &directoryName, 0x40, nullptr, nullptr};
    NativeDiskStatus io{};
    Handle directory;
    REQUIRE(create(&directory.value, FILE_TRAVERSE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &directoryAttributes,
        &io, nullptr, FILE_ATTRIBUTE_NORMAL, ShareAll, FileCreate, DirectoryFile | SynchronousNonAlert, nullptr, 0) == 0);
    REQUIRE(io.information == 2);

    constexpr wchar_t child[] = L"Child.bin";
    constexpr USHORT ChildBytes = sizeof(child) - sizeof(wchar_t);
    const PathString childName{ChildBytes, ChildBytes, child};
    const Attributes childAttributes{sizeof(Attributes), directory.value, &childName, 0x40, nullptr, nullptr};
    Handle file;
    const auto openChild = [&](ULONG disposition)
    {
        return create(&file.value, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &childAttributes, &io, nullptr,
            FILE_ATTRIBUTE_NORMAL, ShareAll, disposition, NonDirectoryFile | SynchronousNonAlert, nullptr, 0);
    };
    REQUIRE(openChild(FileOpenIf) == 0 && io.information == 2);
    const BYTE marker = 0x59;
    DWORD bytesWritten = 0;
    REQUIRE(WriteFile(file.value, &marker, sizeof(marker), &bytesWritten, nullptr) && bytesWritten == sizeof(marker));
    REQUIRE(flush(file.value, &io) == 0 && io.information == 0);
    constexpr ULONG FileNameInformation = 9;
    struct NameInfo { ULONG bytes; wchar_t name[MAX_PATH]; } fileName{};
    REQUIRE(queryFile(file.value, &io, &fileName, sizeof(fileName), FileNameInformation) == 0);
    REQUIRE(fileName.bytes >= ChildBytes && fileName.bytes <= sizeof(fileName.name) &&
        fileName.bytes % sizeof(wchar_t) == 0);
    const std::wstring_view resolvedName(fileName.name, fileName.bytes / sizeof(wchar_t));
    REQUIRE(resolvedName.substr(resolvedName.size() - (ARRAYSIZE(child) - 1)) == child);
    constexpr ULONG FileAccessInformation = 8;
    ULONG granted = 0;
    REQUIRE(queryFile(file.value, &io, &granted, sizeof(granted), FileAccessInformation) == 0 &&
        (granted & (FILE_READ_DATA | FILE_WRITE_DATA)) == (FILE_READ_DATA | FILE_WRITE_DATA));
    file.Reset();
    REQUIRE(openChild(FileOpenIf) == 0 && io.information == 1);
    LARGE_INTEGER size{};
    REQUIRE(GetFileSizeEx(file.value, &size) && size.QuadPart == 1);
    file.Reset();

    REQUIRE(SetFileAttributesW(cleanup.child.c_str(), FILE_ATTRIBUTE_READONLY));
    constexpr LONG AccessDenied = static_cast<LONG>(0xc0000022u);
    constexpr LONG CannotDelete = static_cast<LONG>(0xc0000121u);
    constexpr ULONG DeleteOnClose = 0x1000;
    REQUIRE(openChild(FileOverwrite) == AccessDenied);
    REQUIRE(open(&file.value, FILE_APPEND_DATA | SYNCHRONIZE, &childAttributes, &io,
        ShareAll, NonDirectoryFile | SynchronousNonAlert) == AccessDenied);
    REQUIRE(open(&file.value, FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE, &childAttributes, &io,
        ShareAll, NonDirectoryFile | SynchronousNonAlert | DeleteOnClose) == CannotDelete);
    file.Reset(CreateFileW(cleanup.child.c_str(), GENERIC_WRITE, ShareAll, nullptr, CREATE_ALWAYS, 0, nullptr));
    REQUIRE(file.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    file.Reset(CreateFileW(cleanup.child.c_str(), GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr));
    REQUIRE(file.value != INVALID_HANDLE_VALUE && GetFileSizeEx(file.value, &size) && size.QuadPart == 1);
    Handle reopened;
    reopened.value = ReOpenFile(file.value, GENERIC_WRITE, ShareAll, 0);
    REQUIRE(reopened.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    file.Reset(CreateFileW(cleanup.child.c_str(), FILE_WRITE_ATTRIBUTES, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr));
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    FILE_BASIC_INFO basic{};
    basic.FileAttributes = FILE_ATTRIBUTE_HIDDEN;
    REQUIRE(SetFileInformationByHandle(file.value, FileBasicInfo, &basic, sizeof(basic)));
    file.Reset();
    file.Reset(CreateFileW(cleanup.child.c_str(), GENERIC_WRITE, ShareAll, nullptr, CREATE_ALWAYS, 0, nullptr));
    REQUIRE(file.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(SetFileAttributesW(cleanup.child.c_str(), FILE_ATTRIBUTE_NORMAL));

    REQUIRE(openChild(FileOverwrite) == 0 && io.information == 3);
    REQUIRE(GetFileSizeEx(file.value, &size) && size.QuadPart == 0);
    Handle second;
    second.value = CreateFileW(cleanup.second.c_str(), GENERIC_WRITE, ShareAll, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_READONLY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    REQUIRE(second.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(GetFileAttributesW(cleanup.second.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetLastError() == ERROR_FILE_NOT_FOUND);
    second.value = CreateFileW(cleanup.second.c_str(), GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(second.value != INVALID_HANDLE_VALUE);

    constexpr ULONG FileNamesInformation = 12;
    constexpr wchar_t filter[] = L"*.bin";
    const PathString expression{10, 10, filter};
    alignas(8) BYTE packed[512]{};
    const auto read = [&](HANDLE from, BOOLEAN single, const PathString* pattern, BOOLEAN restart)
    {
        return query(from, nullptr, nullptr, nullptr, &io, packed, sizeof(packed),
            FileNamesInformation, single, pattern, restart);
    };
    const auto validEntry = [&](size_t offset)
    {
        ULONG header[3]{};
        if (io.information > sizeof(packed) || offset > io.information ||
            io.information - offset < sizeof(header)) return false;
        memcpy(header, packed + offset, sizeof(header));
        if (!header[2] || header[2] % sizeof(wchar_t) ||
            header[2] > io.information - offset - sizeof(header)) return false;
        const std::wstring_view name(reinterpret_cast<const wchar_t*>(packed + offset + sizeof(header)),
            header[2] / sizeof(wchar_t));
        return name == L"Child.bin" || name == L"Second.bin";
    };
    Handle duplicate;
    REQUIRE(DuplicateHandle(GetCurrentProcess(), directory.value, GetCurrentProcess(), &duplicate.value,
        0, FALSE, DUPLICATE_SAME_ACCESS));
    REQUIRE(read(directory.value, TRUE, &expression, FALSE) == 0 && validEntry(0));
    REQUIRE(read(duplicate.value, TRUE, nullptr, FALSE) == 0 && validEntry(0));
    REQUIRE(read(directory.value, TRUE, nullptr, FALSE) == static_cast<LONG>(0x80000006u));
    const PathString ignored{2, 2, L"x"};
    REQUIRE(read(duplicate.value, FALSE, &ignored, TRUE) == 0 && validEntry(0));
    ULONG stride = 0;
    memcpy(&stride, packed, sizeof(stride));
    REQUIRE(stride && stride % 4 == 0 && validEntry(stride));
    ULONG last = 1;
    memcpy(&last, packed + stride, sizeof(last));
    REQUIRE(last == 0);

    // The Win32 query shares the native cursor and retains its original filter.
    REQUIRE(!GetFileInformationByHandleEx(directory.value, FileFullDirectoryInfo, packed, sizeof(packed)) &&
        GetLastError() == ERROR_NO_MORE_FILES);
    REQUIRE(!GetFileInformationByHandleEx(directory.value, FileFullDirectoryRestartInfo,
        packed, sizeof(FILE_FULL_DIR_INFO) - 1) && GetLastError() == ERROR_BAD_LENGTH);
    REQUIRE(GetFileInformationByHandleEx(directory.value, FileIdBothDirectoryRestartInfo, packed, sizeof(packed)));
    FILE_ID_INFO childId{}, secondId{};
    REQUIRE(GetFileInformationByHandleEx(file.value, FileIdInfo, &childId, sizeof(childId)) &&
        GetFileInformationByHandleEx(second.value, FileIdInfo, &secondId, sizeof(secondId)));
    const auto* both = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(packed);
    const auto matchesId = [](const auto* entry, const wchar_t* name, const FILE_ID_INFO& id)
    {
        const size_t characters = wcslen(name);
        return entry->FileNameLength == characters * sizeof(wchar_t) &&
            wmemcmp(entry->FileName, name, characters) == 0 &&
            memcmp(&entry->FileId, id.FileId.Identifier, sizeof(entry->FileId)) == 0;
    };
    const bool childFirst = matchesId(both, child, childId);
    REQUIRE(childFirst || matchesId(both, L"Second.bin", secondId));
    REQUIRE(both->NextEntryOffset && both->NextEntryOffset % 8 == 0 &&
        both->NextEntryOffset <= sizeof(packed) - sizeof(FILE_ID_BOTH_DIR_INFO));
    both = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(packed + both->NextEntryOffset);
    REQUIRE(both->NextEntryOffset == 0 && (childFirst ? matchesId(both, L"Second.bin", secondId) :
        matchesId(both, child, childId)));
    REQUIRE(GetFileInformationByHandleEx(duplicate.value, FileIdExtdDirectoryRestartInfo, packed, sizeof(packed)));
    const auto* extended = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(packed);
    REQUIRE(extended->ReparsePointTag == 0 &&
        (matchesId(extended, child, childId) || matchesId(extended, L"Second.bin", secondId)));

    second.Reset();
    second.value = CreateFileW(cleanup.second.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(second.value != INVALID_HANDLE_VALUE);
    const PathString secondName{20, 20, L"Second.bin"};
    const Attributes secondAttributes{sizeof(Attributes), directory.value, &secondName, 0x40, nullptr, nullptr};
    REQUIRE(remove(&secondAttributes) == static_cast<LONG>(0xc0000043u));
    second.Reset();
    REQUIRE(remove(&secondAttributes) == 0 && GetFileAttributesW(cleanup.second.c_str()) == INVALID_FILE_ATTRIBUTES);
    return 0;
}

int CheckFileTimestamps(const wchar_t* temporaryPath)
{
    constexpr WORD Date = ((2004 - 1980) << 9) | (2 << 5) | 29;
    constexpr WORD Time = (13 << 11) | (37 << 5) | 8;
    FILETIME stamp{};
    REQUIRE(DosDateTimeToFileTime(Date, Time, &stamp));
    WORD date = 0, time = 0;
    REQUIRE(FileTimeToDosDateTime(&stamp, &date, &time) && date == Date && time == Time);
    FILETIME invalid{};
    REQUIRE(!FileTimeToDosDateTime(&invalid, &date, &time));
    REQUIRE(!DosDateTimeToFileTime(0, Time, &invalid));

    TemporaryFile source;
    REQUIRE(GetTempFileNameW(temporaryPath, L"fts", 0, source.path));
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    Handle file;
    file.value = CreateFileW(source.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    REQUIRE(!SetFileTime(file.value, nullptr, nullptr, &stamp) && GetLastError() == ERROR_ACCESS_DENIED);
    file.Reset(CreateFileW(source.path, FILE_WRITE_ATTRIBUTES, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr));
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    REQUIRE(SetFileTime(file.value, nullptr, nullptr, &stamp));
    file.Reset();

    file.value = CreateFileW(source.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    FILETIME write{};
    REQUIRE(GetFileTime(file.value, nullptr, nullptr, &write) && CompareFileTime(&write, &stamp) == 0);
    using NativeInformation = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, void*, ULONG, ULONG);
    const auto queryNative = reinterpret_cast<NativeInformation>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
    const auto setNative = reinterpret_cast<NativeInformation>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile"));
    NativeDiskStatus status{};
    FILE_BASIC_INFO result{};
    REQUIRE(queryNative && queryNative(file.value, &status, &result, sizeof(result), 4) == 0 &&
        status.information == sizeof(result) &&
        result.LastWriteTime.LowPart == stamp.dwLowDateTime &&
        static_cast<DWORD>(result.LastWriteTime.HighPart) == stamp.dwHighDateTime);

    struct PathString { USHORT length, capacity; const wchar_t* text; };
    struct FileObjectAttributes
    {
        ULONG length;
        HANDLE root;
        const PathString* name;
        ULONG flags;
        void* security;
        void* qos;
    };
    struct NetworkOpenInfo { LARGE_INTEGER times[4], allocationSize, endOfFile; ULONG attributes; };
    using QueryAttributes = LONG (NTAPI*)(const FileObjectAttributes*, FILE_BASIC_INFO*);
    using QueryFullAttributes = LONG (NTAPI*)(const FileObjectAttributes*, NetworkOpenInfo*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto queryAttributes = reinterpret_cast<QueryAttributes>(GetProcAddress(ntdll, "NtQueryAttributesFile"));
    const auto queryFullAttributes = reinterpret_cast<QueryFullAttributes>(GetProcAddress(ntdll, "ZwQueryFullAttributesFile"));
    REQUIRE(queryAttributes && queryFullAttributes);

    const std::wstring nativePath = std::wstring(L"\\??\\") + source.path;
    const auto pathBytes = static_cast<USHORT>(nativePath.size() * sizeof(wchar_t));
    const PathString path{pathBytes, pathBytes, nativePath.c_str()};
    const FileObjectAttributes attributes{sizeof(FileObjectAttributes), nullptr, &path, 0x40, nullptr, nullptr};
    FILE_BASIC_INFO basicByName{};
    REQUIRE(queryAttributes(&attributes, &basicByName) == 0 &&
        basicByName.LastWriteTime.QuadPart == result.LastWriteTime.QuadPart);

    NetworkOpenInfo fullByName{}, fullByHandle{};
    REQUIRE(queryFullAttributes(&attributes, &fullByName) == 0 &&
        queryNative(file.value, &status, &fullByHandle, sizeof(fullByHandle), 34) == 0 &&
        fullByName.endOfFile.QuadPart == fullByHandle.endOfFile.QuadPart &&
        fullByName.attributes == fullByHandle.attributes);

    FILE_BASIC_INFO update{};
    update.FileAttributes = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE;
    REQUIRE(!SetFileInformationByHandle(file.value, FileBasicInfo, &update, sizeof(update)) &&
        GetLastError() == ERROR_ACCESS_DENIED);
    file.Reset(CreateFileW(source.path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, ShareAll,
        nullptr, OPEN_EXISTING, 0, nullptr));
    REQUIRE(file.value != INVALID_HANDLE_VALUE && setNative);
    REQUIRE(!SetFileInformationByHandle(file.value, FileBasicInfo, &update, sizeof(update) - 1) &&
        GetLastError() == ERROR_BAD_LENGTH);
    REQUIRE(SetFileInformationByHandle(file.value, FileBasicInfo, &update, sizeof(update)));
    REQUIRE(GetFileAttributesW(source.path) == update.FileAttributes);
    REQUIRE(GetFileInformationByHandleEx(file.value, FileBasicInfo, &result, sizeof(result)) &&
        result.FileAttributes == update.FileAttributes &&
        result.LastWriteTime.QuadPart == basicByName.LastWriteTime.QuadPart);

    update = {};
    update.LastWriteTime.QuadPart = result.LastWriteTime.QuadPart + 100000000;
    REQUIRE(setNative(file.value, &status, &update, sizeof(update), 4) == 0);
    REQUIRE(GetFileInformationByHandleEx(file.value, FileBasicInfo, &result, sizeof(result)) &&
        result.LastWriteTime.QuadPart == update.LastWriteTime.QuadPart &&
        result.FileAttributes == (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));
    update = {};
    update.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    REQUIRE(setNative(file.value, &status, &update, sizeof(update), 4) == 0);
    REQUIRE(GetFileAttributesW(source.path) == FILE_ATTRIBUTE_NORMAL);
    return 0;
}

int CheckFileInformationUpdates(const wchar_t* temporaryPath)
{
    using NativeInformation = LONG (NTAPI*)(HANDLE, NativeDiskStatus*, void*, ULONG, ULONG);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto setNative = reinterpret_cast<NativeInformation>(GetProcAddress(ntdll, "NtSetInformationFile"));
    const auto queryNative = reinterpret_cast<NativeInformation>(GetProcAddress(ntdll, "NtQueryInformationFile"));
    REQUIRE(setNative && queryNative);
    constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TemporaryFile source, renamed, nativeName;
    REQUIRE(GetTempFileNameW(temporaryPath, L"fhs", 0, source.path));
    REQUIRE(GetTempFileNameW(temporaryPath, L"fhr", 0, renamed.path) && DeleteFileW(renamed.path));
    REQUIRE(GetTempFileNameW(temporaryPath, L"fhn", 0, nativeName.path) && DeleteFileW(nativeName.path));
    Handle file, peer;
    // A rename through this handle uses its DELETE access even though the
    // handle itself did not grant FILE_SHARE_DELETE to another opener.
    file.value = CreateFileW(source.path, GENERIC_READ | GENERIC_WRITE | DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE);
    FILETIME creation{}, modified{};
    BY_HANDLE_FILE_INFORMATION metadata{};
    REQUIRE(GetFileTime(file.value, &creation, nullptr, &modified));
    REQUIRE(GetFileInformationByHandle(file.value, &metadata));
    REQUIRE((creation.dwLowDateTime || creation.dwHighDateTime) &&
        CompareFileTime(&creation, &metadata.ftCreationTime) == 0 &&
        CompareFileTime(&modified, &metadata.ftLastWriteTime) == 0);
    DWORD written = 0;
    REQUIRE(WriteFile(file.value, "abcdef", 6, &written, nullptr) && written == 6);
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = 3;
    REQUIRE(SetFileInformationByHandle(file.value, FileEndOfFileInfo, &eof, sizeof(eof)));
    NativeDiskStatus status{};
    LARGE_INTEGER position{};
    REQUIRE(queryNative(file.value, &status, &position, sizeof(position), 14) == 0 &&
        status.information == sizeof(position) && position.QuadPart == 6);
    FILE_STANDARD_INFO standard{};
    REQUIRE(GetFileInformationByHandleEx(file.value, FileStandardInfo, &standard, sizeof(standard)) &&
        standard.EndOfFile.QuadPart == 3);
    eof.EndOfFile.QuadPart = 9;
    REQUIRE(setNative(file.value, &status, &eof, sizeof(eof), 20) == 0);
    REQUIRE(queryNative(file.value, &status, &standard, sizeof(standard), 5) == 0 &&
        standard.EndOfFile.QuadPart == 9);
    REQUIRE(queryNative(file.value, &status, &position, sizeof(position), 14) == 0 && position.QuadPart == 6);

    FILE_ALLOCATION_INFO allocation{};
    allocation.AllocationSize.QuadPart = 128 * 1024;
    REQUIRE(SetFileInformationByHandle(file.value, FileAllocationInfo, &allocation, sizeof(allocation)));
    REQUIRE(queryNative(file.value, &status, &standard, sizeof(standard), 5) == 0 &&
        standard.AllocationSize.QuadPart >= allocation.AllocationSize.QuadPart && standard.EndOfFile.QuadPart == 9);
    peer.value = CreateFileW(source.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(peer.value != INVALID_HANDLE_VALUE);
    REQUIRE(!SetFileInformationByHandle(peer.value, FileAllocationInfo, &allocation, sizeof(allocation)) &&
        GetLastError() == ERROR_ACCESS_DENIED);
    allocation.AllocationSize.QuadPart = -1;
    REQUIRE(!SetFileInformationByHandle(file.value, FileAllocationInfo, &allocation, sizeof(allocation)) &&
        GetLastError() == ERROR_INVALID_PARAMETER);
    allocation.AllocationSize.QuadPart = 0;
    REQUIRE(setNative(file.value, &status, &allocation, sizeof(allocation), 19) == 0);
    REQUIRE(GetFileInformationByHandleEx(peer.value, FileStandardInfo, &standard, sizeof(standard)) &&
        standard.AllocationSize.QuadPart == 0 && standard.EndOfFile.QuadPart == 0);
    REQUIRE(queryNative(file.value, &status, &position, sizeof(position), 14) == 0 && position.QuadPart == 6);
    peer.Reset();

    struct Rename
    {
        DWORD flags;
        HANDLE root;
        DWORD nameBytes;
        wchar_t name[MAX_PATH];
    } rename{};
    wcscpy_s(rename.name, renamed.path);
    rename.nameBytes = static_cast<DWORD>(wcslen(rename.name) * sizeof(wchar_t));
    REQUIRE(SetFileInformationByHandle(file.value, FileRenameInfo, &rename, sizeof(rename)));
    REQUIRE(GetFileAttributesW(source.path) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(renamed.path) != INVALID_FILE_ATTRIBUTES);
    const wchar_t* leaf = wcsrchr(nativeName.path, L'\\');
    REQUIRE(leaf != nullptr);
    wcscpy_s(rename.name, leaf + 1);
    rename.nameBytes = static_cast<DWORD>(wcslen(rename.name) * sizeof(wchar_t));
    REQUIRE(setNative(file.value, &status, &rename, sizeof(rename), 10) == 0);
    REQUIRE(GetFileAttributesW(renamed.path) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(nativeName.path) != INVALID_FILE_ATTRIBUTES);

    file.Reset();
    file.value = CreateFileW(nativeName.path, GENERIC_READ | DELETE, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    peer.value = CreateFileW(nativeName.path, DELETE, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(file.value != INVALID_HANDLE_VALUE && peer.value != INVALID_HANDLE_VALUE);
    FILE_DISPOSITION_INFO disposition{TRUE};
    REQUIRE(SetFileInformationByHandle(file.value, FileDispositionInfo, &disposition, sizeof(disposition)));
    REQUIRE(queryNative(peer.value, &status, &standard, sizeof(standard), 5) == 0 &&
        standard.DeletePending && standard.NumberOfLinks == 0);
    Handle reopened;
    reopened.value = CreateFileW(nativeName.path, GENERIC_READ, ShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(reopened.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    disposition.DeleteFile = FALSE;
    REQUIRE(setNative(peer.value, &status, &disposition, sizeof(disposition), 13) == 0);
    REQUIRE(GetFileInformationByHandleEx(file.value, FileStandardInfo, &standard, sizeof(standard)) &&
        !standard.DeletePending && standard.NumberOfLinks == 1);
    disposition.DeleteFile = TRUE;
    REQUIRE(setNative(peer.value, &status, &disposition, sizeof(disposition), 13) == 0);
    peer.Reset();
    REQUIRE(GetFileInformationByHandleEx(file.value, FileStandardInfo, &standard, sizeof(standard)) &&
        standard.DeletePending);
    file.Reset();
    REQUIRE(GetFileAttributesW(nativeName.path) == INVALID_FILE_ATTRIBUTES);

    TemporaryFile directoryPath;
    REQUIRE(GetTempFileNameW(temporaryPath, L"fhd", 0, directoryPath.path));
    REQUIRE(DeleteFileW(directoryPath.path) && CreateDirectoryW(directoryPath.path, nullptr));
    struct DirectoryCleanup
    {
        const wchar_t* path;
        ~DirectoryCleanup() { RemoveDirectoryW(path); }
    } cleanup{directoryPath.path};
    const std::wstring child = std::wstring(directoryPath.path) + L"\\child";
    Handle directory, member;
    directory.value = CreateFileW(directoryPath.path, GENERIC_READ | DELETE, ShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    REQUIRE(directory.value != INVALID_HANDLE_VALUE);
    member.value = CreateFileW(child.c_str(), GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(member.value != INVALID_HANDLE_VALUE);
    member.Reset();
    REQUIRE(!SetFileInformationByHandle(directory.value, FileDispositionInfo, &disposition, sizeof(disposition)) &&
        GetLastError() == ERROR_DIR_NOT_EMPTY);
    REQUIRE(DeleteFileW(child.c_str()));
    REQUIRE(SetFileInformationByHandle(directory.value, FileDispositionInfo, &disposition, sizeof(disposition)));
    REQUIRE(GetFileInformationByHandleEx(directory.value, FileStandardInfo, &standard, sizeof(standard)) &&
        standard.Directory && standard.DeletePending);
    member.value = CreateFileW(child.c_str(), GENERIC_WRITE, ShareAll, nullptr, CREATE_NEW, 0, nullptr);
    REQUIRE(member.value == INVALID_HANDLE_VALUE);
    directory.Reset();
    REQUIRE(GetFileAttributesW(directoryPath.path) == INVALID_FILE_ATTRIBUTES);
    return 0;
}

int CheckNativeLoader(const wchar_t* temporaryPath)
{
    struct WideString { USHORT length, maximum; const wchar_t* data; };
    struct AnsiString { USHORT length, maximum; const char* data; };
    using Load = LONG (NTAPI*)(LPCWSTR, const ULONG*, const WideString*, HMODULE*);
    using LookupEx = LONG (NTAPI*)(ULONG, LPCWSTR, const ULONG*, const WideString*, HMODULE*);
    using Procedure = LONG (NTAPI*)(HMODULE, const AnsiString*, ULONG, FARPROC*);
    using AddReference = LONG (NTAPI*)(ULONG, HMODULE);
    using Unload = LONG (NTAPI*)(HMODULE);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll");
    const auto load = reinterpret_cast<Load>(GetProcAddress(ntdll, "LdrLoadDll"));
    const auto lookup = reinterpret_cast<Load>(GetProcAddress(ntdll, "LdrGetDllHandle"));
    const auto lookupEx = reinterpret_cast<LookupEx>(GetProcAddress(ntdll, "LdrGetDllHandleEx"));
    const auto procedure = reinterpret_cast<Procedure>(GetProcAddress(ntdll, "LdrGetProcedureAddress"));
    const auto addReference = reinterpret_cast<AddReference>(GetProcAddress(ntdll, "LdrAddRefDll"));
    const auto unload = reinterpret_cast<Unload>(GetProcAddress(ntdll, "LdrUnloadDll"));
    REQUIRE(load && lookup && lookupEx && procedure && addReference && unload);

    constexpr char ExportName[] = "BridgeLoaderContractExport!";
    constexpr USHORT ExportLength = sizeof(ExportName) - 2;
    const AnsiString symbol{ ExportLength, ExportLength, ExportName };
    const HMODULE mainImage = GetModuleHandleW(nullptr);
    REQUIRE(mainImage);
    const auto mainExport = GetProcAddress(mainImage, "BridgeLoaderContractExport");
    REQUIRE(mainExport == reinterpret_cast<FARPROC>(&BridgeLoaderContractExport));
    FARPROC byName = nullptr, byOrdinal = nullptr;
    SetLastError(ERROR_ALREADY_EXISTS);
    REQUIRE(procedure(mainImage, &symbol, 0, &byName) == 0 && byName == mainExport);
    REQUIRE(GetLastError() == ERROR_ALREADY_EXISTS);
    REQUIRE(procedure(mainImage, nullptr, 1, &byOrdinal) == 0 && byOrdinal == mainExport);
    REQUIRE(procedure(mainImage, nullptr, 65535, &byOrdinal) == static_cast<LONG>(0xc0000138u));

    wchar_t executable[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, executable, MAX_PATH) > 0);
    using ModuleNameW = DWORD (WINAPI*)(HANDLE, HMODULE, LPWSTR, DWORD);
    using ModuleNameA = DWORD (WINAPI*)(HANDLE, HMODULE, LPSTR, DWORD);
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    const auto modulePathW = reinterpret_cast<ModuleNameW>(GetProcAddress(kernel32, "K32GetModuleFileNameExW"));
    const auto moduleNameW = reinterpret_cast<ModuleNameW>(GetProcAddress(kernel32, "K32GetModuleBaseNameW"));
    const auto modulePathA = reinterpret_cast<ModuleNameA>(GetProcAddress(kernel32, "K32GetModuleFileNameExA"));
    const auto moduleNameA = reinterpret_cast<ModuleNameA>(GetProcAddress(kernel32, "K32GetModuleBaseNameA"));
    REQUIRE(modulePathW && moduleNameW && modulePathA && moduleNameA);

    const HANDLE self = GetCurrentProcess();
    wchar_t queriedPath[MAX_PATH]{}, queriedName[MAX_PATH]{};
    const auto separator = std::wcsrchr(executable, L'\\');
    const auto expectedName = separator ? separator + 1 : executable;
    REQUIRE(modulePathW(self, nullptr, queriedPath, ARRAYSIZE(queriedPath)) == std::wcslen(executable) &&
        std::wcscmp(queriedPath, executable) == 0);
    REQUIRE(moduleNameW(self, mainImage, queriedName, ARRAYSIZE(queriedName)) == std::wcslen(expectedName) &&
        std::wcscmp(queriedName, expectedName) == 0);
    char ansiPath[MAX_PATH]{}, ansiName[MAX_PATH]{};
    REQUIRE(modulePathA(self, mainImage, ansiPath, ARRAYSIZE(ansiPath)) != 0);
    REQUIRE(moduleNameA(self, nullptr, ansiName, ARRAYSIZE(ansiName)) == std::strlen(ansiName));
    const auto ansiSeparator = std::strrchr(ansiPath, '\\');
    REQUIRE(ansiName[0] && std::strcmp(ansiName, ansiSeparator ? ansiSeparator + 1 : ansiPath) == 0);

    Handle snapshot, snapshotAlias;
    snapshot.value = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPPROCESS, GetCurrentProcessId());
    REQUIRE(snapshot.value != INVALID_HANDLE_VALUE);
    REQUIRE(DuplicateHandle(self, snapshot.value, self, &snapshotAlias.value, 0, FALSE, DUPLICATE_SAME_ACCESS));
    snapshot.Reset();
    MODULEENTRY32W moduleEntry{};
    moduleEntry.dwSize = sizeof(moduleEntry);
    REQUIRE(Module32FirstW(snapshotAlias.value, &moduleEntry));
    REQUIRE(moduleEntry.hModule == mainImage && moduleEntry.th32ProcessID == GetCurrentProcessId());
    REQUIRE(moduleEntry.modBaseSize != 0 && _wcsicmp(moduleEntry.szModule, expectedName) == 0);
    PROCESSENTRY32W processEntry{};
    processEntry.dwSize = sizeof(processEntry);
    BOOL foundSelf = Process32FirstW(snapshotAlias.value, &processEntry);
    while (foundSelf && processEntry.th32ProcessID != GetCurrentProcessId())
        foundSelf = Process32NextW(snapshotAlias.value, &processEntry);
    REQUIRE(foundSelf && processEntry.cntThreads > 0 && _wcsicmp(processEntry.szExeFile, expectedName) == 0);
    while (Module32NextW(snapshotAlias.value, &moduleEntry)) {}
    REQUIRE(GetLastError() == ERROR_NO_MORE_FILES);
    REQUIRE(Module32FirstW(snapshotAlias.value, &moduleEntry) && moduleEntry.hModule == mainImage);

    TemporaryFile copy;
    REQUIRE(GetTempFileNameW(temporaryPath, L"ldr", 0, copy.path));
    REQUIRE(CopyFileW(executable, copy.path, FALSE));
    const wchar_t* leaf = wcsrchr(copy.path, L'\\');
    REQUIRE(leaf != nullptr);
    const USHORT length = static_cast<USHORT>(wcslen(leaf + 1) * sizeof(wchar_t));
    const WideString name{ length, length, leaf + 1 };
    const std::wstring absentDirectory = std::wstring(copy.path) + L"\\absent";
    const std::wstring search = absentDirectory + L";" + std::wstring(copy.path, static_cast<size_t>(leaf - copy.path));
    const std::wstring absentSystemDll = absentDirectory + L"\\kernel32.dll";
    REQUIRE(!GetModuleHandleW(absentSystemDll.c_str()) && GetLastError() == ERROR_MOD_NOT_FOUND);
    REQUIRE(!LoadLibraryW(absentSystemDll.c_str()) && GetLastError() == ERROR_MOD_NOT_FOUND);

    HMODULE module = nullptr, found = nullptr;
    const ULONG executableImage = IMAGE_FILE_EXECUTABLE_IMAGE;
    REQUIRE(load(search.c_str(), &executableImage, &name, &module) == 0 && module && module != mainImage);
    REQUIRE(procedure(module, &symbol, 0, &byName) == 0 && byName != mainExport);
    using Export = int (WINAPI*)();
    REQUIRE(reinterpret_cast<Export>(byName)() == 42);
    REQUIRE(addReference(0, module) == 0);
    REQUIRE(lookup(nullptr, nullptr, &name, &found) == 0 && found == module);
    REQUIRE(lookupEx(0, nullptr, nullptr, &name, &found) == 0 && found == module);
    REQUIRE(unload(module) == 0 && FreeLibrary(module));
    REQUIRE(lookup(nullptr, nullptr, &name, &found) == 0 && found == module);
    REQUIRE(unload(module) == 0);
    REQUIRE(lookup(nullptr, nullptr, &name, &found) == static_cast<LONG>(0xc0000135u) && found == module);
    module = LoadLibraryExW(copy.path, nullptr, DONT_RESOLVE_DLL_REFERENCES | LOAD_WITH_ALTERED_SEARCH_PATH);
    REQUIRE(module && FreeLibrary(module));
    module = LoadLibraryExW(copy.path, nullptr, LOAD_LIBRARY_AS_DATAFILE);
    REQUIRE(module);
    const DWORD resourcePathLength = modulePathW(self, module, queriedPath, ARRAYSIZE(queriedPath));
    REQUIRE(FreeLibrary(module));
    REQUIRE(resourcePathLength == 0);

    struct PluginDirectory
    {
        std::wstring path;
        ~PluginDirectory() { RemoveDirectoryW(path.c_str()); }
    } plugins{ std::wstring(copy.path) + L".plugins" };
    REQUIRE(CreateDirectoryW(plugins.path.c_str(), nullptr));
    TemporaryFile plugin;
    REQUIRE(swprintf_s(plugin.path, L"%ls\\loader-image.exe", plugins.path.c_str()) > 0);
    REQUIRE(CopyFileW(executable, plugin.path, TRUE));
    const std::wstring directory(copy.path, static_cast<size_t>(leaf - copy.path));
    const DLL_DIRECTORY_COOKIE cookie = AddDllDirectory(directory.c_str());
    REQUIRE(cookie);
    const std::wstring relative = std::wstring(leaf + 1) + L".plugins\\loader-image.exe";
    module = LoadLibraryExW(relative.c_str(), nullptr, LOAD_LIBRARY_SEARCH_USER_DIRS);
    const BOOL removed = RemoveDllDirectory(cookie);
    REQUIRE(module && removed);
    const FARPROC pluginExport = GetProcAddress(module, "BridgeLoaderContractExport");
    const bool valid = pluginExport && reinterpret_cast<Export>(pluginExport)() == 42;
    REQUIRE(FreeLibrary(module) && valid);
    return 0;
}

int CheckNativeIoCompletion(const wchar_t* temporaryPath)
{
    struct UnicodeString { USHORT length, maximum; LPCWSTR buffer; };
    struct ObjectAttributes
    {
        ULONG length;
        HANDLE root;
        UnicodeString* name;
        ULONG flags;
        void* security;
        void* qos;
    };
    struct IoStatus { ULONG_PTR status, information; };
    struct Entry { ULONG_PTR key; void* context; IoStatus io; };
    struct Binding { HANDLE port; ULONG_PTR key; };
    static_assert(sizeof(Entry) == 32 && sizeof(Binding) == 16, "I/O completion x64 ABI");

    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using Create = LONG (WINAPI*)(HANDLE*, DWORD, const ObjectAttributes*, ULONG);
    using Query = LONG (WINAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
    using Post = LONG (WINAPI*)(HANDLE, void*, void*, LONG, ULONG_PTR);
    using Remove = LONG (WINAPI*)(HANDLE, void**, void**, IoStatus*, const LARGE_INTEGER*);
    using RemoveEx = LONG (WINAPI*)(HANDLE, Entry*, ULONG, ULONG*, const LARGE_INTEGER*, BOOLEAN);
    using OpenFile = LONG (WINAPI*)(HANDLE*, DWORD, const ObjectAttributes*, IoStatus*, ULONG, ULONG);
    using FileInformation = LONG (WINAPI*)(HANDLE, IoStatus*, void*, ULONG, ULONG);
    const auto create = reinterpret_cast<Create>(GetProcAddress(ntdll, "NtCreateIoCompletion"));
    const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "ZwQueryIoCompletion"));
    const auto post = reinterpret_cast<Post>(GetProcAddress(ntdll, "NtSetIoCompletion"));
    const auto remove = reinterpret_cast<Remove>(GetProcAddress(ntdll, "ZwRemoveIoCompletion"));
    const auto removeEx = reinterpret_cast<RemoveEx>(GetProcAddress(ntdll, "NtRemoveIoCompletionEx"));
    const auto openFile = reinterpret_cast<OpenFile>(GetProcAddress(ntdll, "NtOpenFile"));
    const auto setFile = reinterpret_cast<FileInformation>(GetProcAddress(ntdll, "ZwSetInformationFile"));
    const auto queryFile = reinterpret_cast<FileInformation>(GetProcAddress(ntdll, "NtQueryInformationFile"));
    REQUIRE(create && query && post && remove && removeEx && openFile && setFile && queryFile);

    constexpr DWORD QueryState = 1, ModifyState = 2;
    constexpr ULONG_PTR WideInformation = 0x100000007ull;
    constexpr LONG Cancelled = static_cast<LONG>(0xc0000120u);
    Handle port, queryOnly, wrongType, thread;
    REQUIRE(create(&port.value, QueryState | ModifyState | SYNCHRONIZE, nullptr, 1) == 0 && port.value);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), port.value, GetCurrentProcess(), &queryOnly.value, QueryState,
        FALSE, 0));
    REQUIRE(post(queryOnly.value, nullptr, nullptr, 0, 0) == static_cast<LONG>(0xc0000022u));
    REQUIRE(WaitForSingleObject(queryOnly.value, 0) == WAIT_FAILED && GetLastError() == ERROR_ACCESS_DENIED);
    wrongType.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(wrongType.value && post(wrongType.value, nullptr, nullptr, 0, 0) == static_cast<LONG>(0xc0000024u));

    LONG depth = -1;
    ULONG returned = 99;
    ULONG_PTR contextStorage = 42;
    const auto key = reinterpret_cast<void*>(static_cast<ULONG_PTR>(700));
    const auto context = static_cast<void*>(&contextStorage);
    SetLastError(ERROR_ALREADY_EXISTS);
    REQUIRE(query(port.value, 0, &depth, sizeof(depth) + 1, &returned) == static_cast<LONG>(0xc0000004u));
    REQUIRE(depth == -1 && returned == 99);
    REQUIRE(post(port.value, key, context, Cancelled, WideInformation) == 0);
    REQUIRE(query(queryOnly.value, 0, &depth, sizeof(depth), &returned) == 0 &&
        depth == 1 && returned == sizeof(depth) && GetLastError() == ERROR_ALREADY_EXISTS);

    LARGE_INTEGER poll{};
    void* outKey = nullptr;
    void* outContext = nullptr;
    IoStatus io{};
    REQUIRE(remove(port.value, &outKey, &outContext, &io, &poll) == 0);
    REQUIRE(outKey == key && outContext == context && static_cast<LONG>(io.status) == Cancelled &&
        io.information == WideInformation);
    REQUIRE(remove(port.value, &outKey, &outContext, &io, &poll) == WAIT_TIMEOUT);
    REQUIRE(outKey == key && outContext == context && io.information == WideInformation);

    REQUIRE(post(port.value, key, context, Cancelled, WideInformation) == 0);
    DWORD bytes = 0;
    ULONG_PTR winKey = 0;
    LPOVERLAPPED completed = nullptr;
    REQUIRE(!GetQueuedCompletionStatus(port.value, &bytes, &winKey, &completed, 0));
    REQUIRE(GetLastError() == ERROR_OPERATION_ABORTED && bytes == 7 &&
        winKey == reinterpret_cast<ULONG_PTR>(key) && completed == context);

    constexpr ULONG Count = 70;
    Entry entries[Count]{};
    for (ULONG index = 0; index < Count; ++index)
        REQUIRE(PostQueuedCompletionStatus(port.value, index, index + 1, nullptr));
    REQUIRE(removeEx(port.value, entries, Count, &returned, &poll, FALSE) == 0 && returned == Count);
    for (ULONG index = 0; index < Count; ++index)
        REQUIRE(entries[index].key == index + 1 && !entries[index].context &&
            entries[index].io.status == 0 && entries[index].io.information == index);
    thread.value = OpenThread(THREAD_SET_CONTEXT, FALSE, GetCurrentThreadId());
    bool ran = false;
    REQUIRE(thread.value && QueueUserAPC(MarkHandoffApc, thread.value, reinterpret_cast<ULONG_PTR>(&ran)));
    LARGE_INTEGER callbackDeadline{};
    callbackDeadline.QuadPart = -50'000'000;
    REQUIRE(removeEx(port.value, entries, 1, &returned, &callbackDeadline, TRUE) == WAIT_IO_COMPLETION &&
        returned == 0 && ran);

    TemporaryFile scratch;
    REQUIRE(GetTempFileNameW(temporaryPath, L"bnt", 0, scratch.path));
    const std::wstring path = std::wstring(L"\\??\\") + scratch.path;
    const auto pathLength = static_cast<USHORT>(path.size() * sizeof(wchar_t));
    UnicodeString name{pathLength, pathLength, path.c_str()};
    const ObjectAttributes attributes{sizeof(ObjectAttributes), nullptr, &name, 0x40, nullptr, nullptr};
    Handle file;
    REQUIRE(openFile(&file.value, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attributes, &io,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0x40) == 0 && file.value);
    Binding binding{queryOnly.value, 333};
    REQUIRE(setFile(file.value, &io, &binding, sizeof(binding), 30) == static_cast<LONG>(0xc0000022u));
    binding.port = port.value;
    REQUIRE(setFile(file.value, &io, &binding, sizeof(binding), 30) == 0);
    REQUIRE(setFile(file.value, &io, &binding, sizeof(binding), 30) == static_cast<LONG>(0xc000000du));
    ULONG modes = FILE_SKIP_SET_EVENT_ON_HANDLE | 0x4 | 0x8;
    REQUIRE(setFile(file.value, &io, &modes, sizeof(modes), 41) == 0);
    modes = 0;
    REQUIRE(queryFile(file.value, &io, &modes, sizeof(modes), 41) == 0 &&
        modes == (FILE_SKIP_SET_EVENT_ON_HANDLE | 0x4) && io.information == sizeof(modes));

    OVERLAPPED write{};
    REQUIRE(WriteFile(file.value, "x", 1, &bytes, &write) || GetLastError() == ERROR_IO_PENDING);
    REQUIRE(remove(port.value, &outKey, &outContext, &io, &callbackDeadline) == 0);
    REQUIRE(reinterpret_cast<ULONG_PTR>(outKey) == binding.key && outContext == &write &&
        io.status == 0 && io.information == 1 && write.Internal == 0);
    REQUIRE(WaitForSingleObject(file.value, 0) == WAIT_TIMEOUT);
    return 0;
}

int CheckSignalAndWait()
{
    Handle signal, target, restricted, semaphore, mutex, thread;
    signal.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    target.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    semaphore.value = CreateSemaphoreW(nullptr, 1, 1, nullptr);
    mutex.value = CreateMutexW(nullptr, FALSE, nullptr);
    REQUIRE(signal.value && target.value && semaphore.value && mutex.value);
    const HANDLE process = GetCurrentProcess();
    REQUIRE(DuplicateHandle(process, target.value, process, &restricted.value, EVENT_MODIFY_STATE, FALSE, 0));

    REQUIRE(SignalObjectAndWait(signal.value, nullptr, 0, FALSE) == WAIT_FAILED &&
        GetLastError() == ERROR_INVALID_HANDLE);
    REQUIRE(SignalObjectAndWait(signal.value, restricted.value, 0, FALSE) == WAIT_FAILED &&
        GetLastError() == ERROR_ACCESS_DENIED);
    REQUIRE(WaitForSingleObject(signal.value, 0) == WAIT_TIMEOUT);
    REQUIRE(SignalObjectAndWait(semaphore.value, signal.value, 0, FALSE) == WAIT_FAILED &&
        GetLastError() == ERROR_TOO_MANY_POSTS);
    REQUIRE(SignalObjectAndWait(mutex.value, signal.value, 0, FALSE) == WAIT_FAILED &&
        GetLastError() == ERROR_NOT_OWNER);
    REQUIRE(SignalObjectAndWait(signal.value, target.value, 0, FALSE) == WAIT_TIMEOUT);
    REQUIRE(WaitForSingleObject(signal.value, 0) == WAIT_OBJECT_0);
    REQUIRE(SignalObjectAndWait(target.value, target.value, 0, FALSE) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(target.value, 0) == WAIT_TIMEOUT);

    thread.value = OpenThread(THREAD_SET_CONTEXT, FALSE, GetCurrentThreadId());
    REQUIRE(thread.value);
    bool ran = false;
    REQUIRE(QueueUserAPC(MarkHandoffApc, thread.value, reinterpret_cast<ULONG_PTR>(&ran)));
    REQUIRE(SignalObjectAndWait(target.value, target.value, 0, TRUE) == WAIT_IO_COMPLETION);
    REQUIRE(ran && WaitForSingleObject(target.value, 0) == WAIT_OBJECT_0);

    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using NtWait = LONG (WINAPI*)(HANDLE, BOOLEAN, const LARGE_INTEGER*);
    using NtWaitMultiple = LONG (WINAPI*)(ULONG, const HANDLE*, ULONG, BOOLEAN, const LARGE_INTEGER*);
    using NtSignalWait = LONG (WINAPI*)(HANDLE, HANDLE, BOOLEAN, const LARGE_INTEGER*);
    const auto ntWait = reinterpret_cast<NtWait>(GetProcAddress(ntdll, "NtWaitForSingleObject"));
    const auto ntWaitMultiple = reinterpret_cast<NtWaitMultiple>(GetProcAddress(ntdll, "NtWaitForMultipleObjects"));
    const auto ntSignalWait = reinterpret_cast<NtSignalWait>(GetProcAddress(ntdll, "NtSignalAndWaitForSingleObject"));
    REQUIRE(ntWait && ntWaitMultiple && ntSignalWait);
    LARGE_INTEGER immediate{}, relative{}, expired{};
    relative.QuadPart = -10000; // One millisecond in NT 100 ns units.
    expired.QuadPart = 1;
    SetLastError(ERROR_ALREADY_EXISTS);
    REQUIRE(ntWait(target.value, FALSE, &relative) == WAIT_TIMEOUT && GetLastError() == ERROR_ALREADY_EXISTS);
    REQUIRE(ntWait(target.value, FALSE, &expired) == WAIT_TIMEOUT);
    const HANDLE aliases[] = {target.value, target.value};
    REQUIRE(static_cast<ULONG>(ntWaitMultiple(2, aliases, 0, FALSE, &immediate)) == 0xc0000030u);
    REQUIRE(static_cast<ULONG>(ntSignalWait(semaphore.value, target.value, FALSE, &immediate)) == 0xc0000047u);
    REQUIRE(ntSignalWait(target.value, target.value, FALSE, &immediate) == WAIT_OBJECT_0);
    return 0;
}

int CheckMultipleWaits()
{
    Handle event, semaphore, duplicate, mutex, owner;
    event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    semaphore.value = CreateSemaphoreW(nullptr, 1, 1, nullptr);
    REQUIRE(event.value && semaphore.value);
    const HANDLE objects[] = { semaphore.value, event.value };
    REQUIRE(WaitForMultipleObjects(2, objects, TRUE, 0) == WAIT_TIMEOUT);
    REQUIRE(WaitForSingleObject(semaphore.value, 0) == WAIT_OBJECT_0);
    REQUIRE(ReleaseSemaphore(semaphore.value, 1, nullptr) && SetEvent(event.value));
    REQUIRE(WaitForMultipleObjects(2, objects, FALSE, 0) == WAIT_OBJECT_0);
    REQUIRE(ReleaseSemaphore(semaphore.value, 1, nullptr));
    REQUIRE(WaitForMultipleObjects(2, objects, TRUE, 0) == WAIT_OBJECT_0);
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT && WaitForSingleObject(semaphore.value, 0) == WAIT_TIMEOUT);

    REQUIRE(SetEvent(event.value));
    REQUIRE(DuplicateHandle(GetCurrentProcess(), event.value, GetCurrentProcess(), &duplicate.value, 0, FALSE, DUPLICATE_SAME_ACCESS));
    const HANDLE aliases[] = { event.value, duplicate.value };
    REQUIRE(WaitForMultipleObjects(2, aliases, TRUE, 0) == WAIT_FAILED && GetLastError() == ERROR_INVALID_PARAMETER);
    const HANDLE invalid[] = { event.value, nullptr };
    REQUIRE(WaitForMultipleObjects(2, invalid, FALSE, 0) == WAIT_FAILED && GetLastError() == ERROR_INVALID_HANDLE);
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_OBJECT_0);

    mutex.value = CreateMutexW(nullptr, FALSE, nullptr);
    REQUIRE(mutex.value);
    owner.value = CreateThread(nullptr, 0, OwnMutexAndExit, mutex.value, 0, nullptr);
    REQUIRE(owner.value && WaitForSingleObject(owner.value, 5000) == WAIT_OBJECT_0);
    DWORD code = 0;
    REQUIRE(GetExitCodeThread(owner.value, &code) && code == 0 && SetEvent(event.value));
    const HANDLE abandoned[] = { event.value, mutex.value };
    REQUIRE(WaitForMultipleObjects(2, abandoned, TRUE, 0) == WAIT_ABANDONED_0);
    REQUIRE(ReleaseMutex(mutex.value) && WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);

    Handle ready, waiter;
    ready.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(ready.value && ReleaseSemaphore(semaphore.value, 1, nullptr));
    alertableInputs = {ready.value, semaphore.value, event.value, false};
    waiter.value = CreateThread(nullptr, 0, WaitForApc, &alertableInputs, 0, nullptr);
    REQUIRE(waiter.value && WaitForSingleObject(ready.value, 5000) == WAIT_OBJECT_0);
    const bool apcQueued = QueueUserAPC(MarkWaitApc, waiter.value, reinterpret_cast<ULONG_PTR>(&alertableInputs)) != 0;
    REQUIRE(WaitForSingleObject(waiter.value, 10000) == WAIT_OBJECT_0);
    REQUIRE(apcQueued && GetExitCodeThread(waiter.value, &code) && code == 0);
    REQUIRE(WaitForSingleObject(semaphore.value, 0) == WAIT_OBJECT_0);

    MSG message{};
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    constexpr DWORD messageFlags = MWMO_WAITALL | MWMO_INPUTAVAILABLE;
    REQUIRE(SetEvent(event.value));
    REQUIRE(MsgWaitForMultipleObjectsEx(1, &event.value, 0, QS_POSTMESSAGE, messageFlags) == WAIT_TIMEOUT);
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_OBJECT_0);
    constexpr UINT testMessage = WM_APP + 2;
    REQUIRE(SetEvent(event.value) && PostThreadMessageW(GetCurrentThreadId(), testMessage, 0, 0));
    REQUIRE(PeekMessageW(&message, nullptr, testMessage, testMessage, PM_NOREMOVE));
    REQUIRE(MsgWaitForMultipleObjectsEx(1, &event.value, 0, QS_POSTMESSAGE, MWMO_WAITALL) == WAIT_TIMEOUT);
    REQUIRE(MsgWaitForMultipleObjectsEx(1, &event.value, 0, QS_POSTMESSAGE, messageFlags) == WAIT_OBJECT_0);
    REQUIRE(PeekMessageW(&message, nullptr, testMessage, testMessage, PM_REMOVE));
    REQUIRE(WaitForSingleObject(event.value, 0) == WAIT_TIMEOUT);
    return 0;
}
}
static int RunFileContracts(PWSTR command)
{
    const wchar_t* directoryCheck = command ? std::wcsstr(command, CheckChildDirectoryArgument) : nullptr;
    if (directoryCheck) return CheckChildDirectory(directoryCheck + ARRAYSIZE(CheckChildDirectoryArgument) - 1);
    const wchar_t* inheritance = command ? std::wcsstr(command, CheckInheritedHandlesArgument) : nullptr;
    if (inheritance) return CheckInheritedHandles(inheritance + ARRAYSIZE(CheckInheritedHandlesArgument) - 1);
    const wchar_t* inspection = command ? std::wcsstr(command, InspectProcessArgument) : nullptr;
    if (inspection)
    {
        wchar_t* thread = nullptr;
        const DWORD processId = std::wcstoul(inspection + ARRAYSIZE(InspectProcessArgument) - 1, &thread, 10);
        const DWORD threadId = std::wcstoul(thread, nullptr, 10);
        REQUIRE(processId && threadId);
        return InspectProcessHandles(processId, threadId);
    }
    const wchar_t* argument = command ? std::wcsstr(command, L"--writer ") : nullptr;
    if (argument)
        return ChildWriter(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(std::wcstoull(argument + 9, nullptr, 10))));
    argument = command ? std::wcsstr(command, L"--exit-main-thread ") : nullptr;
    if (argument)
    {
        exitInputs.mainThread = OpenThread(SYNCHRONIZE, FALSE, GetCurrentThreadId());
        REQUIRE(exitInputs.mainThread);
        exitInputs.gate = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(std::wcstoull(argument + 19, nullptr, 10)));
        const HANDLE worker = CreateThread(nullptr, 0, OutliveMainThread, &exitInputs, 0, nullptr);
        REQUIRE(worker && CloseHandle(worker));
        ExitThread(13);
    }
    if (command && std::wcsstr(command, L"--exit-worker"))
    {
        const HANDLE worker = CreateThread(nullptr, 0, ExitFromWorker, nullptr, 0, nullptr);
        REQUIRE(worker && CloseHandle(worker));
        SleepEx(INFINITE, TRUE);
        return __LINE__;
    }
    wchar_t directory[MAX_PATH]{}, executable[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, directory) > 0);
    TemporaryFile file;
    REQUIRE(GetTempFileNameW(directory, L"bfh", 0, file.path) != 0);
    SECURITY_ATTRIBUTES security{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    Handle original, duplicate;
    original.value = CreateFileW(file.path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &security, CREATE_ALWAYS, 0, nullptr);
    REQUIRE(original.value != INVALID_HANDLE_VALUE);
    DWORD done = 0, flags = 0;
    REQUIRE(GetHandleInformation(original.value, &flags) && (flags & HANDLE_FLAG_INHERIT));
    REQUIRE(WriteFile(original.value, "ab", 2, &done, nullptr) && done == 2);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), original.value, GetCurrentProcess(),
        &duplicate.value, 0, TRUE, DUPLICATE_SAME_ACCESS));
    LARGE_INTEGER distance{}, position{};
    REQUIRE(SetFilePointerEx(duplicate.value, distance, &position, FILE_CURRENT) && position.QuadPart == 2);
    original.Reset();
    REQUIRE(GetModuleFileNameW(nullptr, executable, MAX_PATH) > 0);
    Handle gate, signal;
    gate.value = CreateEventW(&security, TRUE, FALSE, nullptr);
    REQUIRE(gate.value);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), gate.value, GetCurrentProcess(), &signal.value, 0, FALSE, DUPLICATE_SAME_ACCESS));
    REQUIRE(GetHandleInformation(signal.value, &flags) && !(flags & HANDLE_FLAG_INHERIT));
    std::wstring childCommand = L"\"" + std::wstring(executable) + L"\" --writer " +
        std::to_wstring(reinterpret_cast<ULONG_PTR>(gate.value));
    wchar_t title[] = L"File handle contract";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = WriterStartupFlags;
    startup.lpTitle = title;
    startup.dwX = 30;
    startup.dwY = 40;
    startup.dwXSize = 420;
    startup.dwYSize = 270;
    startup.dwXCountChars = 91;
    startup.dwYCountChars = 28;
    startup.dwFillAttribute = 7;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = startup.hStdError = duplicate.value;
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(executable, &childCommand[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process));
    Handle processHandle, threadHandle, processCopy, threadCopy, reopenedProcess, reopenedThread;
    processHandle.value = process.hProcess;
    threadHandle.value = process.hThread;
    REQUIRE(DuplicateHandle(GetCurrentProcess(), processHandle.value, GetCurrentProcess(), &processCopy.value, 0, FALSE, DUPLICATE_SAME_ACCESS));
    REQUIRE(DuplicateHandle(GetCurrentProcess(), threadHandle.value, GetCurrentProcess(), &threadCopy.value, 0, FALSE, DUPLICATE_SAME_ACCESS));
    processHandle.Reset();
    threadHandle.Reset();
    REQUIRE(GetThreadId(threadCopy.value) == process.dwThreadId);
    threadCopy.Reset();
    reopenedProcess.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.dwProcessId);
    reopenedThread.value = OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, process.dwThreadId);
    REQUIRE(reopenedProcess.value && reopenedThread.value);
    REQUIRE(GetProcessId(processCopy.value) == process.dwProcessId);
    REQUIRE(CheckChildExitCode(processCopy.value, true, STILL_ACTIVE, L"Writer before release"));
    REQUIRE(WaitForSingleObject(processCopy.value, 0) == WAIT_TIMEOUT);
    gate.Reset();
    REQUIRE(SetEvent(signal.value));
    signal.Reset();
    REQUIRE(WaitForSingleObject(reopenedThread.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(reopenedThread.value, false, 0, L"Writer primary thread"));
    REQUIRE(WaitForSingleObject(processCopy.value, 15000) == WAIT_OBJECT_0);
    REQUIRE(CheckChildExitCode(reopenedProcess.value, true, 0, L"Writer process"));
    REQUIRE(SetFilePointerEx(duplicate.value, distance, &position, FILE_CURRENT) && position.QuadPart == 7);
    REQUIRE(WriteFile(duplicate.value, "tail", 4, &done, nullptr) && done == 4);
    REQUIRE(SetFilePointerEx(duplicate.value, distance, nullptr, FILE_BEGIN));
    char bytes[32]{};
    REQUIRE(ReadFile(duplicate.value, bytes, sizeof(bytes), &done, nullptr) && done == 11 && !std::memcmp(bytes,"abchildtail",11));
    REQUIRE(SetHandleInformation(duplicate.value, HANDLE_FLAG_PROTECT_FROM_CLOSE, HANDLE_FLAG_PROTECT_FROM_CLOSE));
    REQUIRE(!CloseHandle(duplicate.value) && GetLastError() == ERROR_INVALID_HANDLE);
    REQUIRE(SetHandleInformation(duplicate.value, HANDLE_FLAG_PROTECT_FROM_CLOSE, 0));
    duplicate.Reset();
    // A second description tests delete-on-close independently of the first.
    TemporaryFile removed;
    REQUIRE(GetTempFileNameW(directory, L"bfd", 0, removed.path) != 0);
    Handle deleting, last;
    deleting.value = CreateFileW(removed.path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    REQUIRE(deleting.value != INVALID_HANDLE_VALUE);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), deleting.value, GetCurrentProcess(), &last.value, 0, FALSE, DUPLICATE_SAME_ACCESS));
    deleting.Reset();
    REQUIRE(GetFileAttributesW(removed.path) != INVALID_FILE_ATTRIBUTES);
    REQUIRE(WriteFile(last.value, "x", 1, &done, nullptr) && done == 1);
    last.Reset();
    REQUIRE(GetFileAttributesW(removed.path) == INVALID_FILE_ATTRIBUTES);
    const int synchronizationAccess = CheckSynchronizationAccess();
    if (synchronizationAccess) return synchronizationAccess;
    const int waitableTimers = CheckWaitableTimers();
    if (waitableTimers) return waitableTimers;
    const int nativeWaitableTimers = CheckNativeWaitableTimers();
    if (nativeWaitableTimers) return nativeWaitableTimers;
    const int threadSynchronization = CheckThreadSynchronization();
    if (threadSynchronization) return threadSynchronization;
    const int overlappedDiskIo = CheckOverlappedDiskIo(directory);
    if (overlappedDiskIo) return overlappedDiskIo;
    const int ioCompletionPorts = CheckIoCompletionPorts(directory);
    if (ioCompletionPorts) return ioCompletionPorts;
    const int nativeIoCompletion = CheckNativeIoCompletion(directory);
    if (nativeIoCompletion) return nativeIoCompletion;
    const int nativeDiskIo = CheckNativeDiskIo(directory);
    if (nativeDiskIo) return nativeDiskIo;
    const int byteRangeLocks = CheckByteRangeLocks(directory);
    if (byteRangeLocks) return byteRangeLocks;
    const int renameOpenFile = CheckRenameOpenFile(directory);
    if (renameOpenFile) return renameOpenFile;
    const int reopenFile = CheckReopenFileAndVolume(directory);
    if (reopenFile) return reopenFile;
    const int createFile2 = CheckCreateFile2(directory);
    if (createFile2) return createFile2;
    const int profile = CheckIniProfiles(directory);
    if (profile) return profile;
    const int fileMappings = CheckFileMappings(directory);
    if (fileMappings) return fileMappings;
    const int replaceFile = CheckReplaceFile(directory);
    if (replaceFile) return replaceFile;
    const int fileInformation = CheckFileInformationUpdates(directory);
    if (fileInformation) return fileInformation;
    const int fileTimestamps = CheckFileTimestamps(directory);
    if (fileTimestamps) return fileTimestamps;
    const int nativeLoader = CheckNativeLoader(directory);
    if (nativeLoader) return nativeLoader;
    const int executableSearch = CheckExecutableSearch(directory);
    if (executableSearch) return executableSearch;
    const int signalAndWait = CheckSignalAndWait();
    if (signalAndWait) return signalAndWait;
    const int multipleWaits = CheckMultipleWaits();
    if (multipleWaits) return multipleWaits;
    const int workerShutdown = CheckThreadShutdown(executable, false);
    if (workerShutdown) return workerShutdown;
    const int primaryShutdown = CheckThreadShutdown(executable, true);
    if (primaryShutdown) return primaryShutdown;
    if (const int suspended = CheckSuspendedStartup(executable)) return suspended;
    return CheckSelectiveInheritance(executable);
}

#ifdef BRIDGE_VALIDATION_SUITE
#include "../Validation/Panel.h"
namespace
{
    template<int (*Test)(const wchar_t*)>
    int FileCase(HWND)
    {
        wchar_t directory[MAX_PATH]{};
        const DWORD size = GetTempPathW(ARRAYSIZE(directory), directory);
        return size && size < ARRAYSIZE(directory) ? Test(directory) : __LINE__;
    }

    template<int (*Test)()>
    int SyncCase(HWND) { return Test(); }

    int SuspendedStartup(HWND)
    {
        wchar_t path[MAX_PATH]{};
        REQUIRE(GetModuleFileNameW(nullptr, path, ARRAYSIZE(path)));
        return CheckSuspendedStartup(path);
    }

    int SelectiveInheritance(HWND)
    {
        wchar_t path[MAX_PATH]{};
        REQUIRE(GetModuleFileNameW(nullptr, path, ARRAYSIZE(path)));
        return CheckSelectiveInheritance(path);
    }

    int ProcessShutdown(HWND)
    {
        wchar_t path[MAX_PATH]{};
        if (!GetModuleFileNameW(nullptr, path, ARRAYSIZE(path))) return __LINE__;
        const int worker = CheckThreadShutdown(path, false);
        return worker ? worker : CheckThreadShutdown(path, true);
    }
}
#endif

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command, int)
{
#ifdef BRIDGE_VALIDATION_SUITE
    if (!command || (!std::wcsstr(command, L"--writer ") && !std::wcsstr(command, L"--exit-main-thread ") &&
        !std::wcsstr(command, L"--exit-worker") && !std::wcsstr(command, InspectProcessArgument) &&
        !std::wcsstr(command, CheckInheritedHandlesArgument) && !std::wcsstr(command, CheckChildDirectoryArgument)))
    {
        Validation::Log log(L"FileHandleContracts");
        const Validation::Button choices[] = {
            {L"Full suite incl. child process", [](HWND) { return RunFileContracts(nullptr); }},
            {L"File metadata / EOF / disposition", FileCase<CheckFileInformationUpdates>},
            {L"File timestamps and DOS dates", FileCase<CheckFileTimestamps>},
            {L"Native create and overwrite", FileCase<CheckNativeFileCreation>},
            {L"Overlapped file I/O", FileCase<CheckOverlappedDiskIo>},
            {L"I/O completion ports", FileCase<CheckIoCompletionPorts>},
            {L"Native I/O completion", FileCase<CheckNativeIoCompletion>},
            {L"Native read / write / cancel", FileCase<CheckNativeDiskIo>},
            {L"Byte-range locks", FileCase<CheckByteRangeLocks>},
            {L"Live rename", FileCase<CheckRenameOpenFile>},
            {L"Reopen file and query volume", FileCase<CheckReopenFileAndVolume>},
            {L"CreateFile2 parameters and overlapped I/O", FileCase<CheckCreateFile2>},
            {L"INI profiles and binary values", FileCase<CheckIniProfiles>},
            {L"ANSI copy progress and cancel", FileCase<CheckAnsiFileCopy>},
            {L"File mappings and COW", FileCase<CheckFileMappings>},
            {L"ReplaceFile and backups", FileCase<CheckReplaceFile>},
            {L"Native loader and DLL search", FileCase<CheckNativeLoader>},
            {L"CreateProcess executable search", FileCase<CheckExecutableSearch>},
            {L"Waitable timers", SyncCase<CheckWaitableTimers>},
            {L"Multi-object waits", SyncCase<CheckMultipleWaits>},
            {L"Thread synchronization", SyncCase<CheckThreadSynchronization>},
            {L"Process and thread shutdown", ProcessShutdown},
            {L"Suspended process and thread startup", SuspendedStartup},
            {L"Selective handle inheritance", SelectiveInheritance},
        };
        processLog = &log;
        const auto result = Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"Files, loader and synchronization");
        processLog = nullptr;
        return result == -1 ? 0 : 1;
    }
#else
    (void)instance;
#endif
    return RunFileContracts(command);
}
