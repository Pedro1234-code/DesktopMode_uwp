// Win32 profile files live in the guest filesystem, including the legacy win.ini.
namespace
{
    enum class ProfileEncoding { Ansi, Utf8, Utf16Le, Utf16Be };
    constexpr wchar_t ProfileDefaultFile[] = L"win.ini";
    std::mutex g_profileLock;

    bool ResolveProfilePath(GuestStorageContext& storage, LPCWSTR fileName, std::wstring& path, DWORD& error)
    {
        std::wstring name = fileName ? fileName : ProfileDefaultFile;
        if (name.empty()) { error = ERROR_ACCESS_DENIED; return false; }
        if (name.find_first_of(L"\\/:") == std::wstring::npos)
            name = L"C:\\Windows\\" + name;
        return storage.CanonicalPath(name.c_str(), &path, &error);
    }

    std::wstring TrimProfileText(const std::wstring& value)
    {
        constexpr wchar_t spaces[] = L" \t\r\n\v\f";
        const size_t first = value.find_first_not_of(spaces);
        return first == std::wstring::npos ? std::wstring{} :
            value.substr(first, value.find_last_not_of(spaces) - first + 1);
    }

    struct ProfileLine
    {
        std::wstring raw;
        std::wstring ending;
        bool header = false;
        bool assignment = false;
        std::wstring name;
        std::wstring value;

        ProfileLine(std::wstring text, std::wstring separator)
            : raw(std::move(text)), ending(std::move(separator))
        {
            const auto line = TrimProfileText(raw);
            if (line.empty() || line.front() == L';') return;
            const size_t close = line.front() == L'[' ? line.find(L']', 1) : std::wstring::npos;
            if (close != std::wstring::npos)
            {
                header = true;
                name = TrimProfileText(line.substr(1, close - 1));
                return;
            }
            const size_t equals = line.find(L'=');
            assignment = equals != std::wstring::npos;
            name = TrimProfileText(line.substr(0, equals));
            if (assignment) value = TrimProfileText(line.substr(equals + 1));
        }
    };

    struct GuestProfile
    {
        ProfileEncoding encoding = ProfileEncoding::Ansi;
        std::wstring newline = L"\r\n";
        std::vector<ProfileLine> lines;

        size_t FindSection(const wchar_t* name) const
        {
            for (size_t i = 0; i < lines.size(); ++i)
                if (lines[i].header && !_wcsicmp(lines[i].name.c_str(), name)) return i;
            return lines.size();
        }

        size_t SectionEnd(size_t start) const
        {
            while (start < lines.size() && !lines[start].header) ++start;
            return start;
        }

        void Insert(size_t index, std::wstring text)
        {
            if (index && lines[index - 1].ending.empty()) lines[index - 1].ending = newline;
            lines.emplace(lines.begin() + index, std::move(text), newline);
        }
    };

    bool LoadGuestProfile(GuestStorageContext& storage, const std::wstring& path,
        GuestProfile& profile, DWORD& error)
    {
        std::vector<BYTE> bytes;
        if (!storage.ReadAllBytes(path.c_str(), &bytes, &error)) return false;
        std::wstring text;
        if (bytes.size() >= 2 && ((bytes[0] == 0xff && bytes[1] == 0xfe) ||
            (bytes[0] == 0xfe && bytes[1] == 0xff)))
        {
            const bool big = bytes[0] == 0xfe;
            profile.encoding = big ? ProfileEncoding::Utf16Be : ProfileEncoding::Utf16Le;
            if (bytes.size() % 2) { error = ERROR_INVALID_DATA; return false; }
            text.reserve((bytes.size() - 2) / 2);
            for (size_t i = 2; i < bytes.size(); i += 2)
                text.push_back(static_cast<wchar_t>(bytes[i + big] | (bytes[i + !big] << 8)));
        }
        else
        {
            const bool utf8 = bytes.size() >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf;
            if (utf8) profile.encoding = ProfileEncoding::Utf8;
            const size_t offset = utf8 ? 3 : 0;
            if (bytes.size() > offset)
            {
                const UINT page = utf8 ? CP_UTF8 : GuestAnsiCodePage;
                const auto input = reinterpret_cast<const char*>(bytes.data() + offset);
                const auto count = static_cast<int>(bytes.size() - offset);
                const int needed = ::MultiByteToWideChar(page, 0, input, count, nullptr, 0);
                if (!needed) { error = ::GetLastError(); return false; }
                text.resize(needed);
                if (!::MultiByteToWideChar(page, 0, input, count, &text[0], needed))
                { error = ::GetLastError(); return false; }
            }
        }
        text.resize(wcslen(text.c_str()));
        for (size_t start = 0; start < text.size();)
        {
            const auto end = text.find_first_of(L"\r\n", start);
            if (end == std::wstring::npos)
            {
                profile.lines.emplace_back(text.substr(start), std::wstring{});
                break;
            }
            const size_t count = text[end] == L'\r' && end + 1 < text.size() && text[end + 1] == L'\n' ? 2 : 1;
            std::wstring ending = text.substr(end, count);
            if (profile.lines.empty()) profile.newline = ending;
            profile.lines.emplace_back(text.substr(start, end - start), std::move(ending));
            start = end + count;
        }
        return true;
    }

