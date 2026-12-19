#pragma once
#include "Tiramisu/x86_cpu.h"
#include <map>
#include <new>
#include <string_view>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    // Bulk host writes bypass the interpreter's per-store checks. Only
    // invalidate blocks if a destination page actually held decoded code.
    inline void NoteWrite(x86_context* cpu, uint32_t address, uint32_t bytes)
    {
        if (!bytes) return;
        const auto last = (address + bytes - 1) >> X86_PAGE_SHIFT;
        for (auto page = address >> X86_PAGE_SHIFT; page <= last; ++page)
            x86_note_code_write(cpu, page << X86_PAGE_SHIFT);
    }

    // Host allocations cannot be returned to PE32 code. Keep bookkeeping
    // outside guest memory and grow the committed prefix of a free VA range.
    class Heap
    {
        struct Block { uint32_t requested, span, owner; };
        std::map<uint32_t, Block> live;
        uint32_t first = 0, limit = 0, committed = 0, hint = 0;

        static uint32_t Span(uint32_t bytes)
        {
            if (bytes > UINT32_MAX - 15) return 0;
            return bytes ? (bytes + 15) & ~15u : 16;
        }
        template<class Commit>
        bool Grow(uint32_t end, Commit& commit)
        {
            if (end <= committed) return true;
            const uint32_t top = (end + 4095) & ~4095u;
            if (top < end || top > limit || !commit(committed, top - committed)) return false;
            committed = top;
            return true;
        }
        uint32_t Gap(uint32_t start, uint32_t span) const
        {
            auto it = live.lower_bound(start);
            if (it != live.begin())
            {
                auto previous = it;
                --previous;
                const auto end = previous->first + previous->second.span;
                if (end > start) start = end;
            }
            for (; it != live.end(); ++it)
            {
                if (span <= it->first - start) return start;
                start = it->first + it->second.span;
            }
            return span <= limit - start ? start : 0;
        }
    public:
        void InitializeRange(uint32_t begin, uint32_t end)
        {
            live.clear();
            committed = first = hint = begin;
            limit = end;
        }
        void Initialize(uint32_t image, uint32_t length, uint32_t stack)
        {
            live.clear();
            constexpr uint32_t low = 0x10000;
            first = limit = committed = hint = 0;
            if (image < low || image > stack || length > stack - image ||
                ((image | length | stack) & 4095)) return;
            const bool before = image - low > stack - image - length;
            committed = first = hint = before ? low : image + length;
            limit = before ? image : stack;
        }
        uint32_t Size(uint32_t owner, uint32_t address) const
        {
            const auto it = live.find(address);
            return it != live.end() && it->second.owner == owner ? it->second.requested : UINT32_MAX;
        }
        bool Free(uint32_t owner, uint32_t address)
        {
            if (!address) return true;
            auto it = live.find(address);
            if (it == live.end() || it->second.owner != owner) return false;
            live.erase(it);
            if (address < hint) hint = address;
            return true;
        }
        template<class Commit>
        uint32_t Allocate(x86_context* cpu, uint32_t owner, uint32_t bytes, bool zero, Commit& commit)
        {
            const uint32_t span = Span(bytes);
            if (!span || !first) return 0;
            uint32_t address = Gap(hint, span);
            if (!address && hint != first) address = Gap(first, span);
            if (!address || !Grow(address + span, commit)) return 0;
            try
            {
                if (!live.emplace(address, Block{bytes, span, owner}).second) return 0;
            }
            catch (const std::bad_alloc&) { return 0; }
            hint = address + span;
            if (zero && bytes)
            {
                memset(cpu->mem.base + address, 0, bytes);
                NoteWrite(cpu, address, bytes);
            }
            return address;
        }
        template<class Commit>
        uint32_t Resize(x86_context* cpu, uint32_t owner, uint32_t address, uint32_t bytes,
                        bool zero, bool inPlace, Commit& commit)
        {
            auto it = live.find(address);
            const uint32_t span = Span(bytes);
            if (!span || it == live.end() || it->second.owner != owner) return 0;
            auto next = it;
            ++next;
            const uint32_t room = (next == live.end() ? limit : next->first) - address;
            const uint32_t old = it->second.requested;
            if (span <= room && Grow(address + span, commit))
            {
                if (zero && bytes > old)
                {
                    memset(cpu->mem.base + address + old, 0, bytes - old);
                    NoteWrite(cpu, address + old, bytes - old);
                }
                if (span < it->second.span && hint > address + span) hint = address + span;
                it->second = {bytes, span, owner};
                return address;
            }
            if (inPlace) return 0;
            const auto moved = Allocate(cpu, owner, bytes, zero, commit);
            if (!moved) return 0;
            memcpy(cpu->mem.base + moved, cpu->mem.base + address, old < bytes ? old : bytes);
            NoteWrite(cpu, moved, old < bytes ? old : bytes);
            Free(owner, address);
            return moved;
        }
    };

    // Only pass validated spans to the native CRT. A host pointer is never
    // exposed to the caller, including on pointer-returning string operations.
    inline uint32_t CrtMemory(x86_context* cpu, std::wstring_view name,
        uint32_t a, uint32_t b, uint32_t count)
    {
        if (name == L"strlen" || name == L"wcslen" || name == L"strcmp" ||
            name == L"wcscmp" || name == L"strncmp" || name == L"wcsncmp")
        {
            const bool wide = name.front() == L'w';
            const bool length = name == L"strlen" || name == L"wcslen";
            const uint32_t limit = name == L"strncmp" || name == L"wcsncmp" ? count : UINT32_MAX;
            for (uint32_t i = 0; i < limit; ++i)
            {
                const auto x = wide ? x86_mem_read16(cpu, a) : x86_mem_read8(cpu, a);
                const auto y = length ? x : wide ? x86_mem_read16(cpu, b) : x86_mem_read8(cpu, b);
                if (cpu->execution != X86_EXEC_OK) return 0;
                if (x != y) return x < y ? UINT32_MAX : 1;
                if (!x) return length ? i : 0;
                a += wide ? 2 : 1;
                b += wide ? 2 : 1;
            }
            return 0;
        }
        if (count && (!x86_span_mapped(cpu, a, count) ||
            ((name == L"memcpy" || name == L"memmove" || name == L"memcmp") &&
             !x86_span_mapped(cpu, b, count))))
        {
            cpu->execution = X86_EXEC_MEMORY;
            return 0;
        }
        if (!count) return name == L"memcmp" || name == L"memchr" ? 0 : a;
        auto data = cpu->mem.base + a;
        if (name == L"memcmp") return static_cast<uint32_t>(memcmp(data, cpu->mem.base + b, count));
        if (name == L"memchr")
        {
            const auto match = static_cast<const uint8_t*>(memchr(data, static_cast<uint8_t>(b), count));
            return match ? static_cast<uint32_t>(match - cpu->mem.base) : 0;
        }
        if (name == L"memset") memset(data, static_cast<uint8_t>(b), count);
        else if (name == L"memcpy" || name == L"memmove") memmove(data, cpu->mem.base + b, count);
        else { cpu->execution = X86_EXEC_UNHANDLED_TRAP; return 0; }
        NoteWrite(cpu, a, count);
        return a;
    }

    template<class Commit>
    uint32_t CrtCall(x86_context* cpu, Heap& heap, uint32_t owner, uint32_t errorAddress,
        std::wstring_view name, uint32_t a, uint32_t b, uint32_t count, Commit& commit)
    {
        if (name == L"_errno") return errorAddress;
        if (name == L"free" || (name == L"realloc" && a && !b))
        {
            if (!heap.Free(owner, a)) x86_mem_write32(cpu, errorAddress, 22); // EINVAL
            return 0;
        }
        if (name == L"_msize")
        {
            const auto size = heap.Size(owner, a);
            if (size == UINT32_MAX) x86_mem_write32(cpu, errorAddress, 22);
            return size;
        }
        uint32_t result = 0;
        if (name == L"malloc") result = heap.Allocate(cpu, owner, a, false, commit);
        else if (name == L"calloc")
        {
            if (!a || b <= UINT32_MAX / a) result = heap.Allocate(cpu, owner, a * b, true, commit);
        }
        else if (name == L"realloc")
        {
            if (a && heap.Size(owner, a) == UINT32_MAX)
            {
                x86_mem_write32(cpu, errorAddress, 22);
                return 0;
            }
            result = a ? heap.Resize(cpu, owner, a, b, false, false, commit)
                       : heap.Allocate(cpu, owner, b, false, commit);
        }
        else return CrtMemory(cpu, name, a, b, count);
        if (!result) x86_mem_write32(cpu, errorAddress, 12); // ENOMEM
        return result;
    }
} } }
