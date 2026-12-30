#pragma once
#include "Bridge/CompatibilityCatalog.h"

namespace Win32Bridge { namespace Bridge {
    namespace HostGeometry
    {
        // Only value operations. No HWND, HDC, GDI object or callback crosses this boundary.
        inline bool CheckRectangles(HMODULE module)
        {
            using Intersect = BOOL (WINAPI*)(RECT*, const RECT*, const RECT*);
            auto intersect = reinterpret_cast<Intersect>(::GetProcAddress(module, "IntersectRect"));
            RECT first{ -4, 1, 7, 8 }, second{ 2, -3, 9, 5 };
            return intersect && intersect(&first, &first, &second) &&
                first.left == 2 && first.top == 1 && first.right == 7 && first.bottom == 5;
        }

        inline bool CheckTransforms(HMODULE module)
        {
            using Combine = BOOL (WINAPI*)(XFORM*, const XFORM*, const XFORM*);
            auto combine = reinterpret_cast<Combine>(::GetProcAddress(module, "CombineTransform"));
            XFORM first{1, 0, 0, 1, 2, -3}, second{2, 0, 0, 3, 1, 4};
            return combine && combine(&first, &first, &second) &&
                first.eM11 == 2 && first.eM22 == 3 && first.eDx == 5 && first.eDy == -5;
        }

        inline HMODULE Observe(LPCWSTR library, bool (*check)(HMODULE))
        {
            HMODULE acquired = nullptr;
            if (!::GetModuleHandleExW(0, library, &acquired)) return nullptr;
            // Successful bindings outlive individual guests and their cached import addresses.
            if (check(acquired)) return acquired;
            ::FreeLibrary(acquired);
            return nullptr;
        }

        inline FARPROC Lookup(const ImportedSymbol& symbol)
        {
            if (symbol.importedByOrdinal) return nullptr;
            if (_wcsicmp(symbol.library.c_str(), L"user32.dll") == 0)
            {
                struct Entry { LPCWSTR name; LPCSTR exportName; };
                static constexpr Entry entries[] = {
                    {L"CopyRect", "CopyRect"}, {L"EqualRect", "EqualRect"},
                    {L"InflateRect", "InflateRect"}, {L"IntersectRect", "IntersectRect"},
                    {L"IsRectEmpty", "IsRectEmpty"}, {L"OffsetRect", "OffsetRect"},
                    {L"PtInRect", "PtInRect"}, {L"SetRect", "SetRect"},
                    {L"SetRectEmpty", "SetRectEmpty"}, {L"SubtractRect", "SubtractRect"},
                    {L"UnionRect", "UnionRect"}
                };
                for (const auto& entry : entries)
                {
                    if (symbol.name != entry.name) continue;
                    static HMODULE user = Observe(L"user32.dll", CheckRectangles);
                    return user ? ::GetProcAddress(user, entry.exportName) : nullptr;
                }
            }
            if (symbol.name == L"CombineTransform" && _wcsicmp(symbol.library.c_str(), L"gdi32.dll") == 0)
            {
                static HMODULE gdi = Observe(L"gdi32.dll", CheckTransforms);
                return gdi ? ::GetProcAddress(gdi, "CombineTransform") : nullptr;
            }
            return nullptr;
        }
    }

    inline ImportResolution ResolveHostGeometry(const ImportedSymbol& symbol)
    {
        const DWORD saved = ::GetLastError();
        const auto address = HostGeometry::Lookup(symbol);
        ::SetLastError(saved);
        if (address)
            return { ImportDisposition::NeedsBridge, L"Host geometry: value-only USER32/GDI32 export.",
                reinterpret_cast<ULONGLONG>(address) };
        return { ImportDisposition::Unsupported, L"", 0 };
    }
}}