    bool EncodeGuestProfile(const GuestProfile& profile, std::vector<BYTE>& bytes, DWORD& error)
    {
        std::wstring text;
        for (const auto& line : profile.lines) { text += line.raw; text += line.ending; }
        if (text.size() > GuestStorageContext::MaximumTransferSize() / sizeof(wchar_t))
        { error = ERROR_FILE_TOO_LARGE; return false; }
        if (profile.encoding == ProfileEncoding::Utf16Le || profile.encoding == ProfileEncoding::Utf16Be)
        {
            const bool big = profile.encoding == ProfileEncoding::Utf16Be;
            bytes.resize((text.size() + 1) * 2);
            bytes[big] = 0xff;
            bytes[!big] = 0xfe;
            for (size_t i = 0; i < text.size(); ++i)
            {
                bytes[2 + i * 2 + big] = static_cast<BYTE>(text[i]);
                bytes[2 + i * 2 + !big] = static_cast<BYTE>(text[i] >> 8);
            }
            return true;
        }
        const bool utf8 = profile.encoding == ProfileEncoding::Utf8;
        if (utf8) bytes = {0xef, 0xbb, 0xbf};
        if (text.empty()) return true;
        const UINT page = utf8 ? CP_UTF8 : GuestAnsiCodePage;
        const auto length = static_cast<int>(text.size());
        const int needed = ::WideCharToMultiByte(page, 0, text.c_str(), length, nullptr, 0, nullptr, nullptr);
        if (!needed) { error = ::GetLastError(); return false; }
        const auto offset = bytes.size();
        bytes.resize(offset + needed);
        if (::WideCharToMultiByte(page, 0, text.c_str(), length,
            reinterpret_cast<char*>(bytes.data() + offset), needed, nullptr, nullptr)) return true;
        error = ::GetLastError();
        return false;
    }

