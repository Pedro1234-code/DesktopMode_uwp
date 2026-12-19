#pragma once
#include "GuestX86Resources.h"

namespace Win32Bridge { namespace Bridge { namespace I386 {
namespace Messages {
    constexpr DWORD MaxChars = 65535;

    inline DWORD Decode(const BYTE* src, DWORD size, bool ansi, std::wstring& text)
    {
        if (!ansi)
        {
            if (size & 1) return ERROR_INVALID_DATA;
            text.resize(size / 2);
            if (size) memcpy(text.data(), src, size);
        }
        else
        {
            text.resize(size);
            const int n = size ? BridgeMultiByteToWideChar(BridgeGetACP(), 0,
                reinterpret_cast<LPCCH>(src), size, text.data(), size) : 0;
            if (!n && size) return ERROR_NO_UNICODE_TRANSLATION;
            text.resize(n);
        }
        const auto end = text.find(wchar_t(0));
        if (end != std::wstring::npos) text.resize(end);
        return 0;
    }

    inline DWORD ReadString(x86_context* c, DWORD address, bool ansi, std::wstring& text)
    {
        const DWORD stride = ansi ? 1 : 2;
        if (!address) return ERROR_NOACCESS;
        for (DWORD n = 0; n <= MaxChars; ++n)
        {
            const DWORD p = address + n * stride;
            if (p < address || !x86_span_mapped(c, p, stride)) return ERROR_NOACCESS;
            if (!(ansi ? x86_mem_read8(c, p) : x86_mem_read16(c, p)))
                return Decode(c->mem.base + address, n * stride, ansi, text);
        }
        return ERROR_MORE_DATA;
    }

    // Like RtlFindMessage in ReactOS, locate the block by ID, then walk
    // variable-length entries. Every offset is relative to the resource.
    inline DWORD FromModule(x86_context* c, const Modules& modules, Resources& resources,
        DWORD module, DWORD id, DWORD language, DWORD error, std::wstring& text)
    {
        DWORD args[] = {0, module, 11, 1, language};
        const DWORD handle = resources.Call(c, modules, L"FindResourceExW", args, error);
        if (!handle) return x86_mem_read32(c, error);
        args[2] = handle;
        const DWORD size = resources.Call(c, modules, L"SizeofResource", args, error);
        const DWORD base = resources.Call(c, modules, L"LoadResource", args, error);
        if (!base || size < 4 || !x86_span_mapped(c, base, size)) return ERROR_INVALID_DATA;
        const DWORD blocks = x86_mem_read32(c, base);
        if (blocks > (size - 4) / 12) return ERROR_INVALID_DATA;
        for (DWORD i = 0; i < blocks; ++i)
        {
            const DWORD block = base + 4 + i * 12;
            const DWORD low = x86_mem_read32(c, block), high = x86_mem_read32(c, block + 4);
            if (id < low || id > high) continue;
            DWORD offset = x86_mem_read32(c, block + 8);
            if (offset < 4 + blocks * 12) return ERROR_INVALID_DATA;
            for (DWORD index = low; ; ++index)
            {
                if (offset > size - 4) return ERROR_INVALID_DATA;
                const DWORD length = x86_mem_read16(c, base + offset);
                if (length < 4 || length > size - offset) return ERROR_INVALID_DATA;
                if (index == id)
                {
                    const WORD encoding = x86_mem_read16(c, base + offset + 2);
                    if (encoding > 1) return ERROR_NOT_SUPPORTED;
                    return Decode(c->mem.base + base + offset + 4, length - 4, !encoding, text);
                }
                offset += length;
            }
        }
        return ERROR_MR_MID_NOT_FOUND;
    }

    inline DWORD Insert(x86_context* c, DWORD word, bool ansi, std::wstring_view format, std::wstring& value)
    {
        size_t i = 0;
        const bool zero = !format.empty() && format.front() == L'0';
        DWORD width = 0;
        while (i < format.size() && format[i] >= '0' && format[i] <= '9')
        {
            width = width * 10 + (format[i++] - '0');
            if (width > MaxChars) return ERROR_MORE_DATA;
        }
        const auto spec = format.substr(i);
        if (spec == L"s" || spec == L"S" || spec == L"ls" || spec == L"hs" || spec == L"ws")
        {
            const bool narrow = spec == L"s" ? ansi : spec == L"S" ? !ansi : spec == L"hs";
            const DWORD status = ReadString(c, word, narrow, value);
            if (status) return status;
        }
        else
        {
            const auto type = spec.size() == 2 && spec.front() == L'l' ? spec.substr(1) : spec;
            if (type == L"u") value = std::to_wstring(word);
            else if (type == L"d" || type == L"i") value = std::to_wstring(LONG(word));
            else if (type == L"x" || type == L"X")
            {
                const auto digits = type == L"x" ? L"0123456789abcdef" : L"0123456789ABCDEF";
                do { value.insert(value.begin(), digits[word & 15]); word >>= 4; } while (word);
            }
            else return ERROR_NOT_SUPPORTED;
        }
        if (width > value.size())
            value.insert(zero && !value.empty() && value.front() == '-' ? 1 : 0, width - value.size(), zero ? L'0' : L' ');
        return 0;
    }

