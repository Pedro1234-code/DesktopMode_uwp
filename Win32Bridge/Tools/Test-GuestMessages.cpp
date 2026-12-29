// Run in an isolated x64 test process, without the runtime's resource scope.
#include "../Bridge/GuestMessages.h"
#include <cstdio>

namespace Win32Bridge { namespace Bridge {
HLOCAL WINAPI BridgeLocalAlloc(UINT flags, SIZE_T size) { return ::GlobalAlloc(flags, size); }

GuestResourceStatus FindGuestResource(HMODULE module, LPCWSTR type, LPCWSTR name,
    LANGID language, bool exact, GuestResourceData* table)
{
    static const BYTE bytes[] = {
        1,0,0,0, 40,0,0,0, 41,0,0,0, 16,0,0,0,
        8,0,0,0, 'A','%','1',0,
        12,0,1,0, 'W',0,'%',0,'1',0,0,0
    };
    if (module || type != MAKEINTRESOURCEW(11) || name != MAKEINTRESOURCEW(1))
        return GuestResourceStatus::TypeNotFound;
    if (exact && language != 0x409) return GuestResourceStatus::LanguageNotFound;
    table->data = bytes;
    table->size = sizeof(bytes);
    return GuestResourceStatus::Success;
}
}}

bool CheckMessages()
{
    using namespace Win32Bridge::Bridge;
    using GuestMessages::Format;
    DWORD error = 0;
    WCHAR w[512]{}, reference[512]{};
    char a[32]{};
    DWORD_PTR args[] = {42};
    auto inserts = reinterpret_cast<va_list*>(args);
    const DWORD systemFlags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD moduleFlags = FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_ARGUMENT_ARRAY;
    const DWORD count = ::FormatMessageW(systemFlags, nullptr, 5, 0, reference, 512, nullptr);
    if (!count || Format(::FormatMessageW, systemFlags | FORMAT_MESSAGE_FROM_HMODULE,
        nullptr, 5, 0, w, 512, nullptr, error) != count || wcscmp(reference, w)) return false;
    if (Format(::FormatMessageW, FORMAT_MESSAGE_FROM_STRING | FORMAT_MESSAGE_ARGUMENT_ARRAY,
        L"%1!04X!", 0, 0, w, 512, inserts, error) != 4 || wcscmp(w, L"002A")) return false;
    if (Format(::FormatMessageW, systemFlags, nullptr, 5, 0, w, 1, nullptr, error)
        || error != ERROR_INSUFFICIENT_BUFFER) return false;
    args[0] = reinterpret_cast<DWORD_PTR>("ok");
    if (Format(::FormatMessageA, moduleFlags, nullptr, 41, 0x409, a, 32, inserts, error) != 3
        || strcmp(a, "Wok")) return false;
    args[0] = reinterpret_cast<DWORD_PTR>(L"ok");
    LPWSTR result = nullptr;
    if (Format(::FormatMessageW, moduleFlags | FORMAT_MESSAGE_ALLOCATE_BUFFER, nullptr,
        40, 0, reinterpret_cast<LPWSTR>(&result), 128, inserts, error) != 3 || !result) return false;
    const bool valid = !wcscmp(result, L"Aok") && ::GlobalSize(result) >= 128 * sizeof(WCHAR);
    if (::GlobalFree(result) || !valid) return false;
    if (Format(::FormatMessageW, moduleFlags, nullptr, 40, 0x416, w, 512, inserts, error)
        || error != ERROR_RESOURCE_LANG_NOT_FOUND) return false;
    GuestResourceData table;
    FindGuestResource(nullptr, MAKEINTRESOURCEW(11), MAKEINTRESOURCEW(1), 0, false, &table);
    std::wstring text;
    while (table.size)
    {
        --table.size;
        if (GuestMessages::ReadEntry(table, 41, text) != ERROR_INVALID_DATA) return false;
    }
    return true;
}