    bool SaveGuestProfile(GuestStorageContext& storage, const std::wstring& path,
        const GuestProfile& profile, DWORD& error)
    {
        std::vector<BYTE> bytes;
        if (!EncodeGuestProfile(profile, bytes, error)) return false;
        static std::atomic<ULONGLONG> nextTemporary{0};
        const auto separator = path.find_last_of(L'\\');
        const std::wstring directory = path.substr(0, separator + 1);
        const DWORD attributes = storage.GetGuestFileAttributes(directory.c_str(), &error);
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        { error = ERROR_PATH_NOT_FOUND; return false; }
        HANDLE file = INVALID_HANDLE_VALUE;
        std::wstring temporary;
        for (unsigned attempt = 0; attempt < 32; ++attempt)
        {
            temporary = directory + L"wbr-ini-" + std::to_wstring(BridgeGetCurrentProcessId()) +
                L"-" + std::to_wstring(nextTemporary.fetch_add(1)) + L".tmp";
            if (storage.CreateFile(temporary.c_str(), GENERIC_WRITE, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                nullptr, &file, &error)) break;
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return false;
        }
        if (file == INVALID_HANDLE_VALUE) return false;
        struct TemporaryProfile
        {
            GuestStorageContext& storage;
            const std::wstring& path;
            HANDLE file;
            bool keep = false;
            ~TemporaryProfile()
            {
                if (file != INVALID_HANDLE_VALUE) storage.CloseFile(file, nullptr);
                if (!keep) storage.DeleteGuestFile(path.c_str(), nullptr);
            }
        } recovery{storage, temporary, file};
        size_t offset = 0;
        while (offset < bytes.size())
        {
            const DWORD request = static_cast<DWORD>((std::min)(bytes.size() - offset,
                static_cast<size_t>(GuestStorageContext::MaximumTransferSize())));
            DWORD written = 0;
            if (!storage.WriteFile(file, bytes.data() + offset, request, &written, &error) || !written) break;
            offset += written;
        }
        bool saved = offset == bytes.size() && storage.FlushFile(file, &error);
        DWORD closeError = ERROR_SUCCESS;
        if (!storage.CloseFile(file, &closeError) && saved) { error = closeError; saved = false; }
        recovery.file = INVALID_HANDLE_VALUE;
        if (saved) saved = storage.MoveGuestPath(temporary.c_str(), path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH, &error);
        recovery.keep = saved;
        if (!saved && !error) error = ERROR_WRITE_FAULT;
        return saved;
    }

    enum class ProfileRead { Value, Keys, Section, SectionNames, StringSectionNames };

    std::wstring ProfileDefaultValue(LPCWSTR fallback)
    {
        std::wstring value = fallback ? fallback : L"";
        const auto last = value.find_last_not_of(L' ');
        value.resize(last == std::wstring::npos ? 0 : last + 1);
        return value;
    }

    std::vector<std::wstring> ReadProfileEntries(ProfileRead mode, LPCWSTR section, LPCWSTR key,
        LPCWSTR fallback, LPCWSTR fileName, DWORD& error)
    {
        std::vector<std::wstring> result;
        if (mode == ProfileRead::Value) result.push_back(ProfileDefaultValue(fallback));
        const auto storage = CurrentGuestStorageContext();
        if (!storage) { error = ERROR_INVALID_HANDLE; return result; }
        std::lock_guard<std::mutex> guard(g_profileLock);
        GuestProfile profile;
        std::wstring path;
        if (!ResolveProfilePath(*storage, fileName, path, error) ||
            !LoadGuestProfile(*storage, path, profile, error)) return result;
        if (mode == ProfileRead::SectionNames || mode == ProfileRead::StringSectionNames)
        {
            for (const auto& line : profile.lines)
                if (line.header && !line.name.empty()) result.push_back(line.name);
            return result;
        }
        if (!section) { error = ERROR_INVALID_PARAMETER; return result; }
        const auto header = profile.FindSection(TrimProfileText(section).c_str());
        if (header == profile.lines.size())
        {
            error = ERROR_FILE_NOT_FOUND;
            return result;
        }
        const auto keyName = key ? TrimProfileText(key) : std::wstring{};
        for (size_t i = header + 1; i < profile.lines.size() && !profile.lines[i].header; ++i)
        {
            const auto& line = profile.lines[i];
            if (line.name.empty()) continue;
            if (mode == ProfileRead::Section)
                result.push_back(line.assignment ? line.name + L'=' + line.value : line.name);
            else if (line.assignment && mode == ProfileRead::Keys) result.push_back(line.name);
            else if (line.assignment && key && !_wcsicmp(line.name.c_str(), keyName.c_str()))
            {
                auto value = line.value;
                if (value.size() >= 2 && (value.front() == L'"' || value.front() == L'\'') &&
                    value.front() == value.back()) value = value.substr(1, value.size() - 2);
                result.front() = std::move(value);
                return result;
            }
        }
        if (mode == ProfileRead::Value) error = ERROR_FILE_NOT_FOUND;
        return result;
    }

