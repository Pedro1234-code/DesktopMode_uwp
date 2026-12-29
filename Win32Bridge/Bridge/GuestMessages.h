#pragma once
#include "GuestResources.h"
#include <algorithm>
#include <cstring>

namespace Win32Bridge { namespace Bridge {
HLOCAL WINAPI BridgeLocalAlloc(UINT flags, SIZE_T bytes);
namespace GuestMessages {
    // MESSAGE_RESOURCE_DATA uses resource-relative offsets. Do not assume
    // alignment, a trailing NUL, or even that the block count fits.
    inline DWORD ReadEntry(const GuestResourceData& table, DWORD id, std::wstring& text)
    {
        DWORD count;
        if (!table.data || table.size < sizeof(count)) return ERROR_INVALID_DATA;
        memcpy(&count, table.data, sizeof(count));
        if (count > (table.size - 4) / 12) return ERROR_INVALID_DATA;
        for (size_t i = 0; i < count; ++i)
        {
            DWORD block[3];
            memcpy(block, table.data + 4 + 12 * i, sizeof(block));
            if (id < block[0] || id > block[1]) continue;
            size_t offset = block[2];
            if (offset < 4 + size_t(count) * 12) return ERROR_INVALID_DATA;
            for (DWORD index = block[0]; ; ++index)
            {
                if (offset > table.size || table.size - offset < 4) return ERROR_INVALID_DATA;
                WORD fields[2];
                memcpy(fields, table.data + offset, sizeof(fields));
                if (fields[0] < 4 || fields[0] > table.size - offset) return ERROR_INVALID_DATA;
                if (index == id)
                {
                    const BYTE* bytes = table.data + offset + 4;
                    const int length = fields[0] - 4;
                    if (fields[1] == 1)
                    {
                        if (length % sizeof(wchar_t)) return ERROR_INVALID_DATA;
                        text.resize(length / sizeof(wchar_t));
                        if (length) memcpy(&text[0], bytes, length);
                    }
                    else if (!fields[1])
                    {
                        text.resize(length);
                        const int n = length ? ::MultiByteToWideChar(CP_ACP, 0,
                            reinterpret_cast<LPCSTR>(bytes), length, &text[0], length) : 0;
                        if (length && !n) return ::GetLastError();
                        text.resize(n);
                    }
                    else return ERROR_NOT_SUPPORTED;
                    const auto end = text.find(L'\0');
                    if (end != std::wstring::npos) text.resize(end);
                    return ERROR_SUCCESS;
                }
                offset += fields[0];
            }
        }
        return ERROR_MR_MID_NOT_FOUND;
    }

    inline DWORD Encode(const std::wstring& text, std::wstring& result)
    {
        result = text;
        return ERROR_SUCCESS;
    }

    inline DWORD Encode(const std::wstring& text, std::string& result)
    {
        const int n = ::WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (!n) return ::GetLastError();
        result.resize(n);
        if (!::WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, &result[0], n, nullptr, nullptr))
            return ::GetLastError();
        result.resize(n - 1);
        return ERROR_SUCCESS;
    }

    template<class Char, class Formatter>
    DWORD Format(Formatter native, DWORD flags, LPCVOID source, DWORD id, DWORD language,
        Char* buffer, DWORD capacity, va_list* arguments, DWORD& error)
    {
        error = ERROR_INVALID_PARAMETER;
        if (!buffer) return 0;
        if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) *reinterpret_cast<Char**>(buffer) = nullptr;
        std::basic_string<Char> pattern;
        if (flags & FORMAT_MESSAGE_FROM_HMODULE)
        {
            if (flags & FORMAT_MESSAGE_FROM_STRING) return 0;
            GuestResourceData table;
            const auto status = FindGuestResource(reinterpret_cast<HMODULE>(const_cast<void*>(source)),
                MAKEINTRESOURCEW(11), MAKEINTRESOURCEW(1), LOWORD(language), language != 0, &table);
            std::wstring text;
            error = status == GuestResourceStatus::Success ? ReadEntry(table, id, text) :
                status == GuestResourceStatus::LanguageNotFound ? ERROR_RESOURCE_LANG_NOT_FOUND :
                status == GuestResourceStatus::InvalidData ? ERROR_INVALID_DATA : ERROR_MR_MID_NOT_FOUND;
            flags &= ~FORMAT_MESSAGE_FROM_HMODULE;
            source = nullptr;
            if (!error)
            {
                error = Encode(text, pattern);
                if (error) return 0;
                source = pattern.c_str();
                flags = (flags & ~FORMAT_MESSAGE_FROM_SYSTEM) | FORMAT_MESSAGE_FROM_STRING;
            }
            else if (!(flags & FORMAT_MESSAGE_FROM_SYSTEM) ||
                (error != ERROR_MR_MID_NOT_FOUND && error != ERROR_RESOURCE_LANG_NOT_FOUND)) return 0;
        }
        // Only the host's own system table or a string reaches Windows.
        // Keep its allocated buffer private; guest LocalFree uses the bridge allocator.
        const bool allocate = (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) != 0;
        Char* temporary = nullptr;
        const DWORD n = native(flags, source, id, language,
            allocate ? reinterpret_cast<Char*>(&temporary) : buffer, capacity, arguments);
        error = n ? ERROR_SUCCESS : ::GetLastError();
        if (allocate && temporary)
        {
            if (n)
            {
                const size_t count = (std::max)(size_t(n) + 1, size_t(capacity));
                auto result = static_cast<Char*>(BridgeLocalAlloc(LMEM_FIXED, count * sizeof(Char)));
                if (result) memcpy(result, temporary, (size_t(n) + 1) * sizeof(Char));
                ::LocalFree(temporary);
                if (!result) { error = ERROR_NOT_ENOUGH_MEMORY; return 0; }
                *reinterpret_cast<Char**>(buffer) = result;
            }
            else ::LocalFree(temporary);
        }
        return n;
    }
}}}
