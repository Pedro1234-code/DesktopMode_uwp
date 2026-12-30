#pragma once
#include <string>

namespace Win32Bridge { namespace Bridge {
    namespace LiberNTGraphics
    {
        constexpr wchar_t User[] = L"libernt-user32.dll";
        constexpr wchar_t Gdi[] = L"libernt-gdi32.dll";
        constexpr wchar_t Services[] = L"bridgewin32u.dll";

        inline bool IsProvider(const std::wstring& leaf)
        {
            return leaf == User || leaf == Gdi || leaf == Services;
        }

        // A provider calls back into the standard guest imports. It must never
        // bind those calls back to itself (including via the service DLL).
        inline const wchar_t* Provider(const std::wstring& library, const std::wstring& name,
            const std::wstring& importer)
        {
            if (IsProvider(importer)) return nullptr;
            const bool user = !_wcsicmp(library.c_str(), L"user32.dll");
            if (!user && _wcsicmp(library.c_str(), L"gdi32.dll")) return nullptr;
            struct Entry { bool user; const wchar_t* name; };
            static constexpr Entry exports[] = {
#define LIBERNT_WIDE_NAME(x) L##x
#define LIBERNT_USER(x) {true, LIBERNT_WIDE_NAME(#x)},
#define LIBERNT_GDI(x) {false, LIBERNT_WIDE_NAME(#x)},
#include "LiberNTGraphics.inc"
#undef LIBERNT_GDI
#undef LIBERNT_USER
#undef LIBERNT_WIDE_NAME
            };
            for (const auto& entry : exports)
                if (entry.user == user && name == entry.name) return user ? User : Gdi;
            return nullptr;
        }
    }
}}
