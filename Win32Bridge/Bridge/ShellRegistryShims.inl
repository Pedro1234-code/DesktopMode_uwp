namespace
{
    template<typename Char>
    struct ShellRegistry;

    template<>
    struct ShellRegistry<char>
    {
        static constexpr auto GetValue = &BridgeRegGetValueA;
        static constexpr auto EnumKey = &BridgeRegEnumKeyExA;
        static constexpr auto EnumValue = &BridgeRegEnumValueA;
        static constexpr auto QueryInfo = &BridgeRegQueryInfoKeyA;
    };

    template<>
    struct ShellRegistry<wchar_t>
    {
        static constexpr auto GetValue = &BridgeRegGetValueW;
        static constexpr auto EnumKey = &BridgeRegEnumKeyExW;
        static constexpr auto EnumValue = &BridgeRegEnumValueW;
        static constexpr auto QueryInfo = &BridgeRegQueryInfoKeyW;
    };

    template<typename Char>
    LSTATUS WINAPI BridgeSHRegGetValue(HKEY key, const Char* subKey, const Char* value, DWORD flags,
        LPDWORD type, PVOID data, LPDWORD size)
    {
        constexpr DWORD NormalMode = 0x00010000u;
        constexpr DWORD SafeModes = 0x00060000u;
        constexpr DWORD NoVirtualization = 0x40000000u;
        constexpr DWORD Options = RRF_RT_ANY | RRF_NOEXPAND | RRF_ZEROONFAILURE |
            NormalMode | SafeModes | NoVirtualization;
        LSTATUS failure = ERROR_SUCCESS;
        if (!(flags & RRF_RT_ANY) || (flags & ~Options) || (data && !size))
            failure = ERROR_INVALID_PARAMETER;
        else if ((flags & SafeModes) && !(flags & NormalMode))
            failure = ERROR_FILE_NOT_FOUND;
        if (failure)
        {
            if (data && size && (flags & RRF_ZEROONFAILURE)) memset(data, 0, *size);
            return failure;
        }
        // The guest models normal boot and a single registry view.
        return ShellRegistry<Char>::GetValue(key, subKey, value,
            flags & (RRF_RT_ANY | RRF_NOEXPAND | RRF_ZEROONFAILURE), type, data, size);
    }

    template<typename Char>
    LSTATUS WINAPI BridgeSHGetValue(HKEY key, const Char* subKey, const Char* name,
        LPDWORD type, PVOID data, LPDWORD size)
    {
        return ShellRegistry<Char>::GetValue(key, subKey, name, RRF_RT_ANY, type, data, size);
    }

    template<typename Char>
    LSTATUS WINAPI BridgeSHQueryValueEx(HKEY key, const Char* name, LPDWORD reserved,
        LPDWORD type, PVOID data, LPDWORD size)
    {
        if (reserved) return ERROR_INVALID_PARAMETER;
        return ShellRegistry<Char>::GetValue(key, nullptr, name, RRF_RT_ANY, type, data, size);
    }

    template<typename Char>
    LSTATUS WINAPI BridgeSHEnumKeyEx(HKEY key, DWORD index, Char* name, LPDWORD size)
    {
        return ShellRegistry<Char>::EnumKey(key, index, name, size, nullptr, nullptr, nullptr, nullptr);
    }

    template<typename Char>
    LSTATUS WINAPI BridgeSHEnumValue(HKEY key, DWORD index, Char* name, LPDWORD characters,
        LPDWORD type, PVOID data, LPDWORD size)
    {
        if (!name)
        {
            DWORD maxName = 0;
            const auto status = ShellRegistry<Char>::QueryInfo(key, nullptr, nullptr, nullptr,
                nullptr, nullptr, nullptr, nullptr, &maxName, nullptr, nullptr, nullptr);
            if (status) return status;
            try
            {
                DWORD capacity = maxName + 1;
                std::vector<Char> scratch(capacity);
                const auto result = ShellRegistry<Char>::EnumValue(key, index, scratch.data(), &capacity,
                    nullptr, type, static_cast<BYTE*>(data), size);
                if (!result && characters) *characters = capacity;
                return result;
            }
            catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
        }
        return ShellRegistry<Char>::EnumValue(key, index, name, characters, nullptr,
            type, static_cast<BYTE*>(data), size);
    }

    template<typename Char>
    LSTATUS WINAPI BridgeSHQueryInfoKey(HKEY key, LPDWORD subKeys, LPDWORD maxSubKey,
        LPDWORD values, LPDWORD maxValue)
    {
        return ShellRegistry<Char>::QueryInfo(key, nullptr, nullptr, nullptr,
            subKeys, maxSubKey, nullptr, values, maxValue, nullptr, nullptr, nullptr);
    }

    template<typename Char>
    LSTATUS WINAPI BridgeSHRegGetPath(HKEY key, const Char* subKey, const Char* name, Char* path, DWORD)
    {
        if (!path) return ERROR_INVALID_PARAMETER;
        DWORD size = MAX_PATH * sizeof(Char);
        return ShellRegistry<Char>::GetValue(key, subKey, name, RRF_RT_REG_SZ, nullptr, path, &size);
    }
}
