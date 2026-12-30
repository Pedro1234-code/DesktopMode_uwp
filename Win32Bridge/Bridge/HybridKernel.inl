namespace
{
    // Resolve only contracts operating on caller-supplied buffers. Guest
    // handles must first be translated and retained by the wrappers below.
    FARPROC HybridHostEntry(bool nt, const char* name)
    {
        static const auto module = [](LPCWSTR dll) {
            HMODULE image = nullptr;
            ::GetModuleHandleExW(0, dll, &image);
            return image;
        };
        static HMODULE ntdll = module(L"ntdll.dll");
        static HMODULE kernel = module(L"kernelbase.dll");
        static HMODULE legacy = module(L"kernel32.dll");
        HMODULE image = nt ? ntdll : kernel;
        auto proc = image ? ::GetProcAddress(image, name) : nullptr;
        return !nt && !proc && legacy ? ::GetProcAddress(legacy, name) : proc;
    }

    BOOL HybridWin32Result(BOOL result)
    {
        if (!result) SetGuestLastError(::GetLastError());
        return result;
    }

    BOOL WINAPI GuestHeapQuery(HANDLE heap, HEAP_INFORMATION_CLASS kind, void* data, SIZE_T size, SIZE_T* used)
    {
        if (kind != HeapCompatibilityInformation) { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
        const auto native = RetainGuestHeap(heap);
        if (!native) return FALSE;
        static const auto query = reinterpret_cast<decltype(&GuestHeapQuery)>(HybridHostEntry(false,"HeapQueryInformation"));
        if (!query) { SetGuestLastError(ERROR_CALL_NOT_IMPLEMENTED); return FALSE; }
        return HybridWin32Result(query(native.get(), kind, data, size, used));
    }

    BOOL WINAPI GuestHeapValidate(HANDLE heap, DWORD flags, const void* block)
    {
        if (!CheckGuestHeapFlags(heap, flags, 0)) return FALSE;
        const auto native = RetainGuestHeap(heap);
        if (!native) return FALSE;
        static const auto validate = reinterpret_cast<decltype(&GuestHeapValidate)>(HybridHostEntry(false,"HeapValidate"));
        if (!validate) { SetGuestLastError(ERROR_CALL_NOT_IMPLEMENTED); return FALSE; }
        return validate(native.get(), flags, block);
    }

    BOOL WINAPI GuestHeapWalk(HANDLE heap, void* entry)
    {
        // The virtual default heap currently shares the shell's allocator.
        // Enumerating that heap would disclose unrelated process allocations.
        if (heap == BridgeGetProcessHeap()) { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
        const auto native = RetainGuestHeap(heap);
        if (!native) return FALSE;
        static const auto walk = reinterpret_cast<decltype(&GuestHeapWalk)>(HybridHostEntry(false,"HeapWalk"));
        if (!walk) { SetGuestLastError(ERROR_CALL_NOT_IMPLEMENTED); return FALSE; }
        return HybridWin32Result(walk(native.get(), entry));
    }

    BOOL WINAPI GuestVerifyConsole(HANDLE handle)
    {
        const auto kernel = CurrentGuestKernelContext();
        return kernel && kernel->Console().Owns(handle);
    }

    BOOL WINAPI GuestCountInput(HANDLE handle, DWORD* count)
    {
        auto kernel = CurrentKernelOrFail();
        if (!kernel) return FALSE;
        if (!count) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        DWORD error = 0, available = 0;
        if (!kernel->Console().ReadKeys(handle, nullptr, 0, &available, true, &error))
        { SetGuestLastError(error); return FALSE; }
        if (!CopyConsoleBytes(count, &available, sizeof(available)))
        { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        return TRUE;
    }

    struct GuestKeyInput
    {
        WORD type, padding;
        BOOL down;
        WORD repeats, vk, scan;
        WCHAR character;
        DWORD modifiers;
    };
    static_assert(sizeof(GuestKeyInput) == 20, "INPUT_RECORD layout");

    template<bool Wide, bool Peek>
    BOOL WINAPI GuestReadInput(HANDLE handle, GuestKeyInput* out, DWORD length, DWORD* count)
    {
        if (!length || !out || !count) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        auto kernel = CurrentKernelOrFail();
        if (!kernel) return FALSE;
        WCHAR chars[128];
        DWORD done = 0, error = 0;
        while (!kernel->Console().ReadKeys(handle, chars, (std::min)(length, 128ul), &done, Peek, &error))
        {
            if (error != ERROR_NO_DATA) { SetGuestLastError(error); return FALSE; }
            BridgeSleep(10);
        }
        for (DWORD i = 0; i < done; ++i)
        {
            GuestKeyInput record{1, 0, TRUE, 1, 0, 0, chars[i], 0};
            if (!Wide)
            {
                char byte = 0;
                record.character = ::WideCharToMultiByte(kernel->Console().CodePage(false), 0, chars + i,
                    1, &byte, 1, nullptr, nullptr) == 1 ? static_cast<unsigned char>(byte) : '?';
            }
            if (!CopyConsoleBytes(out + i, &record, sizeof(record)))
            { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        }
        if (!CopyConsoleBytes(count, &done, sizeof(done))) { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
        return TRUE;
    }

    BOOL WINAPI GuestBeep(DWORD frequency, DWORD duration)
    {
        static const auto beep = reinterpret_cast<decltype(&GuestBeep)>(HybridHostEntry(false, "Beep"));
        if (!beep) { SetGuestLastError(ERROR_CALL_NOT_IMPLEMENTED); return FALSE; }
        return HybridWin32Result(beep(frequency, duration));
    }

    LONG WINAPI GuestThreadInitializationPolicy(HANDLE token, int* policy)
    {
        if (!policy) return ERROR_INVALID_PARAMETER;
        // Current process, thread and effective thread pseudo-tokens.
        const auto id = reinterpret_cast<LONG_PTR>(token);
        if (id != -4 && id != -5 && id != -6) return ERROR_INVALID_HANDLE;
        // A desktop guest does not inherit the UWP host's automatic WinRT
        // initialization policy. The Bridge manages its own apartment.
        const int none = 0;
        return CopyConsoleBytes(policy, &none, sizeof(none)) ? ERROR_SUCCESS : ERROR_NOACCESS;
    }

    ULONGLONG HybridKernelExport(const ImportedSymbol& symbol)
    {
        const bool nt = !_wcsicmp(symbol.library.c_str(), L"ntdll.dll");
        if (symbol.name == L"RtlRaiseException")
            return reinterpret_cast<ULONGLONG>(HybridHostEntry(true, "RtlRaiseException"));
        if (nt)
        {
#define HYBRID_NT(entry) if (symbol.name == L##entry) return reinterpret_cast<ULONGLONG>(HybridHostEntry(true, entry))
            HYBRID_NT("RtlAreBitsClear");
            HYBRID_NT("RtlAreBitsSet");
            HYBRID_NT("RtlInitializeBitMap");
            HYBRID_NT("RtlSetBits");
            HYBRID_NT("RtlTimeToSecondsSince1970");
            HYBRID_NT("vDbgPrintExWithPrefix");
            HYBRID_NT("_snprintf");
            HYBRID_NT("memchr");
            HYBRID_NT("memcmp");
            HYBRID_NT("memcpy");
            HYBRID_NT("memmove");
            HYBRID_NT("memset");
            HYBRID_NT("strchr");
            HYBRID_NT("strrchr");
            HYBRID_NT("strstr");
            HYBRID_NT("wcschr");
            HYBRID_NT("wcsrchr");
            HYBRID_NT("wcsstr");
#undef HYBRID_NT
            return 0;
        }
#define HYBRID_KERNEL(entry, ...) if (symbol.name == L##entry) return reinterpret_cast<ULONGLONG>(&__VA_ARGS__)
        HYBRID_KERNEL("HeapQueryInformation", GuestHeapQuery);
        HYBRID_KERNEL("HeapValidate", GuestHeapValidate);
        HYBRID_KERNEL("HeapWalk", GuestHeapWalk);
        HYBRID_KERNEL("Beep", GuestBeep);
        HYBRID_KERNEL("AppPolicyGetThreadInitializationType", GuestThreadInitializationPolicy);
        HYBRID_KERNEL("VerifyConsoleIoHandle", GuestVerifyConsole);
        HYBRID_KERNEL("GetNumberOfConsoleInputEvents", GuestCountInput);
        HYBRID_KERNEL("PeekConsoleInputA", GuestReadInput<false, true>);
        HYBRID_KERNEL("PeekConsoleInputW", GuestReadInput<true, true>);
        HYBRID_KERNEL("ReadConsoleInputA", GuestReadInput<false, false>);
        HYBRID_KERNEL("ReadConsoleInputW", GuestReadInput<true, false>);
#undef HYBRID_KERNEL
        return 0;
    }
}
