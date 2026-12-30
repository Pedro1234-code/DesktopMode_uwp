// Included by Kernel32Shims.cpp so these adapters share its guest last-error
// state without exporting host KERNEL32 entry points directly to a guest.
// Some SDK configurations omit these declarations even though WindowsApp.lib exports them.
extern "C" WINBASEAPI BOOL WINAPI EnumSystemLocalesA(LOCALE_ENUMPROCA, DWORD);
extern "C" WINBASEAPI BOOL WINAPI EnumSystemLocalesW(LOCALE_ENUMPROCW, DWORD);
namespace
{
    // Match the desktop enum ABI without depending on UWP header visibility.
    enum class GuestComputerNameFormat : int
    {
        NetBios = 0,
        DnsDomain = 2,
        PhysicalDnsDomain = 6,
        End = 8,
    };

    template<typename Char>
    BOOL CopyGuestComputerName(GuestComputerNameFormat format, const Char* name, Char* buffer,
        LPDWORD capacity, DWORD insufficientBuffer)
    {
        if (!capacity || static_cast<unsigned>(format) >= static_cast<unsigned>(GuestComputerNameFormat::End))
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const bool domain = format == GuestComputerNameFormat::DnsDomain ||
            format == GuestComputerNameFormat::PhysicalDnsDomain;
        const DWORD length = domain ? 0 : static_cast<DWORD>(std::char_traits<Char>::length(name));
        if (!buffer || *capacity <= length)
        {
            *capacity = length + 1;
            SetGuestLastError(insufficientBuffer);
            return FALSE;
        }
        std::copy_n(name, length, buffer);
        buffer[length] = Char{};
        *capacity = length;
        SetGuestLastError(ERROR_SUCCESS);
        return TRUE;
    }

    BOOL WINAPI BridgeGetComputerNameA(LPSTR buffer, LPDWORD capacity)
    {
        return CopyGuestComputerName(GuestComputerNameFormat::NetBios, "Win32Bridge",
            buffer, capacity, ERROR_BUFFER_OVERFLOW);
    }

    BOOL WINAPI BridgeGetComputerNameW(LPWSTR buffer, LPDWORD capacity)
    {
        return CopyGuestComputerName(GuestComputerNameFormat::NetBios, L"Win32Bridge",
            buffer, capacity, ERROR_BUFFER_OVERFLOW);
    }

    BOOL WINAPI BridgeGetComputerNameExA(GuestComputerNameFormat format, LPSTR buffer, LPDWORD capacity)
    {
        return CopyGuestComputerName(format, "Win32Bridge", buffer, capacity, ERROR_MORE_DATA);
    }

    BOOL WINAPI BridgeGetComputerNameExW(GuestComputerNameFormat format, LPWSTR buffer, LPDWORD capacity)
    {
        return CopyGuestComputerName(format, L"Win32Bridge", buffer, capacity, ERROR_MORE_DATA);
    }

    template<typename Result>
    Result GuestNlsResult(Result result)
    {
        if (!result) SetGuestLastError(::GetLastError());
        return result;
    }

    LCID WINAPI BridgeConvertDefaultLocale(LCID locale)
    {
        if (locale == LOCALE_SYSTEM_DEFAULT)
            return MAKELCID(BridgeGetSystemDefaultLangID(), SORT_DEFAULT);
        if (locale == LOCALE_USER_DEFAULT || locale == LOCALE_NEUTRAL)
            return MAKELCID(BridgeGetUserDefaultLangID(), SORT_DEFAULT);
        return locale;
    }

    bool ReadGuestLocaleName(LCID locale, wchar_t (&name)[LOCALE_NAME_MAX_LENGTH])
    {
        return GuestNlsResult(::LCIDToLocaleName(BridgeConvertDefaultLocale(locale), name,
            ARRAYSIZE(name), LOCALE_ALLOW_NEUTRAL_NAMES)) != 0;
    }

    UINT GuestLocaleCodePage(const wchar_t* locale, DWORD flags)
    {
        DWORD codePage = GuestAnsiCodePage;
        if ((flags & LOCALE_USE_CP_ACP) == 0)
        {
            DWORD defaultCodePage = 0;
            if (::GetLocaleInfoEx(locale, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                reinterpret_cast<LPWSTR>(&defaultCodePage), sizeof(defaultCodePage) / sizeof(wchar_t)) &&
                defaultCodePage) codePage = defaultCodePage;
        }
        return codePage;
    }

    bool DecodeGuestNlsText(UINT codePage, LPCSTR source, int count, std::wstring& wide)
    {
        if (!source || !count)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        if (count < 0) count = -1;
        const int required = GuestNlsResult(::MultiByteToWideChar(codePage, 0, source, count, nullptr, 0));
        if (!required) return false;
        wide.resize(required);
        return GuestNlsResult(::MultiByteToWideChar(codePage, 0, source, count, &wide[0], required)) != 0;
    }

    template<typename Format>
    int FormatGuestNlsAnsi(UINT codePage, LPSTR output, int capacity, Format format)
    {
        if (capacity < 0 || (!output && capacity))
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
        const int needed = GuestNlsResult(format(nullptr, 0));
        if (!needed) return 0;
        std::wstring wide(needed, L'\0');
        const int written = GuestNlsResult(format(&wide[0], needed));
        if (!written) return 0;
        return GuestNlsResult(::WideCharToMultiByte(codePage, 0, wide.c_str(), written,
            output, capacity, nullptr, nullptr));
    }