    template<typename Character>
    DWORD CopyGuestProfileResult(const std::vector<std::basic_string<Character>>& entries,
        Character* output, DWORD capacity, bool multi, bool reportTruncation)
    {
        if (!capacity)
        {
            if (reportTruncation) SetGuestLastError(ERROR_MORE_DATA);
            return 0;
        }
        if (!output) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
        std::basic_string<Character> result;
        for (const auto& entry : entries)
        {
            result += entry;
            if (multi) result.push_back(Character{});
        }
        const size_t payload = result.size();
        result.push_back(Character{});
        const size_t ending = multi && capacity > 1 ? 2 : 1;
        const bool truncated = result.size() > capacity;
        if (truncated)
        {
            result.resize(capacity - ending);
            result.append(ending, Character{});
        }
        if (!CopyConsoleBytes(output, result.data(), result.size() * sizeof(Character)))
        { SetGuestLastError(ERROR_NOACCESS); return 0; }
        if (reportTruncation && (truncated || (multi && capacity == 1)))
            SetGuestLastError(ERROR_MORE_DATA);
        return static_cast<DWORD>(truncated ? capacity - ending : payload);
    }

    template<typename Character, typename Encode>
    DWORD ReadGuestProfileToBuffer(ProfileRead mode, LPCWSTR section, LPCWSTR key, LPCWSTR fallback,
        Character* output, DWORD capacity, LPCWSTR fileName, Encode encode)
    {
        try
        {
            DWORD error = ERROR_SUCCESS;
            auto wide = ReadProfileEntries(mode, section, key, fallback, fileName, error);
            // GetPrivateProfileString can return a single default string even in enumeration mode.
            const bool missing = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
            const bool defaultString = missing &&
                (mode == ProfileRead::Value || mode == ProfileRead::Keys || mode == ProfileRead::StringSectionNames);
            if (defaultString && mode != ProfileRead::Value) wide.push_back(ProfileDefaultValue(fallback));
            std::vector<std::basic_string<Character>> entries;
            for (const auto& entry : wide) entries.push_back(encode(entry));
            if (error || mode != ProfileRead::Section) SetGuestLastError(error);
            return CopyGuestProfileResult(entries, output, capacity,
                mode != ProfileRead::Value && !defaultString, !error && mode != ProfileRead::Section);
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    UINT WINAPI BridgeGetPrivateProfileIntW(LPCWSTR section, LPCWSTR key, INT fallback, LPCWSTR fileName)
    {
        if (!section || !key) return static_cast<UINT>(fallback);
        try
        {
            DWORD error = ERROR_SUCCESS;
            const auto entries = ReadProfileEntries(ProfileRead::Value, section, key, L"", fileName, error);
            SetGuestLastError(error);
            if (entries.front().empty()) return static_cast<UINT>(fallback);
            const auto* cursor = entries.front().c_str();
            while (*cursor && *cursor <= L' ') ++cursor;
            const bool negative = *cursor == L'-';
            if (*cursor == L'+' || negative) ++cursor;
            unsigned base = 10;
            if (*cursor == L'0')
            {
                switch (towlower(cursor[1]))
                {
                case L'b': base = 2; break;
                case L'o': base = 8; break;
                case L'x': base = 16; break;
                }
                if (base != 10) cursor += 2;
            }
            UINT result = 0;
            for (; *cursor; ++cursor)
            {
                const wchar_t ch = static_cast<wchar_t>(towlower(*cursor));
                const UINT digit = ch >= L'0' && ch <= L'9' ? ch - L'0' :
                    ch >= L'a' && ch <= L'f' ? ch - L'a' + 10 : base;
                if (digit >= base) break;
                result = result * base + digit;
            }
            return negative ? 0u - result : result;
        }
        catch (const std::bad_alloc&)
        { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return static_cast<UINT>(fallback); }
    }

    DWORD ReadGuestProfileW(ProfileRead mode, LPCWSTR section, LPCWSTR key, LPCWSTR fallback,
        LPWSTR output, DWORD capacity, LPCWSTR fileName)
    {
        return ReadGuestProfileToBuffer(mode, section, key, fallback, output, capacity, fileName,
            [](const std::wstring& text) { return text; });
    }

    DWORD ReadGuestProfileA(ProfileRead mode, LPCSTR section, LPCSTR key, LPCSTR fallback,
        LPSTR output, DWORD capacity, LPCSTR fileName)
    {
        try
        {
            std::wstring name, keyName, defaultText, file;
            if ((section && !DecodeGuestNlsText(GuestAnsiCodePage, section, -1, name)) ||
                (key && !DecodeGuestNlsText(GuestAnsiCodePage, key, -1, keyName)) ||
                (fallback && !DecodeGuestNlsText(GuestAnsiCodePage, fallback, -1, defaultText)) ||
                (fileName && !DecodeGuestNlsText(GuestAnsiCodePage, fileName, -1, file))) return 0;
            return ReadGuestProfileToBuffer(mode, section ? name.c_str() : nullptr,
                key ? keyName.c_str() : nullptr, fallback ? defaultText.c_str() : nullptr,
                output, capacity, fileName ? file.c_str() : nullptr, [](const std::wstring& text)
                {
                    if (text.empty()) return std::string{};
                    const auto chars = static_cast<int>(text.size());
                    const int count = ::WideCharToMultiByte(GuestAnsiCodePage, 0, text.c_str(), chars,
                        nullptr, 0, nullptr, nullptr);
                    std::string bytes(count, '\0');
                    if (count) ::WideCharToMultiByte(GuestAnsiCodePage, 0, text.c_str(), chars,
                        &bytes[0], count, nullptr, nullptr);
                    return bytes;
                });
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    }

    template<typename Update>
    BOOL UpdateGuestProfile(LPCWSTR fileName, Update update)
    {
        const auto storage = CurrentGuestStorageContext();
        if (!storage) { SetGuestLastError(ERROR_INVALID_HANDLE); return FALSE; }
        try
        {
            std::lock_guard<std::mutex> guard(g_profileLock);
            DWORD error = ERROR_SUCCESS;
            std::wstring path;
            if (!ResolveProfilePath(*storage, fileName, path, error))
            { SetGuestLastError(error); return FALSE; }
            GuestProfile profile;
            if (!LoadGuestProfile(*storage, path, profile, error) &&
                error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            { SetGuestLastError(error); return FALSE; }
            if (!update(profile)) return TRUE;
            if (SaveGuestProfile(*storage, path, profile, error)) return TRUE;
            SetGuestLastError(error);
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); }
        return FALSE;
    }

    BOOL WINAPI BridgeWritePrivateProfileStringW(LPCWSTR section, LPCWSTR key, LPCWSTR value, LPCWSTR fileName)
    {
        // Writes are synchronous, so there is no cached file to flush.
        if (!section && !key && !value) return FALSE;
        if (!section || !*section || wcspbrk(section, L"]\r\n") ||
            (key && (!*key || wcspbrk(key, L"=\r\n"))) || (value && wcspbrk(value, L"\r\n")))
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        return UpdateGuestProfile(fileName, [&](GuestProfile& profile)
        {
            const auto sectionName = TrimProfileText(section);
            const auto keyName = key ? TrimProfileText(key) : std::wstring{};
            const auto header = profile.FindSection(sectionName.c_str());
            const bool exists = header < profile.lines.size();
            const auto end = exists ? profile.SectionEnd(header + 1) : header;
            if (!key)
            {
                if (!exists) return false;
                profile.lines.erase(profile.lines.begin() + header, profile.lines.begin() + end);
                return true;
            }
            for (size_t index = exists ? header + 1 : end; index < end; ++index)
            {
                auto& line = profile.lines[index];
                if (!line.assignment || _wcsicmp(line.name.c_str(), keyName.c_str())) continue;
                if (!value) profile.lines.erase(profile.lines.begin() + index);
                else line = ProfileLine(line.raw.substr(0, line.raw.find(L'=') + 1) + value, line.ending);
                return true;
            }
            if (!value) return false;
            if (!exists) profile.Insert(header, L"[" + sectionName + L"]");
            profile.Insert(exists ? end : header + 1, keyName + L'=' + value);
            return true;
        });
    }

    template<typename Character>
    bool MeasureProfileEntry(const Character* value, size_t capacity, size_t& length)
    {
        __try
        {
            for (length = 0; length < capacity; ++length)
                if (!value[length]) return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { SetGuestLastError(ERROR_NOACCESS); return false; }
        SetGuestLastError(ERROR_INVALID_DATA);
        return false;
    }

    template<typename Character, typename Decode>
    BOOL WriteGuestProfileSection(LPCWSTR section, const Character* entries, LPCWSTR fileName, Decode decode)
    {
        if (!entries) return BridgeWritePrivateProfileStringW(section, nullptr, nullptr, fileName);
        if (!section || !*section || wcspbrk(section, L"]\r\n"))
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        try
        {
            std::vector<std::wstring> rows;
            constexpr size_t limit = GuestStorageContext::MaximumTransferSize() / sizeof(Character);
            for (size_t offset = 0;;)
            {
                size_t length = 0;
                if (!MeasureProfileEntry(entries + offset, limit - offset, length)) return FALSE;
                if (!length) break;
                std::wstring row;
                if (!decode(entries + offset, static_cast<int>(length), row)) return FALSE;
                if (row.find_first_of(L"\r\n") != std::wstring::npos ||
                    row.find(L'=') == std::wstring::npos || row.front() == L'=')
                { SetGuestLastError(ERROR_INVALID_DATA); return FALSE; }
                rows.push_back(std::move(row));
                offset += length + 1;
            }
            return UpdateGuestProfile(fileName, [&](GuestProfile& profile)
            {
                const auto sectionName = TrimProfileText(section);
                auto header = profile.FindSection(sectionName.c_str());
                if (header == profile.lines.size()) profile.Insert(header, L"[" + sectionName + L"]");
                else profile.lines.erase(profile.lines.begin() + header + 1,
                    profile.lines.begin() + profile.SectionEnd(header + 1));
                for (auto& row : rows) profile.Insert(++header, std::move(row));
                return true;
            });
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }

    BOOL WINAPI BridgeWritePrivateProfileSectionW(LPCWSTR section, LPCWSTR entries, LPCWSTR fileName)
    {
        return WriteGuestProfileSection(section, entries, fileName,
            [](LPCWSTR text, int count, std::wstring& row) { row.assign(text, count); return true; });
    }

    BOOL WINAPI BridgeGetPrivateProfileStructW(LPCWSTR section, LPCWSTR key, void* output,
        UINT size, LPCWSTR fileName)
    {
        if (!section || !key || (!output && size) || size > GuestStorageContext::MaximumTransferSize() / 4)
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        try
        {
            DWORD error = ERROR_SUCCESS;
            const auto entries = ReadProfileEntries(ProfileRead::Value, section, key, L"", fileName, error);
            const auto& value = entries.front();
            if (value.size() != 2ull * size + 2)
            { SetGuestLastError(error ? error : ERROR_BAD_LENGTH); return FALSE; }
            const auto digit = [](wchar_t character)
            {
                if (character >= L'0' && character <= L'9') return character - L'0';
                character = static_cast<wchar_t>(towlower(character));
                return character >= L'a' && character <= L'f' ? character - L'a' + 10 : -1;
            };
            std::vector<BYTE> bytes(size);
            BYTE checksum = 0;
            for (size_t index = 0; index <= size; ++index)
            {
                const int high = digit(value[index * 2]), low = digit(value[index * 2 + 1]);
                const BYTE decoded = static_cast<BYTE>((high * 16) + low);
                if (high < 0 || low < 0 || (index == size && checksum != decoded))
                { SetGuestLastError(ERROR_INVALID_DATA); return FALSE; }
                if (index < size) { bytes[index] = decoded; checksum += decoded; }
            }
            if (!size || CopyConsoleBytes(output, bytes.data(), size)) return TRUE;
            SetGuestLastError(ERROR_NOACCESS);
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); }
        return FALSE;
    }

    BOOL WINAPI BridgeWritePrivateProfileStructW(LPCWSTR section, LPCWSTR key, const void* input,
        UINT size, LPCWSTR fileName)
    {
        if (!input) return BridgeWritePrivateProfileStringW(section, key, nullptr, fileName);
        if (!section || !key || size > GuestStorageContext::MaximumTransferSize() / 4)
        { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        try
        {
            std::vector<BYTE> bytes(size);
            if (size && !CopyConsoleBytes(bytes.data(), input, size))
            { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
            std::wstring encoded;
            encoded.reserve(2ull * size + 2);
            constexpr wchar_t hex[] = L"0123456789ABCDEF";
            const auto append = [&](BYTE byte) { encoded += hex[byte >> 4]; encoded += hex[byte & 15]; };
            BYTE checksum = 0;
            for (const BYTE byte : bytes) { append(byte); checksum += byte; }
            append(checksum);
            return BridgeWritePrivateProfileStringW(section, key, encoded.c_str(), fileName);
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }

    DWORD WINAPI BridgeGetPrivateProfileStringW(LPCWSTR section, LPCWSTR key, LPCWSTR fallback,
        LPWSTR output, DWORD capacity, LPCWSTR file)
    {
        const auto mode = !section ? ProfileRead::StringSectionNames : !key ? ProfileRead::Keys : ProfileRead::Value;
        return ReadGuestProfileW(mode, section, key, fallback, output, capacity, file);
    }

    DWORD WINAPI BridgeGetPrivateProfileStringA(LPCSTR section, LPCSTR key, LPCSTR fallback,
        LPSTR output, DWORD capacity, LPCSTR file)
    {
        const auto mode = !section ? ProfileRead::StringSectionNames : !key ? ProfileRead::Keys : ProfileRead::Value;
        return ReadGuestProfileA(mode, section, key, fallback, output, capacity, file);
    }

    template<typename Result, typename Call>
    Result InvokeProfileAnsi(LPCSTR section, LPCSTR key, LPCSTR file, Result failure, Call call)
    {
        try
        {
            std::wstring wideSection, wideKey, wideFile;
            if ((section && !DecodeGuestNlsText(GuestAnsiCodePage, section, -1, wideSection)) ||
                (key && !DecodeGuestNlsText(GuestAnsiCodePage, key, -1, wideKey)) ||
                (file && !DecodeGuestNlsText(GuestAnsiCodePage, file, -1, wideFile))) return failure;
            return call(section ? wideSection.c_str() : nullptr, key ? wideKey.c_str() : nullptr,
                file ? wideFile.c_str() : nullptr);
        }
        catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return failure; }
    }

    UINT WINAPI BridgeGetPrivateProfileIntA(LPCSTR section, LPCSTR key, INT fallback, LPCSTR file)
    {
        return InvokeProfileAnsi(section, key, file, static_cast<UINT>(fallback),
            [&](LPCWSTR name, LPCWSTR entry, LPCWSTR path)
            { return BridgeGetPrivateProfileIntW(name, entry, fallback, path); });
    }

    BOOL WINAPI BridgeWritePrivateProfileStringA(LPCSTR section, LPCSTR key, LPCSTR value, LPCSTR file)
    {
        return InvokeProfileAnsi<BOOL>(section, key, file, FALSE,
            [&](LPCWSTR name, LPCWSTR entry, LPCWSTR path)
            {
                std::wstring wide;
                if (value && !DecodeGuestNlsText(GuestAnsiCodePage, value, -1, wide)) return FALSE;
                return BridgeWritePrivateProfileStringW(name, entry, value ? wide.c_str() : nullptr, path);
            });
    }

    BOOL WINAPI BridgeWritePrivateProfileSectionA(LPCSTR section, LPCSTR entries, LPCSTR file)
    {
        return InvokeProfileAnsi<BOOL>(section, nullptr, file, FALSE,
            [&](LPCWSTR name, LPCWSTR, LPCWSTR path)
            {
                return WriteGuestProfileSection(name, entries, path,
                    [](LPCSTR text, int length, std::wstring& row)
                    { return DecodeGuestNlsText(GuestAnsiCodePage, text, length, row); });
            });
    }

    BOOL WINAPI BridgeGetPrivateProfileStructA(LPCSTR section, LPCSTR key, void* output, UINT size, LPCSTR file)
    {
        return InvokeProfileAnsi<BOOL>(section, key, file, FALSE,
            [&](LPCWSTR name, LPCWSTR entry, LPCWSTR path)
            { return BridgeGetPrivateProfileStructW(name, entry, output, size, path); });
    }

    BOOL WINAPI BridgeWritePrivateProfileStructA(LPCSTR section, LPCSTR key, const void* input, UINT size, LPCSTR file)
    {
        return InvokeProfileAnsi<BOOL>(section, key, file, FALSE,
            [&](LPCWSTR name, LPCWSTR entry, LPCWSTR path)
            { return BridgeWritePrivateProfileStructW(name, entry, input, size, path); });
    }

    DWORD WINAPI BridgeGetPrivateProfileSectionA(LPCSTR section, LPSTR output, DWORD capacity, LPCSTR file)
    {
        if (!section) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
        return ReadGuestProfileA(ProfileRead::Section, section, nullptr, nullptr, output, capacity, file);
    }

    DWORD WINAPI BridgeGetPrivateProfileSectionNamesA(LPSTR output, DWORD capacity, LPCSTR file)
    {
        return ReadGuestProfileA(ProfileRead::SectionNames, nullptr, nullptr, nullptr, output, capacity, file);
    }

    UINT WINAPI BridgeGetProfileIntA(LPCSTR section, LPCSTR key, INT fallback)
    {
        return BridgeGetPrivateProfileIntA(section, key, fallback, nullptr);
    }

    DWORD WINAPI BridgeGetProfileStringA(LPCSTR section, LPCSTR key, LPCSTR fallback, LPSTR output, DWORD capacity)
    {
        return BridgeGetPrivateProfileStringA(section, key, fallback, output, capacity, nullptr);
    }

    DWORD WINAPI BridgeGetProfileSectionA(LPCSTR section, LPSTR output, DWORD capacity)
    {
        return BridgeGetPrivateProfileSectionA(section, output, capacity, nullptr);
    }

    BOOL WINAPI BridgeWriteProfileStringA(LPCSTR section, LPCSTR key, LPCSTR value)
    {
        return BridgeWritePrivateProfileStringA(section, key, value, nullptr);
    }

    BOOL WINAPI BridgeWriteProfileSectionA(LPCSTR section, LPCSTR entries)
    {
        return BridgeWritePrivateProfileSectionA(section, entries, nullptr);
    }

    DWORD WINAPI BridgeGetPrivateProfileSectionW(LPCWSTR section, LPWSTR output, DWORD capacity, LPCWSTR file)
    {
        if (!section) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
        return ReadGuestProfileW(ProfileRead::Section, section, nullptr, nullptr, output, capacity, file);
    }

    DWORD WINAPI BridgeGetPrivateProfileSectionNamesW(LPWSTR output, DWORD capacity, LPCWSTR file)
    {
        return ReadGuestProfileW(ProfileRead::SectionNames, nullptr, nullptr, nullptr, output, capacity, file);
    }

    UINT WINAPI BridgeGetProfileIntW(LPCWSTR section, LPCWSTR key, INT fallback)
    {
        return BridgeGetPrivateProfileIntW(section, key, fallback, nullptr);
    }

    DWORD WINAPI BridgeGetProfileStringW(LPCWSTR section, LPCWSTR key, LPCWSTR fallback, LPWSTR output, DWORD capacity)
    {
        return BridgeGetPrivateProfileStringW(section, key, fallback, output, capacity, nullptr);
    }

    DWORD WINAPI BridgeGetProfileSectionW(LPCWSTR section, LPWSTR output, DWORD capacity)
    {
        return BridgeGetPrivateProfileSectionW(section, output, capacity, nullptr);
    }

    BOOL WINAPI BridgeWriteProfileStringW(LPCWSTR section, LPCWSTR key, LPCWSTR value)
    {
        return BridgeWritePrivateProfileStringW(section, key, value, nullptr);
    }

    BOOL WINAPI BridgeWriteProfileSectionW(LPCWSTR section, LPCWSTR entries)
    {
        return BridgeWritePrivateProfileSectionW(section, entries, nullptr);
    }
}
