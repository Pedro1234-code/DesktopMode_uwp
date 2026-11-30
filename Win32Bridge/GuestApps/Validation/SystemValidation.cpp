#include "Panel.h"
#include <ole2.h>
#include <oleauto.h>
#include <psapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    Validation::Log* registryLog = nullptr;
    constexpr wchar_t RegistryChildArgument[] = L"--registry-child ";
    constexpr DWORD RegistryParentValue = 0x1379ace;
    constexpr DWORD RegistryChildValue = 0x2468bdf;

    int PrivateHeap(HWND)
    {
        struct HeapScope
        {
            HANDLE handle = HeapCreate(0, 0, 0);
            ~HeapScope() { if (handle) HeapDestroy(handle); }
        } heap;
        if (!heap.handle || heap.handle == GetProcessHeap()) return __LINE__;

        HANDLE first = nullptr;
        const DWORD count = GetProcessHeaps(1, &first);
        if (count < 2 || !first) return __LINE__;
        std::vector<HANDLE> heaps(count);
        const DWORD returned = GetProcessHeaps(count, heaps.data());
        if (returned < 2 || std::find(heaps.begin(), heaps.end(), heap.handle) == heaps.end() ||
            std::find(heaps.begin(), heaps.end(), GetProcessHeap()) == heaps.end())
            return __LINE__;

        using NativeAllocate = PVOID (NTAPI*)(PVOID, ULONG, SIZE_T);
        const auto allocate = reinterpret_cast<NativeAllocate>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlAllocateHeap"));
        if (!allocate) return __LINE__;
        auto bytes = static_cast<BYTE*>(allocate(heap.handle, HEAP_ZERO_MEMORY, 16));
        if (!bytes || !std::all_of(bytes, bytes + 16, [](BYTE value) { return value == 0; }))
            return __LINE__;
        bytes[0] = 0x67;
        bytes = static_cast<BYTE*>(HeapReAlloc(heap.handle, HEAP_ZERO_MEMORY, bytes, 48));
        if (!bytes) return __LINE__;
        const SIZE_T size = HeapSize(heap.handle, 0, bytes);
        if (size == static_cast<SIZE_T>(-1) || size < 48 || bytes[0] != 0x67 ||
            !std::all_of(bytes + 16, bytes + 48, [](BYTE value) { return value == 0; }))
            return __LINE__;
        return HeapFree(heap.handle, 0, bytes) ? 0 : __LINE__;
    }

    int Registry(HWND)
    {
        wchar_t path[100]{};
        swprintf_s(path, L"Software\\Win32BridgeValidation-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        HKEY key = nullptr;
        LONG result = RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &key, nullptr);
        registryLog->Write(L"EVENT", L"RegCreateKeyExW", result);
        if (result) return result;
        const DWORD expected = 0x13579bdf;
        result = RegSetValueExW(key, L"Value", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&expected), sizeof(expected));
        registryLog->Write(L"EVENT", L"RegSetValueExW", result);
        RegCloseKey(key);
        if (!result) result = RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &key);
        if (!result)
        {
            DWORD actual = 0, size = sizeof(actual), kind = 0;
            result = RegQueryValueExW(key, L"Value", nullptr, &kind, reinterpret_cast<BYTE*>(&actual), &size);
            if (!result && (actual != expected || size != sizeof(actual) || kind != REG_DWORD)) result = ERROR_INVALID_DATA;
            RegCloseKey(key);
        }
        const LONG cleaned = RegDeleteKeyW(HKEY_CURRENT_USER, path);
        registryLog->Write(L"EVENT", L"RegDeleteKeyW", cleaned);
        return result ? result : cleaned;
    }

    int LegacyRegistry(HWND)
    {
        char path[100]{};
        sprintf_s(path, "Software\\Win32BridgeLegacy-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        struct Cleanup
        {
            const char* path;
            HKEY key = nullptr;
            ~Cleanup()
            {
                if (key) RegCloseKey(key);
                RegDeleteTreeA(HKEY_CURRENT_USER, path);
            }
        } handles{path};
        LONG status = RegCreateKeyA(HKEY_CURRENT_USER, path, &handles.key);
        if (status) return status;

        char empty = 'x';
        LONG bytes = sizeof(empty);
        status = RegQueryValueA(handles.key, nullptr, &empty, &bytes);
        if (status || empty || bytes != sizeof(empty)) return __LINE__;

        constexpr wchar_t value[] = L"Guest registry";
        status = RegSetValueW(handles.key, L"Child", REG_SZ, value, 0);
        if (status) return status;

        HKEY child = nullptr;
        status = RegOpenKeyA(handles.key, "Child", &child);
        if (status) return status;
        char narrow[32]{};
        bytes = sizeof(narrow);
        status = RegQueryValueA(child, nullptr, narrow, &bytes);
        RegCloseKey(child);
        if (status || std::strcmp(narrow, "Guest registry") != 0) return __LINE__;

        wchar_t wide[32]{};
        bytes = sizeof(wide);
        status = RegQueryValueW(handles.key, L"Child", wide, &bytes);
        if (status || bytes != sizeof(value) || std::wcscmp(wide, value) != 0) return __LINE__;
        return RegDeleteKeyExA(handles.key, "Child", KEY_WOW64_64KEY, 0);
    }

    int NativeRegistry(HWND)
    {
        struct UnicodeString { USHORT length, maximumLength; const wchar_t* buffer; };
        struct ObjectAttributes { ULONG length; HANDLE root; UnicodeString* name; ULONG attributes; void* security; void* qos; };
        struct PartialValue { ULONG title, type, length, value; };
        struct ValueEntry { const UnicodeString* name; ULONG length, offset, type; };
        using Create = LONG (NTAPI*)(HANDLE*, REGSAM, const ObjectAttributes*, ULONG, const UnicodeString*, ULONG, ULONG*);
        using Query = LONG (NTAPI*)(HANDLE, const UnicodeString*, ULONG, void*, ULONG, ULONG*);
        using QueryKey = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        using EnumerateKey = LONG (NTAPI*)(HANDLE, ULONG, ULONG, void*, ULONG, ULONG*);
        using QueryValues = LONG (NTAPI*)(HANDLE, ValueEntry*, ULONG, void*, ULONG*, ULONG*);
        using KeyOperation = LONG (NTAPI*)(HANDLE);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return GetLastError();
        const auto create = reinterpret_cast<Create>(GetProcAddress(ntdll, "NtCreateKey"));
        const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "ZwQueryValueKey"));
        const auto queryKey = reinterpret_cast<QueryKey>(GetProcAddress(ntdll, "NtQueryKey"));
        const auto enumerateKey = reinterpret_cast<EnumerateKey>(GetProcAddress(ntdll, "ZwEnumerateKey"));
        const auto queryValues = reinterpret_cast<QueryValues>(GetProcAddress(ntdll, "NtQueryMultipleValueKey"));
        const auto remove = reinterpret_cast<KeyOperation>(GetProcAddress(ntdll, "NtDeleteKey"));
        const auto close = reinterpret_cast<KeyOperation>(GetProcAddress(ntdll, "NtClose"));
        if (!create || !query || !queryKey || !enumerateKey || !queryValues || !remove || !close)
            return ERROR_PROC_NOT_FOUND;

        wchar_t path[100]{};
        swprintf_s(path, L"Software\\Win32BridgeNative-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        struct Cleanup
        {
            const wchar_t* path;
            KeyOperation close;
            HANDLE child = nullptr;
            HKEY root = nullptr;
            ~Cleanup()
            {
                if (child) close(child);
                if (root) RegCloseKey(root);
                RegDeleteTreeW(HKEY_CURRENT_USER, path);
            }
        } handles{path, close};
        const LONG opened = RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0,
            KEY_ALL_ACCESS, nullptr, &handles.root, nullptr);
        if (opened) return opened;

        UnicodeString childName{10, 10, L"Child"};
        const ObjectAttributes attributes{sizeof(ObjectAttributes), handles.root, &childName, 0x40, nullptr, nullptr};
        ULONG disposition = 0;
        const LONG created = create(&handles.child, KEY_QUERY_VALUE | KEY_SET_VALUE | DELETE,
            &attributes, 0, nullptr, 0, &disposition);
        if (created || disposition != REG_CREATED_NEW_KEY) return __LINE__;

        const DWORD expected = 0x6e617469;
        if (RegSetValueExW(reinterpret_cast<HKEY>(handles.child), L"Value", 0, REG_DWORD,
            reinterpret_cast<const BYTE*>(&expected), sizeof(expected))) return __LINE__;
        const UnicodeString valueName{10, 10, L"Value"};
        ULONG needed = 0;
        constexpr ULONG KeyValuePartial = 2;
        if (query(handles.child, &valueName, KeyValuePartial, nullptr, 0, &needed) != static_cast<LONG>(0xc0000023u) ||
            needed != sizeof(PartialValue)) return __LINE__;
        PartialValue result{};
        if (query(handles.child, &valueName, KeyValuePartial, &result, sizeof(result), &needed) ||
            result.type != REG_DWORD || result.length != sizeof(expected) || result.value != expected)
            return __LINE__;

        constexpr ULONG KeyBasic = 0;
        struct BasicKey { LONGLONG lastWrite; ULONG title, nameBytes; wchar_t name[5]; };
        BasicKey basic{};
        if (enumerateKey(handles.root, 0, KeyBasic, &basic, sizeof(basic), &needed) ||
            basic.nameBytes != sizeof(basic.name) || std::wstring_view(basic.name, 5) != L"Child")
            return __LINE__;
        if (enumerateKey(handles.root, 1, KeyBasic, &basic, sizeof(basic), &needed) != static_cast<LONG>(0x8000001au))
            return __LINE__;

        constexpr ULONG KeyFull = 2;
        struct FullKey
        {
            LONGLONG lastWrite;
            ULONG title, classOffset, classBytes, subKeys, maxSubKeyName, maxClass, values, maxValueName, maxValueData;
        };
        FullKey full{};
        if (queryKey(handles.child, KeyFull, &full, sizeof(full), &needed) ||
            full.subKeys != 0 || full.values != 1 || full.maxValueName != 10 || full.maxValueData != sizeof(expected))
            return __LINE__;

        constexpr ULONG KeyName = 3;
        struct NameKey { ULONG nameBytes; wchar_t name[256]; };
        NameKey name{};
        if (queryKey(handles.child, KeyName, &name, sizeof(name), &needed) ||
            name.nameBytes < sizeof(basic.name) || name.nameBytes > sizeof(name.name) ||
            std::wstring_view(name.name, name.nameBytes / sizeof(wchar_t)).substr(
                name.nameBytes / sizeof(wchar_t) - 5) != L"Child") return __LINE__;

        const auto child = reinterpret_cast<HKEY>(handles.child);
        wchar_t labelName[] = L"Label";
        constexpr wchar_t label[] = L"bridge";
        if (RegSetValueExW(child, labelName, 0, REG_SZ, reinterpret_cast<const BYTE*>(label), sizeof(label)))
            return __LINE__;
        const UnicodeString labelString{10, 10, labelName};
        ValueEntry nativeEntries[] = {{&valueName}, {&labelString}};
        ULONG capacity = 0;
        const LONG probe = queryValues(handles.child, nativeEntries, ARRAYSIZE(nativeEntries), nullptr, &capacity, &needed);
        if ((probe != static_cast<LONG>(0x80000005u) && probe != static_cast<LONG>(0xc0000023u)) ||
            needed < sizeof(expected) + sizeof(label)) return __LINE__;
        alignas(8) BYTE packed[64]{};
        capacity = sizeof(packed);
        if (queryValues(handles.child, nativeEntries, ARRAYSIZE(nativeEntries), packed, &capacity, &needed) ||
            nativeEntries[0].type != REG_DWORD || nativeEntries[0].length != sizeof(expected) ||
            nativeEntries[1].type != REG_SZ || nativeEntries[1].length != sizeof(label) ||
            nativeEntries[0].offset > sizeof(packed) - sizeof(expected) ||
            nativeEntries[1].offset > sizeof(packed) - sizeof(label) ||
            memcmp(packed + nativeEntries[0].offset, &expected, sizeof(expected)) ||
            memcmp(packed + nativeEntries[1].offset, label, sizeof(label))) return __LINE__;

        char valueAnsi[] = "Value";
        char labelAnsi[] = "Label";
        VALENTA entries[] = {{valueAnsi}, {labelAnsi}};
        DWORD bytes = 0;
        if (RegQueryMultipleValuesA(child, entries, ARRAYSIZE(entries), nullptr, &bytes) != ERROR_MORE_DATA ||
            bytes < sizeof(expected) + sizeof("bridge") || bytes > sizeof(packed)) return __LINE__;
        const auto packedBase = reinterpret_cast<ULONG_PTR>(packed);
        if (RegQueryMultipleValuesA(child, entries, ARRAYSIZE(entries), reinterpret_cast<char*>(packed), &bytes) ||
            entries[0].ve_type != REG_DWORD || entries[0].ve_valuelen != sizeof(expected) ||
            entries[1].ve_type != REG_SZ || entries[1].ve_valuelen != sizeof("bridge") ||
            entries[0].ve_valueptr < packedBase ||
            entries[0].ve_valueptr - packedBase > sizeof(packed) - sizeof(expected) ||
            entries[1].ve_valueptr < packedBase ||
            entries[1].ve_valueptr - packedBase > sizeof(packed) - sizeof("bridge") ||
            memcmp(reinterpret_cast<const void*>(entries[0].ve_valueptr), &expected, sizeof(expected)) ||
            memcmp(reinterpret_cast<const void*>(entries[1].ve_valueptr), "bridge", sizeof("bridge"))) return __LINE__;

        if (remove(handles.child) || close(handles.child)) return __LINE__;
        handles.child = nullptr;
        return 0;
    }

    int Automation(HWND)
    {
        VARIANT original{}, copy{};
        VariantInit(&original);
        VariantInit(&copy);
        original.vt = VT_BSTR;
        constexpr wchar_t value[] = {L'A', 0, L'Z'};
        original.bstrVal = SysAllocStringLen(value, ARRAYSIZE(value));
        if (!original.bstrVal) return E_OUTOFMEMORY;
        const HRESULT copied = VariantCopy(&copy, &original);
        const bool equal = SUCCEEDED(copied) && copy.vt == VT_BSTR &&
            SysStringLen(copy.bstrVal) == ARRAYSIZE(value) && copy.bstrVal[2] == L'Z';
        VariantClear(&copy);
        VariantClear(&original);
        return equal ? 0 : E_FAIL;
    }

    int Stream(HWND)
    {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(init)) return init;
        IStream* stream = SHCreateMemStream(nullptr, 0);
        HRESULT result = E_NOINTERFACE;
        if (stream)
        {
            result = S_OK;
            const char expected[] = "Win32 stream";
            char actual[sizeof(expected)]{};
            ULONG count = 0;
            LARGE_INTEGER origin{};
            if (FAILED(stream->Write(expected, sizeof(expected), &count)) || count != sizeof(expected) ||
                FAILED(stream->Seek(origin, STREAM_SEEK_SET, nullptr)) ||
                FAILED(stream->Read(actual, sizeof(actual), &count)) || count != sizeof(actual) ||
                std::memcmp(expected, actual, sizeof(actual)) != 0) result = E_FAIL;
            stream->Release();
        }
        CoUninitialize();
        return FAILED(result) ? result : 0;
    }

    int VirtualMemory(HWND)
    {
        auto bytes = static_cast<BYTE*>(VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!bytes) return GetLastError();
        bytes[4096] = 19;
        DWORD prior = 0;
        MEMORY_BASIC_INFORMATION info{};
        const bool correct = VirtualProtect(bytes + 4096, 4096, PAGE_READONLY, &prior) &&
            VirtualQuery(bytes + 4096, &info, sizeof(info)) == sizeof(info) &&
            prior == PAGE_READWRITE && info.Protect == PAGE_READONLY && bytes[4096] == 19;
        const bool released = VirtualFree(bytes, 0, MEM_RELEASE);
        return correct && released ? 0 : __LINE__;
    }

    int Environment(HWND)
    {
        const wchar_t name[] = L"WIN32BRIDGE_VALIDATION_SESSION";
        wchar_t before[512]{}, expanded[32]{};
        SetLastError(ERROR_SUCCESS);
        const DWORD count = GetEnvironmentVariableW(name, before, ARRAYSIZE(before));
        const bool exists = count || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        if (count >= ARRAYSIZE(before)) return Validation::Skip;
        if (!SetEnvironmentVariableW(name, L"ok")) return GetLastError();
        const DWORD size = ExpandEnvironmentStringsW(L"test:%WIN32BRIDGE_VALIDATION_SESSION%", expanded, ARRAYSIZE(expanded));
        const BOOL restored = SetEnvironmentVariableW(name, exists ? before : nullptr);
        return restored && size == 8 && std::wcscmp(expanded, L"test:ok") == 0 ? 0 : __LINE__;
    }

    int AnsiSystemPaths(HWND)
    {
        char system[MAX_PATH]{}, windows[MAX_PATH]{}, sharedWindows[MAX_PATH]{};
        const UINT systemLength = GetSystemDirectoryA(system, ARRAYSIZE(system));
        if (!systemLength || systemLength >= ARRAYSIZE(system) ||
            GetSystemDirectoryA(nullptr, 0) != systemLength + 1)
            return __LINE__;
        if (!GetWindowsDirectoryA(windows, ARRAYSIZE(windows)) ||
            !GetSystemWindowsDirectoryA(sharedWindows, ARRAYSIZE(sharedWindows)) ||
            std::strcmp(windows, sharedWindows) != 0)
            return __LINE__;
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        if (!GetFileAttributesExA(system, GetFileExInfoStandard, &attributes) ||
            !(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return __LINE__;

        char temp[MAX_PATH]{};
        const DWORD tempLength = GetTempPathA(ARRAYSIZE(temp), temp);
        if (!tempLength || tempLength >= ARRAYSIZE(temp) ||
            GetTempPathA(0, nullptr) != tempLength + 1 || temp[tempLength - 1] != '\\')
            return __LINE__;

        char drives[MAX_PATH]{};
        const DWORD length = GetLogicalDriveStringsA(ARRAYSIZE(drives), drives);
        if (length < 4 || length >= ARRAYSIZE(drives) || drives[length - 1] || drives[length] ||
            GetLogicalDriveStringsA(0, nullptr) != length + 1)
            return __LINE__;
        const char root[] = {system[0], ':', '\\', '\0'};
        ULARGE_INTEGER available{}, total{}, freeBytes{};
        DWORD sectors = 0, bytes = 0, freeClusters = 0, totalClusters = 0;
        return GetDriveTypeA(root) == DRIVE_FIXED &&
            GetDiskFreeSpaceExA(root, &available, &total, &freeBytes) &&
            GetDiskFreeSpaceA(root, &sectors, &bytes, &freeClusters, &totalClusters) &&
            sectors && bytes && totalClusters ? 0 : __LINE__;
    }

    int AnsiPathMetadata(HWND)
    {
        char path[MAX_PATH]{}, *filePart = nullptr;
        const DWORD pathLength = GetFullPathNameA("metadata-check.txt", ARRAYSIZE(path), path, &filePart);
        if (!pathLength || pathLength >= ARRAYSIZE(path) || !filePart ||
            std::strcmp(filePart, "metadata-check.txt") != 0 ||
            GetFullPathNameA("metadata-check.txt", 0, nullptr, nullptr) != pathLength + 1)
            return __LINE__;

        char module[MAX_PATH]{};
        const DWORD moduleLength = GetModuleFileNameA(nullptr, module, ARRAYSIZE(module));
        if (!moduleLength || moduleLength >= ARRAYSIZE(module)) return __LINE__;
        const HANDLE file = CreateFileA(module, FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        const DWORD finalLength = GetFinalPathNameByHandleA(file, path, ARRAYSIZE(path), 0);
        const DWORD needed = GetFinalPathNameByHandleA(file, nullptr, 0, 0);
        CloseHandle(file);
        if (!finalLength || finalLength >= ARRAYSIZE(path) || needed != finalLength + 1)
            return __LINE__;

        char root[] = {module[0], ':', '\\', '\0'};
        char volume[MAX_PATH]{}, fileSystem[MAX_PATH]{};
        DWORD serial = 0, maxComponent = 0, flags = 0;
        return GetVolumeInformationA(root, volume, ARRAYSIZE(volume), &serial, &maxComponent,
            &flags, fileSystem, ARRAYSIZE(fileSystem)) && fileSystem[0] && maxComponent ? 0 : __LINE__;
    }

    int ComputerIdentity(HWND)
    {
        char name[256]{}, netBios[256]{};
        DWORD required = 0;
        if (GetComputerNameExA(ComputerNameNetBIOS, nullptr, &required) ||
            GetLastError() != ERROR_MORE_DATA || !required) return __LINE__;
        DWORD size = ARRAYSIZE(name), basicSize = ARRAYSIZE(netBios);
        if (!GetComputerNameExA(ComputerNameNetBIOS, name, &size) ||
            !GetComputerNameA(netBios, &basicSize) ||
            size + 1 != required || basicSize != size || std::strcmp(name, netBios) != 0)
            return __LINE__;
        return 0;
    }

    int DosPathResolution(HWND)
    {
        wchar_t original[MAX_PATH]{}, windows[MAX_PATH]{}, path[MAX_PATH]{};
        const DWORD originalLength = GetCurrentDirectoryW(ARRAYSIZE(original), original);
        const UINT windowsLength = GetWindowsDirectoryW(windows, ARRAYSIZE(windows));
        if (!originalLength || originalLength >= ARRAYSIZE(original) ||
            !windowsLength || windowsLength >= ARRAYSIZE(windows))
            return __LINE__;
        if (!SetCurrentDirectoryW(windows)) return GetLastError();

        const std::wstring expected = std::wstring(windows) + L"\\validation.txt";
        const std::wstring relativeToDrive = std::wstring(windows, 2) + L"validation.txt";
        wchar_t* part = nullptr;
        const auto length = GetFullPathNameW(L".\\subdir\\..\\validation.txt", ARRAYSIZE(path), path, &part);
        const bool relative = length == expected.size() && path == expected &&
            part && std::wcscmp(part, L"validation.txt") == 0;
        const bool driveRelative = GetFullPathNameW(relativeToDrive.c_str(), ARRAYSIZE(path),
            path, nullptr) == expected.size() && path == expected;
        const std::wstring rooted = std::wstring(windows, 2) + L"\\validation.txt";
        const bool rootRelative = GetFullPathNameW(L"\\subdir\\..\\validation.txt", ARRAYSIZE(path),
            path, nullptr) == rooted.size() && path == rooted;

        using RtlFullPath = ULONG (NTAPI*)(PCWSTR, ULONG, PWSTR, PWSTR*);
        using RtlPathType = ULONG (NTAPI*)(PCWSTR);
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto fullPath = reinterpret_cast<RtlFullPath>(GetProcAddress(ntdll, "RtlGetFullPathName_U"));
        const auto pathType = reinterpret_cast<RtlPathType>(GetProcAddress(ntdll, "RtlDetermineDosPathNameType_U"));
        const bool native = fullPath && pathType && pathType(relativeToDrive.c_str()) == 3 &&
            pathType(L"\\\\server\\share") == 1 && pathType(L"\\\\?\\C:\\file") == 6 &&
            fullPath(relativeToDrive.c_str(), sizeof(path), path, nullptr) == expected.size() * sizeof(wchar_t) &&
            path == expected;
        const BOOL restored = SetCurrentDirectoryW(original);
        return restored && relative && driveRelative && rootRelative && native ? 0 : __LINE__;
    }

    struct WaitCallbackState
    {
        HANDLE done;
        volatile LONG result = static_cast<LONG>(WAIT_FAILED);
    };

    void CALLBACK RecordWait(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT result)
    {
        const auto state = static_cast<WaitCallbackState*>(context);
        InterlockedExchange(&state->result, static_cast<LONG>(result));
        SetEvent(state->done);
    }

    int ThreadpoolWait(HWND)
    {
        WaitCallbackState state{};
        struct Cleanup
        {
            HANDLE target = nullptr;
            HANDLE done = nullptr;
            PTP_WAIT wait = nullptr;
            ~Cleanup()
            {
                if (wait)
                {
                    SetThreadpoolWait(wait, nullptr, nullptr);
                    WaitForThreadpoolWaitCallbacks(wait, TRUE);
                    CloseThreadpoolWait(wait);
                }
                if (done) CloseHandle(done);
                if (target) CloseHandle(target);
            }
        } handles;
        handles.target = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.done = handles.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.target || !handles.done) return GetLastError();
        handles.wait = CreateThreadpoolWait(&RecordWait, &state, nullptr);
        if (!handles.wait) return GetLastError();

        SetThreadpoolWait(handles.wait, handles.target, nullptr);
        if (!SetEvent(handles.target) || WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0 ||
            state.result != WAIT_OBJECT_0 || WaitForSingleObject(handles.target, 0) != WAIT_TIMEOUT)
            return __LINE__;

        ULARGE_INTEGER ticks{};
        ticks.QuadPart = static_cast<ULONGLONG>(-100000ll);
        FILETIME timeout{ticks.LowPart, ticks.HighPart};
        SetThreadpoolWait(handles.wait, handles.target, &timeout);
        if (WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0 || state.result != WAIT_TIMEOUT)
            return __LINE__;

        SetThreadpoolWait(handles.wait, handles.target, nullptr);
        SetThreadpoolWait(handles.wait, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(handles.wait, TRUE);
        if (!SetEvent(handles.target) || WaitForSingleObject(handles.done, 25) != WAIT_TIMEOUT)
            return __LINE__;
        return WaitForSingleObject(handles.target, 0) == WAIT_OBJECT_0 ? 0 : __LINE__;
    }

    void CALLBACK CountThreadpoolWork(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK)
    {
        InterlockedIncrement(static_cast<volatile LONG*>(context));
    }

    DWORD WINAPI SignalThreadpoolWork(void* context)
    {
        const auto done = static_cast<HANDLE>(context);
        const BOOL signaled = SetEvent(done);
        const DWORD result = signaled ? ERROR_SUCCESS : GetLastError();
        CloseHandle(done);
        return result;
    }

    void CALLBACK SignalSimpleThreadpoolWork(PTP_CALLBACK_INSTANCE, void* context)
    {
        SignalThreadpoolWork(context);
    }

    int ThreadpoolWork(HWND)
    {
        volatile LONG calls = 0;
        const PTP_WORK work = CreateThreadpoolWork(&CountThreadpoolWork, const_cast<LONG*>(&calls), nullptr);
        if (!work) return GetLastError();
        for (int index = 0; index < 3; ++index) SubmitThreadpoolWork(work);
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        const LONG firstBatch = InterlockedCompareExchange(&calls, 0, 0);
        SubmitThreadpoolWork(work);
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
        if (firstBatch != 3 || calls != 4) return __LINE__;

        for (const bool simple : {false, true})
        {
            const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!done) return GetLastError();
            HANDLE callbackHandle = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), done, GetCurrentProcess(),
                &callbackHandle, 0, FALSE, DUPLICATE_SAME_ACCESS))
            {
                const DWORD error = GetLastError();
                CloseHandle(done);
                return error;
            }
            const BOOL submitted = simple
                ? TrySubmitThreadpoolCallback(&SignalSimpleThreadpoolWork, callbackHandle, nullptr)
                : QueueUserWorkItem(&SignalThreadpoolWork, callbackHandle, WT_EXECUTEDEFAULT);
            const DWORD result = submitted ? WaitForSingleObject(done, 5000) : GetLastError();
            if (!submitted) CloseHandle(callbackHandle);
            CloseHandle(done);
            if (!submitted) return result;
            if (result != WAIT_OBJECT_0) return __LINE__;
        }
        return 0;
    }

    void CALLBACK SignalThreadpoolTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER)
    {
        SetEvent(static_cast<HANDLE>(context));
    }

    int ThreadpoolTimer(HWND)
    {
        struct Cleanup
        {
            HANDLE done = nullptr;
            PTP_TIMER timer = nullptr;
            ~Cleanup()
            {
                if (timer)
                {
                    SetThreadpoolTimer(timer, nullptr, 0, 0);
                    WaitForThreadpoolTimerCallbacks(timer, TRUE);
                    CloseThreadpoolTimer(timer);
                }
                if (done) CloseHandle(done);
            }
        } handles;
        handles.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.done) return GetLastError();
        handles.timer = CreateThreadpoolTimer(&SignalThreadpoolTimer, handles.done, nullptr);
        if (!handles.timer) return GetLastError();
        if (IsThreadpoolTimerSet(handles.timer)) return __LINE__;

        LARGE_INTEGER delay{};
        delay.QuadPart = -100000;
        FILETIME due{delay.LowPart, static_cast<DWORD>(delay.HighPart)};
        SetThreadpoolTimer(handles.timer, &due, 0, 0);
        if (!IsThreadpoolTimerSet(handles.timer) || WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0)
            return __LINE__;
        WaitForThreadpoolTimerCallbacks(handles.timer, FALSE);
        if (!IsThreadpoolTimerSet(handles.timer) || WaitForSingleObject(handles.done, 30) != WAIT_TIMEOUT)
            return __LINE__;

        SetThreadpoolTimer(handles.timer, &due, 25, 0);
        if (WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0) return __LINE__;
        WaitForThreadpoolTimerCallbacks(handles.timer, TRUE);
        if (WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0) return __LINE__;
        SetThreadpoolTimer(handles.timer, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(handles.timer, TRUE);
        if (!ResetEvent(handles.done) || IsThreadpoolTimerSet(handles.timer)) return __LINE__;
        return WaitForSingleObject(handles.done, 100) == WAIT_TIMEOUT ? 0 : __LINE__;
    }

    struct RegisteredWaitState
    {
        HANDLE called;
        HANDLE release;
        volatile LONG timedOut = -1;
    };

    void CALLBACK RecordRegisteredWait(void* context, BOOLEAN timedOut)
    {
        const auto state = static_cast<RegisteredWaitState*>(context);
        InterlockedExchange(&state->timedOut, timedOut);
        SetEvent(state->called);
        WaitForSingleObject(state->release, INFINITE);
    }

    int RegisteredWait(HWND)
    {
        struct Cleanup
        {
            HANDLE target = nullptr, called = nullptr, release = nullptr, completion = nullptr, wait = nullptr;
            ~Cleanup()
            {
                if (release) SetEvent(release);
                if (wait) UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
                for (HANDLE handle : {target, called, release, completion})
                    if (handle) CloseHandle(handle);
            }
        };
        RegisteredWaitState state{};
        Cleanup handles;
        handles.target = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.called = handles.called = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.release = handles.release = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        handles.completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.target || !handles.called || !handles.release || !handles.completion) return __LINE__;
        if (!RegisterWaitForSingleObject(&handles.wait, handles.target,
            &RecordRegisteredWait, &state, INFINITE, WT_EXECUTEDEFAULT)) return __LINE__;
        for (int index = 0; index < 2; ++index)
            if (!SetEvent(handles.target) || WaitForSingleObject(handles.called, 5000) != WAIT_OBJECT_0 ||
                state.timedOut != FALSE) return __LINE__;

        if (!ResetEvent(handles.release) || !SetEvent(handles.target) ||
            WaitForSingleObject(handles.called, 5000) != WAIT_OBJECT_0) return __LINE__;
        if (!UnregisterWaitEx(handles.wait, handles.completion) && GetLastError() != ERROR_IO_PENDING)
            return __LINE__;
        handles.wait = nullptr;
        const bool drainedEarly = WaitForSingleObject(handles.completion, 0) != WAIT_TIMEOUT;
        SetEvent(handles.release);
        if (WaitForSingleObject(handles.completion, 5000) != WAIT_OBJECT_0 || drainedEarly) return __LINE__;

        if (!RegisterWaitForSingleObject(&handles.wait, handles.target,
            &RecordRegisteredWait, &state, 5, WT_EXECUTEONLYONCE) ||
            WaitForSingleObject(handles.called, 5000) != WAIT_OBJECT_0 || state.timedOut != TRUE ||
            !SetEvent(handles.target) || WaitForSingleObject(handles.called, 25) != WAIT_TIMEOUT)
            return __LINE__;
        return 0;
    }

    int ProcessDiagnostics(HWND)
    {
        std::vector<DWORD> ids(1024);
        DWORD bytes = 0;
        for (;;)
        {
            const DWORD capacity = static_cast<DWORD>(ids.size() * sizeof(DWORD));
            if (!EnumProcesses(ids.data(), capacity, &bytes) || bytes > capacity || bytes % sizeof(DWORD))
                return __LINE__;
            if (bytes < capacity) break;
            if (ids.size() >= 65536) return __LINE__;
            ids.resize(ids.size() * 2);
        }
        const auto end = ids.begin() + bytes / sizeof(DWORD);
        if (std::find(ids.begin(), end, GetCurrentProcessId()) == end) return __LINE__;

        wchar_t image[MAX_PATH]{}, query[MAX_PATH]{};
        DWORD size = ARRAYSIZE(query);
        const DWORD written = GetProcessImageFileNameW(GetCurrentProcess(), image, ARRAYSIZE(image));
        if (!written || !QueryFullProcessImageNameW(GetCurrentProcess(), PROCESS_NAME_NATIVE, query, &size) ||
            written != size || std::wcscmp(image, query) != 0) return __LINE__;

        FILETIME processStart{}, threadStart{}, threadAgain{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &processStart, &exited, &kernel, &user) ||
            !GetThreadTimes(GetCurrentThread(), &threadStart, &exited, &kernel, &user) ||
            !GetThreadTimes(GetCurrentThread(), &threadAgain, &exited, &kernel, &user) ||
            CompareFileTime(&threadStart, &threadAgain) != 0 ||
            CompareFileTime(&threadStart, &processStart) < 0)
            return __LINE__;
        return 0;
    }

    int RegistryChild(const wchar_t* arguments)
    {
        wchar_t* suffix = nullptr;
        const auto foreign = reinterpret_cast<HKEY>(static_cast<ULONG_PTR>(std::wcstoull(arguments, &suffix, 10)));
        if (!foreign || !suffix || *suffix != L' ') return __LINE__;
        const auto path = suffix + 1;
        DWORD value = 0, size = sizeof(value);
        if (RegQueryValueExW(foreign, L"Ready", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &size)
            != ERROR_INVALID_HANDLE) return __LINE__;
        size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, path, L"Ready", RRF_RT_REG_DWORD, nullptr, &value, &size) ||
            value != RegistryParentValue) return __LINE__;
        return RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Reply", REG_DWORD,
            &RegistryChildValue, sizeof(RegistryChildValue));
    }

    int RegistryAcrossProcesses(HWND)
    {
        const std::wstring path = L"Software\\Win32Bridge-registry-share-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        struct Cleanup
        {
            const std::wstring& path;
            HKEY user = nullptr;
            HKEY key = nullptr;
            HANDLE event = nullptr;
            HANDLE child = nullptr;
            ~Cleanup()
            {
                if (child) CloseHandle(child);
                if (key) RegCloseKey(key);
                if (user) RegCloseKey(user);
                if (event) CloseHandle(event);
                RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            }
        } handles{path};

        if (RegOpenCurrentUser(KEY_READ, &handles.user) ||
            RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
                KEY_READ | KEY_WRITE, nullptr, &handles.key, nullptr) ||
            RegSetValueExW(handles.key, L"Ready", 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&RegistryParentValue), sizeof(RegistryParentValue))) return __LINE__;
        const HKEY duplicate = SHRegDuplicateHKey(handles.key);
        if (!duplicate || RegCloseKey(duplicate)) return __LINE__;
        handles.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.event || RegNotifyChangeKeyValue(handles.key, FALSE,
            REG_NOTIFY_CHANGE_LAST_SET, handles.event, TRUE)) return __LINE__;

        wchar_t image[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
        if (!length || length >= ARRAYSIZE(image)) return __LINE__;
        std::wstring command = L"\"" + std::wstring(image) + L"\" " + RegistryChildArgument +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(handles.key)) + L" " + path;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(image, &command[0], nullptr, nullptr, FALSE, 0,
            nullptr, nullptr, &startup, &process)) return GetLastError();
        CloseHandle(process.hThread);
        handles.child = process.hProcess;
        if (WaitForSingleObject(handles.child, 15000) != WAIT_OBJECT_0) return __LINE__;
        DWORD childCode = 0;
        if (!GetExitCodeProcess(handles.child, &childCode)) return GetLastError();
        if (childCode) return static_cast<int>(childCode);
        FILETIME starts{}, ends{}, kernel{}, user{};
        if (!GetProcessTimes(handles.child, &starts, &ends, &kernel, &user) ||
            (!ends.dwLowDateTime && !ends.dwHighDateTime) || CompareFileTime(&starts, &ends) > 0)
            return __LINE__;
        DWORD value = 0, size = sizeof(value);
        return WaitForSingleObject(handles.event, 0) == WAIT_OBJECT_0 &&
            !RegGetValueW(handles.user, path.c_str(), L"Reply", RRF_RT_REG_DWORD,
                nullptr, &value, &size) && value == RegistryChildValue ? 0 : __LINE__;
    }

    int RegistryNotifications(HWND)
    {
        const std::wstring path = L"Software\\Win32Bridge-notify-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        struct Cleanup
        {
            const std::wstring& path;
            HKEY root = nullptr;
            HKEY subtree = nullptr;
            HANDLE event = nullptr;
            ~Cleanup()
            {
                if (subtree) RegCloseKey(subtree);
                if (root) RegCloseKey(root);
                if (event) CloseHandle(event);
                RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            }
        } handles{path};
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
            KEY_READ | KEY_WRITE, nullptr, &handles.root, nullptr)) return __LINE__;
        handles.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.event) return GetLastError();
        if (RegNotifyChangeKeyValue(handles.root, FALSE, REG_NOTIFY_CHANGE_LAST_SET,
            handles.event, TRUE)) return __LINE__;

        const DWORD value = 7;
        if (RegSetKeyValueW(handles.root, L"Child", L"Value", REG_DWORD, &value, sizeof(value)) ||
            WaitForSingleObject(handles.event, 0) != WAIT_TIMEOUT ||
            RegSetKeyValueW(handles.root, nullptr, L"Value", REG_DWORD, &value, sizeof(value)) ||
            WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0) return __LINE__;
        if (RegDeleteKeyValueW(handles.root, nullptr, L"Value") ||
            WaitForSingleObject(handles.event, 0) != WAIT_TIMEOUT) return __LINE__;

        if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_NOTIFY, &handles.subtree) ||
            RegNotifyChangeKeyValue(handles.subtree, TRUE, REG_NOTIFY_CHANGE_LAST_SET,
                handles.event, TRUE) ||
            RegDeleteKeyValueW(handles.root, L"Child", L"Value") ||
            WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0) return __LINE__;
        if (RegNotifyChangeKeyValue(handles.subtree, TRUE, REG_NOTIFY_CHANGE_LAST_SET,
            handles.event, TRUE) || RegCloseKey(handles.subtree)) return __LINE__;
        handles.subtree = nullptr;
        return WaitForSingleObject(handles.event, 1000) == WAIT_OBJECT_0 ? 0 : __LINE__;
    }

    int ShellRegistryValues(HWND)
    {
        const std::string root = "Software\\Win32Bridge-shell-reg-" +
            std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
        struct Cleanup
        {
            const std::string& key;
            HKEY opened = nullptr;
            ~Cleanup()
            {
                if (opened) RegCloseKey(opened);
                SHDeleteKeyA(HKEY_CURRENT_USER, key.c_str());
            }
        } cleanup{root};
        const std::string child = root + "\\Child";
        const char path[] = "%SystemRoot%\\Config";
        if (SHSetValueA(HKEY_CURRENT_USER, child.c_str(), "Path", REG_EXPAND_SZ, path, sizeof(path)))
            return __LINE__;
        if (RegOpenKeyExA(HKEY_CURRENT_USER, child.c_str(), 0, KEY_QUERY_VALUE, &cleanup.opened))
            return __LINE__;

        DWORD type = 0, size = 0;
        if (SHRegGetValueA(cleanup.opened, nullptr, "Path", SRRF_RT_REG_EXPAND_SZ | SRRF_NOEXPAND,
            &type, nullptr, &size) || type != REG_EXPAND_SZ || size != sizeof(path)) return __LINE__;
        char expected[MAX_PATH]{}, expanded[MAX_PATH]{};
        const auto expectedSize = ExpandEnvironmentStringsA(path, expected, ARRAYSIZE(expected));
        size = sizeof(expanded);
        if (!expectedSize || expectedSize > ARRAYSIZE(expected) ||
            SHQueryValueExA(cleanup.opened, "Path", nullptr, &type, expanded, &size) ||
            type != REG_SZ || size != expectedSize || std::strcmp(expanded, expected) != 0)
            return __LINE__;
        char small[] = {'x', 'x'};
        size = sizeof(small);
        if (RegGetValueA(cleanup.opened, nullptr, "Path", RRF_RT_REG_SZ | RRF_ZEROONFAILURE,
            nullptr, small, &size) != ERROR_MORE_DATA || size != expectedSize || small[0] || small[1])
            return __LINE__;
        if (SHDeleteKeyA(HKEY_CURRENT_USER, root.c_str())) return __LINE__;
        return RegGetValueA(cleanup.opened, nullptr, "Path", RRF_RT_ANY, nullptr, nullptr, nullptr)
            == ERROR_KEY_DELETED ? 0 : __LINE__;
    }

    int ShellStrings(HWND)
    {
        char value[] = "  settings=42  ";
        if (!StrTrimA(value, " ") || std::strcmp(value, "settings=42") != 0 ||
            StrChrA(value, '=') != value + 8 || StrStrIA(value, "TINGS") != value + 3)
            return __LINE__;
        int parsed = -1;
        if (!StrToIntExA(value + 9, STIF_DEFAULT, &parsed) || parsed != 42 ||
            !StrToIntExW(L"4294967319", STIF_DEFAULT, &parsed) || parsed != 23 ||
            StrToIntExW(L"+ 9", STIF_DEFAULT, &parsed) || parsed != 23)
            return __LINE__;
        LONGLONG wide = 0;
        if (!StrToInt64ExW(L"-0x200000004suffix", STIF_SUPPORT_HEX, &wide) || wide != 0x200000004ll ||
            StrCmpLogicalW(L"file2", L"file10") >= 0 || StrCmpNIW(L"Open", L"oPeNing", 4) != 0)
            return __LINE__;

        wchar_t combined[8] = L"file";
        if (StrCatBuffW(combined, L"12345", ARRAYSIZE(combined)) != combined ||
            std::wcscmp(combined, L"file123") != 0) return __LINE__;
        auto local = StrDupW(combined);
        if (!local) return __LINE__;
        const bool copyIsValid = std::wcscmp(local, combined) == 0;
        const auto localFailure = LocalFree(local);
        if (!copyIsValid || localFailure) return __LINE__;
        LPWSTR task = nullptr;
        if (FAILED(SHStrDupA("settings", &task)) || !task) return __LINE__;
        const bool valid = std::wcscmp(task, L"settings") == 0;
        CoTaskMemFree(task);
        return valid ? 0 : __LINE__;
    }

    int ShellPaths(HWND)
    {
        char path[MAX_PATH]{};
        if (PathCombineA(path, "C:\\tool", "data\\..\\config") != path ||
            std::strcmp(path, "C:\\tool\\config") != 0) return __LINE__;
        if (!PathAddExtensionA(path, ".ini") || PathFindExtensionA(path) != path + 14 ||
            std::strcmp(PathFindFileNameA(path), "config.ini") != 0) return __LINE__;
        PathStripPathA(path);
        PathRemoveExtensionA(path);
        if (std::strcmp(path, "config") != 0 || !PathRemoveFileSpecA(path) || *path)
            return __LINE__;

        wchar_t root[MAX_PATH] = L"\\\\server\\share\\dir";
        const auto suffix = PathSkipRootW(root);
        if (!suffix || std::wcscmp(suffix, L"dir") != 0 || !PathStripToRootW(root) ||
            std::wcscmp(root, L"\\\\server\\share") != 0 || !PathIsRootW(root))
            return __LINE__;
        wchar_t command[] = L"\"C:\\Program Files\\app.exe\" /test";
        const auto args = PathGetArgsW(command);
        if (!args || std::wcscmp(args, L"/test") != 0) return __LINE__;
        PathRemoveArgsW(command);
        PathUnquoteSpacesW(command);
        return std::wcscmp(command, L"C:\\Program Files\\app.exe") == 0 && !PathIsRelativeW(L"\\file")
            ? 0 : __LINE__;
    }

    int AnsiFileEnumeration(HWND)
    {
        char temp[MAX_PATH]{};
        const DWORD length = GetTempPathA(ARRAYSIZE(temp), temp);
        if (!length || length >= ARRAYSIZE(temp)) return __LINE__;
        const std::string directory = std::string(temp) + "bridge-find-" +
            std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
        wchar_t widePath[MAX_PATH]{};
        if (!MultiByteToWideChar(CP_ACP, 0, directory.c_str(), -1, widePath, ARRAYSIZE(widePath)))
            return GetLastError();
        const std::wstring wideDirectory(widePath);
        if (!CreateDirectoryW(wideDirectory.c_str(), nullptr)) return GetLastError();
        const bool emptyDirectory = PathIsDirectoryA(directory.c_str()) &&
            PathIsDirectoryEmptyW(wideDirectory.c_str());

        const std::string names[] = {"abc", "abcd", "abc.txt", "abc.tx"};
        bool created = true;
        for (const auto& name : names)
        {
            const std::string path = directory + "\\" + name;
            const auto file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
            if (file == INVALID_HANDLE_VALUE) { created = false; break; }
            CloseHandle(file);
        }

        WIN32_FIND_DATAA data{};
        bool exact = false, pattern = false;
        const bool nonemptyDirectory = created && !PathIsDirectoryEmptyA(directory.c_str());
        if (created)
        {
            const auto file = FindFirstFileA((directory + "\\abc.txt").c_str(), &data);
            if (file != INVALID_HANDLE_VALUE)
            {
                const BOOL closed = FindClose(file);
                exact = closed && std::strcmp(data.cFileName, "abc.txt") == 0;
            }
            const auto search = FindFirstFileExA((directory + "\\abc.???").c_str(), FindExInfoBasic,
                &data, FindExSearchLimitToDirectories, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (search != INVALID_HANDLE_VALUE)
            {
                unsigned found = 0;
                bool valid = true;
                do
                {
                    unsigned bit = 0;
                    if (std::strcmp(data.cFileName, "abc") == 0) bit = 1;
                    else if (std::strcmp(data.cFileName, "abc.tx") == 0) bit = 2;
                    else if (std::strcmp(data.cFileName, "abc.txt") == 0) bit = 4;
                    valid = valid && bit && !(found & bit) && !data.cAlternateFileName[0];
                    found |= bit;
                } while (FindNextFileA(search, &data));
                const DWORD error = GetLastError();
                const BOOL closed = FindClose(search);
                pattern = valid && found == 7 && error == ERROR_NO_MORE_FILES && closed;
            }
        }

        for (const auto& name : names)
            DeleteFileW((wideDirectory + L"\\" + std::wstring(name.begin(), name.end())).c_str());
        const BOOL removed = RemoveDirectoryW(wideDirectory.c_str());
        return removed && exact && pattern && emptyDirectory && nonemptyDirectory ? 0 : __LINE__;
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command, int)
{
    if (command && std::wcsncmp(command, RegistryChildArgument, ARRAYSIZE(RegistryChildArgument) - 1) == 0)
        return RegistryChild(command + ARRAYSIZE(RegistryChildArgument) - 1);
    Validation::Log log(L"SystemValidation");
    registryLog = &log;
    const Validation::Button choices[] = {{L"Registry create / reopen / remove", Registry}, {L"COM memory stream", Stream},
        {L"OLE Automation and BSTR", Automation}, {L"Virtual memory and protection", VirtualMemory},
        {L"Private heap and native RTL", PrivateHeap},
        {L"Environment and expansion", Environment}, {L"ANSI system paths and drives", AnsiSystemPaths},
        {L"ANSI path and volume metadata", AnsiPathMetadata}, {L"Computer identity", ComputerIdentity},
        {L"DOS path resolution", DosPathResolution}, {L"SHLWAPI path helpers", ShellPaths},
        {L"SHLWAPI string helpers", ShellStrings}, {L"SHLWAPI registry values", ShellRegistryValues},
        {L"Registry change notifications", RegistryNotifications},
        {L"Legacy registry and default values", LegacyRegistry},
        {L"Native registry and Win32 handle sharing", NativeRegistry},
        {L"Registry across guest processes", RegistryAcrossProcesses},
        {L"Process and thread diagnostics", ProcessDiagnostics},
        {L"Thread pool waits", ThreadpoolWait},
        {L"Thread pool work and one-shot callbacks", ThreadpoolWork},
        {L"Thread pool timers and cancellation", ThreadpoolTimer},
        {L"Registered waits and cancellation", RegisteredWait},
        {L"ANSI file enumeration", AnsiFileEnumeration}};
    Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"System validation");
    return 0;
}