    template<typename Format>
    int FormatGuestNlsDateTimeA(LCID locale, DWORD flags, LPCSTR pattern, LPSTR output,
        int capacity, Format format)
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        if (!ReadGuestLocaleName(locale, name)) return 0;
        const UINT codePage = GuestLocaleCodePage(name, flags);
        try
        {
            std::wstring widePattern;
            if (pattern && !DecodeGuestNlsText(codePage, pattern, -1, widePattern)) return 0;
            return FormatGuestNlsAnsi(codePage, output, capacity, [&](LPWSTR buffer, int size)
            {
                return format(name, flags & ~LOCALE_USE_CP_ACP, pattern ? widePattern.c_str() : nullptr,
                    buffer, size);
            });
        }
        catch (const std::bad_alloc&)
        { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    int WINAPI BridgeGetDateFormatA(LCID locale, DWORD flags, const SYSTEMTIME* date,
        LPCSTR pattern, LPSTR buffer, int count)
    {
        return FormatGuestNlsDateTimeA(locale, flags, pattern, buffer, count,
            [&](LPCWSTR name, DWORD options, LPCWSTR format, LPWSTR output, int size)
            { return ::GetDateFormatEx(name, options, date, format, output, size, nullptr); });
    }

    int WINAPI BridgeGetTimeFormatA(LCID locale, DWORD flags, const SYSTEMTIME* time,
        LPCSTR pattern, LPSTR buffer, int count)
    {
        return FormatGuestNlsDateTimeA(locale, flags, pattern, buffer, count,
            [&](LPCWSTR name, DWORD options, LPCWSTR format, LPWSTR output, int size)
            { return ::GetTimeFormatEx(name, options, time, format, output, size); });
    }

    int WINAPI BridgeLCIDToLocaleName(LCID locale, LPWSTR name, int count, DWORD flags)
    {
        return GuestNlsResult(::LCIDToLocaleName(BridgeConvertDefaultLocale(locale), name, count, flags));
    }

    LPCWSTR GuestNlsLocaleName(LPCWSTR name)
    {
        return !name || wcscmp(name, LOCALE_NAME_SYSTEM_DEFAULT) == 0 ? L"en-US" : name;
    }

    BOOL WINAPI BridgeEnumSystemLocalesA(LOCALE_ENUMPROCA callback, DWORD flags)
    {
        return GuestNlsResult(::EnumSystemLocalesA(callback, flags));
    }

    BOOL WINAPI BridgeEnumSystemLocalesW(LOCALE_ENUMPROCW callback, DWORD flags)
    {
        return GuestNlsResult(::EnumSystemLocalesW(callback, flags));
    }

    BOOL WINAPI BridgeEnumSystemLocalesEx(LOCALE_ENUMPROCEX callback, DWORD flags, LPARAM data, LPVOID reserved)
    {
        return GuestNlsResult(::EnumSystemLocalesEx(callback, flags, data, reserved));
    }

    BOOL WINAPI BridgeEnumSystemCodePagesW(CODEPAGE_ENUMPROCW callback, DWORD flags)
    {
        return GuestNlsResult(::EnumSystemCodePagesW(callback, flags));
    }

    BOOL WINAPI BridgeEnumDateFormatsExEx(DATEFMT_ENUMPROCEXEX callback, LPCWSTR locale, DWORD flags, LPARAM data)
    {
        return GuestNlsResult(::EnumDateFormatsExEx(callback, GuestNlsLocaleName(locale), flags, data));
    }

    BOOL WINAPI BridgeEnumTimeFormatsEx(TIMEFMT_ENUMPROCEX callback, LPCWSTR locale, DWORD flags, LPARAM data)
    {
        return GuestNlsResult(::EnumTimeFormatsEx(callback, GuestNlsLocaleName(locale), flags, data));
    }

    BOOL WINAPI BridgeEnumCalendarInfoExEx(CALINFO_ENUMPROCEXEX callback, LPCWSTR locale,
        CALID calendar, LPCWSTR reserved, CALTYPE type, LPARAM data)
    {
        return GuestNlsResult(::EnumCalendarInfoExEx(callback, GuestNlsLocaleName(locale), calendar,
            reserved, type, data));
    }

    int WINAPI BridgeGetCalendarInfoEx(LPCWSTR locale, CALID calendar, LPCWSTR reserved,
        CALTYPE type, LPWSTR output, int count, LPDWORD value)
    {
        return GuestNlsResult(::GetCalendarInfoEx(GuestNlsLocaleName(locale), calendar, reserved,
            type, output, count, value));
    }

    template<typename Callback>
    struct LegacyNlsEnumeration
    {
        static constexpr bool Ansi =
            std::is_invocable_v<Callback, LPSTR> || std::is_invocable_v<Callback, LPSTR, CALID>;

        Callback callback;
        UINT codePage;
        DWORD conversionError = ERROR_SUCCESS;

        template<typename Char>
        BOOL Notify(Char* text, CALID calendar) const
        {
            if constexpr (std::is_invocable_v<Callback, Char*, CALID>)
                return callback(text, calendar);
            else
                return callback(text);
        }

        BOOL NotifyWide(LPWSTR text, CALID calendar)
        {
            if constexpr (Ansi)
            {
                const int size = ::WideCharToMultiByte(codePage, 0, text, -1, nullptr, 0, nullptr, nullptr);
                if (size)
                {
                    std::string result;
                    try
                    {
                        result.resize(size);
                    }
                    catch (const std::bad_alloc&)
                    {
                        conversionError = ERROR_NOT_ENOUGH_MEMORY;
                        return FALSE;
                    }
                    if (::WideCharToMultiByte(codePage, 0, text, -1, &result[0], size, nullptr, nullptr))
                        return Notify(&result[0], calendar);
                }
                conversionError = ::GetLastError();
                return FALSE;
            }
            else
            {
                return Notify(text, calendar);
            }
        }

        static BOOL CALLBACK Date(LPWSTR text, CALID calendar, LPARAM context)
        {
            return reinterpret_cast<LegacyNlsEnumeration*>(context)->NotifyWide(text, calendar);
        }

        static BOOL CALLBACK Time(LPWSTR text, LPARAM context)
        {
            return Date(text, 0, context);
        }

        static BOOL CALLBACK Calendar(LPWSTR text, CALID calendar, LPWSTR, LPARAM context)
        {
            return Date(text, calendar, context);
        }
    };

    template<typename Callback, typename Enumerate>
    BOOL EnumerateLegacyNls(Callback callback, LCID locale, DWORD codePageFlags, Enumerate enumerate)
    {
        if (!callback)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        if (!ReadGuestLocaleName(locale, name)) return FALSE;

        LegacyNlsEnumeration<Callback> state{callback, 0};
        if constexpr (LegacyNlsEnumeration<Callback>::Ansi)
            state.codePage = GuestLocaleCodePage(name, codePageFlags);
        const BOOL result = enumerate(name, state, reinterpret_cast<LPARAM>(&state));
        if (state.conversionError != ERROR_SUCCESS)
        {
            SetGuestLastError(state.conversionError);
            return FALSE;
        }
        return GuestNlsResult(result);
    }

    template<typename Callback>
    BOOL EnumLegacyDateFormats(Callback callback, LCID locale, DWORD flags)
    {
        return EnumerateLegacyNls(callback, locale, flags,
            [&](LPCWSTR name, const auto& state, LPARAM context)
            {
                return ::EnumDateFormatsExEx(state.Date, name, flags, context);
            });
    }

    template<typename Callback>
    BOOL EnumLegacyTimeFormats(Callback callback, LCID locale, DWORD flags)
    {
        return EnumerateLegacyNls(callback, locale, flags,
            [&](LPCWSTR name, const auto& state, LPARAM context)
            {
                return ::EnumTimeFormatsEx(state.Time, name, flags, context);
            });
    }

    template<typename Callback>
    BOOL EnumLegacyCalendarInfo(Callback callback, LCID locale, CALID calendar, CALTYPE type)
    {
        const DWORD codePageFlags = (type & CAL_USE_CP_ACP) ? LOCALE_USE_CP_ACP : 0;
        return EnumerateLegacyNls(callback, locale, codePageFlags,
            [&](LPCWSTR name, const auto& state, LPARAM context)
            {
                return ::EnumCalendarInfoExEx(state.Calendar, name, calendar, nullptr, type, context);
            });
    }

    BOOL WINAPI BridgeEnumDateFormatsA(DATEFMT_ENUMPROCA callback, LCID locale, DWORD flags)
    {
        return EnumLegacyDateFormats(callback, locale, flags);
    }

    BOOL WINAPI BridgeEnumDateFormatsW(DATEFMT_ENUMPROCW callback, LCID locale, DWORD flags)
    {
        return EnumLegacyDateFormats(callback, locale, flags);
    }

    BOOL WINAPI BridgeEnumDateFormatsExA(DATEFMT_ENUMPROCEXA callback, LCID locale, DWORD flags)
    {
        return EnumLegacyDateFormats(callback, locale, flags);
    }

    BOOL WINAPI BridgeEnumDateFormatsExW(DATEFMT_ENUMPROCEXW callback, LCID locale, DWORD flags)
    {
        return EnumLegacyDateFormats(callback, locale, flags);
    }

    BOOL WINAPI BridgeEnumTimeFormatsA(TIMEFMT_ENUMPROCA callback, LCID locale, DWORD flags)
    {
        if (flags & ~LOCALE_USE_CP_ACP)
        {
            SetGuestLastError(ERROR_INVALID_FLAGS);
            return FALSE;
        }
        return EnumLegacyTimeFormats(callback, locale, flags);
    }

    BOOL WINAPI BridgeEnumTimeFormatsW(TIMEFMT_ENUMPROCW callback, LCID locale, DWORD flags)
    {
        return EnumLegacyTimeFormats(callback, locale, flags);
    }

    BOOL WINAPI BridgeEnumCalendarInfoA(CALINFO_ENUMPROCA callback, LCID locale, CALID calendar, CALTYPE type)
    {
        return EnumLegacyCalendarInfo(callback, locale, calendar, type);
    }

    BOOL WINAPI BridgeEnumCalendarInfoW(CALINFO_ENUMPROCW callback, LCID locale, CALID calendar, CALTYPE type)
    {
        return EnumLegacyCalendarInfo(callback, locale, calendar, type);
    }

    BOOL WINAPI BridgeEnumCalendarInfoExA(CALINFO_ENUMPROCEXA callback, LCID locale, CALID calendar, CALTYPE type)
    {
        return EnumLegacyCalendarInfo(callback, locale, calendar, type);
    }

    BOOL WINAPI BridgeEnumCalendarInfoExW(CALINFO_ENUMPROCEXW callback, LCID locale, CALID calendar, CALTYPE type)
    {
        return EnumLegacyCalendarInfo(callback, locale, calendar, type);
    }

    LCID WINAPI BridgeLocaleNameToLCID(LPCWSTR name, DWORD flags)
    {
        return GuestNlsResult(::LocaleNameToLCID(GuestNlsLocaleName(name), flags));
    }

    int WINAPI BridgeGetSystemDefaultLocaleName(LPWSTR name, int count)
    {
        return BridgeLCIDToLocaleName(LOCALE_SYSTEM_DEFAULT, name, count, 0);
    }

    LCID WINAPI BridgeGetSystemDefaultLCID()
    {
        return BridgeConvertDefaultLocale(LOCALE_SYSTEM_DEFAULT);
    }

    int WINAPI BridgeGetUserDefaultLocaleName(LPWSTR name, int count)
    {
        return BridgeLCIDToLocaleName(LOCALE_USER_DEFAULT, name, count, 0);
    }

    int WINAPI BridgeResolveLocaleName(LPCWSTR name, LPWSTR output, int count)
    {
        return GuestNlsResult(::ResolveLocaleName(GuestNlsLocaleName(name), output, count));
    }

    BOOL WINAPI BridgeIsValidLocaleName(LPCWSTR name)
    {
        return name && ::IsValidLocaleName(GuestNlsLocaleName(name));
    }

    int WINAPI BridgeFindNLSStringEx(LPCWSTR name, DWORD flags, LPCWSTR source, int sourceCount,
        LPCWSTR value, int valueCount, LPINT found, LPNLSVERSIONINFO version, LPVOID reserved, LPARAM parameter)
    {
        const int result = ::FindNLSStringEx(GuestNlsLocaleName(name), flags, source, sourceCount,
            value, valueCount, found, version, reserved, parameter);
        if (result < 0) SetGuestLastError(::GetLastError());
        return result;
    }

    int WINAPI BridgeFindStringOrdinal(DWORD flags, LPCWSTR source, int sourceCount,
        LPCWSTR value, int valueCount, BOOL ignoreCase)
    {
        const int result = ::FindStringOrdinal(flags, source, sourceCount, value, valueCount, ignoreCase);
        if (result < 0) SetGuestLastError(::GetLastError());
        return result;
    }

    int WINAPI BridgeGetCalendarInfoA(LCID locale, CALID calendar, CALTYPE type, LPSTR text, int count, LPDWORD value)
    {
        return GuestNlsResult(::GetCalendarInfoA(BridgeConvertDefaultLocale(locale), calendar, type, text, count, value));
    }

    int WINAPI BridgeGetCalendarInfoW(LCID locale, CALID calendar, CALTYPE type, LPWSTR text, int count, LPDWORD value)
    {
        return GuestNlsResult(::GetCalendarInfoW(BridgeConvertDefaultLocale(locale), calendar, type, text, count, value));
    }

    BOOL WINAPI BridgeGetStringTypeA(LCID locale, DWORD type, LPCSTR source, int count, LPWORD result)
    {
        return GuestNlsResult(::GetStringTypeA(BridgeConvertDefaultLocale(locale), type, source, count, result));
    }

    BOOL WINAPI BridgeIsDBCSLeadByteEx(UINT page, BYTE value)
    {
        ::SetLastError(ERROR_SUCCESS);
        return GuestNlsResult(::IsDBCSLeadByteEx(ResolveGuestCodePage(page), value));
    }

    int WINAPI BridgeGetStringScripts(DWORD flags, LPCWSTR text, int count, LPWSTR scripts, int capacity)
    {
        return GuestNlsResult(::GetStringScripts(flags, text, count, scripts, capacity));
    }

    BOOL WINAPI BridgeVerifyScripts(DWORD flags, LPCWSTR allowed, int allowedCount, LPCWSTR scripts, int count)
    {
        ::SetLastError(ERROR_SUCCESS);
        return GuestNlsResult(::VerifyScripts(flags, allowed, allowedCount, scripts, count));
    }

    BOOL WINAPI BridgeIsNLSDefinedString(NLS_FUNCTION function, DWORD flags, LPNLSVERSIONINFO version, LPCWSTR text, int count)
    {
        ::SetLastError(ERROR_SUCCESS);
        return GuestNlsResult(::IsNLSDefinedString(function, flags, version, text, count));
    }

    BOOL WINAPI BridgeIsDBCSLeadByte(BYTE value)
    {
        return BridgeIsDBCSLeadByteEx(CP_ACP, value);
    }

    #pragma warning(push)
    #pragma warning(disable : 4996) // NT 6.1 callers supply numeric GeoIDs.
    int WINAPI BridgeGetGeoInfoW(GEOID id, GEOTYPE type, LPWSTR text, int count, LANGID language)
    {
        return GuestNlsResult(::GetGeoInfoW(id, type, text, count,
            language ? language : BridgeGetUserDefaultLangID()));
    }
    #pragma warning(pop)

    int WINAPI BridgeGetGeoInfoA(GEOID id, GEOTYPE type, LPSTR text, int count, LANGID language)
    {
        try
        {
            return FormatGuestNlsAnsi(GuestAnsiCodePage, text, count, [&](LPWSTR buffer, int size)
            { return BridgeGetGeoInfoW(id, type, buffer, size, language); });
        }
        catch (const std::bad_alloc&)
        { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    int WINAPI BridgeIdnToAscii(DWORD flags, LPCWSTR source, int count, LPWSTR output, int capacity)
    {
        return GuestNlsResult(::IdnToAscii(flags, source, count, output, capacity));
    }

    int WINAPI BridgeIdnToUnicode(DWORD flags, LPCWSTR source, int count, LPWSTR output, int capacity)
    {
        return GuestNlsResult(::IdnToUnicode(flags, source, count, output, capacity));
    }

    int WINAPI BridgeIdnToNameprepUnicode(DWORD flags, LPCWSTR source, int count, LPWSTR output, int capacity)
    {
        return GuestNlsResult(::IdnToNameprepUnicode(flags, source, count, output, capacity));
    }

    int WINAPI BridgeNormalizeString(NORM_FORM form, LPCWSTR source, int count, LPWSTR output, int capacity)
    {
        const int result = ::NormalizeString(form, source, count, output, capacity);
        if (result <= 0) SetGuestLastError(::GetLastError());
        return result;
    }

    BOOL WINAPI BridgeIsNormalizedString(NORM_FORM form, LPCWSTR source, int count)
    {
        ::SetLastError(ERROR_SUCCESS);
        return GuestNlsResult(::IsNormalizedString(form, source, count));
    }

    BOOL WINAPI BridgeGetNLSVersion(NLS_FUNCTION function, LCID locale, LPNLSVERSIONINFO version)
    {
        return GuestNlsResult(::GetNLSVersion(function, BridgeConvertDefaultLocale(locale), version));
    }

    BOOL WINAPI BridgeGetNLSVersionEx(NLS_FUNCTION function, LPCWSTR name, LPNLSVERSIONINFOEX version)
    {
        return GuestNlsResult(::GetNLSVersionEx(function, GuestNlsLocaleName(name), version));
    }

    int WINAPI BridgeGetDurationFormatEx(LPCWSTR name, DWORD flags, const SYSTEMTIME* duration,
        ULONGLONG ticks, LPCWSTR format, LPWSTR output, int count)
    {
        return GuestNlsResult(::GetDurationFormatEx(GuestNlsLocaleName(name), flags,
            duration, ticks, format, output, count));
    }

    int WINAPI BridgeGetDurationFormat(LCID locale, DWORD flags, const SYSTEMTIME* duration,
        ULONGLONG ticks, LPCWSTR format, LPWSTR output, int count)
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        if (!ReadGuestLocaleName(locale, name)) return 0;
        return GuestNlsResult(::GetDurationFormatEx(name, flags, duration, ticks, format, output, count));
    }

    int WINAPI BridgeGetNumberFormatEx(LPCWSTR name, DWORD flags, LPCWSTR value,
        const NUMBERFMTW* format, LPWSTR output, int count)
    {
        return GuestNlsResult(::GetNumberFormatEx(GuestNlsLocaleName(name), flags, value, format, output, count));
    }

    int WINAPI BridgeGetCurrencyFormatEx(LPCWSTR name, DWORD flags, LPCWSTR value,
        const CURRENCYFMTW* format, LPWSTR output, int count)
    {
        return GuestNlsResult(::GetCurrencyFormatEx(GuestNlsLocaleName(name), flags, value, format, output, count));
    }

    int WINAPI BridgeGetNumberFormatW(LCID locale, DWORD flags, LPCWSTR value,
        const NUMBERFMTW* format, LPWSTR output, int count)
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        return ReadGuestLocaleName(locale, name)
            ? BridgeGetNumberFormatEx(name, flags & ~LOCALE_USE_CP_ACP, value, format, output, count) : 0;
    }

    int WINAPI BridgeGetCurrencyFormatW(LCID locale, DWORD flags, LPCWSTR value,
        const CURRENCYFMTW* format, LPWSTR output, int count)
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        return ReadGuestLocaleName(locale, name)
            ? BridgeGetCurrencyFormatEx(name, flags & ~LOCALE_USE_CP_ACP, value, format, output, count) : 0;
    }

