#pragma once
#include "GuestX86Heap.h"
#include "Bridge/Kernel32Shims.h"

namespace Win32Bridge { namespace Bridge { namespace I386 {
    // Borrow standard streams. Close only files opened by this session on teardown.
    class Files
    {
        static constexpr DWORD Standard = 0x100;
        DWORD next = 0x1000;
        HANDLE streams[3]{};
        std::map<DWORD, HANDLE> files;
        std::map<DWORD, std::pair<int, HANDLE>> borrowed;
    public:
        Files() = default;
        Files(const Files&) = delete;
        Files& operator=(const Files&) = delete;
        ~Files() { for (auto& file : files) BridgeCloseHandle(file.second); }

        DWORD StandardHandle(DWORD id)
        {
            const DWORD index = STD_INPUT_HANDLE - id;
            if (index >= 3) return MAXDWORD;
            auto handle = BridgeGetStdHandle(id);
            if (handle == INVALID_HANDLE_VALUE) return MAXDWORD;
            streams[index] = handle;
            return handle ? Standard + index : 0;
        }
        HANDLE Lookup(DWORD token) const
        {
            if (token - Standard < 3) return streams[token - Standard];
            const auto descriptor = borrowed.find(token);
            if (descriptor != borrowed.end()) return descriptor->second.second;
            const auto it = files.find(token);
            return it == files.end() ? nullptr : it->second;
        }
        DWORD Borrow(int fd, HANDLE handle)
        {
            if (!handle || handle == INVALID_HANDLE_VALUE) return MAXDWORD;
            for (const auto& entry : borrowed)
                if (entry.second.first == fd && entry.second.second == handle) return entry.first;
            if (next >= 0x70000000) return MAXDWORD;
            try { borrowed.emplace(next, std::make_pair(fd, handle)); }
            catch (const std::bad_alloc&) { return MAXDWORD; }
            next += 4;
            return next - 4;
        }
        void ReleaseDescriptor(int fd)
        {
            for (auto it = borrowed.begin(); it != borrowed.end(); )
                if (it->second.first == fd) it = borrowed.erase(it);
                else ++it;
        }
        bool Borrowed(DWORD token) const { return borrowed.count(token) != 0; }
        DWORD Insert(HANDLE handle)
        {
            if (next >= 0x70000000) return MAXDWORD;
            try { files.emplace(next, handle); }
            catch (const std::bad_alloc&) { return MAXDWORD; }
            next += 4;
            return next - 4;
        }
        void Forget(DWORD token)
        {
            if (token - Standard < 3) streams[token - Standard] = nullptr;
            else files.erase(token);
        }
    };

