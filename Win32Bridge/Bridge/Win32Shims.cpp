#include "pch.h"
#include "Bridge/DialogResources.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge/ApiSet.h"
#include "Bridge/HostXmlLite.h"
#include "Bridge/HostGeometry.h"
#include "Bridge/GuestResources.h"
#include "Bridge/GuestWindow.h"
#include "Bridge\\Win32Shims.h"
#include "Bridge\\GDI\\Gdi32Shims.h"
#include "Bridge/Advapi32Shims.h"
#include "Bridge/CryptoShims.h"
#include "Bridge/CommonControlsShims.h"
#include "Bridge/Comdlg32Shims.h"
#include "Bridge/OleShims.h"
#include "Bridge/MprShims.h"
#include "Bridge/CRT/MsvcrtShims.h"
#include "Bridge/Shell32Shims.h"
#include "Bridge\\Kernel32Shims.h"
#include "Bridge\\User32Shims.h"
#include "Bridge/VersionShims.h"
#include "Bridge/ExportAliases.h"
#include "Bridge/MemoryStreams.h"
#include "Bridge/FileStreams.h"
#include "Bridge/WindowsCodecs.h"
#include "Bridge/DirectX/GraphicsShims.h"
#include "Bridge/DirectX/AudioShims.h"
#if defined(WIN32BRIDGE_DIAGNOSTIC_STUBS) && defined(_M_X64)
#include "Bridge/Generated/DiagnosticStubs/DiagnosticStubShards.h"
#endif

#include <climits>
#include <cstdint>
#include <new>
#include <type_traits>

using namespace Win32Bridge::Bridge;

namespace
{
    bool IsUserLibrary(const std::wstring& library)
    {
        return _wcsicmp(library.c_str(), L"user32.dll") == 0 ||
            _wcsnicmp(library.c_str(), L"api-ms-win-ntuser-", 18) == 0 ||
            _wcsnicmp(library.c_str(), L"ext-ms-win-ntuser-", 18) == 0;
    }

    struct GuestUrlComponentsW final
    {
        DWORD size;
        LPWSTR scheme;
        DWORD schemeLength;
        int schemeId;
        LPWSTR host;
        DWORD hostLength;
        USHORT port;
        LPWSTR user;
        DWORD userLength;
        LPWSTR password;
        DWORD passwordLength;
        LPWSTR path;
        DWORD pathLength;
        LPWSTR extra;
        DWORD extraLength;
    };
    static_assert(sizeof(GuestUrlComponentsW) == 104, "URL_COMPONENTSW x64 guest ABI mismatch");

    bool CopyUrlPart(LPWSTR& destination, DWORD& capacity, const wchar_t* source, size_t length)
    {
        if (!destination)
        {
            destination = const_cast<LPWSTR>(source);
            capacity = static_cast<DWORD>(length);
            return true;
        }
        if (capacity <= length)
        {
            capacity = static_cast<DWORD>(length + 1);
            return false;
        }
        if (length) memcpy(destination, source, length * sizeof(wchar_t));
        destination[length] = L'\0';
        capacity = static_cast<DWORD>(length);
        return true;
    }

}