    template<typename Ansi, typename Wide>
    bool WidenGuestNumberFormat(UINT codePage, const Ansi& input, Wide& result,
        std::wstring& decimal, std::wstring& thousands)
    {
        if (!DecodeGuestNlsText(codePage, input.lpDecimalSep, -1, decimal) ||
            !DecodeGuestNlsText(codePage, input.lpThousandSep, -1, thousands)) return false;
        result.NumDigits = input.NumDigits;
        result.LeadingZero = input.LeadingZero;
        result.Grouping = input.Grouping;
        result.lpDecimalSep = &decimal[0];
        result.lpThousandSep = &thousands[0];
        result.NegativeOrder = input.NegativeOrder;
        return true;
    }

    int WINAPI BridgeGetNumberFormatA(LCID locale, DWORD flags, LPCSTR value,
        const NUMBERFMTA* format, LPSTR output, int count)
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        if (!ReadGuestLocaleName(locale, name)) return 0;
        const UINT codePage = GuestLocaleCodePage(name, flags);
        try
        {
            std::wstring number, decimal, thousands;
            NUMBERFMTW native{};
            if (!DecodeGuestNlsText(codePage, value, -1, number) ||
                (format && !WidenGuestNumberFormat(codePage, *format, native, decimal, thousands))) return 0;
            return FormatGuestNlsAnsi(codePage, output, count, [&](LPWSTR buffer, int capacity)
            {
                return ::GetNumberFormatEx(name, flags & ~LOCALE_USE_CP_ACP, number.c_str(),
                    format ? &native : nullptr, buffer, capacity);
            });
        }
        catch (const std::bad_alloc&)
        { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    int WINAPI BridgeGetCurrencyFormatA(LCID locale, DWORD flags, LPCSTR value,
        const CURRENCYFMTA* format, LPSTR output, int count)
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
        if (!ReadGuestLocaleName(locale, name)) return 0;
        const UINT codePage = GuestLocaleCodePage(name, flags);
        try
        {
            std::wstring number, decimal, thousands, symbol;
            CURRENCYFMTW native{};
            if (!DecodeGuestNlsText(codePage, value, -1, number)) return 0;
            if (format)
            {
                if (!WidenGuestNumberFormat(codePage, *format, native, decimal, thousands) ||
                    !DecodeGuestNlsText(codePage, format->lpCurrencySymbol, -1, symbol)) return 0;
                native.PositiveOrder = format->PositiveOrder;
                native.lpCurrencySymbol = &symbol[0];
            }
            return FormatGuestNlsAnsi(codePage, output, count, [&](LPWSTR buffer, int capacity)
            {
                return ::GetCurrencyFormatEx(name, flags & ~LOCALE_USE_CP_ACP, number.c_str(),
                    format ? &native : nullptr, buffer, capacity);
            });
        }
        catch (const std::bad_alloc&)
        { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    int WINAPI BridgeFoldStringA(DWORD flags, LPCSTR source, int count, LPSTR output, int capacity)
    {
        try
        {
            std::wstring text;
            if (!DecodeGuestNlsText(GuestAnsiCodePage, source, count, text)) return 0;
            const int characters = count < 0 ? -1 : static_cast<int>(text.size());
            return FormatGuestNlsAnsi(GuestAnsiCodePage, output, capacity, [&](LPWSTR buffer, int size)
            { return ::FoldStringW(flags, text.c_str(), characters, buffer, size); });
        }
        catch (const std::bad_alloc&)
        { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    #pragma warning(push)
    #pragma warning(disable : 4996) // Legacy CPINFOEX is the guest ABI.
    BOOL WINAPI BridgeGetCPInfoExW(UINT codePage, DWORD flags, LPCPINFOEXW info)
    {
        return GuestNlsResult(::GetCPInfoExW(ResolveGuestCodePage(codePage), flags, info));
    }

    BOOL WINAPI BridgeGetCPInfoExA(UINT codePage, DWORD flags, LPCPINFOEXA info)
    {
        if (!info) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        CPINFOEXW wide{};
        if (!BridgeGetCPInfoExW(codePage, flags, &wide)) return FALSE;
        CPINFOEXA result{};
        result.MaxCharSize = wide.MaxCharSize;
        memcpy(result.DefaultChar, wide.DefaultChar, sizeof(result.DefaultChar));
        memcpy(result.LeadByte, wide.LeadByte, sizeof(result.LeadByte));
        result.UnicodeDefaultChar = wide.UnicodeDefaultChar;
        result.CodePage = wide.CodePage;
        if (!GuestNlsResult(::WideCharToMultiByte(GuestAnsiCodePage, 0, wide.CodePageName, -1,
            result.CodePageName, ARRAYSIZE(result.CodePageName), nullptr, nullptr))) return FALSE;
        if (CopyConsoleBytes(info, &result, sizeof(result))) return TRUE;
        SetGuestLastError(ERROR_NOACCESS);
        return FALSE;
    }
    #pragma warning(pop)
}

void WINAPI Win32Bridge::Bridge::BridgeGetLocalTime(LPSYSTEMTIME systemTime)
{
    if (!systemTime) { SetGuestLastError(ERROR_INVALID_PARAMETER); return; }
    ::GetLocalTime(systemTime);
    SetGuestLastError(ERROR_SUCCESS);
}

int WINAPI Win32Bridge::Bridge::BridgeGetDateFormatW(
    LCID locale, DWORD flags, const SYSTEMTIME* date, LPCWSTR format, LPWSTR buffer, int characterCount)
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    return ReadGuestLocaleName(locale, name) ? GuestNlsResult(::GetDateFormatEx(name,
        flags & ~LOCALE_USE_CP_ACP, date, format, buffer, characterCount, nullptr)) : 0;
}

int WINAPI Win32Bridge::Bridge::BridgeGetTimeFormatW(
    LCID locale, DWORD flags, const SYSTEMTIME* time, LPCWSTR format, LPWSTR buffer, int characterCount)
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    return ReadGuestLocaleName(locale, name) ? GuestNlsResult(::GetTimeFormatEx(name,
        flags & ~LOCALE_USE_CP_ACP, time, format, buffer, characterCount)) : 0;
}
LANGID WINAPI Win32Bridge::Bridge::BridgeGetUserDefaultUILanguage()
{
    return BridgeGetUserDefaultLangID();
}

int WINAPI Win32Bridge::Bridge::BridgeFindNLSString(
    LCID locale, DWORD flags, LPCWSTR source, int sourceCount, LPCWSTR value,
    int valueCount, LPINT foundCount)
{
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!ReadGuestLocaleName(locale, name)) return -1;
    const int result = ::FindNLSStringEx(name, flags, source, sourceCount, value, valueCount,
        foundCount, nullptr, nullptr, 0);
    if (result < 0) SetGuestLastError(::GetLastError());
    return result;
}

int WINAPI Win32Bridge::Bridge::BridgeLstrcmpW(LPCWSTR left, LPCWSTR right)
{
    const int result = wcscmp(left ? left : L"", right ? right : L"");
    return result < 0 ? -1 : result > 0 ? 1 : 0;
}

int WINAPI Win32Bridge::Bridge::BridgeLstrcmpiW(LPCWSTR left, LPCWSTR right)
{
    const int result = _wcsicmp(left ? left : L"", right ? right : L"");
    return result < 0 ? -1 : result > 0 ? 1 : 0;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetVersionExW(LPOSVERSIONINFOW information)
{
    if (!information || (information->dwOSVersionInfoSize != sizeof(OSVERSIONINFOW) &&
        information->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXW)))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const DWORD size = information->dwOSVersionInfoSize;
    ZeroMemory(information, size);
    information->dwOSVersionInfoSize = size;
    information->dwMajorVersion = 10;
    information->dwMinorVersion = 0;
    information->dwBuildNumber = 19045;
    information->dwPlatformId = VER_PLATFORM_WIN32_NT;
    if (size == sizeof(OSVERSIONINFOEXW))
        reinterpret_cast<OSVERSIONINFOEXW*>(information)->wProductType = VER_NT_WORKSTATION;
    return TRUE;
}

namespace
{
    constexpr LONG GuestVersionInvalid = static_cast<LONG>(0xc000000d);
    constexpr LONG GuestVersionMismatch = static_cast<LONG>(0xc0000059);

