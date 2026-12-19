#pragma once
#include "GuestX86Imports.h"
#include <cerrno>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    // MS CRT flag values differ from x87 and MXCSR bit positions.
    namespace FloatControl {
        constexpr DWORD Exceptions = 0x8001f, Round = 0x300, Precision = 0x30000,
            InfinityMode = 0x40000, Denormals = 0x3000000;
        constexpr DWORD ExceptionBits[] = {0x10, 0x80000, 8, 4, 2, 1};
        constexpr DWORD DenormalBits[] = {0, 0x8040, 0x40, 0x8000};

        inline DWORD Status(DWORD bits)
        {
            DWORD flags = 0;
            for (unsigned i = 0; i < 6; ++i)
                if (bits & (1u << i)) flags |= ExceptionBits[i];
            return flags;
        }
        inline DWORD Control(DWORD& bits, bool sse, DWORD value, DWORD mask)
        {
            const unsigned shift = sse ? 7 : 0;
            const unsigned rounding = sse ? 13 : 10;
            DWORD flags = Status(bits >> shift) | (((bits >> rounding) & 3) << 8);
            if (sse)
            {
                for (DWORD i = 0; i < 4; ++i)
                    if ((bits & 0x8040) == DenormalBits[i]) flags |= i << 24;
                mask &= Exceptions | Round | Denormals;
            }
            else
            {
                if ((bits & 0x300) == 0) flags |= 0x20000;
                if ((bits & 0x300) == 0x200) flags |= 0x10000;
                if (bits & 0x1000) flags |= InfinityMode;
                mask &= Exceptions | Round | Precision | InfinityMode;
            }
            if (!mask) return flags;
            flags = (flags & ~mask) | (value & mask);
            bits &= ~((0x3fu << shift) | (3u << rounding));
            for (unsigned i = 0; i < 6; ++i)
                if (flags & ExceptionBits[i]) bits |= 1u << (i + shift);
            bits |= ((flags >> 8) & 3) << rounding;
            if (sse) bits = (bits & ~0x8040u) | DenormalBits[(flags >> 24) & 3];
            else
            {
                if (mask & Precision)
                    bits = (bits & ~0x300u) | ((flags & Precision) == 0 ? 0x300u :
                        (flags & Precision) == 0x10000 ? 0x200u : 0u);
                if (mask & InfinityMode) bits = (bits & ~0x1000u) | ((flags & InfinityMode) >> 6);
            }
            return flags;
        }

        inline DWORD Call(x86_context* cpu, std::wstring_view name, const DWORD* a, DWORD error)
        {
            auto& r = cpu->regs;
            if (name == L"_fpreset" || name == L"fpreset")
            {
                r.fpu_cw = 0x027f;
                r.fpu_sw = 0;
                r.fpu_tw = 0xffff;
                r.fpu_top = 0;
                memset(r.fpu_tags, 3, sizeof(r.fpu_tags));
                r.mxcsr = 0x1f80;
                return 0;
            }
            if (name == L"_statusfp" || name == L"_statusfp2" || name == L"_clearfp")
            {
                const DWORD x = Status(r.fpu_sw), s = Status(r.mxcsr);
                if (name == L"_statusfp2")
                {
                    if (a[1]) x86_mem_write32(cpu, a[1], x);
                    if (a[2]) x86_mem_write32(cpu, a[2], s);
                }
                if (name == L"_clearfp") { r.fpu_sw &= 0x7f00; r.mxcsr &= ~0x3fu; }
                return x | s;
            }
            const bool split = name == L"__control87_2", secure = name == L"_controlfp_s";
            const DWORD value = a[secure ? 2 : 1];
            DWORD mask = a[secure ? 3 : 2];
            const bool invalid = secure && (value & mask & ~(Exceptions | Round | Precision | InfinityMode | Denormals));
            if (invalid) { mask = 0; x86_mem_write32(cpu, error, EINVAL); }
            if (!split && name != L"_control87") mask &= ~0x80000u;
            DWORD cw = r.fpu_cw, mx = r.mxcsr;
            const DWORD x = Control(cw, false, value, split && !a[3] ? 0 : mask);
            const DWORD s = Control(mx, true, value, split && !a[4] ? 0 : mask);
            r.fpu_cw = WORD(cw);
            r.mxcsr = mx;
            if (split)
            {
                if (a[3]) x86_mem_write32(cpu, a[3], x);
                if (a[4]) x86_mem_write32(cpu, a[4], s);
                return 1;
            }
            const DWORD flags = x | s | (((x ^ s) & (Exceptions | Round)) ? 0x80000000u : 0u);
            if (!secure) return flags;
            if (a[1]) x86_mem_write32(cpu, a[1], flags);
            return invalid ? EINVAL : 0;
        }
    }
} } }
