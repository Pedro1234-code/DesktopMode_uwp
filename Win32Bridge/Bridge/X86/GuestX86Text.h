#pragma once
#include "GuestX86Imports.h"
#include "GuestX86Heap.h"
#include <cerrno>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    // Read only as far as the operation requires. A bounded string can end
    // exactly at a page boundary without a terminator in the following page.
    inline DWORD CallCrtText(x86_context* cpu, const Entry& entry, const DWORD* a, DWORD error)
    {
        using namespace TextFlags;
        const unsigned flags = entry.textFlags;
        const bool wide = (flags & Wide) != 0, secure = (flags & Secure) != 0;
        const bool large = (flags & LongLong) != 0, unsign = (flags & Unsigned) != 0;
        const DWORD stride = wide ? 2 : 1;
        auto read = [&](DWORD address) -> DWORD {
            return wide ? x86_mem_read16(cpu, address) : x86_mem_read8(cpu, address);
        };
        auto write = [&](DWORD address, DWORD ch) {
            if (wide) x86_mem_write16(cpu, address, WORD(ch));
            else x86_mem_write8(cpu, address, BYTE(ch));
        };
        auto failure = [&](DWORD status, DWORD dest = 0) {
            if (dest) write(dest, 0);
            x86_mem_write32(cpu, error, status);
            return status;
        };
        auto digit = [](DWORD ch) -> DWORD {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'z') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'Z') return ch - 'A' + 10;
            return 36;
        };
        const DWORD first = a[1], second = a[2];
        if (entry.text == TextOp::Parse)
        {
            const bool decimal = (flags & Decimal) != 0;
            DWORD base = decimal ? 10 : a[3], p = first;
            if (large) cpu->regs.edx = 0;
            if (!first || base == 1 || base > 36)
            {
                failure(EINVAL);
                return 0;
            }
            DWORD ch = read(p);
            while (ch == ' ' || (ch >= 9 && ch <= 13)) { p += stride; ch = read(p); }
            const bool negative = ch == '-';
            if (negative || ch == '+') { p += stride; ch = read(p); }
            if ((!base || base == 16) && ch == '0' && (read(p + stride) | 32u) == 'x' &&
                digit(read(p + 2 * stride)) < 16)
            {
                base = 16;
                p += 2 * stride;
                ch = read(p);
            }
            if (!base) base = ch == '0' ? 8 : 10;
            const DWORD start = p;
            const uint64_t mask = large ? UINT64_MAX : UINT32_MAX;
            const uint64_t limit = unsign ? mask : (mask >> 1) + (negative ? 1 : 0);
            uint64_t value = 0;
            bool overflow = false;
            while (digit(ch) < base)
            {
                const DWORD n = digit(ch);
                if (value > (limit - n) / base) overflow = true;
                else value = value * base + n;
                p += stride;
                ch = read(p);
            }
            if (cpu->execution != X86_EXEC_OK) return 0;
            if (!decimal && second) x86_mem_write32(cpu, second, p == start ? first : p);
            if (overflow) { failure(ERANGE); value = limit; }
            if (negative && !(unsign && overflow)) value = 0ull - value;
            if (large) cpu->regs.edx = DWORD(value >> 32);
            return DWORD(value);
        }
        if (entry.text == TextOp::Format)
        {
            const DWORD index = large ? 3 : 2;
            const DWORD out = a[index], capacity = secure ? a[index + 1] : MAXDWORD;
            const DWORD base = a[index + (secure ? 2 : 1)];
            if (!out || !capacity || base < 2 || base > 36)
            {
                failure(EINVAL, out && capacity ? out : 0);
                return secure ? EINVAL : 0;
            }
            uint64_t value = large ? (uint64_t(second) << 32) | first : first;
            const bool negative = !unsign && base == 10 && (value >> (large ? 63 : 31));
            if (negative) value = large ? 0ull - value : DWORD(0u - first);
            char digits[65];
            DWORD n = 0;
            do {
                digits[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[value % base];
                value /= base;
            } while (value);
            if (negative) digits[n++] = '-';
            if (capacity <= n) return failure(ERANGE, out);
            if (!x86_span_mapped(cpu, out, (n + 1) * stride)) { cpu->execution = X86_EXEC_MEMORY; return 0; }
            for (DWORD i = 0; i < n; ++i) write(out + i * stride, digits[n - i - 1]);
            write(out + n * stride, 0);
            return secure ? 0 : out;
        }
        if (entry.text == TextOp::Length)
        {
            if (secure && !first) return 0;
            DWORD i = 0;
            while (i < second && read(first + i * stride)) ++i;
            return i;
        }
        if (entry.text == TextOp::FindChar)
        {
            DWORD match = 0;
            const DWORD needle = wide ? WORD(second) : BYTE(second);
            for (DWORD p = first; cpu->execution == X86_EXEC_OK; p += stride)
            {
                const DWORD ch = read(p);
                if (ch == needle) { match = p; if (!(flags & Reverse)) break; }
                if (!ch) break;
            }
            return match;
        }
        if (entry.text == TextOp::FindString)
        {
            if (!read(second)) return first;
            for (DWORD p = first; read(p); p += stride)
            {
                DWORD q = second;
                while (read(q) && read(q) == read(p + (q - second))) q += stride;
                if (!read(q)) return p;
                if (cpu->execution != X86_EXEC_OK) break;
            }
            return 0;
        }
        if (entry.text == TextOp::Compare)
        {
            const auto fold = [](DWORD ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32u : ch; };
            const DWORD limit = flags & Limited ? a[3] : MAXDWORD;
            for (DWORD i = 0; i < limit; ++i)
            {
                const DWORD x = fold(read(first + i * stride)), y = fold(read(second + i * stride));
                if (x != y) return x < y ? MAXDWORD : 1;
                if (!x) break;
            }
            return 0;
        }

        const bool append = entry.text == TextOp::Append;
        const bool bounded = (flags & Limited) != 0;
        const DWORD capacity = secure ? second : MAXDWORD;
        const DWORD source = secure ? a[3] : second;
        const DWORD limit = bounded ? a[secure ? 4 : 3] : MAXDWORD;
        const bool truncate = secure && bounded && limit == MAXDWORD;
        if (secure && !limit && !capacity && !first) return 0;
        if (secure && (!first || !capacity)) return failure(EINVAL);
        if (secure && !source && limit) return failure(EINVAL, first);
        DWORD offset = 0;
        if (append)
        {
            while (offset < capacity && read(first + offset * stride)) ++offset;
            if (offset == capacity) return failure(EINVAL, first);
        }
        const DWORD room = capacity - offset;
        DWORD n = 0;
        while (n < limit && n < room && read(source + n * stride)) ++n;
        if (cpu->execution != X86_EXEC_OK) return 0;
        const bool clipped = n == room;
        if (clipped && !truncate) return failure(ERANGE, first);
        if (clipped) --n;
        const bool pad = !secure && bounded && !append;
        const DWORD total = pad ? limit : n + 1;
        if (!total) return first;
        const DWORD dest = first + offset * stride;
        if (total > MAXDWORD / stride || !x86_span_mapped(cpu, dest, total * stride))
        { cpu->execution = X86_EXEC_MEMORY; return 0; }
        if (n) memmove(cpu->mem.base + dest, cpu->mem.base + source, n * stride);
        if (total > n) memset(cpu->mem.base + dest + n * stride, 0, (total - n) * stride);
        NoteWrite(cpu, dest, total * stride);
        return secure ? (clipped ? 80u : 0u) : first; // STRUNCATE
    }
} } }