    LONG NTAPI GuestRtlGetVersion(OSVERSIONINFOW* info)
    {
        if (!info || (info->dwOSVersionInfoSize != sizeof(OSVERSIONINFOW) &&
            info->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXW))) return GuestVersionInvalid;
        return BridgeGetVersionExW(info) ? 0 : GuestVersionInvalid;
    }

    void NTAPI GuestRtlGetNtVersionNumbers(DWORD* major, DWORD* minor, DWORD* build)
    {
        OSVERSIONINFOW info{};
        info.dwOSVersionInfoSize = sizeof(info);
        GuestRtlGetVersion(&info);
        if (major) *major = info.dwMajorVersion;
        if (minor) *minor = info.dwMinorVersion;
        if (build) *build = info.dwBuildNumber | 0xf0000000u;
    }

    ULONGLONG WINAPI GuestVerSetConditionMask(ULONGLONG mask, DWORD type, BYTE condition)
    {
        if (!type) return 0;
        unsigned shift = 0;
        while (type >>= 1) shift += 3;
        return mask | (1ULL << 63) | (ULONGLONG(condition & 7) << (shift & 63));
    }

    // Compare the virtual OS, independent of the UWP host's build and manifest.
    // Field grouping follows the ReactOS sdk/lib/rtl/version.c reference.
    template<class Info>
    LONG CheckGuestVersion(const Info* requested, DWORD types, ULONGLONG mask)
    {
        if (!requested || !types || !mask || (types & ~0xffu)) return GuestVersionInvalid;
        OSVERSIONINFOEXW actual{};
        actual.dwOSVersionInfoSize = sizeof(actual);
        GuestRtlGetVersion(reinterpret_cast<OSVERSIONINFOW*>(&actual));
        const auto condition = [mask](DWORD field) {
            return static_cast<unsigned>((mask >> (3 * field)) & 7);
        };
        const auto compare = [](unsigned op, DWORD a, DWORD b) {
            switch (op)
            {
            case VER_EQUAL: return a == b;
            case VER_GREATER: return a > b;
            case VER_GREATER_EQUAL: return a >= b;
            case VER_LESS: return a < b;
            case VER_LESS_EQUAL: return a <= b;
            default: return false;
            }
        };
        if (types & VER_SUITENAME)
        {
            const unsigned op = condition(6);
            if (op != VER_AND && op != VER_OR) return GuestVersionInvalid;
            const WORD wanted = requested->wSuiteMask;
            const WORD common = actual.wSuiteMask & wanted;
            if (op == VER_AND ? common != wanted : wanted && !common) return GuestVersionMismatch;
        }
        if ((types & VER_PRODUCT_TYPE) && !compare(condition(7), actual.wProductType, requested->wProductType))
            return GuestVersionMismatch;
        if ((types & VER_PLATFORMID) && !compare(condition(3), actual.dwPlatformId, requested->dwPlatformId))
            return GuestVersionMismatch;
        if ((types & VER_BUILDNUMBER) && !compare(condition(2), actual.dwBuildNumber, requested->dwBuildNumber))
            return GuestVersionMismatch;

        struct Part { unsigned field; DWORD current, target; };
        const Part parts[] = {
            {1, actual.dwMajorVersion, requested->dwMajorVersion},
            {0, actual.dwMinorVersion, requested->dwMinorVersion},
            {5, actual.wServicePackMajor, requested->wServicePackMajor},
            {4, actual.wServicePackMinor, requested->wServicePackMinor}
        };
        unsigned op = VER_EQUAL;
        for (const auto& part : parts)
        {
            if (!(types & (1u << part.field))) continue;
            if (op == VER_EQUAL) op = condition(part.field);
            if (part.current != part.target)
                return compare(op, part.current, part.target) ? 0 : GuestVersionMismatch;
        }
        return compare(op, 0, 0) ? 0 : GuestVersionMismatch;
    }