    inline DWORD Render(x86_context* c, bool ansi, DWORD flags, DWORD args,
        const std::wstring& source, std::wstring& result)
    {
        const DWORD width = flags & 0xff;
        DWORD array = 0;
        size_t line = 0, space = std::wstring::npos;
        for (size_t i = 0; i < source.size(); ++i)
        {
            wchar_t ch = source[i];
            if (ch == '\r' || ch == '\n')
            {
                if (ch == '\r' && i + 1 < source.size() && source[i + 1] == '\n') ++i;
                if (width) ch = ' ';
                else { result += L"\r\n"; continue; }
            }
            if (ch == '%' && !(flags & FORMAT_MESSAGE_IGNORE_INSERTS))
            {
                if (++i == source.size()) return ERROR_INVALID_PARAMETER;
                ch = source[i];
                if (ch == '0') break;
                if (ch == 'n') { result += L"\r\n"; line = result.size(); space = std::wstring::npos; continue; }
                if (ch == 'r') ch = '\r';
                else if (ch == 't') ch = '\t';
                else if (ch == 'b') ch = ' ';
                else if (ch >= '1' && ch <= '9')
                {
                    DWORD index = ch - '1';
                    if (i + 1 < source.size() && source[i+1] >= '0' && source[i+1] <= '9')
                        index = (index + 1) * 10 + (source[++i] - '0') - 1;
                    std::wstring_view spec = L"s";
                    if (i + 1 < source.size() && source[i+1] == '!')
                    {
                        const auto end = source.find(L'!', i + 2);
                        if (end == std::wstring::npos) return ERROR_INVALID_PARAMETER;
                        spec = std::wstring_view(source).substr(i + 2, end - (i + 2));
                        i = end;
                    }
                    if (!array)
                    {
                        if (!args || !x86_span_mapped(c, args, 4)) return ERROR_INVALID_PARAMETER;
                        array = flags & FORMAT_MESSAGE_ARGUMENT_ARRAY ? args : x86_mem_read32(c, args);
                    }
                    if (!array || !x86_span_mapped(c, array, 4 * (index + 1))) return ERROR_NOACCESS;
                    std::wstring value;
                    const DWORD status = Insert(c, x86_mem_read32(c, array + index * 4), ansi, spec, value);
                    if (status) return status;
                    if (result.size() + value.size() > MaxChars) return ERROR_MORE_DATA;
                    result += value;
                    continue;
                }
            }
            if (ch == ' ' || ch == '\t') space = result.size();
            result += ch;
            if (width && width != 255 && result.size() - line > width && space != std::wstring::npos)
            {
                result.replace(space, 1, L"\r\n");
                line = space + 2;
                space = std::wstring::npos;
            }
            if (result.size() > MaxChars) return ERROR_MORE_DATA;
        }
        return result.size() > MaxChars ? ERROR_MORE_DATA : 0;
    }
    template<class Commit>
    DWORD Format(x86_context* c, const Modules& modules, Resources& resources, Heap& heap, Commit& commit,
                 DWORD owner, DWORD error, const DWORD* a, bool ansi)
    {
        const DWORD flags = a[1], dest = a[5], capacity = a[6];
        auto fail = [&](DWORD status) -> DWORD { x86_mem_write32(c, error, status); return 0; };
        const bool allocate = (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) != 0;
        const bool literal = (flags & FORMAT_MESSAGE_FROM_STRING) != 0;
        const bool module = (flags & FORMAT_MESSAGE_FROM_HMODULE) != 0;
        const bool system = (flags & FORMAT_MESSAGE_FROM_SYSTEM) != 0;
        if (!dest || (literal && (module || system)) || !(literal || module || system))
            return fail(ERROR_INVALID_PARAMETER);
        if (allocate && !x86_span_mapped(c, dest, 4)) return fail(ERROR_NOACCESS);
        std::wstring source, rendered;
        DWORD status = ERROR_MR_MID_NOT_FOUND;
        if (literal) status = ReadString(c, a[2], ansi, source);
        else if (module) status = FromModule(c, modules, resources, a[2], a[3], a[4], error, source);
        if (status && system)
        {
            // Resolve only a system message ID. Guest addresses and arguments
            // never cross into the host message formatter.
            source.resize(MaxChars + 1);
            const DWORD length = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, a[3], a[4], source.data(), DWORD(source.size()), nullptr);
            if (!length) return fail(::GetLastError());
            source.resize(length);
            status = 0;
        }
        if (status) return fail(status);
        status = Render(c, ansi, flags, a[7], source, rendered);
        if (status) return fail(status);
        const DWORD stride = ansi ? 1 : 2;
        DWORD count = DWORD(rendered.size()) + 1;
        if (ansi)
        {
            count = BridgeWideCharToMultiByte(BridgeGetACP(), 0, rendered.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (!count) return fail(ERROR_NO_UNICODE_TRANSLATION);
        }
        if (count > 131072 / stride) return fail(ERROR_MORE_DATA);
        DWORD address = dest;
        if (allocate)
        {
            if (capacity > MAXDWORD / stride) return fail(ERROR_NOT_ENOUGH_MEMORY);
            address = heap.Allocate(c, owner, (std::max)(capacity, count) * stride, true, commit);
            if (!address) return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
        else if (count > capacity) return fail(ERROR_INSUFFICIENT_BUFFER);
        else if (!x86_span_mapped(c, dest, count * stride)) return fail(ERROR_NOACCESS);
        if (ansi)
        {
            if (!BridgeWideCharToMultiByte(BridgeGetACP(), 0, rendered.c_str(), -1,
                reinterpret_cast<char*>(c->mem.base + address), count, nullptr, nullptr))
            {
                if (allocate) heap.Free(owner, address);
                return fail(ERROR_NO_UNICODE_TRANSLATION);
            }
        }
        else memcpy(c->mem.base + address, rendered.c_str(), count * stride);
        NoteWrite(c, address, count * stride);
        if (allocate) x86_mem_write32(c, dest, address);
        return count - 1;
    }
} } } }