    inline DWORD FileCall(x86_context* cpu, Files& files, std::wstring_view name,
        const DWORD* a, DWORD errorCell)
    {
        auto fail = [&](DWORD error, DWORD result = 0u) {
            x86_mem_write32(cpu, errorCell, error);
            return result;
        };
        if (name == L"GetStdHandle")
        {
            const DWORD token = files.StandardHandle(a[1]);
            return token == MAXDWORD ? fail(ERROR_INVALID_HANDLE, MAXDWORD) : token;
        }
        if (name == L"GetTempPathW")
        {
            wchar_t path[MAX_PATH + 2]{};
            const DWORD length = BridgeGetTempPathW(ARRAYSIZE(path), path);
            if (!length) return fail(BridgeGetLastError());
            if (length >= ARRAYSIZE(path)) return fail(ERROR_FILENAME_EXCED_RANGE);
            if (a[1] <= length) return length + 1;
            const DWORD bytes = (length + 1) * 2;
            if (!x86_span_mapped(cpu, a[2], bytes)) return fail(ERROR_NOACCESS);
            memcpy(cpu->mem.base + a[2], path, bytes);
            NoteWrite(cpu, a[2], bytes);
            return length;
        }
        if (name == L"CreateFileW" || name == L"CreateFileA" ||
            name == L"DeleteFileW" || name == L"GetFileAttributesW")
        {
            const DWORD invalid = name == L"DeleteFileW" ? 0 : MAXDWORD;
            const DWORD width = name.back() == L'W' ? 2 : 1;
            DWORD count = 0;
            for (; count < 32768; ++count)
            {
                if (a[1] > MAXDWORD - count * width ||
                    !x86_span_mapped(cpu, a[1] + count * width, width)) return fail(ERROR_NOACCESS, invalid);
                const auto ch = width == 2 ? x86_mem_read16(cpu, a[1] + count * 2) : x86_mem_read8(cpu, a[1] + count);
                if (!ch) break;
            }
            if (count == 32768) return fail(ERROR_FILENAME_EXCED_RANGE, invalid);
            const auto path = reinterpret_cast<LPCWSTR>(cpu->mem.base + a[1]);
            if (name == L"DeleteFileW") return BridgeDeleteFileW(path) ? TRUE : fail(BridgeGetLastError());
            if (name == L"GetFileAttributesW")
            {
                const auto result = BridgeGetFileAttributesW(path);
                return result == MAXDWORD ? fail(BridgeGetLastError(), result) : result;
            }
            if (a[7] || (a[6] & FILE_FLAG_OVERLAPPED)) return fail(ERROR_NOT_SUPPORTED, invalid);
            SECURITY_ATTRIBUTES security{};
            if (a[4])
            {
                constexpr DWORD GuestSecuritySize = 3 * sizeof(DWORD);
                if (!x86_span_mapped(cpu, a[4], GuestSecuritySize))
                    return fail(ERROR_NOACCESS, invalid);
                if (x86_mem_read32(cpu, a[4]) < GuestSecuritySize)
                    return fail(ERROR_INVALID_PARAMETER, invalid);
                security.nLength = sizeof(security);
                security.bInheritHandle = x86_mem_read32(cpu, a[4] + 8) != 0;
                // Guest ACL pointers never cross the ABI. The shared shim uses only inheritance.
            }
            auto attributes = a[4] ? &security : nullptr;
            HANDLE file = width == 2 ? BridgeCreateFileW(path, a[2], a[3], attributes, a[5], a[6], nullptr)
                : BridgeCreateFileA(reinterpret_cast<LPCSTR>(path), a[2], a[3], attributes, a[5], a[6], nullptr);
            const DWORD status = BridgeGetLastError();
            if (file == INVALID_HANDLE_VALUE) return fail(status, invalid);
            const DWORD token = files.Insert(file);
            if (token == MAXDWORD)
            {
                BridgeCloseHandle(file);
                return fail(ERROR_NOT_ENOUGH_MEMORY, invalid);
            }
            x86_mem_write32(cpu, errorCell, status);
            return token;
        }
        HANDLE file = files.Lookup(a[1]);
        const bool low = name == L"GetFileSize" || name == L"SetFilePointer";
        if (!file) return fail(ERROR_INVALID_HANDLE, low ? MAXDWORD : 0);
        if (name == L"CloseHandle")
        {
            if (files.Borrowed(a[1])) return fail(ERROR_INVALID_HANDLE);
            if (!BridgeCloseHandle(file)) return fail(BridgeGetLastError());
            files.Forget(a[1]);
            return TRUE;
        }
        if (name == L"GetFileType")
        {
            const DWORD type = BridgeGetFileType(file);
            return type ? type : fail(BridgeGetLastError());
        }
        if (name == L"FlushFileBuffers") return BridgeFlushFileBuffers(file) ? TRUE : fail(BridgeGetLastError());
        if (name == L"SetEndOfFile") return BridgeSetEndOfFile(file) ? TRUE : fail(BridgeGetLastError());
        if (low || name == L"GetFileSizeEx" || name == L"SetFilePointerEx")
        {
            const bool seek = name.front() == L'S';
            const DWORD out = seek ? a[low ? 3 : 4] : a[2];
            if ((out || (!seek && !low)) && !x86_span_mapped(cpu, out, low ? 4 : 8))
                return fail(ERROR_NOACCESS, low ? MAXDWORD : 0);
            LARGE_INTEGER result{}, distance{};
            if (seek)
            {
                distance.QuadPart = static_cast<LONG>(a[2]);
                if (!low) distance.HighPart = static_cast<LONG>(a[3]);
                else if (out) distance.HighPart = static_cast<LONG>(x86_mem_read32(cpu, out));
                if (!BridgeSetFilePointerEx(file, distance, &result, a[low ? 4 : 5]))
                    return fail(BridgeGetLastError(), low ? MAXDWORD : 0);
            }
            else if (!BridgeGetFileSizeEx(file, &result)) return fail(BridgeGetLastError(), low ? MAXDWORD : 0);
            if (out)
            {
                if (!low) x86_mem_write32(cpu, out, result.LowPart);
                x86_mem_write32(cpu, out + (low ? 0 : 4), result.HighPart);
            }
            if (low && result.LowPart == MAXDWORD) x86_mem_write32(cpu, errorCell, ERROR_SUCCESS);
            return low ? result.LowPart : TRUE;
        }
        const bool mode = name == L"GetConsoleMode";
        const bool read = name == L"ReadFile" || name == L"ReadConsoleW" || name == L"ReadConsoleA";
        const bool wide = name == L"ReadConsoleW" || name == L"WriteConsoleW";
        const DWORD out = mode ? a[2] : a[4];
        if ((out || mode || read || name == L"WriteFile") && !x86_span_mapped(cpu, out, 4))
            return fail(ERROR_NOACCESS);
        if (!mode && a[5]) return fail(ERROR_NOT_SUPPORTED);
        const ULONGLONG bytes = static_cast<ULONGLONG>(a[3]) * (wide ? 2 : 1);
        if (bytes > MAXDWORD || (bytes && !x86_span_mapped(cpu, a[2], static_cast<DWORD>(bytes))))
            return fail(ERROR_NOACCESS);
        auto data = cpu->mem.base + a[2];
        DWORD value = 0;
        BOOL ok = FALSE;
        if (mode) ok = BridgeGetConsoleMode(file, &value);
        else if (name == L"ReadFile") ok = BridgeReadFile(file, data, a[3], &value, nullptr);
        else if (name == L"WriteFile") ok = BridgeWriteFile(file, data, a[3], &value, nullptr);
        else if (name == L"ReadConsoleW") ok = BridgeReadConsoleW(file, data, a[3], &value, nullptr);
        else if (name == L"ReadConsoleA") ok = BridgeReadConsoleA(file, data, a[3], &value, nullptr);
        else if (name == L"WriteConsoleW") ok = BridgeWriteConsoleW(file, data, a[3], &value, nullptr);
        else if (name == L"WriteConsoleA") ok = BridgeWriteConsoleA(file, data, a[3], &value, nullptr);
        else return fail(ERROR_CALL_NOT_IMPLEMENTED);
        if (read && value) NoteWrite(cpu, a[2], value * (wide ? 2 : 1));
        if (out && (ok || name == L"ReadFile" || name == L"WriteFile")) x86_mem_write32(cpu, out, value);
        return ok ? TRUE : fail(BridgeGetLastError());
    }
}}}
