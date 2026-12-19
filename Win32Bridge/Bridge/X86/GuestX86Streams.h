#pragma once
#include "GuestX86Files.h"
#include "GuestX86Messages.h"
#include "Bridge/CRT/X86Io.h"
#include <array>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    class Streams
    {
        // MSVCRT programs can compute &_iob[index] with a 32-byte stride.
        // Only the flags and descriptor are mirrored. No host pointer is
        // stored in the wire header or accepted back from guest memory.
        struct Slot { void* stream = nullptr; int descriptor = -1; };
        std::array<Slot, StreamCount> slots{};
        static DWORD Address(DWORD index) { return StreamBase + index * StreamSize; }
        void Sync(x86_context* cpu, DWORD index, const IoRequest& q)
        {
            slots[index] = {q.stream, q.descriptor};
            x86_mem_write32(cpu, Address(index) + 12, q.flags);
            x86_mem_write32(cpu, Address(index) + 16, DWORD(q.descriptor));
        }
    public:
        void Initialize(x86_context* cpu)
        {
            for (DWORD i = 0; i < 3; ++i)
            {
                const DWORD args[] = {0, i, 0, 0};
                IoRequest q;
                InvokeIo(L"__acrt_iob_func", args, q);
                Sync(cpu, i, q);
            }
        }
        DWORD Call(x86_context* cpu, Files& files, bool ucrt, DWORD error, std::wstring_view name, const DWORD* a)
        {
            auto fail = [&](int code, DWORD result = MAXDWORD) {
                x86_mem_write32(cpu, error, code);
                return result;
            };
            if (name == L"__iob_func") return StreamBase;
            if (name == L"__acrt_iob_func")
                return a[1] < 3 && slots[a[1]].stream ? Address(a[1]) : fail(EINVAL, 0);
            if (name == L"_get_osfhandle")
            {
                const auto h = DescriptorHandle(int(a[1]));
                if (!h || h == INVALID_HANDLE_VALUE) return fail(EBADF);
                const DWORD token = files.Borrow(int(a[1]), h);
                return token == MAXDWORD ? fail(ENOMEM) : token;
            }
            IoRequest q;
            const bool secure = name == L"fopen_s" || name == L"_wfopen_s";
            const bool attach = name == L"_fdopen" || name == L"_wfdopen";
            if (secure || attach || name == L"fopen" || name == L"_wfopen")
            {
                auto reject = [&](int code) { return fail(code, secure ? DWORD(code) : 0); };
                if (secure)
                {
                    if (!a[1] || !x86_span_mapped(cpu, a[1], 4)) return reject(EINVAL);
                    x86_mem_write32(cpu, a[1], 0);
                }
                DWORD index = 3;
                while (index < StreamCount && slots[index].stream) ++index;
                if (index == StreamCount) return reject(EMFILE);
                const bool ansi = name.front() != L'_' || name == L"_fdopen";
                std::wstring path, mode;
                if ((!attach && Messages::ReadString(cpu, a[secure ? 2 : 1], ansi, path)) ||
                    Messages::ReadString(cpu, a[secure ? 3 : 2], ansi, mode)) return reject(EINVAL);
                q.path = attach ? nullptr : path.c_str();
                q.mode = mode.c_str();
                q.defaultMode = int(x86_mem_read32(cpu, CrtAddress(ucrt, FileMode)));
                q.commit = x86_mem_read32(cpu, CrtAddress(ucrt, CommitMode)) != 0;
                InvokeIo(name, a, q);
                if (!q.stream) return reject(q.error ? q.error : EIO);
                memset(cpu->mem.base + Address(index), 0, StreamSize);
                NoteWrite(cpu, Address(index), StreamSize);
                Sync(cpu, index, q);
                if (!secure) return Address(index);
                x86_mem_write32(cpu, a[1], Address(index));
                return 0;
            }
            const bool block = name == L"fread" || name == L"fwrite";
            const bool line = name == L"fgets" || name == L"fgetws";
            const bool descriptor = name.front() == L'_' && name != L"_fileno" &&
                name != L"_fseeki64" && name != L"_ftelli64" && name != L"_putws";
            const bool standardIn = name == L"getchar" || name == L"getwchar";
            const bool standardOut = name == L"putchar" || name == L"putwchar" || name == L"puts" || name == L"_putws";
            const bool second = name == L"fputs" || name == L"fputws" || name == L"fputc" ||
                name == L"putc" || name == L"putwc" || name == L"fputwc" || name == L"ungetc" || name == L"ungetwc";
            DWORD index = StreamCount;
            if (!descriptor && !(name == L"fflush" && !a[1]))
            {
                const DWORD addr = standardIn ? Address(0) : standardOut ? Address(1) :
                    a[block ? 4 : line ? 3 : second ? 2 : 1];
                index = (addr - StreamBase) / StreamSize;
                if (index >= StreamCount || addr != Address(index) || !slots[index].stream)
                    return fail(EBADF, block || line ? 0 : MAXDWORD);
                q.stream = slots[index].stream;
            }
            DWORD buffer = 0, size = 0;
            bool output = false;
            LONGLONG position = 0;
            if (block)
            {
                if (!a[2] || !a[3]) return 0;
                if (a[3] > MAXDWORD / a[2]) return fail(EINVAL, 0);
                buffer = a[1]; size = a[2] * a[3]; output = name == L"fread";
            }
            else if (line)
            {
                if (!a[2] || a[2] > INT_MAX) return fail(EINVAL, 0);
                buffer = a[1]; size = a[2] * (name == L"fgetws" ? 2 : 1); output = true;
            }
            else if (name == L"_read" || name == L"_write")
            {
                if (a[3] > INT_MAX) return fail(EINVAL);
                buffer = a[2]; size = a[3]; output = name == L"_read";
            }
            else if (name == L"fgetpos" || name == L"fsetpos")
            {
                if (!a[2] || !x86_span_mapped(cpu, a[2], 8)) return fail(EINVAL);
                memcpy(&position, cpu->mem.base + a[2], 8);
                q.buffer = &position;
            }
            else if (name == L"puts" || name == L"_putws" || name == L"fputs" || name == L"fputws")
            {
                const DWORD step = name == L"puts" || name == L"fputs" ? 1 : 2;
                buffer = a[1];
                if (!buffer) return fail(EINVAL);
                for (DWORD p = buffer; ; p += step)
                {
                    if (p < buffer || !x86_span_mapped(cpu, p, step)) return fail(EINVAL);
                    if (!(step == 1 ? x86_mem_read8(cpu, p) : x86_mem_read16(cpu, p))) break;
                }
                q.buffer = cpu->mem.base + buffer;
            }
            if (size)
            {
                if (!buffer || !x86_span_mapped(cpu, buffer, size)) return fail(EINVAL, block || line ? 0 : MAXDWORD);
                q.buffer = cpu->mem.base + buffer;
            }
            const LONGLONG result = InvokeIo(name, a, q);
            if (q.error) x86_mem_write32(cpu, error, q.error);
            if (output && size) NoteWrite(cpu, buffer, size);
            if (name == L"fgetpos" && !result)
            {
                memcpy(cpu->mem.base + a[2], &position, 8);
                NoteWrite(cpu, a[2], 8);
            }
            if (name == L"_ftelli64" || name == L"_lseeki64" || name == L"_telli64" || name == L"_filelengthi64")
                cpu->regs.edx = DWORD(ULONGLONG(result) >> 32);
            if (index < StreamCount)
            {
                if (name == L"fclose") files.ReleaseDescriptor(slots[index].descriptor);
                Sync(cpu, index, q);
            }
            if (name == L"_close" && !result) files.ReleaseDescriptor(int(a[1]));
            if (name == L"_dup2" && !result && a[1] != a[2]) files.ReleaseDescriptor(int(a[2]));
            return DWORD(result);
        }
    };
}}}
