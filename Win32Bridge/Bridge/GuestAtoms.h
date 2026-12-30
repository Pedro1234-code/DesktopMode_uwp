#pragma once
#include <windows.h>
#include <map>
#include <mutex>
#include <string>

namespace Win32Bridge { namespace Bridge {
    // Shared by guest processes in this shell, independent of the host atom table.
    class GuestAtoms
    {
        struct Entry { std::wstring name; DWORD references; };
        std::mutex lock;
        std::map<ATOM, Entry> entries;
    public:
        static GuestAtoms& Shared()
        {
            static GuestAtoms table;
            return table;
        }

        ATOM Lookup(LPCWSTR name, bool add)
        {
            const auto raw = reinterpret_cast<ULONG_PTR>(name);
            if (raw <= 0xffff) return raw < 0xc000 ? static_cast<ATOM>(raw) : 0;
            const size_t length = wcsnlen_s(name, 256);
            if (!length || length > 255) return 0;
            if (*name == L'#' && length > 1 && wcsspn(name + 1, L"0123456789") == length - 1)
            {
                const auto number = wcstoul(name + 1, nullptr, 10);
                return number < 0xc000 ? static_cast<ATOM>(number) : 0;
            }
            std::lock_guard<std::mutex> guard(lock);
            DWORD available = 0xc000;
            for (auto& item : entries)
            {
                if (item.first == available) ++available;
                if (CompareStringOrdinal(name, -1, item.second.name.c_str(), -1, TRUE) != CSTR_EQUAL)
                    continue;
                if (add)
                {
                    if (item.second.references == MAXDWORD) return 0;
                    ++item.second.references;
                }
                return item.first;
            }
            if (!add || available > 0xffff) return 0;
            const auto atom = static_cast<ATOM>(available);
            entries.emplace(atom, Entry{name, 1});
            return atom;
        }

        std::wstring Name(ATOM atom)
        {
            std::lock_guard<std::mutex> guard(lock);
            auto found = entries.find(atom);
            return found == entries.end() ? std::wstring{} : found->second.name;
        }

        bool Release(ATOM atom)
        {
            if (atom < 0xc000) return atom != 0;
            std::lock_guard<std::mutex> guard(lock);
            auto found = entries.find(atom);
            if (found == entries.end()) return false;
            if (--found->second.references == 0) entries.erase(found);
            return true;
        }
    };
}}
