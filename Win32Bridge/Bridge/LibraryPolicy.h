#pragma once
#include <cwchar>

namespace Win32Bridge { namespace Bridge {
    enum class LibraryPreference { BridgeFirst, GuestForExplicitLoad, GuestForAllImports };

    // Applies after API-set normalization and below an explicit app-local override.
    inline LibraryPreference PreferredLibraryProvider(const wchar_t* library)
    {
        // STL objects, allocators and exception helpers must share one runtime image.
        if (!_wcsicmp(library, L"msvcp140.dll") || !_wcsicmp(library, L"msvcp140_app.dll"))
            return LibraryPreference::GuestForAllImports;
        // Preserve existing static bindings for services that own virtual handles.
        constexpr const wchar_t* explicitLoads[] = {
            L"dwmapi.dll", L"uxtheme.dll", L"wer.dll", L"powrprof.dll", L"winmm.dll"
        };
        for (const auto* candidate : explicitLoads)
            if (!_wcsicmp(library, candidate)) return LibraryPreference::GuestForExplicitLoad;
        return LibraryPreference::BridgeFirst;
    }
}}
