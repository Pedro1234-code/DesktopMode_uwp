#pragma once
#include "Bridge/LiberNTGraphics.h"

namespace Win32Bridge { namespace Bridge { namespace LiberNTProviders {
    constexpr wchar_t Mmio[] = L"libernt-mmio.dll";

    inline bool IsProvider(const std::wstring& leaf)
    {
        return leaf == Mmio || LiberNTGraphics::IsProvider(leaf);
    }

    // A family with opaque handles must always resolve to one owning image.
    // Other WINMM imports such as timeGetTime retain the normal binding.
    inline const wchar_t* Provider(const std::wstring& library, const std::wstring& name,
        const std::wstring& importer)
    {
        if (importer == Mmio) return nullptr;
        if (_wcsicmp(library.c_str(), L"winmm.dll"))
            return LiberNTGraphics::Provider(library, name, importer);
        static constexpr const wchar_t* names[] = {
#define LIBERNT_MMIO_WIDEN(x) L##x
#define LIBERNT_MMIO(x) LIBERNT_MMIO_WIDEN(#x),
#include "Bridge/LiberNTMmio.inc"
#undef LIBERNT_MMIO
#undef LIBERNT_MMIO_WIDEN
        };
        for (const auto* entry : names)
            if (name == entry) return Mmio;
        return nullptr;
    }
}}}
