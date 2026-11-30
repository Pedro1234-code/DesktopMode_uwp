namespace
{
    template<typename Char>
    size_t ShellStringLength(const Char* text, size_t limit)
    {
        size_t count = 0;
        while (count < limit && text[count]) ++count;
        return count;
    }

    wchar_t ShellAnsiCharacter(char value)
    {
        if (static_cast<unsigned char>(value) < 0x80) return value;
        wchar_t result = 0;
        ::MultiByteToWideChar(BridgeGetACP(), 0, &value, 1, &result, 1);
        return result;
    }

    bool ShellCharactersEqual(wchar_t first, wchar_t second, bool ignoreCase)
    {
        if (first == second) return true;
        if (!ignoreCase) return false;
        if (first < 0x80 && second < 0x80)
        {
            if (first >= 'A' && first <= 'Z') first += 'a' - 'A';
            if (second >= 'A' && second <= 'Z') second += 'a' - 'A';
            return first == second;
        }
        return ::CompareStringOrdinal(&first, 1, &second, 1, TRUE) == CSTR_EQUAL;
    }

    bool ShellCharactersEqual(char first, char second, bool ignoreCase)
    {
        return first == second || (ignoreCase &&
            ShellCharactersEqual(ShellAnsiCharacter(first), ShellAnsiCharacter(second), true));
    }

    template<typename Char>
    using ShellCharacterArg = typename std::conditional<std::is_same<Char, char>::value, WORD, wchar_t>::type;

    template<typename Char>
    BOOL WINAPI BridgeChrCmpI(ShellCharacterArg<Char> first, ShellCharacterArg<Char> second)
    {
        if (first == second) return FALSE;
        // The guest ANSI locale uses a single-byte code page.
        if (std::is_same<Char, char>::value && (first > 0xff || second > 0xff)) return TRUE;
        return !ShellCharactersEqual(static_cast<Char>(first), static_cast<Char>(second), true);
    }

    template<typename Char, bool IgnoreCase>
    Char* FindShellStringCharacter(const Char* text, ShellCharacterArg<Char> value, size_t limit)
    {
        if (!text || (std::is_same<Char, char>::value && value > 0xff)) return nullptr;
        const auto match = static_cast<Char>(value);
        for (size_t index = 0; index < limit && text[index]; ++index)
            if (ShellCharactersEqual(text[index], match, IgnoreCase)) return const_cast<Char*>(text + index);
        return nullptr;
    }

    template<typename Char, bool IgnoreCase>
    Char* WINAPI BridgeStrChr(const Char* text, ShellCharacterArg<Char> value)
    {
        if (text && !IgnoreCase && !value && std::is_same<Char, wchar_t>::value)
            return const_cast<Char*>(text + std::char_traits<Char>::length(text));
        return FindShellStringCharacter<Char, IgnoreCase>(text, value, SIZE_MAX);
    }

    template<bool IgnoreCase>
    wchar_t* WINAPI BridgeStrChrNW(LPCWSTR text, wchar_t match, UINT limit)
    {
        return FindShellStringCharacter<wchar_t, IgnoreCase>(text, match, limit);
    }

    template<typename Char, bool IgnoreCase>
    Char* WINAPI BridgeStrRChr(const Char* text, const Char* end, ShellCharacterArg<Char> value)
    {
        if (!text || (std::is_same<Char, char>::value && value > 0xff)) return nullptr;
        const auto match = static_cast<Char>(value);
        const Char* found = nullptr;
        for (; (!end || text < end || (std::is_same<Char, char>::value && text == end)) && *text; ++text)
            if (ShellCharactersEqual(*text, match, IgnoreCase)) found = text;
        return const_cast<Char*>(found);
    }

    template<typename Char, bool IgnoreCase>
    Char* SearchShellString(const Char* text, const Char* needle, size_t candidates, bool reverse)
    {
        if (!text || !needle || !*needle) return nullptr;
        const size_t length = std::char_traits<Char>::length(needle);
        const Char* found = nullptr;
        for (; candidates && *text; --candidates, ++text)
        {
            size_t index = 0;
            while (index < length && text[index] &&
                ShellCharactersEqual(text[index], needle[index], IgnoreCase)) ++index;
            if (index == length)
            {
                if (!reverse) return const_cast<Char*>(text);
                found = text;
            }
        }
        return const_cast<Char*>(found);
    }

    template<typename Char, bool IgnoreCase>
    Char* WINAPI BridgeStrStr(const Char* text, const Char* needle)
    {
        return SearchShellString<Char, IgnoreCase>(text, needle, SIZE_MAX, false);
    }

    template<bool IgnoreCase>
    wchar_t* WINAPI BridgeStrStrNW(LPCWSTR text, LPCWSTR needle, UINT limit)
    {
        return SearchShellString<wchar_t, IgnoreCase>(text, needle, limit, false);
    }

    template<typename Char>
    Char* WINAPI BridgeStrRStrI(const Char* text, const Char* end, const Char* needle)
    {
        if (!text || (end && end <= text)) return nullptr;
        return SearchShellString<Char, true>(text, needle, end ? end - text : SIZE_MAX, true);
    }

    template<typename Char>
    bool ShellStringContains(const Char* set, Char value, bool ignoreCase)
    {
        for (; *set; ++set)
            if (ShellCharactersEqual(*set, value, ignoreCase)) return true;
        return false;
    }

    template<typename Char, bool InSet, bool IgnoreCase = false>
    int WINAPI BridgeStrSpan(const Char* text, const Char* set)
    {
        if (!text || !set) return 0;
        const auto start = text;
        while (*text && ShellStringContains(set, *text, IgnoreCase) == InSet) ++text;
        return static_cast<int>(text - start);
    }

    template<typename Char>
    Char* WINAPI BridgeStrPBrk(const Char* text, const Char* set)
    {
        if (!text || !set) return nullptr;
        const auto position = text + BridgeStrSpan<Char, false>(text, set);
        return *position ? const_cast<Char*>(position) : nullptr;
    }

    template<typename Char>
    BOOL WINAPI BridgeStrTrim(Char* text, const Char* set)
    {
        if (!text || !set || !*text) return FALSE;
        const auto first = text + BridgeStrSpan<Char, true>(text, set);
        auto end = first + std::char_traits<Char>::length(first);
        while (end > first && ShellStringContains(set, end[-1], false)) --end;
        const size_t length = end - first;
        if (text == first && !*end) return FALSE;
        std::char_traits<Char>::move(text, first, length);
        text[length] = 0;
        return TRUE;
    }

    int CompareShellStrings(LPCWSTR first, int firstLength, LPCWSTR second, int secondLength, DWORD flags)
    {
        return ::CompareStringEx(LOCALE_NAME_USER_DEFAULT, flags, first, firstLength ? firstLength : -1,
            second, secondLength ? secondLength : -1, nullptr, nullptr, 0) - CSTR_EQUAL;
    }

    bool DecodeShellAnsiString(LPCSTR text, int length, std::wstring& decoded)
    {
        if (!length) return true;
        const int required = ::MultiByteToWideChar(BridgeGetACP(), 0, text, length, nullptr, 0);
        if (!required) return false;
        decoded.resize(required);
        if (!::MultiByteToWideChar(BridgeGetACP(), 0, text, length, &decoded[0], required)) return false;
        if (length == -1) decoded.pop_back();
        return true;
    }

    int CompareShellStrings(LPCSTR first, int firstLength, LPCSTR second, int secondLength, DWORD flags)
    {
        try
        {
            std::wstring left, right;
            if (DecodeShellAnsiString(first, firstLength, left) &&
                DecodeShellAnsiString(second, secondLength, right))
                return CompareShellStrings(left.c_str(), static_cast<int>(left.size()),
                    right.c_str(), static_cast<int>(right.size()), flags);
        }
        catch (const std::bad_alloc&) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); }
        return -2;
    }

    template<typename Char, bool IgnoreCase>
    int WINAPI BridgeStrCmpN(const Char* first, const Char* second, int count)
    {
        if (!first || !second || count < -1) return -2;
        const DWORD flags = IgnoreCase ? NORM_IGNORECASE : 0;
        if (count == -1) return CompareShellStrings(first, -1, second, -1, flags);
        if (!count) return -2;
        return CompareShellStrings(first, static_cast<int>(ShellStringLength(first, count)),
            second, static_cast<int>(ShellStringLength(second, count)), flags);
    }

    template<typename Char, bool IgnoreCase>
    int WINAPI BridgeStrCmp(const Char* first, const Char* second)
    {
        return BridgeStrCmpN<Char, IgnoreCase>(first, second, -1);
    }

    template<typename Char, bool IgnoreCase>
    int WINAPI BridgeStrCmpNC(const Char* first, const Char* second, int count)
    {
        if (!first || !second || count <= 0) return 0;
        using CodeUnit = typename std::make_unsigned<Char>::type;
        for (int index = 0; index < count; ++index)
        {
            auto a = static_cast<CodeUnit>(first[index]);
            auto b = static_cast<CodeUnit>(second[index]);
            if (IgnoreCase)
            {
                if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
                if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
            }
            if (a != b) return a < b ? -1 : 1;
            if (!a) return 0;
        }
        return 0;
    }

    template<typename Char, bool IgnoreCase>
    int WINAPI BridgeStrCmpC(const Char* first, const Char* second)
    {
        return BridgeStrCmpNC<Char, IgnoreCase>(first, second, INT_MAX);
    }

    int WINAPI BridgeStrCmpLogicalW(LPCWSTR first, LPCWSTR second)
    {
        if (!first || !second) return 0;
        return CompareShellStrings(first, -1, second, -1, NORM_IGNORECASE | SORT_DIGITSASNUMBERS);
    }

    template<typename Char>
    BOOL WINAPI BridgeStrIsIntlEqual(BOOL caseSensitive, const Char* first, const Char* second, int count)
    {
        return caseSensitive ? BridgeStrCmpN<Char, false>(first, second, count) == 0
            : BridgeStrCmpN<Char, true>(first, second, count) == 0;
    }

    template<typename Char, typename Integer>
    BOOL WINAPI BridgeStrToIntEx(const Char* text, DWORD flags, Integer* result)
    {
        if (!text || !result) return FALSE;
        while (*text == ' ' || *text == '\t' || *text == '\n') ++text;
        const bool negative = *text == '-';
        if (negative || *text == '+') ++text;
        constexpr DWORD SupportHex = 1;
        const bool hex = (flags & SupportHex) && *text == '0' && (text[1] == 'x' || text[1] == 'X');
        const unsigned base = hex ? 16 : 10;
        if (hex) text += 2;
        const auto start = text;
        ULONGLONG value = 0;
        for (; *text; ++text)
        {
            unsigned digit;
            if (*text >= '0' && *text <= '9') digit = *text - '0';
            else if (hex && *text >= 'a' && *text <= 'f') digit = *text - 'a' + 10;
            else if (hex && *text >= 'A' && *text <= 'F') digit = *text - 'A' + 10;
            else break;
            value = value * base + digit;
        }
        if (text == start) return FALSE;
        if (negative && !hex) value = 0 - value;
        const auto bits = static_cast<typename std::make_unsigned<Integer>::type>(value);
        memcpy(result, &bits, sizeof(bits));
        return TRUE;
    }

    template<typename Char>
    int WINAPI BridgeStrToInt(const Char* text)
    {
        int result = 0;
        if (text && (*text == '-' || (*text >= '0' && *text <= '9')))
            BridgeStrToIntEx(text, 0, &result);
        return result;
    }

    template<typename Char>
    Char* WINAPI BridgeStrDup(const Char* text)
    {
        const auto length = text ? std::char_traits<Char>::length(text) : 0;
        auto copy = static_cast<Char*>(BridgeLocalAlloc(0, (length + 1) * sizeof(Char)));
        if (!copy) return nullptr;
        if (length) std::char_traits<Char>::copy(copy, text, length);
        copy[length] = 0;
        return copy;
    }

    template<typename Char>
    Char* WINAPI BridgeStrCpyN(Char* destination, const Char* source, int capacity)
    {
        if (!destination || !source || capacity <= 0) return destination;
        const auto length = ShellStringLength(source, capacity - 1);
        std::char_traits<Char>::move(destination, source, length);
        destination[length] = 0;
        return destination;
    }

    LPWSTR WINAPI BridgeStrCpyW(LPWSTR destination, LPCWSTR source)
    {
        if (!destination || !source) return nullptr;
        std::char_traits<wchar_t>::move(destination, source, wcslen(source) + 1);
        return destination;
    }

    LPWSTR WINAPI BridgeStrCatW(LPWSTR destination, LPCWSTR source)
    {
        if (!destination || !source) return nullptr;
        BridgeStrCpyW(destination + wcslen(destination), source);
        return destination;
    }

    template<typename Char>
    Char* WINAPI BridgeStrNCat(Char* destination, const Char* source, int count)
    {
        if (destination) BridgeStrCpyN(destination + std::char_traits<Char>::length(destination), source, count);
        return destination;
    }

    template<typename Char>
    Char* WINAPI BridgeStrCatBuff(Char* destination, const Char* source, int capacity)
    {
        if (destination && capacity > 0)
        {
            const auto used = ShellStringLength(destination, capacity);
            BridgeStrCpyN(destination + used, source, capacity - static_cast<int>(used));
        }
        return destination;
    }

    DWORD WINAPI BridgeStrCatChainW(LPWSTR destination, DWORD capacity, DWORD at, LPCWSTR source)
    {
        if (!destination) return 0;
        if (at == MAXDWORD) at = static_cast<DWORD>(wcslen(destination));
        if (!capacity) return at;
        if (at == capacity) --at;
        if (!source || at >= capacity) return at;
        const auto added = ShellStringLength(source, capacity - at - 1);
        std::char_traits<wchar_t>::move(destination + at, source, added);
        destination[at + added] = 0;
        return at + static_cast<DWORD>(added);
    }
}
