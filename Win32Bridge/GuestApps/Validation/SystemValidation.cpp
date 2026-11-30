#include "Panel.h"
#include <ole2.h>
#include <oleauto.h>
#include <shlwapi.h>
#include <cstring>
#include <string>

namespace
{
    Validation::Log* registryLog = nullptr;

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
        return removed && exact && pattern ? 0 : __LINE__;
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    Validation::Log log(L"SystemValidation");
    registryLog = &log;
    const Validation::Button choices[] = {{L"Registry create / reopen / remove", Registry}, {L"COM memory stream", Stream},
        {L"OLE Automation and BSTR", Automation}, {L"Virtual memory and protection", VirtualMemory},
        {L"Environment and expansion", Environment}, {L"ANSI system paths and drives", AnsiSystemPaths},
        {L"ANSI path and volume metadata", AnsiPathMetadata}, {L"Computer identity", ComputerIdentity},
        {L"DOS path resolution", DosPathResolution}, {L"ANSI file enumeration", AnsiFileEnumeration}};
    Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"System validation");
    return 0;
}
