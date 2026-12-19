#pragma once
#include "GuestX86Heap.h"
#include "GuestX86Imports.h"
#include "Bridge/CRT/MsvcrtShims.h"
#include "Bridge/Kernel32Shims.h"
#include <cerrno>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    class Startup
    {
        struct Arguments { DWORD vector = 0, count = 0; };
        Arguments arguments[2][2]; // [expanded][wide]
        DWORD environments[2]{}, tails[2]{};
        static constexpr DWORD StorageOwner = 0x7f070000u;

        template<class Commit>
        static DWORD CopyString(x86_context* cpu, Heap& heap, Commit& commit, LPCWSTR text, bool wide)
        {
            const size_t length = wcslen(text);
            if (length >= INT_MAX) return 0;
            const int bytes = wide ? 0 : BridgeWideCharToMultiByte(BridgeGetACP(), 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (!wide && bytes <= 0) return 0;
            const DWORD size = wide ? DWORD((length + 1) * sizeof(wchar_t)) : DWORD(bytes);
            const DWORD address = heap.Allocate(cpu, StorageOwner, size, false, commit);
            if (!address) return 0;
            auto dest = cpu->mem.base + address;
            if (wide) memcpy(dest, text, size);
            else if (!BridgeWideCharToMultiByte(BridgeGetACP(), 0, text, -1,
                reinterpret_cast<char*>(dest), bytes, nullptr, nullptr))
            {
                heap.Free(StorageOwner, address);
                return 0;
            }
            NoteWrite(cpu, address, size);
            return address;
        }

        template<class Commit>
        static Arguments CopyVector(x86_context* cpu, Heap& heap, Commit& commit, wchar_t** input, bool wide)
        {
            DWORD count = 0;
            while (input[count]) if (++count >= MAXDWORD / 4) return {};
            const DWORD address = heap.Allocate(cpu, StorageOwner, (count + 1) * 4, true, commit);
            if (!address) return {};
            for (DWORD i = 0; i < count; ++i)
            {
                const DWORD item = CopyString(cpu, heap, commit, input[i], wide);
                if (!item)
                {
                    for (DWORD j = 0; j < i; ++j) heap.Free(StorageOwner, x86_mem_read32(cpu, address + j * 4));
                    heap.Free(StorageOwner, address);
                    return {};
                }
                x86_mem_write32(cpu, address + i * 4, item);
            }
            return {address, count};
        }

    public:
        template<class Commit>
        bool Initialize(x86_context* cpu, Heap& heap, Commit& commit, DWORD command, DWORD commandA)
        {
            wchar_t **argv = nullptr, **env = nullptr;
            LPCWSTR program = nullptr;
            if (GetCrtStartupView(1, argv, env, program) || !argv || !env || !program) return false;
            const auto line = reinterpret_cast<LPCWSTR>(cpu->mem.base + command);
            auto tail = line;
            bool quoted = false;
            while (*tail)
            {
                if (*tail == L'"') quoted = !quoted;
                if (!quoted && (*tail == L' ' || *tail == L'\t')) break;
                ++tail;
            }
            while (*tail == L' ' || *tail == L'\t') ++tail;
            const int prefix = int(tail - line);
            const int bytes = prefix ? BridgeWideCharToMultiByte(BridgeGetACP(), 0, line, prefix, nullptr, 0, nullptr, nullptr) : 0;
            if (prefix && !bytes) return false;
            tails[0] = commandA + bytes;
            tails[1] = command + 2 * prefix;
            for (int i = 0; i < 2; ++i)
            {
                const bool wide = i != 0;
                auto& args = arguments[0][i];
                args = CopyVector(cpu, heap, commit, argv, wide);
                environments[i] = CopyVector(cpu, heap, commit, env, wide).vector;
                const DWORD path = CopyString(cpu, heap, commit, program, wide);
                if (!args.vector || !environments[i] || !path) return false;
                for (bool ucrt : {false, true})
                {
                    x86_mem_write32(cpu, CrtAddress(ucrt, ArgCount), args.count);
                    x86_mem_write32(cpu, CrtAddress(ucrt, wide ? WideArgVector : ArgVector), args.vector);
                    x86_mem_write32(cpu, CrtAddress(ucrt, wide ? WideEnvironmentVector : EnvironmentVector), environments[i]);
                    x86_mem_write32(cpu, CrtAddress(ucrt, wide ? WideProgramPtr : ProgramPtr), path);
                    x86_mem_write32(cpu, CrtAddress(ucrt, wide ? WideCommandPtr : CommandPtr), wide ? command : commandA);
                    x86_mem_write32(cpu, CrtAddress(ucrt, FileMode), 0x4000);
                }
            }
            return cpu->execution == X86_EXEC_OK;
        }

        template<class Commit>
        bool Call(x86_context* cpu, Heap& heap, Commit& commit, bool ucrt,
            std::wstring_view name, const DWORD* a, DWORD& result)
        {
            auto value = [&](CrtField field) { return x86_mem_read32(cpu, CrtAddress(ucrt, field)); };
            auto output = [&](DWORD address) { return address && x86_span_mapped(cpu, address, 4); };
            if (name.substr(0, 4) == L"__p_")
            {
                for (DWORD i = 0; i < ARRAYSIZE(CrtVariables); ++i)
                    if (name.substr(4) == CrtVariables[i]) { result = CrtAddress(ucrt, i); return true; }
                return false;
            }
            const bool mainArgs = name == L"__getmainargs" || name == L"__wgetmainargs";
            if (mainArgs || name == L"_configure_narrow_argv" || name == L"_configure_wide_argv")
            {
                const bool wide = name == L"__wgetmainargs" || name == L"_configure_wide_argv";
                const DWORD mode = mainArgs ? (a[4] ? 2 : 1) : a[1];
                if (mode > 2 || (mainArgs && (!output(a[1]) || !output(a[2]) || !output(a[3]))))
                { result = EINVAL; return true; }
                result = 0;
                if (!mode) return true;
                auto& args = arguments[mode - 1][wide];
                if (!args.vector)
                {
                    wchar_t **argv = nullptr, **env = nullptr;
                    LPCWSTR program = nullptr;
                    result = GetCrtStartupView(int(mode), argv, env, program);
                    if (result) return true;
                    args = CopyVector(cpu, heap, commit, argv, wide);
                    if (!args.vector) { result = ENOMEM; return true; }
                }
                x86_mem_write32(cpu, CrtAddress(ucrt, ArgCount), args.count);
                x86_mem_write32(cpu, CrtAddress(ucrt, wide ? WideArgVector : ArgVector), args.vector);
                if (mainArgs)
                {
                    x86_mem_write32(cpu, a[1], args.count);
                    x86_mem_write32(cpu, a[2], args.vector);
                    x86_mem_write32(cpu, a[3], value(wide ? WideEnvironmentVector : EnvironmentVector));
                }
            }
            else if (name == L"_get_initial_narrow_environment") result = environments[0];
            else if (name == L"_get_initial_wide_environment") result = environments[1];
            else if (name == L"_initialize_narrow_environment" || name == L"_initialize_wide_environment") result = 0;
            else if (name == L"_get_narrow_winmain_command_line") result = tails[0];
            else if (name == L"_get_wide_winmain_command_line") result = tails[1];
            else if (name == L"_query_app_type") result = value(AppType);
            else if (name == L"_set_app_type" || name == L"__set_app_type")
            { x86_mem_write32(cpu, CrtAddress(ucrt, AppType), a[1]); result = 0; }
            else if (name == L"_set_fmode")
            {
                if (a[1] != 0x4000 && a[1] != 0x8000 && a[1] != 0x10000) result = EINVAL;
                else { x86_mem_write32(cpu, CrtAddress(ucrt, FileMode), a[1]); result = 0; }
            }
            else if (name == L"_get_pgmptr" || name == L"_get_wpgmptr" || name == L"_get_fmode")
            {
                if (!output(a[1])) { result = EINVAL; return true; }
                x86_mem_write32(cpu, a[1], value(name == L"_get_fmode" ? FileMode :
                    name == L"_get_pgmptr" ? ProgramPtr : WideProgramPtr));
                result = 0;
            }
            else return false;
            return true;
        }
    };
} } }