namespace Win32Bridge
{
namespace Bridge
{
int WINAPI BridgeMessageBoxW(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type)
{
    return ShowGuestMessageBox(owner, text, caption, type);
}

BOOL WINAPI BridgeGetCursorPos(LPPOINT point)
{
    const auto manager = CurrentGuestWindowManager();
    if (!manager)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    __try
    {
        *point = manager->GuestPointerPosition();
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
}

SHORT WINAPI BridgeGetAsyncKeyState(int virtualKey)
{
    return MouseInput().GetAsyncKeyState(virtualKey);
}

SHORT WINAPI BridgeGetKeyState(int virtualKey)
{
    return MouseInput().GetKeyState(virtualKey);
}

ULONGLONG MessageBoxWAdapterAddress()
{
    return reinterpret_cast<ULONGLONG>(&BridgeMessageBoxW);
}

BOOL WINAPI BridgeOpenPrinterW(LPWSTR, PHANDLE printer, LPVOID)
{
    RuntimeDiagnostics::RecordStubCall(BridgeGetCurrentProcessId(), L"winspool.drv", L"OpenPrinterW");
    if (printer) *printer = nullptr;
    BridgeSetLastError(1801u); // ERROR_INVALID_PRINTER_NAME
    return FALSE;
}

BOOL WINAPI BridgeGetPrinterDriverW(HANDLE, LPWSTR, DWORD, LPBYTE, DWORD, LPDWORD required)
{
    RuntimeDiagnostics::RecordStubCall(BridgeGetCurrentProcessId(), L"winspool.drv", L"GetPrinterDriverW");
    if (required) *required = 0;
    BridgeSetLastError(1797u); // ERROR_UNKNOWN_PRINTER_DRIVER
    return FALSE;
}

BOOL WINAPI BridgeClosePrinter(HANDLE)
{
    RuntimeDiagnostics::RecordStubCall(BridgeGetCurrentProcessId(), L"winspool.drv", L"ClosePrinter");
    return TRUE;
}

template<typename Char>
const Char* FindShellPathCharacter(const Char* text, Char character)
{
    while (*text && *text != character) ++text;
    return text;
}

template<typename Char>
bool IsShellPathSeparator(Char value)
{
    return value == '\\' || value == '/';
}

template<typename Char>
int WINAPI BridgePathGetDriveNumber(const Char* path)
{
    if (!path || !path[0] || path[1] != ':') return -1;
    if (path[0] >= 'A' && path[0] <= 'Z') return path[0] - 'A';
    if (path[0] >= 'a' && path[0] <= 'z') return path[0] - 'a';
    return -1;
}

template<typename Char>
BOOL WINAPI BridgePathIsFileSpec(const Char* path)
{
    if (!path) return FALSE;
    while (*path)
    {
        if (*path == '\\' || *path == ':') return FALSE;
        ++path;
    }
    return TRUE;
}

template<typename Char>
Char* WINAPI BridgePathFindExtension(const Char* path)
{
    if (!path) return nullptr;
    const Char* extension = nullptr;
    for (; *path; ++path)
    {
        if (*path == '\\' || *path == ' ') extension = nullptr;
        else if (*path == '.') extension = path;
    }
    return const_cast<Char*>(extension ? extension : path);
}

BOOL WINAPI BridgePathFileExistsW(LPCWSTR path)
{
    if (!path || !*path)
    {
        BridgeSetLastError(ERROR_FILE_NOT_FOUND);
        return FALSE;
    }
    return BridgeGetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

template<typename Char>
Char* WINAPI BridgePathFindFileName(const Char* path)
{
    if (!path) return nullptr;
    const Char* result = path;
    for (; *path; ++path)
        if ((IsShellPathSeparator(*path) || *path == ':') &&
            path[1] && !IsShellPathSeparator(path[1])) result = path + 1;
    return const_cast<Char*>(result);
}

template<typename Char>
void WINAPI BridgePathRemoveExtension(Char* path)
{
    const auto extension = BridgePathFindExtension(path);
    if (extension) *extension = 0;
}

template<typename Char>
BOOL WINAPI BridgePathIsUNC(const Char* path)
{
    return path && path[0] == '\\' && path[1] == '\\';
}

template<typename Char>
BOOL WINAPI BridgePathIsUNCServer(const Char* path)
{
    return BridgePathIsUNC(path) && path[2] &&
        !*FindShellPathCharacter(path + 2, Char('\\'));
}

template<typename Char>
BOOL WINAPI BridgePathIsUNCServerShare(const Char* path)
{
    if (!BridgePathIsUNC(path) || !path[2]) return FALSE;
    const auto serverEnd = FindShellPathCharacter(path + 2, Char('\\'));
    return serverEnd != path + 2 && *serverEnd && serverEnd[1] &&
        !*FindShellPathCharacter(serverEnd + 1, Char('\\'));
}

template<typename Char>
Char* WINAPI BridgePathSkipRoot(const Char* path)
{
    if (BridgePathIsUNC(path))
    {
        const Char* serverEnd = FindShellPathCharacter(path + 2, Char('\\'));
        if (!*serverEnd || serverEnd == path + 2) return nullptr;
        const Char* shareEnd = FindShellPathCharacter(serverEnd + 1, Char('\\'));
        return *shareEnd && shareEnd != serverEnd + 1 ? const_cast<Char*>(shareEnd + 1) : nullptr;
    }
    return BridgePathGetDriveNumber(path) >= 0 && path[2] == '\\'
        ? const_cast<Char*>(path + 3) : nullptr;
}

template<typename Char>
BOOL WINAPI BridgePathIsRoot(const Char* path)
{
    if (!path || !*path) return FALSE;
    if (*path != '\\')
        return BridgePathGetDriveNumber(path) >= 0 && path[2] == '\\' && !path[3];
    if (!path[1]) return TRUE;
    return BridgePathIsUNCServer(path) || BridgePathIsUNCServerShare(path);
}

template<typename Char>
BOOL WINAPI BridgePathStripToRoot(Char* path)
{
    if (BridgePathIsRoot(path)) return TRUE;
    const auto suffix = BridgePathSkipRoot(path);
    if (suffix)
    {
        // UNC share roots use the spelling without a trailing separator.
        (BridgePathIsUNC(path) ? suffix - 1 : suffix)[0] = 0;
        return TRUE;
    }
    if (path && *path == '\\' && path[1] != '\\')
    {
        path[1] = 0;
        return TRUE;
    }
    return FALSE;
}

template<typename Char>
BOOL WINAPI BridgePathRemoveFileSpec(Char* path)
{
    if (!path || !*path) return FALSE;
    Char* first = path;
    if (BridgePathGetDriveNumber(path) >= 0)
    {
        first += 2;
        if (IsShellPathSeparator(*first)) ++first;
    }
    else
    {
        while (first - path < 2 && IsShellPathSeparator(*first)) ++first;
    }
    if (!*first) return FALSE;
    Char* last = first;
    for (Char* cursor = first; *cursor; ++cursor)
        if (IsShellPathSeparator(*cursor)) last = cursor;
    while (last > first && IsShellPathSeparator(last[-1])) --last;
    *last = 0;
    return TRUE;
}

template<typename Char>
void WINAPI BridgePathStripPath(Char* path)
{
    if (!path) return;
    const auto file = BridgePathFindFileName(path);
    if (file != path) std::char_traits<Char>::move(path, file, std::char_traits<Char>::length(file) + 1);
}

BOOL WINAPI BridgePathCanonicalizeW(LPWSTR destination, LPCWSTR source);
LPWSTR WINAPI BridgePathCombineW(LPWSTR destination, LPCWSTR directory, LPCWSTR file);

BOOL WINAPI BridgePathAppendW(LPWSTR path, LPCWSTR more)
{
    if (!path || !more) return FALSE;
    if (!BridgePathIsUNC(more))
        while (IsShellPathSeparator(*more)) ++more;
    return BridgePathCombineW(path, path, more) != nullptr;
}

LPWSTR WINAPI BridgePathCombineW(LPWSTR destination, LPCWSTR directory, LPCWSTR file)
{
    if (!destination) return nullptr;
    if ((!directory && !file) || (directory && wcsnlen_s(directory, MAX_PATH) == MAX_PATH) ||
        (file && wcsnlen_s(file, MAX_PATH) == MAX_PATH))
    {
        *destination = 0;
        return nullptr;
    }
    std::wstring result = directory ? directory : L"";
    if (file && *file)
    {
        if (result.empty() || BridgePathGetDriveNumber(file) >= 0 || BridgePathIsUNC(file))
            result = file;
        else
        {
            if (*file == L'\\')
            {
                if (BridgePathGetDriveNumber(result.c_str()) >= 0)
                    result.resize(2);
                else
                {
                    wchar_t root[MAX_PATH]{};
                    wcscpy_s(root, result.c_str());
                    result = BridgePathStripToRoot(root) ? root : L"";
                }
                ++file;
            }
            if (!result.empty() && result.back() != L'\\') result.push_back(L'\\');
            result.append(file);
        }
    }
    wchar_t canonical[MAX_PATH] = {};
    if (!BridgePathCanonicalizeW(canonical, result.c_str()))
    {
        *destination = 0;
        return nullptr;
    }
    wcscpy_s(destination, MAX_PATH, canonical);
    return destination;
}

BOOL WINAPI BridgePathCanonicalizeW(LPWSTR destination, LPCWSTR source)
{
    if (!destination || !source)
    {
        if (destination) *destination = 0;
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const size_t length = wcsnlen_s(source, MAX_PATH);
    if (length == MAX_PATH)
    {
        *destination = 0;
        return FALSE;
    }
    const std::wstring input(source, length);
    std::wstring prefix;
    size_t offset = 0;
    bool driveRelative = false;
    size_t protectedComponents = 0;
    if (input.size() >= 2 && input[1] == L':')
    {
        const bool rooted = input.size() >= 3 && input[2] == L'\\';
        prefix = input.substr(0, rooted ? 3 : 2);
        driveRelative = !rooted;
        offset = prefix.size();
    }
    else if (input.rfind(L"\\\\", 0) == 0)
    {
        prefix = L"\\\\";
        offset = 2;
        // A UNC server/share pair is the namespace root and cannot be removed
        // by a following ".." component.
        protectedComponents = 2;
    }
    else if (!input.empty() && input[0] == L'\\')
    {
        prefix = L"\\";
        offset = 1;
    }
    std::vector<std::wstring> components;
    while (offset <= input.size())
    {
        const size_t next = input.find(L'\\', offset);
        const std::wstring part = input.substr(offset,
            next == std::wstring::npos ? std::wstring::npos : next - offset);
        if (!part.empty() && part != L".")
        {
            if (part == L".." && components.size() > protectedComponents &&
                components.back() != L"..")
                components.pop_back();
            else if (part != L".." || prefix.empty() || driveRelative)
                components.push_back(part);
        }
        if (next == std::wstring::npos) break;
        offset = next + 1;
    }
    std::wstring result = prefix;
    for (size_t index = 0; index < components.size(); ++index)
    {
        if (!result.empty() && result.back() != L'\\' &&
            !(driveRelative && index == 0))
            result.push_back(L'\\');
        result += components[index];
    }
    if (result.empty()) result = input.empty() ? L"\\" : L".";
    if (result.size() == 2 && BridgePathGetDriveNumber(result.c_str()) >= 0) result += L'\\';
    if (!input.empty() && input.back() == L'\\' && result.back() != L'\\') result += L'\\';
    if (result.size() >= MAX_PATH)
    {
        *destination = 0;
        return FALSE;
    }
    wcscpy_s(destination, MAX_PATH, result.c_str());
    return TRUE;
}

BOOL WINAPI BridgePathCompactPathExW(
    LPWSTR destination, LPCWSTR source, UINT maximumCharacters, DWORD)
{
    if (!destination || !source || maximumCharacters == 0) return FALSE;
    const size_t length = wcslen(source);
    if (length + 1 <= maximumCharacters)
    {
        wcscpy_s(destination, maximumCharacters, source);
        return TRUE;
    }
    if (maximumCharacters < 5)
    {
        destination[0] = L'\0';
        return FALSE;
    }
    const size_t available = maximumCharacters - 4;
    const size_t left = available / 2;
    const size_t right = available - left;
    std::wstring result(source, source + left);
    result += L"...";
    result.append(source + length - right, source + length);
    wcscpy_s(destination, maximumCharacters, result.c_str());
    return TRUE;
}

BOOL WINAPI BridgePathIsNetworkPathW(LPCWSTR path)
{
    return BridgePathIsUNC(path);
}

template<typename Char>
BOOL WINAPI BridgePathIsRelative(const Char* path)
{
    return !path || !*path || (*path != '\\' && path[1] != ':');
}

BOOL WINAPI BridgePathMatchSpecW(LPCWSTR path, LPCWSTR specification)
{
    if (!path || !specification) return FALSE;
    const auto matches = [](const wchar_t* text, const wchar_t* pattern, const auto& self) -> bool
    {
        while (*pattern)
        {
            if (*pattern == L'*')
            {
                while (*pattern == L'*') ++pattern;
                if (!*pattern) return true;
                for (; *text; ++text) if (self(text, pattern, self)) return true;
                return false;
            }
            if (!*text || (*pattern != L'?' && towlower(*pattern) != towlower(*text))) return false;
            ++text; ++pattern;
        }
        return *text == L'\0';
    };
    const wchar_t* current = specification;
    while (*current)
    {
        const wchar_t* separator = wcschr(current, L';');
        std::wstring pattern(current,
            separator ? separator : current + wcslen(current));
        // Shell wildcards historically treat *.* as the all-files pattern,
        // including names without a period.
        if (pattern == L"*.*") pattern = L"*";
        if (matches(path, pattern.c_str(), matches)) return TRUE;
        if (!separator) break;
        current = separator + 1;
    }
    return FALSE;
}

template<typename Char>
Char* WINAPI BridgePathBuildRoot(Char* path, int drive)
{
    if (path && drive >= 0 && drive < 26)
    {
        path[0] = static_cast<Char>('A' + drive);
        path[1] = ':';
        path[2] = '\\';
        path[3] = 0;
    }
    return path;
}

template<typename Char>
Char* WINAPI BridgePathAddBackslash(Char* path)
{
    if (!path) return nullptr;
    const auto length = std::char_traits<Char>::length(path);
    if (length >= MAX_PATH) return nullptr;
    auto end = path + length;
    if (length && end[-1] != '\\')
    {
        if (length + 1 >= MAX_PATH) return nullptr;
        *end++ = '\\';
        *end = 0;
    }
    return end;
}

template<typename Char>
Char* WINAPI BridgePathRemoveBackslash(Char* path)
{
    if (!path) return nullptr;
    const auto length = std::char_traits<Char>::length(path);
    auto last = path + (length ? length - 1 : 0);
    if (*last == '\\' && !BridgePathIsRoot(path)) *last = 0;
    return last;
}

template<typename Char>
BOOL WINAPI BridgePathRenameExtension(Char* path, const Char* extension)
{
    if (!path || !extension) return FALSE;
    const auto destination = BridgePathFindExtension(path);
    const auto length = std::char_traits<Char>::length(extension);
    if (static_cast<size_t>(destination - path) + length >= MAX_PATH) return FALSE;
    std::char_traits<Char>::move(destination, extension, length + 1);
    return TRUE;
}

template<typename Char>
BOOL WINAPI BridgePathAddExtension(Char* path, const Char* extension)
{
    constexpr Char defaultExtension[] = {'.', 'e', 'x', 'e', 0};
    return path && !*BridgePathFindExtension(path) &&
        BridgePathRenameExtension(path, extension ? extension : defaultExtension);
}

template<typename Char>
Char* WINAPI BridgePathGetArgs(const Char* path)
{
    if (!path) return nullptr;
    bool quoted = false;
    for (; *path; ++path)
    {
        if (*path == ' ' && !quoted) return const_cast<Char*>(path + 1);
        if (*path == '"') quoted = !quoted;
    }
    return const_cast<Char*>(path);
}

template<typename Char>
void WINAPI BridgePathRemoveArgs(Char* path)
{
    const auto args = BridgePathGetArgs(path);
    if (args && args > path && args[-1] == ' ') args[-1] = 0;
}

template<typename Char>
void WINAPI BridgePathRemoveBlanks(Char* path)
{
    if (!path) return;
    auto first = path;
    while (*first == ' ') ++first;
    auto end = first + std::char_traits<Char>::length(first);
    while (end > first && end[-1] == ' ') --end;
    std::char_traits<Char>::move(path, first, end - first);
    path[end - first] = 0;
}

template<typename Char>
void WINAPI BridgePathUnquoteSpaces(Char* path)
{
    if (!path || *path != '"') return;
    const auto length = std::char_traits<Char>::length(path);
    if (length < 2 || path[length - 1] != '"') return;
    std::char_traits<Char>::move(path, path + 1, length - 2);
    path[length - 2] = 0;
}

template<typename Char>
Char* WINAPI BridgePathFindNextComponent(const Char* path)
{
    if (!path || !*path) return nullptr;
    auto separator = FindShellPathCharacter(path, Char('\\'));
    if (*separator) ++separator;
    if (*separator == '\\') ++separator;
    return const_cast<Char*>(separator);
}

BOOL WINAPI BridgePathIsDirectoryW(LPCWSTR path)
{
    if (!path || !*path) return FALSE;
    const DWORD attributes = BridgeGetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

BOOL WINAPI BridgePathIsDirectoryEmptyW(LPCWSTR path)
{
    if (!BridgePathIsDirectoryW(path)) return FALSE;
    wchar_t pattern[MAX_PATH]{};
    if (!BridgePathCombineW(pattern, path, L"*")) return FALSE;
    WIN32_FIND_DATAW entry{};
    const HANDLE search = BridgeFindFirstFileW(pattern, &entry);
    if (search == INVALID_HANDLE_VALUE)
        return BridgeGetLastError() == ERROR_FILE_NOT_FOUND;
    bool empty = false;
    do
    {
        if (wcscmp(entry.cFileName, L".") != 0 && wcscmp(entry.cFileName, L"..") != 0)
            break;
        if (!BridgeFindNextFileW(search, &entry))
        {
            empty = BridgeGetLastError() == ERROR_NO_MORE_FILES;
            break;
        }
    } while (true);
    BridgeFindClose(search);
    return empty;
}

bool DecodeShellAnsiPath(LPCSTR path, wchar_t (&buffer)[MAX_PATH])
{
    return ::MultiByteToWideChar(BridgeGetACP(), 0, path, -1, buffer, MAX_PATH) != 0;
}

bool EncodeShellAnsiPath(LPCWSTR path, LPSTR output)
{
    return ::WideCharToMultiByte(BridgeGetACP(), 0, path, -1, output, MAX_PATH, nullptr, nullptr) != 0;
}

template<BOOL (WINAPI* Procedure)(LPCWSTR)>
BOOL WINAPI BridgeShellAnsiPathQuery(LPCSTR path)
{
    wchar_t buffer[MAX_PATH]{};
    return path && DecodeShellAnsiPath(path, buffer) && Procedure(buffer);
}

BOOL WINAPI BridgePathCanonicalizeA(LPSTR destination, LPCSTR source)
{
    wchar_t input[MAX_PATH]{}, result[MAX_PATH]{};
    if (!source || !destination)
    {
        if (destination) *destination = 0;
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (DecodeShellAnsiPath(source, input) && BridgePathCanonicalizeW(result, input) &&
        EncodeShellAnsiPath(result, destination)) return TRUE;
    *destination = 0;
    return FALSE;
}

LPSTR WINAPI BridgePathCombineA(LPSTR destination, LPCSTR directory, LPCSTR file)
{
    wchar_t base[MAX_PATH]{}, name[MAX_PATH]{}, result[MAX_PATH]{};
    if (!destination) return nullptr;
    if ((!directory || DecodeShellAnsiPath(directory, base)) &&
        (!file || DecodeShellAnsiPath(file, name)) &&
        BridgePathCombineW(result, directory ? base : nullptr, file ? name : nullptr) &&
        EncodeShellAnsiPath(result, destination)) return destination;
    *destination = 0;
    return nullptr;
}

BOOL WINAPI BridgePathAppendA(LPSTR path, LPCSTR more)
{
    wchar_t base[MAX_PATH]{}, name[MAX_PATH]{};
    if (!path || !more) return FALSE;
    if (DecodeShellAnsiPath(path, base) && DecodeShellAnsiPath(more, name) &&
        BridgePathAppendW(base, name) && EncodeShellAnsiPath(base, path)) return TRUE;
    *path = 0;
    return FALSE;
}

BOOL WINAPI BridgePathMatchSpecA(LPCSTR path, LPCSTR specification)
{
    wchar_t text[MAX_PATH]{}, pattern[MAX_PATH]{};
    return path && specification && DecodeShellAnsiPath(path, text) &&
        DecodeShellAnsiPath(specification, pattern) && BridgePathMatchSpecW(text, pattern);
}

BOOL WINAPI BridgePathCompactPathExA(LPSTR destination, LPCSTR source, UINT capacity, DWORD flags)
{
    wchar_t input[MAX_PATH]{}, result[MAX_PATH]{};
    const UINT limit = (std::min)(capacity, static_cast<UINT>(MAX_PATH));
    return destination && source && limit && DecodeShellAnsiPath(source, input) &&
        BridgePathCompactPathExW(result, input, limit, flags) &&
        BridgeWideCharToMultiByte(CP_ACP, 0, result, -1, destination,
            static_cast<int>(limit), nullptr, nullptr) != 0;
}

#include "Bridge/ShellStringShims.inl"
#include "Bridge/ShellRegistryShims.inl"

HRESULT WINAPI BridgeAssocQueryStringW(
    DWORD, DWORD, LPCWSTR, LPCWSTR, LPWSTR output, DWORD* characters)
{
    if (output && characters && *characters) output[0] = L'\0';
    return HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION);
}

COLORREF WINAPI BridgeColorHLSToRGB(WORD hue, WORD luminance, WORD saturation)
{
    const double h = (hue % 240) / 240.0;
    const double l = (std::min<WORD>)(luminance, 240) / 240.0;
    const double s = (std::min<WORD>)(saturation, 240) / 240.0;
    if (s == 0.0)
    {
        const BYTE value = static_cast<BYTE>(l * 255.0 + 0.5);
        return RGB(value, value, value);
    }
    const double q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
    const double p = 2.0 * l - q;
    const auto channel = [p, q](double t)
    {
        if (t < 0.0) t += 1.0;
        if (t > 1.0) t -= 1.0;
        const double value = t < 1.0 / 6.0 ? p + (q - p) * 6.0 * t :
            t < 0.5 ? q : t < 2.0 / 3.0 ? p + (q - p) * (2.0 / 3.0 - t) * 6.0 : p;
        return static_cast<BYTE>(value * 255.0 + 0.5);
    };
    return RGB(channel(h + 1.0 / 3.0), channel(h), channel(h - 1.0 / 3.0));
}

void WINAPI BridgeColorRGBToHLS(COLORREF color, WORD* hue, WORD* luminance, WORD* saturation)
{
    const double r = GetRValue(color) / 255.0, g = GetGValue(color) / 255.0, b = GetBValue(color) / 255.0;
    const double maximum = (std::max)(r, (std::max)(g, b));
    const double minimum = (std::min)(r, (std::min)(g, b));
    const double delta = maximum - minimum;
    const double l = (maximum + minimum) / 2.0;
    double h = 0.0, s = 0.0;
    if (delta != 0.0)
    {
        s = l < 0.5 ? delta / (maximum + minimum) : delta / (2.0 - maximum - minimum);
        h = maximum == r ? (g - b) / delta : maximum == g ? 2.0 + (b - r) / delta : 4.0 + (r - g) / delta;
        h /= 6.0;
        if (h < 0.0) h += 1.0;
    }
    if (hue) *hue = static_cast<WORD>(h * 240.0 + 0.5);
    if (luminance) *luminance = static_cast<WORD>(l * 240.0 + 0.5);
    if (saturation) *saturation = static_cast<WORD>(s * 240.0 + 0.5);
}

COLORREF WINAPI BridgeColorAdjustLuma(COLORREF color, int amount, BOOL scale)
{
    WORD h = 0, l = 0, s = 0;
    BridgeColorRGBToHLS(color, &h, &l, &s);
    const int adjusted = scale ? l + (240 - l) * amount / 1000 : l + amount * 240 / 1000;
    return BridgeColorHLSToRGB(h, static_cast<WORD>((std::max)(0, (std::min)(240, adjusted))), s);
}

HRESULT WINAPI BridgeSHStrDupW(LPCWSTR source, LPWSTR* result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (!source) return E_INVALIDARG;
    const size_t bytes = (wcslen(source) + 1) * sizeof(wchar_t);
    LPWSTR copy = static_cast<LPWSTR>(BridgeCoTaskMemAlloc(bytes));
    if (!copy) return E_OUTOFMEMORY;
    memcpy(copy, source, bytes);
    *result = copy;
    return S_OK;
}

HRESULT WINAPI BridgeSHStrDupA(LPCSTR source, LPWSTR* result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (!source) return E_INVALIDARG;
    const int count = ::MultiByteToWideChar(BridgeGetACP(), 0, source, -1, nullptr, 0);
    if (!count) return HRESULT_FROM_WIN32(::GetLastError());
    auto copy = static_cast<LPWSTR>(BridgeCoTaskMemAlloc(static_cast<size_t>(count) * sizeof(wchar_t)));
    if (!copy) return E_OUTOFMEMORY;
    if (!::MultiByteToWideChar(BridgeGetACP(), 0, source, -1, copy, count))
    {
        const auto error = HRESULT_FROM_WIN32(::GetLastError());
        BridgeCoTaskMemFree(copy);
        return error;
    }
    *result = copy;
    return S_OK;
}

HRESULT WINAPI BridgeDwmSetWindowAttribute(HWND, DWORD, LPCVOID, DWORD) { return S_OK; }
HRESULT WINAPI BridgeDwmGetColorizationColor(DWORD* color, BOOL* opaque)
{
    if (!color || !opaque) return E_INVALIDARG;
    *color = 0xff0078d4u;
    *opaque = TRUE;
    return S_OK;
}

BOOL WINAPI BridgeIsNetworkAlive(LPDWORD flags)
{
    if (flags) *flags = 0;
    BridgeSetLastError(ERROR_NETWORK_UNREACHABLE);
    return FALSE;
}

BOOL WINAPI BridgeIsDestinationReachableW(LPCWSTR, PVOID)
{
    BridgeSetLastError(ERROR_NETWORK_UNREACHABLE);
    return FALSE;
}

PIMAGE_NT_HEADERS WINAPI BridgeImageNtHeader(PVOID base)
{
    if (!base) return nullptr;
    // Older bridge code used 0x10000 as an opaque main-module token. Accept it
    // at this boundary so callers holding that identity never dereference the
    // token as memory. New GetModuleHandle calls return the real mapped base.
    if (reinterpret_cast<ULONG_PTR>(base) == 0x10000)
        base = const_cast<BYTE*>(CurrentGuestImageBase());
    if (!base) return nullptr;
    __try
    {
        auto* dos = static_cast<PIMAGE_DOS_HEADER>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return nullptr;
        auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(
            static_cast<BYTE*>(base) + static_cast<size_t>(dos->e_lfanew));
        return nt->Signature == IMAGE_NT_SIGNATURE ? nt : nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

LONG WINAPI BridgeWinVerifyTrust(HWND, GUID*, PVOID)
{
    RuntimeDiagnostics::RecordStubCall(BridgeGetCurrentProcessId(), L"wintrust.dll", L"WinVerifyTrust");
    // Trust must never be fabricated.  The guest currently has no certificate
    // chain engine, so unsigned/unverifiable is the only safe answer.
    return static_cast<LONG>(0x800B0100u); // TRUST_E_NOSIGNATURE
}

BOOL WINAPI BridgeInternetCrackUrlW(
    LPCWSTR url, DWORD urlLength, DWORD, GuestUrlComponentsW* parts)
{
    if (!url || !parts || parts->size < sizeof(GuestUrlComponentsW))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const size_t length = urlLength ? urlLength : wcslen(url);
    const std::wstring value(url, length);
    size_t schemeEnd = value.find(L':');
    if (schemeEnd == std::wstring::npos)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const std::wstring scheme = value.substr(0, schemeEnd);
    parts->schemeId = _wcsicmp(scheme.c_str(), L"http") == 0 ? 3 :
        _wcsicmp(scheme.c_str(), L"https") == 0 ? 4 :
        _wcsicmp(scheme.c_str(), L"ftp") == 0 ? 1 :
        _wcsicmp(scheme.c_str(), L"file") == 0 ? 5 : 0;
    size_t authority = schemeEnd + 1;
    if (authority + 1 < length && value[authority] == L'/' && value[authority + 1] == L'/') authority += 2;
    size_t pathAt = value.find_first_of(L"/?#", authority);
    const size_t authorityEnd = pathAt == std::wstring::npos ? length : pathAt;
    size_t hostAt = authority;
    size_t at = value.find(L'@', authority);
    size_t colon = value.find(L':', authority);
    size_t userLength = 0, passwordAt = 0, passwordLength = 0;
    if (at != std::wstring::npos && at < authorityEnd)
    {
        if (colon != std::wstring::npos && colon < at)
        {
            userLength = colon - authority;
            passwordAt = colon + 1;
            passwordLength = at - passwordAt;
        }
        else userLength = at - authority;
        hostAt = at + 1;
    }
    size_t portColon = value.rfind(L':', authorityEnd);
    size_t hostEnd = authorityEnd;
    parts->port = parts->schemeId == 4 ? 443 : parts->schemeId == 3 ? 80 : parts->schemeId == 1 ? 21 : 0;
    if (portColon != std::wstring::npos && portColon >= hostAt && portColon < authorityEnd)
    {
        hostEnd = portColon;
        wchar_t* end = nullptr;
        const unsigned long parsed = wcstoul(value.c_str() + portColon + 1, &end, 10);
        if (end == value.c_str() + authorityEnd && parsed <= 65535) parts->port = static_cast<USHORT>(parsed);
    }
    size_t extraAt = pathAt == std::wstring::npos ? length : value.find_first_of(L"?#", pathAt);
    if (extraAt == std::wstring::npos) extraAt = length;
    const size_t actualPathAt = pathAt == std::wstring::npos ? length : pathAt;
    bool ok = true;
    ok = CopyUrlPart(parts->scheme, parts->schemeLength, url, schemeEnd) && ok;
    ok = CopyUrlPart(parts->host, parts->hostLength, url + hostAt, hostEnd - hostAt) && ok;
    ok = CopyUrlPart(parts->user, parts->userLength, url + authority, userLength) && ok;
    ok = CopyUrlPart(parts->password, parts->passwordLength, url + passwordAt, passwordLength) && ok;
    ok = CopyUrlPart(parts->path, parts->pathLength, url + actualPathAt, extraAt - actualPathAt) && ok;
    ok = CopyUrlPart(parts->extra, parts->extraLength, url + extraAt, length - extraAt) && ok;
    if (!ok) BridgeSetLastError(ERROR_INSUFFICIENT_BUFFER);
    else BridgeSetLastError(ERROR_SUCCESS);
    return ok ? TRUE : FALSE;
}

DWORD WINAPI BridgeTimeGetTime()
{
    return BridgeGetTickCount();
}

UINT WINAPI BridgeTimeGetSystemTime(void* output, UINT size)
{
    // MMTIME contains a tag and an eight-byte union, even when only u.ms is used.
    constexpr UINT timeMs = 1, mmTimeSize = 12, cannotComplete = 129;
    if (!output || size < mmTimeSize) return cannotComplete;
    __try
    {
        const auto fields = static_cast<DWORD*>(output);
        fields[0] = timeMs;
        fields[1] = BridgeTimeGetTime();
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return cannotComplete; }
}

ImportResolution ResolveAuxiliaryImport(const ImportedSymbol& symbol)
{
    ImportResolution resolution = CompatibilityCatalog::Resolve(symbol);
    if (_wcsicmp(symbol.library.c_str(), L"winmm.dll") == 0)
    {
        if (symbol.name == L"timeGetTime") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTimeGetTime);
        else if (symbol.name == L"timeGetSystemTime") resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTimeGetSystemTime);
    }
    else if (_wcsicmp(symbol.library.c_str(), L"winspool.drv") == 0)
    {
        if (_wcsicmp(symbol.name.c_str(), L"openprinterw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenPrinterW);
        else if (_wcsicmp(symbol.name.c_str(), L"getprinterdriverw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPrinterDriverW);
        else if (_wcsicmp(symbol.name.c_str(), L"closeprinter") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeClosePrinter);
    }
    else if (_wcsicmp(symbol.library.c_str(), L"shlwapi.dll") == 0)
    {
        static const struct { LPCWSTR name; ULONGLONG address; } exports[] =
        {
            {L"ChrCmpIA", reinterpret_cast<ULONGLONG>(&BridgeChrCmpI<char>)},
            {L"ChrCmpIW", reinterpret_cast<ULONGLONG>(&BridgeChrCmpI<wchar_t>)},
            {L"PathAddBackslashA", reinterpret_cast<ULONGLONG>(&BridgePathAddBackslash<char>)},
            {L"PathAddBackslashW", reinterpret_cast<ULONGLONG>(&BridgePathAddBackslash<wchar_t>)},
            {L"PathAddExtensionA", reinterpret_cast<ULONGLONG>(&BridgePathAddExtension<char>)},
            {L"PathAddExtensionW", reinterpret_cast<ULONGLONG>(&BridgePathAddExtension<wchar_t>)},
            {L"PathAppendA", reinterpret_cast<ULONGLONG>(&BridgePathAppendA)},
            {L"PathAppendW", reinterpret_cast<ULONGLONG>(&BridgePathAppendW)},
            {L"PathBuildRootA", reinterpret_cast<ULONGLONG>(&BridgePathBuildRoot<char>)},
            {L"PathBuildRootW", reinterpret_cast<ULONGLONG>(&BridgePathBuildRoot<wchar_t>)},
            {L"PathCanonicalizeA", reinterpret_cast<ULONGLONG>(&BridgePathCanonicalizeA)},
            {L"PathCanonicalizeW", reinterpret_cast<ULONGLONG>(&BridgePathCanonicalizeW)},
            {L"PathCombineA", reinterpret_cast<ULONGLONG>(&BridgePathCombineA)},
            {L"PathCombineW", reinterpret_cast<ULONGLONG>(&BridgePathCombineW)},
            {L"PathCompactPathExA", reinterpret_cast<ULONGLONG>(&BridgePathCompactPathExA)},
            {L"PathCompactPathExW", reinterpret_cast<ULONGLONG>(&BridgePathCompactPathExW)},
            {L"PathFileExistsA", reinterpret_cast<ULONGLONG>(&BridgeShellAnsiPathQuery<BridgePathFileExistsW>)},
            {L"PathFileExistsW", reinterpret_cast<ULONGLONG>(&BridgePathFileExistsW)},
            {L"PathFindExtensionA", reinterpret_cast<ULONGLONG>(&BridgePathFindExtension<char>)},
            {L"PathFindExtensionW", reinterpret_cast<ULONGLONG>(&BridgePathFindExtension<wchar_t>)},
            {L"PathFindFileNameA", reinterpret_cast<ULONGLONG>(&BridgePathFindFileName<char>)},
            {L"PathFindFileNameW", reinterpret_cast<ULONGLONG>(&BridgePathFindFileName<wchar_t>)},
            {L"PathFindNextComponentA", reinterpret_cast<ULONGLONG>(&BridgePathFindNextComponent<char>)},
            {L"PathFindNextComponentW", reinterpret_cast<ULONGLONG>(&BridgePathFindNextComponent<wchar_t>)},
            {L"PathGetArgsA", reinterpret_cast<ULONGLONG>(&BridgePathGetArgs<char>)},
            {L"PathGetArgsW", reinterpret_cast<ULONGLONG>(&BridgePathGetArgs<wchar_t>)},
            {L"PathGetDriveNumberA", reinterpret_cast<ULONGLONG>(&BridgePathGetDriveNumber<char>)},
            {L"PathGetDriveNumberW", reinterpret_cast<ULONGLONG>(&BridgePathGetDriveNumber<wchar_t>)},
            {L"PathIsDirectoryA", reinterpret_cast<ULONGLONG>(&BridgeShellAnsiPathQuery<BridgePathIsDirectoryW>)},
            {L"PathIsDirectoryEmptyA", reinterpret_cast<ULONGLONG>(&BridgeShellAnsiPathQuery<BridgePathIsDirectoryEmptyW>)},
            {L"PathIsDirectoryEmptyW", reinterpret_cast<ULONGLONG>(&BridgePathIsDirectoryEmptyW)},
            {L"PathIsDirectoryW", reinterpret_cast<ULONGLONG>(&BridgePathIsDirectoryW)},
            {L"PathIsFileSpecA", reinterpret_cast<ULONGLONG>(&BridgePathIsFileSpec<char>)},
            {L"PathIsFileSpecW", reinterpret_cast<ULONGLONG>(&BridgePathIsFileSpec<wchar_t>)},
            {L"PathIsNetworkPathA", reinterpret_cast<ULONGLONG>(&BridgeShellAnsiPathQuery<BridgePathIsNetworkPathW>)},
            {L"PathIsNetworkPathW", reinterpret_cast<ULONGLONG>(&BridgePathIsNetworkPathW)},
            {L"PathIsRelativeA", reinterpret_cast<ULONGLONG>(&BridgePathIsRelative<char>)},
            {L"PathIsRelativeW", reinterpret_cast<ULONGLONG>(&BridgePathIsRelative<wchar_t>)},
            {L"PathIsRootA", reinterpret_cast<ULONGLONG>(&BridgePathIsRoot<char>)},
            {L"PathIsRootW", reinterpret_cast<ULONGLONG>(&BridgePathIsRoot<wchar_t>)},
            {L"PathIsUNCA", reinterpret_cast<ULONGLONG>(&BridgePathIsUNC<char>)},
            {L"PathIsUNCServerA", reinterpret_cast<ULONGLONG>(&BridgePathIsUNCServer<char>)},
            {L"PathIsUNCServerShareA", reinterpret_cast<ULONGLONG>(&BridgePathIsUNCServerShare<char>)},
            {L"PathIsUNCServerShareW", reinterpret_cast<ULONGLONG>(&BridgePathIsUNCServerShare<wchar_t>)},
            {L"PathIsUNCServerW", reinterpret_cast<ULONGLONG>(&BridgePathIsUNCServer<wchar_t>)},
            {L"PathIsUNCW", reinterpret_cast<ULONGLONG>(&BridgePathIsUNC<wchar_t>)},
            {L"PathMatchSpecA", reinterpret_cast<ULONGLONG>(&BridgePathMatchSpecA)},
            {L"PathMatchSpecW", reinterpret_cast<ULONGLONG>(&BridgePathMatchSpecW)},
            {L"PathRemoveArgsA", reinterpret_cast<ULONGLONG>(&BridgePathRemoveArgs<char>)},
            {L"PathRemoveArgsW", reinterpret_cast<ULONGLONG>(&BridgePathRemoveArgs<wchar_t>)},
            {L"PathRemoveBackslashA", reinterpret_cast<ULONGLONG>(&BridgePathRemoveBackslash<char>)},
            {L"PathRemoveBackslashW", reinterpret_cast<ULONGLONG>(&BridgePathRemoveBackslash<wchar_t>)},
            {L"PathRemoveBlanksA", reinterpret_cast<ULONGLONG>(&BridgePathRemoveBlanks<char>)},
            {L"PathRemoveBlanksW", reinterpret_cast<ULONGLONG>(&BridgePathRemoveBlanks<wchar_t>)},
            {L"PathRemoveExtensionA", reinterpret_cast<ULONGLONG>(&BridgePathRemoveExtension<char>)},
            {L"PathRemoveExtensionW", reinterpret_cast<ULONGLONG>(&BridgePathRemoveExtension<wchar_t>)},
            {L"PathRemoveFileSpecA", reinterpret_cast<ULONGLONG>(&BridgePathRemoveFileSpec<char>)},
            {L"PathRemoveFileSpecW", reinterpret_cast<ULONGLONG>(&BridgePathRemoveFileSpec<wchar_t>)},
            {L"PathRenameExtensionA", reinterpret_cast<ULONGLONG>(&BridgePathRenameExtension<char>)},
            {L"PathRenameExtensionW", reinterpret_cast<ULONGLONG>(&BridgePathRenameExtension<wchar_t>)},
            {L"PathSkipRootA", reinterpret_cast<ULONGLONG>(&BridgePathSkipRoot<char>)},
            {L"PathSkipRootW", reinterpret_cast<ULONGLONG>(&BridgePathSkipRoot<wchar_t>)},
            {L"PathStripPathA", reinterpret_cast<ULONGLONG>(&BridgePathStripPath<char>)},
            {L"PathStripPathW", reinterpret_cast<ULONGLONG>(&BridgePathStripPath<wchar_t>)},
            {L"PathStripToRootA", reinterpret_cast<ULONGLONG>(&BridgePathStripToRoot<char>)},
            {L"PathStripToRootW", reinterpret_cast<ULONGLONG>(&BridgePathStripToRoot<wchar_t>)},
            {L"PathUnquoteSpacesA", reinterpret_cast<ULONGLONG>(&BridgePathUnquoteSpaces<char>)},
            {L"PathUnquoteSpacesW", reinterpret_cast<ULONGLONG>(&BridgePathUnquoteSpaces<wchar_t>)},
            {L"IntlStrEqWorkerA", reinterpret_cast<ULONGLONG>(&BridgeStrIsIntlEqual<char>)},
            {L"IntlStrEqWorkerW", reinterpret_cast<ULONGLONG>(&BridgeStrIsIntlEqual<wchar_t>)},
            {L"SHStrDupA", reinterpret_cast<ULONGLONG>(&BridgeSHStrDupA)},
            {L"SHStrDupW", reinterpret_cast<ULONGLONG>(&BridgeSHStrDupW)},
            {L"SHRegGetValueA", reinterpret_cast<ULONGLONG>(&BridgeSHRegGetValue<char>)},
            {L"SHGetValueA", reinterpret_cast<ULONGLONG>(&BridgeSHGetValue<char>)},
            {L"SHSetValueA", reinterpret_cast<ULONGLONG>(&BridgeRegSetKeyValueA)},
            {L"SHQueryValueExA", reinterpret_cast<ULONGLONG>(&BridgeSHQueryValueEx<char>)},
            {L"SHDeleteValueA", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyValueA)},
            {L"SHEnumKeyExA", reinterpret_cast<ULONGLONG>(&BridgeSHEnumKeyEx<char>)},
            {L"SHEnumValueA", reinterpret_cast<ULONGLONG>(&BridgeSHEnumValue<char>)},
            {L"SHQueryInfoKeyA", reinterpret_cast<ULONGLONG>(&BridgeSHQueryInfoKey<char>)},
            {L"SHRegGetPathA", reinterpret_cast<ULONGLONG>(&BridgeSHRegGetPath<char>)},
            {L"SHDeleteKeyA", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteTreeA)},
            {L"SHRegGetValueW", reinterpret_cast<ULONGLONG>(&BridgeSHRegGetValue<wchar_t>)},
            {L"SHGetValueW", reinterpret_cast<ULONGLONG>(&BridgeSHGetValue<wchar_t>)},
            {L"SHSetValueW", reinterpret_cast<ULONGLONG>(&BridgeRegSetKeyValueW)},
            {L"SHQueryValueExW", reinterpret_cast<ULONGLONG>(&BridgeSHQueryValueEx<wchar_t>)},
            {L"SHDeleteValueW", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteKeyValueW)},
            {L"SHEnumKeyExW", reinterpret_cast<ULONGLONG>(&BridgeSHEnumKeyEx<wchar_t>)},
            {L"SHEnumValueW", reinterpret_cast<ULONGLONG>(&BridgeSHEnumValue<wchar_t>)},
            {L"SHQueryInfoKeyW", reinterpret_cast<ULONGLONG>(&BridgeSHQueryInfoKey<wchar_t>)},
            {L"SHRegGetPathW", reinterpret_cast<ULONGLONG>(&BridgeSHRegGetPath<wchar_t>)},
            {L"SHDeleteKeyW", reinterpret_cast<ULONGLONG>(&BridgeRegDeleteTreeW)},
            {L"SHRegDuplicateHKey", reinterpret_cast<ULONGLONG>(&BridgeSHRegDuplicateHKey)},
            {L"StrCSpnA", reinterpret_cast<ULONGLONG>(&BridgeStrSpan<char, false>)},
            {L"StrCSpnIA", reinterpret_cast<ULONGLONG>(&BridgeStrSpan<char, false, true>)},
            {L"StrCSpnIW", reinterpret_cast<ULONGLONG>(&BridgeStrSpan<wchar_t, false, true>)},
            {L"StrCSpnW", reinterpret_cast<ULONGLONG>(&BridgeStrSpan<wchar_t, false>)},
            {L"StrCatBuffA", reinterpret_cast<ULONGLONG>(&BridgeStrCatBuff<char>)},
            {L"StrCatBuffW", reinterpret_cast<ULONGLONG>(&BridgeStrCatBuff<wchar_t>)},
            {L"StrCatChainW", reinterpret_cast<ULONGLONG>(&BridgeStrCatChainW)},
            {L"StrCatW", reinterpret_cast<ULONGLONG>(&BridgeStrCatW)},
            {L"StrChrA", reinterpret_cast<ULONGLONG>(&BridgeStrChr<char, false>)},
            {L"StrChrIA", reinterpret_cast<ULONGLONG>(&BridgeStrChr<char, true>)},
            {L"StrChrIW", reinterpret_cast<ULONGLONG>(&BridgeStrChr<wchar_t, true>)},
            {L"StrChrNIW", reinterpret_cast<ULONGLONG>(&BridgeStrChrNW<true>)},
            {L"StrChrNW", reinterpret_cast<ULONGLONG>(&BridgeStrChrNW<false>)},
            {L"StrChrW", reinterpret_cast<ULONGLONG>(&BridgeStrChr<wchar_t, false>)},
            {L"StrCmpCA", reinterpret_cast<ULONGLONG>(&BridgeStrCmpC<char, false>)},
            {L"StrCmpCW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpC<wchar_t, false>)},
            {L"StrCmpICA", reinterpret_cast<ULONGLONG>(&BridgeStrCmpC<char, true>)},
            {L"StrCmpICW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpC<wchar_t, true>)},
            {L"StrCmpIW", reinterpret_cast<ULONGLONG>(&BridgeStrCmp<wchar_t, true>)},
            {L"StrCmpLogicalW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpLogicalW)},
            {L"StrCmpNA", reinterpret_cast<ULONGLONG>(&BridgeStrCmpN<char, false>)},
            {L"StrCmpNCA", reinterpret_cast<ULONGLONG>(&BridgeStrCmpNC<char, false>)},
            {L"StrCmpNCW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpNC<wchar_t, false>)},
            {L"StrCmpNIA", reinterpret_cast<ULONGLONG>(&BridgeStrCmpN<char, true>)},
            {L"StrCmpNICA", reinterpret_cast<ULONGLONG>(&BridgeStrCmpNC<char, true>)},
            {L"StrCmpNICW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpNC<wchar_t, true>)},
            {L"StrCmpNIW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpN<wchar_t, true>)},
            {L"StrCmpNW", reinterpret_cast<ULONGLONG>(&BridgeStrCmpN<wchar_t, false>)},
            {L"StrCmpW", reinterpret_cast<ULONGLONG>(&BridgeStrCmp<wchar_t, false>)},
            {L"StrCpyNW", reinterpret_cast<ULONGLONG>(&BridgeStrCpyN<wchar_t>)},
            {L"StrCpyW", reinterpret_cast<ULONGLONG>(&BridgeStrCpyW)},
            {L"StrDupA", reinterpret_cast<ULONGLONG>(&BridgeStrDup<char>)},
            {L"StrDupW", reinterpret_cast<ULONGLONG>(&BridgeStrDup<wchar_t>)},
            {L"StrIsIntlEqualA", reinterpret_cast<ULONGLONG>(&BridgeStrIsIntlEqual<char>)},
            {L"StrIsIntlEqualW", reinterpret_cast<ULONGLONG>(&BridgeStrIsIntlEqual<wchar_t>)},
            {L"StrNCatA", reinterpret_cast<ULONGLONG>(&BridgeStrNCat<char>)},
            {L"StrNCatW", reinterpret_cast<ULONGLONG>(&BridgeStrNCat<wchar_t>)},
            {L"StrPBrkA", reinterpret_cast<ULONGLONG>(&BridgeStrPBrk<char>)},
            {L"StrPBrkW", reinterpret_cast<ULONGLONG>(&BridgeStrPBrk<wchar_t>)},
            {L"StrRChrA", reinterpret_cast<ULONGLONG>(&BridgeStrRChr<char, false>)},
            {L"StrRChrIA", reinterpret_cast<ULONGLONG>(&BridgeStrRChr<char, true>)},
            {L"StrRChrIW", reinterpret_cast<ULONGLONG>(&BridgeStrRChr<wchar_t, true>)},
            {L"StrRChrW", reinterpret_cast<ULONGLONG>(&BridgeStrRChr<wchar_t, false>)},
            {L"StrRStrIA", reinterpret_cast<ULONGLONG>(&BridgeStrRStrI<char>)},
            {L"StrRStrIW", reinterpret_cast<ULONGLONG>(&BridgeStrRStrI<wchar_t>)},
            {L"StrSpnA", reinterpret_cast<ULONGLONG>(&BridgeStrSpan<char, true>)},
            {L"StrSpnW", reinterpret_cast<ULONGLONG>(&BridgeStrSpan<wchar_t, true>)},
            {L"StrStrA", reinterpret_cast<ULONGLONG>(&BridgeStrStr<char, false>)},
            {L"StrStrIA", reinterpret_cast<ULONGLONG>(&BridgeStrStr<char, true>)},
            {L"StrStrIW", reinterpret_cast<ULONGLONG>(&BridgeStrStr<wchar_t, true>)},
            {L"StrStrNIW", reinterpret_cast<ULONGLONG>(&BridgeStrStrNW<true>)},
            {L"StrStrNW", reinterpret_cast<ULONGLONG>(&BridgeStrStrNW<false>)},
            {L"StrStrW", reinterpret_cast<ULONGLONG>(&BridgeStrStr<wchar_t, false>)},
            {L"StrToInt64ExA", reinterpret_cast<ULONGLONG>(&BridgeStrToIntEx<char, LONGLONG>)},
            {L"StrToInt64ExW", reinterpret_cast<ULONGLONG>(&BridgeStrToIntEx<wchar_t, LONGLONG>)},
            {L"StrToIntA", reinterpret_cast<ULONGLONG>(&BridgeStrToInt<char>)},
            {L"StrToIntExA", reinterpret_cast<ULONGLONG>(&BridgeStrToIntEx<char, int>)},
            {L"StrToIntExW", reinterpret_cast<ULONGLONG>(&BridgeStrToIntEx<wchar_t, int>)},
            {L"StrToIntW", reinterpret_cast<ULONGLONG>(&BridgeStrToInt<wchar_t>)},
            {L"StrTrimA", reinterpret_cast<ULONGLONG>(&BridgeStrTrim<char>)},
            {L"StrTrimW", reinterpret_cast<ULONGLONG>(&BridgeStrTrim<wchar_t>)},
        };
        for (const auto& entry : exports)
        {
            if (_wcsicmp(symbol.name.c_str(), entry.name) == 0)
            {
                resolution.targetAddress = entry.address;
                break;
            }
        }
        if (_wcsicmp(symbol.name.c_str(), L"assocquerystringw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAssocQueryStringW);
        else if (_wcsicmp(symbol.name.c_str(), L"coloradjustluma") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeColorAdjustLuma);
        else if (_wcsicmp(symbol.name.c_str(), L"colorhlstorgb") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeColorHLSToRGB);
        else if (_wcsicmp(symbol.name.c_str(), L"colorrgbtohls") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeColorRGBToHLS);
    }
    else if (_wcsicmp(symbol.library.c_str(), L"dwmapi.dll") == 0)
    {
        if (_wcsicmp(symbol.name.c_str(), L"dwmsetwindowattribute") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDwmSetWindowAttribute);
        else if (_wcsicmp(symbol.name.c_str(), L"dwmgetcolorizationcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDwmGetColorizationColor);
    }
    else if (_wcsicmp(symbol.library.c_str(), L"sensapi.dll") == 0)
    {
        if (_wcsicmp(symbol.name.c_str(), L"isnetworkalive") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsNetworkAlive);
        else if (_wcsicmp(symbol.name.c_str(), L"isdestinationreachablew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsDestinationReachableW);
    }
    else if (_wcsicmp(symbol.library.c_str(), L"dbghelp.dll") == 0 && _wcsicmp(symbol.name.c_str(), L"imagentheader") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageNtHeader);
    else if (_wcsicmp(symbol.library.c_str(), L"wintrust.dll") == 0 && _wcsicmp(symbol.name.c_str(), L"winverifytrust") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWinVerifyTrust);
    else if (_wcsicmp(symbol.library.c_str(), L"wininet.dll") == 0 && _wcsicmp(symbol.name.c_str(), L"internetcrackurlw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInternetCrackUrlW);
    if (resolution.targetAddress)
    {
        resolution.disposition = ImportDisposition::NeedsBridge;
        if (_wcsicmp(symbol.library.c_str(), L"shlwapi.dll") == 0)
            resolution.note = L"SHLWAPI adapter for guest paths, strings and shell utilities.";
        else if (_wcsicmp(symbol.library.c_str(), L"dwmapi.dll") == 0)
            resolution.note = L"DWM compatibility adapter for the bridge-owned top-level surface.";
        else if (_wcsicmp(symbol.library.c_str(), L"sensapi.dll") == 0 ||
            _wcsicmp(symbol.library.c_str(), L"wininet.dll") == 0)
            resolution.note = L"Sandbox-aware networking compatibility adapter.";
        else if (_wcsicmp(symbol.library.c_str(), L"dbghelp.dll") == 0)
            resolution.note = L"PE metadata helper operating on guest-mapped images.";
        else if (_wcsicmp(symbol.library.c_str(), L"wintrust.dll") == 0)
            resolution.note = L"Isolated trust adapter; host certificate state is not exposed.";
    }
    return resolution;
}

#include "Bridge/OptionalContracts.inl"
#include "Bridge/OptionalApiStubs.inl"

#if defined(WIN32BRIDGE_DIAGNOSTIC_STUBS) && defined(_M_X64)
[[noreturn]] void InvokeDiagnosticApiStub(unsigned index)
{
    const auto& shard = DiagnosticStubShards[index / DiagnosticStubShardSize];
    const auto& entry = shard.entries[index % DiagnosticStubShardSize];
    RuntimeDiagnostics::RecordStubCall(BridgeGetCurrentProcessId(), entry.library, entry.name, entry.ordinal);
    ::RaiseException(0xc0000002u, EXCEPTION_NONCONTINUABLE, 0, nullptr); // STATUS_NOT_IMPLEMENTED
    __assume(0);
}
#endif

ImportResolution ResolveDiagnosticApiStub(const ImportedSymbol& symbol)
{
#if defined(WIN32BRIDGE_DIAGNOSTIC_STUBS) && defined(_M_X64)
    const auto* library = symbol.library.c_str();
    for (const auto& shard : DiagnosticStubShards)
    {
        if (!shard.count) continue;
        const auto end = shard.entries + shard.count;
        if (_wcsicmp((end - 1)->library, library) < 0) continue;
        if (_wcsicmp(shard.entries->library, library) > 0) break;
        const auto start = std::lower_bound(shard.entries, end, library,
            [](const DiagnosticApiEntry& entry, const wchar_t* key)
            {
                return _wcsicmp(entry.library, key) < 0;
            });
        for (auto entry = start; entry != end && _wcsicmp(entry->library, library) == 0; ++entry)
        {
            if (symbol.importedByOrdinal ? entry->ordinal == symbol.ordinal : symbol.name == entry->name)
                return {ImportDisposition::NeedsBridge, L"Diagnostic stub; invocation raises STATUS_NOT_IMPLEMENTED.",
                    reinterpret_cast<ULONGLONG>(entry->invoke), true};
        }
    }
#else
    (void)symbol;
#endif
    return {};
}

static ImportResolution ResolveRuntimeImportDirect(const ImportedSymbol& symbol)
{
    ImportedSymbol canonical = symbol;
    canonical.library = ApiSetHostLibrary(symbol.library);
    auto resolution = CompatibilityCatalog::Resolve(canonical);
    const auto xml = ResolveHostXmlLite(canonical);
    if (xml.targetAddress) return xml;
    const auto geometry = ResolveHostGeometry(canonical);
    if ((canonical.library == L"user32.dll" && canonical.name == L"IntersectRect") ||
        (canonical.library == L"gdi32.dll" && canonical.name == L"CombineTransform"))
        RuntimeDiagnostics::Record(L"HOST GEOMETRY: " + canonical.name +
            (geometry.targetAddress ? L" native." : L" bridge fallback."));
    if (geometry.targetAddress) return geometry;
    const auto optionalResolution = ResolveOptionalContractImport(canonical);
    if (optionalResolution.targetAddress != 0) return optionalResolution;
    const auto nativeResolution = ResolveNativeGuestImport(canonical);
    if (nativeResolution.targetAddress != 0) return nativeResolution;
    const auto versionResolution = ResolveVersionImport(canonical);
    if (versionResolution.targetAddress != 0) return versionResolution;
    const auto registryResolution = ResolveAdvapi32Import(canonical);
    if (registryResolution.targetAddress != 0) return registryResolution;
    if (_wcsicmp(canonical.library.c_str(), L"kernel32.dll") == 0 ||
        _wcsicmp(canonical.library.c_str(), L"kernelbase.dll") == 0 ||
        _wcsicmp(canonical.library.c_str(), L"normaliz.dll") == 0 ||
        _wcsicmp(canonical.library.c_str(), L"psapi.dll") == 0 ||
        _wcsicmp(canonical.library.c_str(), L"ntdll.dll") == 0)
    {
        return ResolveKernel32Import(canonical);
    }
    const auto cryptoResolution = ResolveCryptoImport(canonical);
    if (cryptoResolution.targetAddress != 0) return cryptoResolution;
    const auto commonControlsResolution = ResolveCommonControlsImport(canonical);
    if (commonControlsResolution.targetAddress != 0) return commonControlsResolution;
    const auto commonDialogResolution = ResolveComdlg32Import(canonical);
    if (commonDialogResolution.targetAddress != 0) return commonDialogResolution;
    const auto streamResolution = ResolveMemoryStreamImport(canonical);
    if (streamResolution.targetAddress != 0) return streamResolution;
    const auto fileStreamResolution = ResolveFileStreamImport(canonical);
    if (fileStreamResolution.targetAddress != 0) return fileStreamResolution;
    const auto codecsResolution = ResolveWindowsCodecsImport(canonical);
    if (codecsResolution.targetAddress != 0) return codecsResolution;
    const auto graphicsResolution = ResolveGraphicsImport(canonical);
    if (graphicsResolution.targetAddress != 0) return graphicsResolution;
    const auto audioResolution = ResolveAudioImport(canonical);
    if (audioResolution.targetAddress != 0) return audioResolution;
    const auto oleResolution = ResolveOleImport(canonical);
    if (oleResolution.targetAddress != 0) return oleResolution;
    const auto mprResolution = ResolveMprImport(canonical);
    if (mprResolution.targetAddress != 0) return mprResolution;
    const auto shellResolution = ResolveShell32Import(canonical);
    if (shellResolution.targetAddress != 0) return shellResolution;
    const auto msvcrtResolution = ResolveMsvcrtImport(canonical);
    if (msvcrtResolution.targetAddress != 0) return msvcrtResolution;
    const auto auxiliaryResolution = ResolveAuxiliaryImport(canonical);
    if (auxiliaryResolution.targetAddress != 0) return auxiliaryResolution;

    const auto gdiResolution = ResolveGdi32Import(canonical);
    if (gdiResolution.targetAddress != 0)
    {
        return gdiResolution;
    }

    const auto userResolution = ResolveUser32Import(canonical);
    if (userResolution.targetAddress != 0)
    {
        return userResolution;
    }

    if (!IsUserLibrary(canonical.library))
    {
        return resolution;
    }

    if (_wcsicmp(canonical.name.c_str(), L"messageboxw") == 0)
    {
        resolution.targetAddress = MessageBoxWAdapterAddress();
    }
    else if (_wcsicmp(canonical.name.c_str(), L"getcursorpos") == 0)
    {
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCursorPos);
    }
    else if (_wcsicmp(canonical.name.c_str(), L"getasynckeystate") == 0)
    {
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetAsyncKeyState);
    }
    else if (_wcsicmp(canonical.name.c_str(), L"getkeystate") == 0)
    {
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetKeyState);
    }
    return resolution;
}

ImportResolution ResolveRuntimeImport(const ImportedSymbol& symbol)
{
    ImportedSymbol current = symbol;
    current.library = ApiSetHostLibrary(current.library);
    auto resolution = ResolveRuntimeImportDirect(current);
    if (resolution.targetAddress != 0) return resolution;

    std::vector<ImportedSymbol> visited;
    ImportedSymbol redirected;
    while (ExportAliases::Redirect(current, &redirected))
    {
        if (visited.size() >= 32) break;
        visited.push_back(current);
        redirected.library = ApiSetHostLibrary(redirected.library);
        const auto repeated = std::find_if(visited.begin(), visited.end(),
            [&redirected](const ImportedSymbol& previous)
            {
                return _wcsicmp(previous.library.c_str(), redirected.library.c_str()) == 0 &&
                    previous.importedByOrdinal == redirected.importedByOrdinal &&
                    (redirected.importedByOrdinal ? previous.ordinal == redirected.ordinal
                                                 : previous.name == redirected.name);
            });
        if (repeated != visited.end()) break;
        current = redirected;
        auto resolved = ResolveRuntimeImportDirect(current);
        if (resolved.targetAddress != 0)
        {
            resolved.note = L"ReactOS export alias -> " + current.library + L"!" +
                (current.importedByOrdinal ? L"#" + std::to_wstring(current.ordinal) : current.name) + L".";
            return resolved;
        }
    }
    ImportedSymbol reference = symbol;
    reference.library = ApiSetHostLibrary(reference.library);
    if (ExportAliases::RedirectReference(reference, &redirected))
    {
        auto resolved = ResolveRuntimeImportDirect(redirected);
        if (resolved.targetAddress)
        {
            resolved.note = L"NT 6.1 reference alias -> " + redirected.library + L"!" +
                (redirected.importedByOrdinal ? L"#" + std::to_wstring(redirected.ordinal) : redirected.name) + L".";
            resolved.preferGuestExport = true;
            return resolved;
        }
    }
    // Try the explicit stub catalog after concrete bindings, including aliases.
    for (const auto& candidate : visited)
    {
        auto stub = ResolveOptionalApiStub(candidate);
        if (stub.targetAddress) return stub;
    }
    auto stub = ResolveOptionalApiStub(current);
    if (stub.targetAddress) return stub;
    return resolution;
}
}
}
