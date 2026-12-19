#pragma once
#include "GuestX86Modules.h"
#include "GuestX86Heap.h"
#include "Bridge/GuestResources.h"
#include "Bridge/Kernel32Shims.h"

namespace Win32Bridge { namespace Bridge { namespace I386 {
    class Resources
    {
        struct Item { DWORD module, data, size; };
        std::map<DWORD, Item> handles;
        DWORD next = 0x7e000000;

        static LPCWSTR Identifier(x86_context* c, DWORD p, bool ansi, std::wstring& text)
        {
            if (p <= 65535) return reinterpret_cast<LPCWSTR>(ULONG_PTR(p));
            const DWORD step = ansi ? 1 : 2;
            for (DWORD i = 0; i < 32768; ++i)
            {
                if (p > MAXDWORD - i * step || !x86_span_mapped(c, p + i * step, step)) break;
                if (ansi ? x86_mem_read8(c, p + i) : x86_mem_read16(c, p + i * 2)) continue;
                if (!ansi) return reinterpret_cast<LPCWSTR>(c->mem.base + p);
                text.resize(i + 1);
                if (!BridgeMultiByteToWideChar(BridgeGetACP(), 0, reinterpret_cast<LPCCH>(c->mem.base + p),
                    i + 1, text.data(), i + 1)) break;
                return text.c_str();
            }
            return nullptr;
        }
    public:
        void Forget(DWORD base)
        {
            for (auto it = handles.begin(); it != handles.end();)
                if (it->second.module == base) it = handles.erase(it);
                else ++it;
        }
        DWORD Call(x86_context* c, const Modules& modules, std::wstring_view api, const DWORD* a, DWORD error)
        {
            auto fail = [&](DWORD status) -> DWORD { x86_mem_write32(c, error, status); return 0; };
            if (api == L"FreeResource") return 0; // Resources have module lifetime.
            if (api == L"LockResource")
            {
                for (auto& h : handles) if (h.second.data == a[1]) return a[1];
                return fail(ERROR_INVALID_HANDLE);
            }
            const DWORD base = a[1] ? a[1] : c->image_va;
            if (api == L"LoadResource" || api == L"SizeofResource")
            {
                auto h = handles.find(a[2]);
                if (h == handles.end() || h->second.module != base) return fail(ERROR_INVALID_HANDLE);
                return api == L"LoadResource" ? h->second.data : h->second.size;
            }
            DWORD size = c->image_size;
            if (base != c->image_va)
            {
                const auto dll = modules.ByBase(base);
                if (!dll) return fail(ERROR_MOD_NOT_FOUND);
                size = static_cast<DWORD>(dll->image.bytes.size());
            }
            const bool string = api == L"LoadStringW" || api == L"LoadStringA";
            const bool exact = api == L"FindResourceExA" || api == L"FindResourceExW";
            const bool ansi = api.back() == L'A';
            const DWORD typeId = string ? 6 : a[exact ? 2 : 3];
            const DWORD nameId = string ? ((a[2] & 65535) >> 4) + 1 : a[exact ? 3 : 2];
            std::wstring typeBuffer, nameBuffer;
            auto type = Identifier(c, typeId, ansi, typeBuffer);
            auto name = Identifier(c, nameId, ansi, nameBuffer);
            if (!name || !type) return fail(ERROR_INVALID_PARAMETER);
            GuestResourceScope scope(c->mem.base + base, size);
            GuestResourceData data;
            const auto status = FindGuestResource(nullptr, type, name, exact ? WORD(a[4]) : 0, exact && WORD(a[4]), &data);
            if (status == GuestResourceStatus::TypeNotFound) return fail(ERROR_RESOURCE_TYPE_NOT_FOUND);
            if (status == GuestResourceStatus::LanguageNotFound) return fail(ERROR_RESOURCE_LANG_NOT_FOUND);
            if (status == GuestResourceStatus::NameNotFound) return fail(ERROR_RESOURCE_NAME_NOT_FOUND);
            if (status != GuestResourceStatus::Success || !data.data) return fail(ERROR_RESOURCE_DATA_NOT_FOUND);
            const auto offset = ULONG_PTR(data.data) - ULONG_PTR(c->mem.base + base);
            if (offset > size || data.size > size - offset) return fail(ERROR_INVALID_DATA);
            DWORD address = base + DWORD(offset);
            if (!string)
            {
                for (auto& h : handles)
                    if (h.second.module == base && h.second.data == address && h.second.size == data.size) return h.first;
                handles.emplace(next, Item{base, address, DWORD(data.size)});
                return next++;
            }
            DWORD remaining = DWORD(data.size), count = 0;
            for (DWORD i = 0; i <= (a[2] & 15); ++i)
            {
                if (remaining < 2) return fail(ERROR_INVALID_DATA);
                count = x86_mem_read16(c, address);
                remaining -= 2;
                address += 2;
                if (count * 2 > remaining) return fail(ERROR_INVALID_DATA);
                if (i == (a[2] & 15)) break;
                remaining -= count * 2;
                address += count * 2;
            }
            if (!a[4] && !ansi)
            {
                if (!x86_span_mapped(c, a[3], 4)) return fail(ERROR_NOACCESS);
                x86_mem_write32(c, a[3], address);
                return count;
            }
            if (!a[4] || a[4] > INT_MAX) return fail(ERROR_INVALID_PARAMETER);
            const DWORD width = ansi ? 1 : 2;
            if (!x86_span_mapped(c, a[3], a[4] * width)) return fail(ERROR_NOACCESS);
            BYTE* out = c->mem.base + a[3];
            if (ansi && count)
            {
                const auto src = reinterpret_cast<LPCWCH>(c->mem.base + address);
                const auto cp = BridgeGetACP();
                DWORD lo = 0, hi = count;
                while (lo < hi)
                {
                    const DWORD mid = (lo + hi + 1) / 2;
                    int bytes = BridgeWideCharToMultiByte(cp, 0, src, mid, nullptr, 0, nullptr, nullptr);
                    if (bytes > 0 && DWORD(bytes) < a[4]) lo = mid;
                    else hi = mid - 1;
                }
                if (lo && lo < count && IS_HIGH_SURROGATE(src[lo-1]) && IS_LOW_SURROGATE(src[lo])) --lo;
                count = lo ? BridgeWideCharToMultiByte(cp, 0, src, lo, reinterpret_cast<LPSTR>(out), a[4]-1, nullptr, nullptr) : 0;
            }
            else
            {
                count = (std::min)(count, a[4]-1);
                memmove(out, c->mem.base + address, count * width);
            }
            memset(out + count * width, 0, width);
            NoteWrite(c, a[3], (count + 1) * width);
            return count;
        }
    };
}}}