    LONG NTAPI GuestRtlVerifyVersionInfo(OSVERSIONINFOEXW* info, DWORD types, ULONGLONG mask)
    {
        return CheckGuestVersion(info, types, mask);
    }

    template<class Info>
    BOOL WINAPI BridgeVerifyVersionInfo(Info* info, DWORD types, ULONGLONG mask)
    {
        const LONG status = CheckGuestVersion(info, types, mask);
        if (!status) return TRUE;
        SetGuestLastError(status == GuestVersionMismatch ? ERROR_OLD_WIN_VERSION : ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BOOL WINAPI BridgeGetVersionExA(LPOSVERSIONINFOA information)
    {
        if (!information || (information->dwOSVersionInfoSize != sizeof(OSVERSIONINFOA) &&
            information->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXA)))
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const DWORD size = information->dwOSVersionInfoSize;
        OSVERSIONINFOEXW wide{};
        wide.dwOSVersionInfoSize = sizeof(wide);
        if (!BridgeGetVersionExW(reinterpret_cast<LPOSVERSIONINFOW>(&wide))) return FALSE;

        OSVERSIONINFOEXA result{};
        result.dwOSVersionInfoSize = size;
        result.dwMajorVersion = wide.dwMajorVersion;
        result.dwMinorVersion = wide.dwMinorVersion;
        result.dwBuildNumber = wide.dwBuildNumber;
        result.dwPlatformId = wide.dwPlatformId;
        if (!BridgeWideCharToMultiByte(CP_ACP, 0, wide.szCSDVersion, -1,
            result.szCSDVersion, _countof(result.szCSDVersion), nullptr, nullptr)) return FALSE;
        result.wServicePackMajor = wide.wServicePackMajor;
        result.wServicePackMinor = wide.wServicePackMinor;
        result.wSuiteMask = wide.wSuiteMask;
        result.wProductType = wide.wProductType;
        memcpy(information, &result, size);
        return TRUE;
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeWow64DisableWow64FsRedirection(PVOID* oldValue)
{
    if (!oldValue) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *oldValue = nullptr;
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeWow64RevertWow64FsRedirection(PVOID)
{
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

void WINAPI Win32Bridge::Bridge::BridgeFreeLibraryAndExitThread(HMODULE module, DWORD exitCode)
{
    BridgeFreeLibrary(module);
    // Return through the same guest exit boundary as ExitThread. Ending
    // the host thread here would skip FLS, DLL detach and worker completion.
    BridgeExitThread(exitCode);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsWow64Process(HANDLE, PBOOL wow64Process)
{
    if (!wow64Process) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *wow64Process = FALSE;
    SetGuestLastError(ERROR_SUCCESS);
    return TRUE;
}

HLOCAL WINAPI Win32Bridge::Bridge::BridgeLocalReAlloc(HLOCAL memory, SIZE_T bytes, UINT flags)
{
    if (!memory) return BridgeLocalAlloc(flags, bytes);
    return reinterpret_cast<HLOCAL>(BridgeGlobalReAlloc(reinterpret_cast<HGLOBAL>(memory), bytes, flags));
}

SIZE_T WINAPI Win32Bridge::Bridge::BridgeLocalSize(HLOCAL memory)
{
    return BridgeGlobalSize(reinterpret_cast<HGLOBAL>(memory));
}

LPVOID WINAPI Win32Bridge::Bridge::BridgeLocalLock(HLOCAL memory)
{
    return BridgeGlobalLock(reinterpret_cast<HGLOBAL>(memory));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeLocalUnlock(HLOCAL memory)
{
    return BridgeGlobalUnlock(reinterpret_cast<HGLOBAL>(memory));
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetACP() { return GuestAnsiCodePage; }

void WINAPI Win32Bridge::Bridge::BridgeGetStartupInfoW(LPSTARTUPINFOW startupInfo)
{
    if (!startupInfo) { SetGuestLastError(ERROR_INVALID_PARAMETER); return; }
    STARTUPINFOW info{};
    info.cb = sizeof(info);
    if (auto runtime = CurrentGuestRuntime()) runtime->GetStartupInfo(info);
    const bool copied = CopyConsoleBytes(startupInfo, &info, sizeof(info));
    if (!copied) SetGuestLastError(ERROR_NOACCESS);
}

namespace
{
    bool IsDosSeparator(wchar_t value)
    {
        return value == L'\\' || value == L'/';
    }

    enum class GuestDosPathType : ULONG
    {
        Unknown, UncAbsolute, DriveAbsolute, DriveRelative, Rooted, Relative,
        LocalDevice, RootLocalDevice
    };

    GuestDosPathType ClassifyDosPath(std::wstring_view path)
    {
        if (path.empty()) return GuestDosPathType::Relative;
        if (!IsDosSeparator(path.front()))
        {
            if (path.size() < 2 || path[1] != L':') return GuestDosPathType::Relative;
            return path.size() >= 3 && IsDosSeparator(path[2])
                ? GuestDosPathType::DriveAbsolute : GuestDosPathType::DriveRelative;
        }
        if (path.size() < 2 || !IsDosSeparator(path[1])) return GuestDosPathType::Rooted;
        if (path.size() >= 3 && (path[2] == L'.' || path[2] == L'?'))
        {
            if (path.size() == 3) return GuestDosPathType::RootLocalDevice;
            if (IsDosSeparator(path[3])) return GuestDosPathType::LocalDevice;
        }
        return GuestDosPathType::UncAbsolute;
    }

    ULONG NTAPI GuestRtlDetermineDosPathNameTypeU(PCWSTR path)
    {
        return static_cast<ULONG>(path ? ClassifyDosPath(path) : GuestDosPathType::Unknown);
    }

    // Qualify everything from the guest's current directory before asking
    // GetFullPathNameW to normalize the spelling. Fully qualified paths don't
    // consult the host current directory or per-drive directories.
    bool BuildGuestFullPath(LPCWSTR fileName, std::wstring& full, size_t& partOffset)
    {
        if (!fileName || !*fileName || std::wstring_view(fileName).find_first_not_of(L' ') == std::wstring_view::npos)
        {
            SetGuestLastError(ERROR_INVALID_NAME);
            return false;
        }
        std::wstring qualified = fileName;
        const auto type = ClassifyDosPath(qualified);
        if (type == GuestDosPathType::Relative || type == GuestDosPathType::DriveRelative ||
            type == GuestDosPathType::Rooted)
        {
            const auto storage = CurrentStorageOrFail();
            if (!storage) return false;
            const auto current = storage->CurrentDirectory();
            if (type == GuestDosPathType::Rooted)
            {
                qualified.insert(0, current, 0, 2);
            }
            else
            {
                std::wstring base = current;
                if (type == GuestDosPathType::DriveRelative)
                {
                    if (std::towupper(qualified.front()) != std::towupper(current[0]))
                    {
                        base.assign(qualified, 0, 2);
                        base += L'\\';
                    }
                    qualified.erase(0, 2);
                }
                if (!qualified.empty() && base.back() != L'\\') base += L'\\';
                qualified.insert(0, base);
            }
        }

        const DWORD required = ::GetFullPathNameW(qualified.c_str(), 0, nullptr, nullptr);
        if (!required)
        {
            SetGuestLastError(::GetLastError());
            return false;
        }
        full.resize(required);
        LPWSTR part = nullptr;
        const DWORD length = ::GetFullPathNameW(qualified.c_str(), required, full.data(), &part);
        if (!length || length >= required)
        {
            SetGuestLastError(length ? ERROR_INSUFFICIENT_BUFFER : ::GetLastError());
            return false;
        }
        partOffset = part ? static_cast<size_t>(part - full.data()) : std::wstring::npos;
        full.resize(length);
        return true;
    }

    DWORD WINAPI BridgeGetFullPathNameA(
        LPCSTR fileName, DWORD capacity, LPSTR buffer, LPSTR* filePart)
    {
        std::wstring decoded, full;
        size_t partOffset = std::wstring::npos;
        const UINT codePage = GuestFileApiCodePage();
        if (filePart) *filePart = nullptr;
        if (!DecodeGuestAnsiPath(fileName, decoded, codePage) ||
            !BuildGuestFullPath(fileName ? decoded.c_str() : nullptr, full, partOffset)) return 0;
        const DWORD length = CopyGuestAnsiString(full.c_str(), buffer ? capacity : 0, buffer, codePage);
        if (filePart && buffer && length && length < capacity && partOffset != std::wstring::npos)
        {
            const int prefix = partOffset ? BridgeWideCharToMultiByte(codePage, 0, full.c_str(),
                static_cast<int>(partOffset), nullptr, 0, nullptr, nullptr) : 0;
            if (partOffset && !prefix) return 0;
            *filePart = buffer + prefix;
        }
        return length;
    }

    ULONG NTAPI GuestRtlGetFullPathNameU(PCWSTR fileName, ULONG bytes, PWSTR buffer, PWSTR* filePart)
    {
        const DWORD savedError = BridgeGetLastError();
        const DWORD characters = BridgeGetFullPathNameW(fileName, bytes / sizeof(wchar_t), buffer, filePart);
        SetGuestLastError(savedError);
        return characters * sizeof(wchar_t);
    }
}


DWORD WINAPI Win32Bridge::Bridge::BridgeGetFullPathNameW(
    LPCWSTR fileName, DWORD bufferLength, LPWSTR buffer, LPWSTR* filePart)
{
    std::wstring full;
    size_t partOffset = std::wstring::npos;
    if (filePart) *filePart = nullptr;
    if (!BuildGuestFullPath(fileName, full, partOffset)) return 0;
    const DWORD length = static_cast<DWORD>(full.size());
    if (!buffer || bufferLength <= length)
    {
        if (buffer && bufferLength) buffer[0] = L'\0';
        return length + 1;
    }
    memcpy(buffer, full.c_str(), static_cast<size_t>(length + 1) * sizeof(wchar_t));
    if (filePart && partOffset != std::wstring::npos) *filePart = buffer + partOffset;
    SetGuestLastError(ERROR_SUCCESS);
    return length;
}

int WINAPI Win32Bridge::Bridge::BridgeFoldStringW(
    DWORD flags, LPCWSTR source, int sourceCount, LPWSTR destination, int destinationCount)
{
    return GuestNlsResult(::FoldStringW(flags, source, sourceCount, destination, destinationCount));
}
int WINAPI Win32Bridge::Bridge::BridgeMulDiv(int number, int numerator, int denominator)
{
    if (denominator == 0) return -1;
    const LONGLONG product = static_cast<LONGLONG>(number) * numerator;
    const LONGLONG half = denominator > 0 ? denominator / 2 : -denominator / 2;
    const LONGLONG result = (product >= 0 ? product + half : product - half) / denominator;
    return result < INT_MIN || result > INT_MAX ? -1 : static_cast<int>(result);
}

int WINAPI Win32Bridge::Bridge::BridgeGetLocaleInfoW(
    LCID locale, LCTYPE type, LPWSTR data, int characterCount)
{
    return GuestNlsResult(::GetLocaleInfoW(BridgeConvertDefaultLocale(locale), type, data, characterCount));
}
UINT WINAPI Win32Bridge::Bridge::BridgeSetErrorMode(UINT mode)
{
    const auto kernel = CurrentGuestKernelContext();
    return kernel ? kernel->SetProcessErrorMode(mode, true) : 0;
}

namespace
{
UINT WINAPI BridgeGetErrorMode()
{
    const auto kernel = CurrentGuestKernelContext();
    return kernel ? kernel->ProcessErrorMode() : 0;
}

DWORD* CurrentThreadHardErrorMode()
{
    const auto kernel = CurrentGuestKernelContext();
    return kernel ? kernel->CurrentThreadHardErrorMode() : nullptr;
}

constexpr DWORD ThreadFailCritical = 0x1;
constexpr DWORD ThreadNoFaultBox = 0x2;
constexpr DWORD ThreadNoOpenFileBox = 0x8000;
constexpr DWORD NativeThreadFailCritical = 0x10;
constexpr DWORD NativeThreadNoFaultBox = 0x20;
constexpr DWORD NativeThreadNoOpenFileBox = 0x40;

DWORD NativeToWin32ThreadErrorMode(DWORD mode)
{
    return ((mode & NativeThreadFailCritical) ? ThreadFailCritical : 0) |
        ((mode & NativeThreadNoFaultBox) ? ThreadNoFaultBox : 0) |
        ((mode & NativeThreadNoOpenFileBox) ? ThreadNoOpenFileBox : 0);
}

DWORD NTAPI GuestRtlGetThreadErrorMode()
{
    const auto mode = CurrentThreadHardErrorMode();
    return mode ? *mode : 0;
}

LONG NTAPI GuestRtlSetThreadErrorMode(DWORD mode, DWORD* oldMode)
{
    constexpr DWORD supported = NativeThreadFailCritical | NativeThreadNoFaultBox | NativeThreadNoOpenFileBox;
    if (mode & ~supported) return static_cast<LONG>(0xc00000efu); // STATUS_INVALID_PARAMETER_1
    const auto current = CurrentThreadHardErrorMode();
    if (!current) return static_cast<LONG>(0xc0000008u); // STATUS_INVALID_HANDLE
    if (oldMode && !CopyConsoleBytes(oldMode, current, sizeof(*current)))
        return static_cast<LONG>(0xc0000005u); // STATUS_ACCESS_VIOLATION
    *current = mode;
    return 0;
}

DWORD WINAPI BridgeGetThreadErrorMode()
{
    return NativeToWin32ThreadErrorMode(GuestRtlGetThreadErrorMode());
}

BOOL WINAPI BridgeSetThreadErrorMode(DWORD mode, DWORD* oldMode)
{
    constexpr DWORD supported = ThreadFailCritical | ThreadNoFaultBox | ThreadNoOpenFileBox;
    if (mode & ~supported) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const auto current = CurrentThreadHardErrorMode();
    if (!current) { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
    const DWORD previous = NativeToWin32ThreadErrorMode(*current);
    if (oldMode && !CopyConsoleBytes(oldMode, &previous, sizeof(previous)))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    *current = ((mode & ThreadFailCritical) ? NativeThreadFailCritical : 0) |
        ((mode & ThreadNoFaultBox) ? NativeThreadNoFaultBox : 0) |
        ((mode & ThreadNoOpenFileBox) ? NativeThreadNoOpenFileBox : 0);
    return TRUE;
}

struct GuestUnicodeString
{
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

void NTAPI BridgeRtlInitUnicodeString(
    GuestUnicodeString* destination, PCWSTR source)
{
    if (!destination) return;
    const size_t characters = source ? wcslen(source) : 0;
    const size_t bytes = (std::min)(characters * sizeof(wchar_t),
        static_cast<size_t>((std::numeric_limits<USHORT>::max)() - sizeof(wchar_t)));
    destination->Length = static_cast<USHORT>(bytes);
    destination->MaximumLength = static_cast<USHORT>(bytes + sizeof(wchar_t));
    destination->Buffer = const_cast<PWSTR>(source);
}

LONG NTAPI BridgeNtQueryLicenseValue(
    GuestUnicodeString*, PULONG type, PVOID, ULONG, PULONG resultLength)
{
    if (type) *type = REG_NONE;
    if (resultLength) *resultLength = 0;
    return static_cast<LONG>(0xC0000034L);
}

ULONG WINAPI BridgeWinSqmIncrementDWORD(PVOID, ULONG, DWORD)
{
    return ERROR_SUCCESS;
}

ULONG WINAPI BridgeWinSqmAddToStream(PVOID, ULONG, ULONG, PVOID)
{
    return ERROR_SUCCESS;
}
}
