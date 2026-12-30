#include "Panel.h"
#include <ole2.h>
#include <oleauto.h>
#include <ctxtcall.h>
#include <propidl.h>
#include <psapi.h>
#include <shlwapi.h>
#include <xaudio2.h>
#include <xmllite.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    int HybridGeometry(HWND)
    {
        RECT a{-5, 1, 10, 8}, b{2, -3, 11, 5}, expected{2, 1, 10, 5};
        if (!IntersectRect(&a, &a, &b) || !EqualRect(&a, &expected) ||
            !PtInRect(&a, POINT{2, 1}) || PtInRect(&a, POINT{10, 5})) return __LINE__;
        XFORM x{1, 0, 0, 1, 2, -3}, y{2, 0, 0, 3, 1, 4};
        if (!CombineTransform(&x, &x, &y) || x.eDx != 5 || x.eDy != -5 ||
            x.eM11 != 2 || x.eM22 != 3 || x.eM12 || x.eM21) return __LINE__;
        return 0;
    }

    int HybridWait(HWND)
    {
        HANDLE events[] = { CreateEventW(nullptr, TRUE, FALSE, nullptr),
            CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, FALSE, FALSE, nullptr) };
        const bool ok = events[0] && events[1] && events[2] &&
            WaitForSingleObject(events[0], 10) == WAIT_TIMEOUT &&
            WaitForMultipleObjects(2, events, FALSE, 10) == WAIT_TIMEOUT &&
            SetEvent(events[1]) && WaitForMultipleObjects(2, events, FALSE, 0) == WAIT_OBJECT_0 + 1 &&
            WaitForSingleObject(events[1], 0) == WAIT_OBJECT_0 &&
            SetEvent(events[0]) && WaitForMultipleObjects(2, events, FALSE, 0) == WAIT_OBJECT_0 &&
            WaitForMultipleObjects(2, events, TRUE, 0) == WAIT_OBJECT_0 &&
            ResetEvent(events[0]) && ResetEvent(events[1]) && SetEvent(events[2]) &&
            WaitForMultipleObjects(3, events, FALSE, 0) == WAIT_OBJECT_0 + 2 &&
            WaitForMultipleObjects(3, events, FALSE, 10) == WAIT_TIMEOUT;
        for (HANDLE event : events) if (event) CloseHandle(event);
        return ok ? 0 : __LINE__;
    }

    int HybridMixed(HWND)
    {
        HANDLE objects[] = { CreateEventW(nullptr, FALSE, TRUE, nullptr),
            CreateSemaphoreW(nullptr, 0, 2, nullptr) };
        auto check = [&]() -> int
        {
            if (!objects[0] || !objects[1]) return __LINE__;
            // A failed group wait must leave every ready member untouched.
            if (WaitForMultipleObjects(2, objects, TRUE, 10) != WAIT_TIMEOUT ||
                WaitForSingleObject(objects[0], 0) != WAIT_OBJECT_0) return __LINE__;
            LONG previous = -1;
            if (!ReleaseSemaphore(objects[1], 1, &previous) || previous != 0 ||
                WaitForMultipleObjects(2, objects, TRUE, 10) != WAIT_TIMEOUT ||
                !ReleaseSemaphore(objects[1], 1, &previous) || previous != 1 ||
                !SetEvent(objects[0]) ||
                WaitForMultipleObjects(2, objects, TRUE, 0) != WAIT_OBJECT_0 ||
                WaitForSingleObject(objects[0], 0) != WAIT_TIMEOUT ||
                WaitForMultipleObjects(2, objects, FALSE, 0) != WAIT_OBJECT_0 + 1 ||
                WaitForMultipleObjects(2, objects, FALSE, 0) != WAIT_TIMEOUT) return __LINE__;

            for (BOOL all : { FALSE, TRUE })
            {
                if (all && !SetEvent(objects[0])) return __LINE__;
                HANDLE workerHandle = nullptr;
                if (!DuplicateHandle(GetCurrentProcess(), objects[1], GetCurrentProcess(),
                    &workerHandle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return __LINE__;
                HANDLE thread = CreateThread(nullptr, 0, [](void* handle) -> DWORD
                {
                    Sleep(10);
                    const BOOL released = ReleaseSemaphore(handle, 1, nullptr);
                    CloseHandle(handle);
                    return released ? 0 : 1;
                }, workerHandle, 0, nullptr);
                if (!thread)
                {
                    CloseHandle(workerHandle);
                    return __LINE__;
                }
                const DWORD result = WaitForMultipleObjects(2, objects, all, 1000);
                const DWORD joined = WaitForSingleObject(thread, 1000);
                CloseHandle(thread);
                if (result != (all ? WAIT_OBJECT_0 : WAIT_OBJECT_0 + 1) ||
                    joined != WAIT_OBJECT_0 ||
                    WaitForMultipleObjects(2, objects, FALSE, 0) != WAIT_TIMEOUT) return __LINE__;
            }
            return 0;
        };
        const int result = check();
        for (HANDLE object : objects) if (object) CloseHandle(object);
        return result;
    }

    int HybridSection(HWND)
    {
        wchar_t temp[MAX_PATH]{};
        struct Sample
        {
            wchar_t path[MAX_PATH]{};
            HANDLE file = INVALID_HANDLE_VALUE, mapping = nullptr;
            const DWORD* view = nullptr;
            DWORD* copy = nullptr;
            DWORD* sibling = nullptr;
            void Close()
            {
                if (mapping) CloseHandle(mapping);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                mapping = nullptr;
                file = INVALID_HANDLE_VALUE;
            }
            ~Sample()
            {
                if (view) UnmapViewOfFile(view);
                if (copy) UnmapViewOfFile(copy);
                if (sibling) UnmapViewOfFile(sibling);
                Close();
                if (*path) DeleteFileW(path);
            }
        } sample;
        const DWORD length = GetTempPathW(MAX_PATH, temp);
        if (!length || length >= MAX_PATH || !GetTempFileNameW(temp, L"wbs", 0, sample.path)) return __LINE__;
        sample.file = CreateFileW(sample.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD value = 0x12345678, written = 0;
        if (sample.file == INVALID_HANDLE_VALUE ||
            !WriteFile(sample.file, &value, sizeof(value), &written, nullptr) || written != sizeof(value)) return __LINE__;
        sample.Close();
        sample.file = CreateFileW(sample.path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (sample.file == INVALID_HANDLE_VALUE) return __LINE__;
        BYTE first = 0;
        DWORD received = 0;
        if (!ReadFile(sample.file, &first, 1, &received, nullptr) || received != 1 || first != 0x78)
            return __LINE__;
        sample.mapping = CreateFileMappingW(sample.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!sample.mapping) return __LINE__;
        sample.view = static_cast<const DWORD*>(MapViewOfFile(sample.mapping, FILE_MAP_READ, 0, 0, sizeof(value)));
        BYTE tail[3]{};
        if (!ReadFile(sample.file, tail, sizeof(tail), &received, nullptr) || received != sizeof(tail) ||
            tail[0] != 0x56 || tail[1] != 0x34 || tail[2] != 0x12) return __LINE__;
        if (!ReadFile(sample.file, &first, 1, &received, nullptr) || received != 0) return __LINE__;
        LARGE_INTEGER start{};
        DWORD reread = 0;
        if (!SetFilePointerEx(sample.file, start, nullptr, FILE_BEGIN) ||
            !ReadFile(sample.file, &reread, sizeof(reread), &received, nullptr) ||
            received != sizeof(reread) || reread != value) return __LINE__;
        CloseHandle(sample.mapping);
        sample.mapping = CreateFileMappingW(sample.file, nullptr, PAGE_WRITECOPY, 0, 0, nullptr);
        if (!sample.mapping) return __LINE__;
        sample.copy = static_cast<DWORD*>(MapViewOfFile(sample.mapping, FILE_MAP_COPY, 0, 0, sizeof(value)));
        sample.sibling = static_cast<DWORD*>(MapViewOfFile(sample.mapping, FILE_MAP_COPY, 0, 0, sizeof(value)));
        sample.Close();
        if (!sample.view || !sample.copy || !sample.sibling || *sample.copy != value) return __LINE__;
        *sample.copy = 0;
        return *sample.view == value && *sample.sibling == value ? 0 : __LINE__;
    }

    int HybridSharedSection(HWND)
    {
        struct Sample
        {
            wchar_t path[MAX_PATH]{};
            HANDLE file = INVALID_HANDLE_VALUE, alias = nullptr, rw = nullptr, ro = nullptr;
            DWORD* writer = nullptr;
            const DWORD* reader = nullptr;
            void Close()
            {
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                if (alias) CloseHandle(alias);
                if (rw) CloseHandle(rw);
                if (ro) CloseHandle(ro);
                file = INVALID_HANDLE_VALUE;
                alias = rw = ro = nullptr;
            }
            ~Sample()
            {
                if (writer) UnmapViewOfFile(writer);
                if (reader) UnmapViewOfFile(reader);
                Close();
                if (*path) DeleteFileW(path);
            }
        } sample;
        wchar_t temp[MAX_PATH]{};
        const DWORD length = GetTempPathW(MAX_PATH, temp);
        if (!length || length >= MAX_PATH || !GetTempFileNameW(temp, L"wbw", 0, sample.path)) return __LINE__;
        sample.file = CreateFileW(sample.path, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (sample.file == INVALID_HANDLE_VALUE ||
            !DuplicateHandle(GetCurrentProcess(), sample.file, GetCurrentProcess(), &sample.alias,
                0, FALSE, DUPLICATE_SAME_ACCESS)) return __LINE__;
        const DWORD first = 0x01020304, second = 0x11223344, updated = 0xf0e0d0c0;
        DWORD n = 0;
        LARGE_INTEGER zero{}, pos{};
        if (!WriteFile(sample.file, &first, sizeof(first), &n, nullptr) || n != sizeof(first) ||
            !WriteFile(sample.alias, &second, sizeof(second), &n, nullptr) || n != sizeof(second) ||
            !SetFilePointerEx(sample.file, zero, &pos, FILE_CURRENT) || pos.QuadPart != 8 ||
            !FlushFileBuffers(sample.alias)) return __LINE__;
        sample.rw = CreateFileMappingW(sample.file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
        sample.ro = CreateFileMappingW(sample.alias, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!sample.rw || !sample.ro) return __LINE__;
        sample.writer = static_cast<DWORD*>(MapViewOfFile(sample.rw, FILE_MAP_WRITE, 0, 0, 8));
        sample.reader = static_cast<const DWORD*>(MapViewOfFile(sample.ro, FILE_MAP_READ, 0, 0, 8));
        if (!sample.writer || !sample.reader || sample.writer[0] != first ||
            sample.reader[1] != second) return __LINE__;
        sample.Close();
        sample.writer[1] = updated;
        // A snapshot fallback may persist bytes but cannot pass this independent
        // section coherence check merely by writing the snapshot back on flush.
        const bool coherent = sample.reader[1] == updated;
        if (!FlushViewOfFile(sample.writer + 1, sizeof(updated))) return __LINE__;
        if (!UnmapViewOfFile(sample.writer)) return __LINE__;
        sample.writer = nullptr;
        if (!UnmapViewOfFile(sample.reader)) return __LINE__;
        sample.reader = nullptr;
        sample.file = CreateFileW(sample.path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
            FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD values[2]{};
        if (sample.file == INVALID_HANDLE_VALUE || !ReadFile(sample.file, values, sizeof(values), &n, nullptr) ||
            n != sizeof(values) || values[0] != first || values[1] != updated) return __LINE__;
        return coherent ? 0 : __LINE__;
    }

    int XmlLibrary(HWND)
    {
        struct Resources
        {
            HMODULE module = LoadLibraryW(L"xmllite.dll");
            IXmlReader* reader = nullptr;
            IXmlWriter* writer = nullptr;
            IStream* stream = nullptr;
            ~Resources()
            {
                if (reader) reader->Release();
                if (writer) writer->Release();
                if (stream) stream->Release();
                if (module) FreeLibrary(module);
            }
        } xml;
        if (!xml.module || GetModuleHandleW(L"xmllite.dll") != xml.module) return __LINE__;
        auto create = reinterpret_cast<decltype(&CreateXmlReader)>(
            GetProcAddress(xml.module, "CreateXmlReader"));
        if (!create || FAILED(create(__uuidof(IXmlReader),
            reinterpret_cast<void**>(&xml.reader), nullptr)) || !xml.reader) return __LINE__;
        auto createWriter = reinterpret_cast<decltype(&CreateXmlWriter)>(
            GetProcAddress(xml.module, "CreateXmlWriter"));
        if (!createWriter || FAILED(createWriter(__uuidof(IXmlWriter),
            reinterpret_cast<void**>(&xml.writer), nullptr)) || !xml.writer) return __LINE__;
        xml.stream = SHCreateMemStream(nullptr, 0);
        if (!xml.stream || FAILED(xml.writer->SetOutput(xml.stream)) ||
            FAILED(xml.writer->SetProperty(XmlWriterProperty_OmitXmlDeclaration, TRUE)) ||
            FAILED(xml.writer->WriteElementString(nullptr, L"item", nullptr, L"A&B")) ||
            FAILED(xml.writer->Flush())) return __LINE__;
        xml.writer->Release();
        xml.writer = nullptr;
        LARGE_INTEGER start{};
        if (FAILED(xml.stream->Seek(start, STREAM_SEEK_SET, nullptr)) ||
            FAILED(xml.reader->SetInput(xml.stream))) return __LINE__;
        XmlNodeType type{};
        const WCHAR* value = nullptr;
        UINT length = 0;
        if (xml.reader->Read(&type) != S_OK || type != XmlNodeType_Element ||
            xml.reader->GetLocalName(&value, &length) != S_OK || !value ||
            std::wstring_view(value, length) != L"item") return __LINE__;
        if (xml.reader->Read(&type) != S_OK || type != XmlNodeType_Text ||
            xml.reader->GetValue(&value, &length) != S_OK || !value ||
            std::wstring_view(value, length) != L"A&B") return __LINE__;
        if (xml.reader->Read(&type) != S_OK || type != XmlNodeType_EndElement ||
            xml.reader->Read(&type) != S_FALSE) return __LINE__;
        return 0;
    }

#ifdef BRIDGE_HYBRID_AUTOMATIC
}

// Same checks as the interactive panel. The isolated runner has no XAML
// surface, and must not require keystrokes or guest command-line switches.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    Validation::Log log(L"HybridSystem");
    const struct { LPCWSTR name; int (*run)(HWND); } checks[] = {
        {L"Geometry", HybridGeometry}, {L"Manual events", HybridWait},
        {L"Semaphore and atomic wait", HybridMixed}, {L"Private views", HybridSection},
        {L"Shared writable views", HybridSharedSection}, {L"XmlLite", XmlLibrary}
    };
    int failure = 0;
    for (const auto& test : checks)
    {
        const int result = test.run(nullptr);
        log.Write(Validation::Outcome(result), test.name, result);
        if (result && !failure) failure = result;
    }
    return failure;
}
#else
    Validation::Log* registryLog = nullptr;
    constexpr wchar_t RegistryChildArgument[] = L"--registry-child ";
    constexpr wchar_t ErrorModeChildArgument[] = L"--error-mode-child ";
    constexpr DWORD RegistryParentValue = 0x1379ace;
    constexpr DWORD RegistryChildValue = 0x2468bdf;

    int PrivateHeap(HWND)
    {
        struct HeapScope
        {
            HANDLE handle = HeapCreate(0, 0, 0);
            ~HeapScope() { if (handle) HeapDestroy(handle); }
        } heap;
        if (!heap.handle || heap.handle == GetProcessHeap()) return __LINE__;

        HANDLE first = nullptr;
        const DWORD count = GetProcessHeaps(1, &first);
        if (count < 2 || !first) return __LINE__;
        std::vector<HANDLE> heaps(count);
        const DWORD returned = GetProcessHeaps(count, heaps.data());
        if (returned < 2 || std::find(heaps.begin(), heaps.end(), heap.handle) == heaps.end() ||
            std::find(heaps.begin(), heaps.end(), GetProcessHeap()) == heaps.end())
            return __LINE__;

        using NativeAllocate = PVOID (NTAPI*)(PVOID, ULONG, SIZE_T);
        const auto allocate = reinterpret_cast<NativeAllocate>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlAllocateHeap"));
        if (!allocate) return __LINE__;
        auto bytes = static_cast<BYTE*>(allocate(heap.handle, HEAP_ZERO_MEMORY, 16));
        if (!bytes || !std::all_of(bytes, bytes + 16, [](BYTE value) { return value == 0; }))
            return __LINE__;
        bytes[0] = 0x67;
        bytes = static_cast<BYTE*>(HeapReAlloc(heap.handle, HEAP_ZERO_MEMORY, bytes, 48));
        if (!bytes) return __LINE__;
        const SIZE_T size = HeapSize(heap.handle, 0, bytes);
        if (size == static_cast<SIZE_T>(-1) || size < 48 || bytes[0] != 0x67 ||
            !std::all_of(bytes + 16, bytes + 48, [](BYTE value) { return value == 0; }))
            return __LINE__;
        return HeapFree(heap.handle, 0, bytes) ? 0 : __LINE__;
    }

    int Registry(HWND)
    {
        wchar_t path[100]{};
        swprintf_s(path, L"Software\\Win32BridgeValidation-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        HKEY key = nullptr;
        LONG result = RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &key, nullptr);
        registryLog->Write(L"EVENT", L"RegCreateKeyExW", result);
        if (result) return result;
        const DWORD expected = 0x13579bdf;
        result = RegSetValueExW(key, L"Value", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&expected), sizeof(expected));
        registryLog->Write(L"EVENT", L"RegSetValueExW", result);
        RegCloseKey(key);
        if (!result) result = RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &key);
        if (!result)
        {
            DWORD actual = 0, size = sizeof(actual), kind = 0;
            result = RegQueryValueExW(key, L"Value", nullptr, &kind, reinterpret_cast<BYTE*>(&actual), &size);
            if (!result && (actual != expected || size != sizeof(actual) || kind != REG_DWORD)) result = ERROR_INVALID_DATA;
            RegCloseKey(key);
        }
        const LONG cleaned = RegDeleteKeyW(HKEY_CURRENT_USER, path);
        registryLog->Write(L"EVENT", L"RegDeleteKeyW", cleaned);
        return result ? result : cleaned;
    }

    int LegacyRegistry(HWND)
    {
        char path[100]{};
        sprintf_s(path, "Software\\Win32BridgeLegacy-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        struct Cleanup
        {
            const char* path;
            HKEY key = nullptr;
            ~Cleanup()
            {
                if (key) RegCloseKey(key);
                RegDeleteTreeA(HKEY_CURRENT_USER, path);
            }
        } handles{path};
        LONG status = RegCreateKeyA(HKEY_CURRENT_USER, path, &handles.key);
        if (status) return status;

        char empty = 'x';
        LONG bytes = sizeof(empty);
        status = RegQueryValueA(handles.key, nullptr, &empty, &bytes);
        if (status || empty || bytes != sizeof(empty)) return __LINE__;

        constexpr wchar_t value[] = L"Guest registry";
        status = RegSetValueW(handles.key, L"Child", REG_SZ, value, 0);
        if (status) return status;

        HKEY child = nullptr;
        status = RegOpenKeyA(handles.key, "Child", &child);
        if (status) return status;
        char narrow[32]{};
        bytes = sizeof(narrow);
        status = RegQueryValueA(child, nullptr, narrow, &bytes);
        RegCloseKey(child);
        if (status || std::strcmp(narrow, "Guest registry") != 0) return __LINE__;

        wchar_t wide[32]{};
        bytes = sizeof(wide);
        status = RegQueryValueW(handles.key, L"Child", wide, &bytes);
        if (status || bytes != sizeof(value) || std::wcscmp(wide, value) != 0) return __LINE__;
        return RegDeleteKeyExA(handles.key, "Child", KEY_WOW64_64KEY, 0);
    }

    int NativeRegistry(HWND)
    {
        struct UnicodeString { USHORT length, maximumLength; const wchar_t* buffer; };
        struct ObjectAttributes { ULONG length; HANDLE root; UnicodeString* name; ULONG attributes; void* security; void* qos; };
        struct PartialValue { ULONG title, type, length, value; };
        struct ValueEntry { const UnicodeString* name; ULONG length, offset, type; };
        using Create = LONG (NTAPI*)(HANDLE*, REGSAM, const ObjectAttributes*, ULONG, const UnicodeString*, ULONG, ULONG*);
        using Query = LONG (NTAPI*)(HANDLE, const UnicodeString*, ULONG, void*, ULONG, ULONG*);
        using QueryKey = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        using EnumerateKey = LONG (NTAPI*)(HANDLE, ULONG, ULONG, void*, ULONG, ULONG*);
        using QueryValues = LONG (NTAPI*)(HANDLE, ValueEntry*, ULONG, void*, ULONG*, ULONG*);
        using KeyOperation = LONG (NTAPI*)(HANDLE);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return GetLastError();
        const auto create = reinterpret_cast<Create>(GetProcAddress(ntdll, "NtCreateKey"));
        const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "ZwQueryValueKey"));
        const auto queryKey = reinterpret_cast<QueryKey>(GetProcAddress(ntdll, "NtQueryKey"));
        const auto enumerateKey = reinterpret_cast<EnumerateKey>(GetProcAddress(ntdll, "ZwEnumerateKey"));
        const auto queryValues = reinterpret_cast<QueryValues>(GetProcAddress(ntdll, "NtQueryMultipleValueKey"));
        const auto remove = reinterpret_cast<KeyOperation>(GetProcAddress(ntdll, "NtDeleteKey"));
        const auto close = reinterpret_cast<KeyOperation>(GetProcAddress(ntdll, "NtClose"));
        if (!create || !query || !queryKey || !enumerateKey || !queryValues || !remove || !close)
            return ERROR_PROC_NOT_FOUND;

        wchar_t path[100]{};
        swprintf_s(path, L"Software\\Win32BridgeNative-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        struct Cleanup
        {
            const wchar_t* path;
            KeyOperation close;
            HANDLE child = nullptr;
            HKEY root = nullptr;
            ~Cleanup()
            {
                if (child) close(child);
                if (root) RegCloseKey(root);
                RegDeleteTreeW(HKEY_CURRENT_USER, path);
            }
        } handles{path, close};
        const LONG opened = RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0,
            KEY_ALL_ACCESS, nullptr, &handles.root, nullptr);
        if (opened) return opened;

        UnicodeString childName{10, 10, L"Child"};
        const ObjectAttributes attributes{sizeof(ObjectAttributes), handles.root, &childName, 0x40, nullptr, nullptr};
        ULONG disposition = 0;
        const LONG created = create(&handles.child, KEY_QUERY_VALUE | KEY_SET_VALUE | DELETE,
            &attributes, 0, nullptr, 0, &disposition);
        if (created || disposition != REG_CREATED_NEW_KEY) return __LINE__;

        const DWORD expected = 0x6e617469;
        if (RegSetValueExW(reinterpret_cast<HKEY>(handles.child), L"Value", 0, REG_DWORD,
            reinterpret_cast<const BYTE*>(&expected), sizeof(expected))) return __LINE__;
        const UnicodeString valueName{10, 10, L"Value"};
        ULONG needed = 0;
        constexpr ULONG KeyValuePartial = 2;
        if (query(handles.child, &valueName, KeyValuePartial, nullptr, 0, &needed) != static_cast<LONG>(0xc0000023u) ||
            needed != sizeof(PartialValue)) return __LINE__;
        PartialValue result{};
        if (query(handles.child, &valueName, KeyValuePartial, &result, sizeof(result), &needed) ||
            result.type != REG_DWORD || result.length != sizeof(expected) || result.value != expected)
            return __LINE__;

        constexpr ULONG KeyBasic = 0;
        struct BasicKey { LONGLONG lastWrite; ULONG title, nameBytes; wchar_t name[5]; };
        BasicKey basic{};
        if (enumerateKey(handles.root, 0, KeyBasic, &basic, sizeof(basic), &needed) ||
            basic.nameBytes != sizeof(basic.name) || std::wstring_view(basic.name, 5) != L"Child")
            return __LINE__;
        if (enumerateKey(handles.root, 1, KeyBasic, &basic, sizeof(basic), &needed) != static_cast<LONG>(0x8000001au))
            return __LINE__;

        constexpr ULONG KeyFull = 2;
        struct FullKey
        {
            LONGLONG lastWrite;
            ULONG title, classOffset, classBytes, subKeys, maxSubKeyName, maxClass, values, maxValueName, maxValueData;
        };
        FullKey full{};
        if (queryKey(handles.child, KeyFull, &full, sizeof(full), &needed) ||
            full.subKeys != 0 || full.values != 1 || full.maxValueName != 10 || full.maxValueData != sizeof(expected))
            return __LINE__;

        constexpr ULONG KeyName = 3;
        struct NameKey { ULONG nameBytes; wchar_t name[256]; };
        NameKey name{};
        if (queryKey(handles.child, KeyName, &name, sizeof(name), &needed) ||
            name.nameBytes < sizeof(basic.name) || name.nameBytes > sizeof(name.name) ||
            std::wstring_view(name.name, name.nameBytes / sizeof(wchar_t)).substr(
                name.nameBytes / sizeof(wchar_t) - 5) != L"Child") return __LINE__;

        const auto child = reinterpret_cast<HKEY>(handles.child);
        wchar_t labelName[] = L"Label";
        constexpr wchar_t label[] = L"bridge";
        if (RegSetValueExW(child, labelName, 0, REG_SZ, reinterpret_cast<const BYTE*>(label), sizeof(label)))
            return __LINE__;
        const UnicodeString labelString{10, 10, labelName};
        ValueEntry nativeEntries[] = {{&valueName}, {&labelString}};
        ULONG capacity = 0;
        const LONG probe = queryValues(handles.child, nativeEntries, ARRAYSIZE(nativeEntries), nullptr, &capacity, &needed);
        if ((probe != static_cast<LONG>(0x80000005u) && probe != static_cast<LONG>(0xc0000023u)) ||
            needed < sizeof(expected) + sizeof(label)) return __LINE__;
        alignas(8) BYTE packed[64]{};
        capacity = sizeof(packed);
        if (queryValues(handles.child, nativeEntries, ARRAYSIZE(nativeEntries), packed, &capacity, &needed) ||
            nativeEntries[0].type != REG_DWORD || nativeEntries[0].length != sizeof(expected) ||
            nativeEntries[1].type != REG_SZ || nativeEntries[1].length != sizeof(label) ||
            nativeEntries[0].offset > sizeof(packed) - sizeof(expected) ||
            nativeEntries[1].offset > sizeof(packed) - sizeof(label) ||
            memcmp(packed + nativeEntries[0].offset, &expected, sizeof(expected)) ||
            memcmp(packed + nativeEntries[1].offset, label, sizeof(label))) return __LINE__;

        char valueAnsi[] = "Value";
        char labelAnsi[] = "Label";
        VALENTA entries[] = {{valueAnsi}, {labelAnsi}};
        DWORD bytes = 0;
        if (RegQueryMultipleValuesA(child, entries, ARRAYSIZE(entries), nullptr, &bytes) != ERROR_MORE_DATA ||
            bytes < sizeof(expected) + sizeof("bridge") || bytes > sizeof(packed)) return __LINE__;
        const auto packedBase = reinterpret_cast<ULONG_PTR>(packed);
        if (RegQueryMultipleValuesA(child, entries, ARRAYSIZE(entries), reinterpret_cast<char*>(packed), &bytes) ||
            entries[0].ve_type != REG_DWORD || entries[0].ve_valuelen != sizeof(expected) ||
            entries[1].ve_type != REG_SZ || entries[1].ve_valuelen != sizeof("bridge") ||
            entries[0].ve_valueptr < packedBase ||
            entries[0].ve_valueptr - packedBase > sizeof(packed) - sizeof(expected) ||
            entries[1].ve_valueptr < packedBase ||
            entries[1].ve_valueptr - packedBase > sizeof(packed) - sizeof("bridge") ||
            memcmp(reinterpret_cast<const void*>(entries[0].ve_valueptr), &expected, sizeof(expected)) ||
            memcmp(reinterpret_cast<const void*>(entries[1].ve_valueptr), "bridge", sizeof("bridge"))) return __LINE__;

        if (remove(handles.child) || close(handles.child)) return __LINE__;
        handles.child = nullptr;
        return 0;
    }

    int Automation(HWND)
    {
        VARIANT original{}, copy{};
        VariantInit(&original);
        VariantInit(&copy);
        original.vt = VT_BSTR;
        constexpr wchar_t value[] = {L'A', 0, L'Z'};
        original.bstrVal = SysAllocStringLen(value, ARRAYSIZE(value));
        if (!original.bstrVal) return E_OUTOFMEMORY;
        const HRESULT copied = VariantCopy(&copy, &original);
        const bool equal = SUCCEEDED(copied) && copy.vt == VT_BSTR &&
            SysStringLen(copy.bstrVal) == ARRAYSIZE(value) && copy.bstrVal[2] == L'Z';
        VariantClear(&copy);
        VariantClear(&original);
        return equal ? 0 : E_FAIL;
    }

    int AutomationDispatchArguments(HWND)
    {
        VARIANT arguments[3]{};
        arguments[0].vt = VT_I4;
        arguments[0].lVal = 11;
        arguments[1].vt = VT_I4;
        arguments[1].lVal = 22;
        arguments[2].vt = VT_I4;
        arguments[2].lVal = 33;
        DISPID named = DISPID_PROPERTYPUT;
        DISPPARAMS parameters{arguments, &named, ARRAYSIZE(arguments), 1};
        VARIANT result{};
        UINT error = 99;
        if (DispGetParam(&parameters, 0, VT_I4, &result, &error) != S_OK ||
            result.vt != VT_I4 || result.lVal != 33 || error != 99 ||
            DispGetParam(&parameters, 1, VT_I4, &result, nullptr) != S_OK || result.lVal != 22 ||
            DispGetParam(&parameters, 2, VT_I4, &result, &error) != DISP_E_PARAMNOTFOUND || error != 99 ||
            DispGetParam(&parameters, static_cast<UINT>(DISPID_PROPERTYPUT), VT_I4, &result, nullptr) != S_OK ||
            result.lVal != 11) return __LINE__;
        named = 0;
        if (DispGetParam(&parameters, 0, VT_I4, &result, nullptr) != S_OK || result.lVal != 11)
            return __LINE__;
        if (DispGetParam(&parameters, 1, VT_DISPATCH, &result, &error) != DISP_E_TYPEMISMATCH || error != 1)
            return __LINE__;

        IUnknown* dispatch = nullptr;
        if (CreateStdDispatch(nullptr, nullptr, nullptr, &dispatch) != E_INVALIDARG || dispatch)
            return __LINE__;
        return 0;
    }

    int AutomationStandardDispatch(HWND)
    {
        struct Metadata final : ITypeInfo
        {
            ULONG refs = 1;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
            {
                if (!result) return E_POINTER;
                *result = nullptr;
                if (iid != __uuidof(IUnknown) && iid != __uuidof(ITypeInfo)) return E_NOINTERFACE;
                *result = static_cast<ITypeInfo*>(this);
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override { return --refs; }
            HRESULT STDMETHODCALLTYPE GetTypeAttr(TYPEATTR**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetTypeComp(ITypeComp**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetFuncDesc(UINT, FUNCDESC**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetVarDesc(UINT, VARDESC**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetNames(MEMBERID, BSTR*, UINT, UINT*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetRefTypeOfImplType(UINT, HREFTYPE*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetImplTypeFlags(UINT, INT*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetIDsOfNames(LPOLESTR* names, UINT count, MEMBERID* ids) override
            {
                if (count != 1 || std::wcscmp(names[0], L"Value") != 0) return DISP_E_UNKNOWNNAME;
                ids[0] = 42;
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE Invoke(void* object, MEMBERID member, WORD flags, DISPPARAMS*,
                VARIANT* result, EXCEPINFO*, UINT*) override
            {
                if (member != 42 || flags != DISPATCH_PROPERTYGET) return DISP_E_MEMBERNOTFOUND;
                result->vt = VT_I4;
                result->lVal = *static_cast<LONG*>(object);
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE GetDocumentation(MEMBERID, BSTR*, BSTR*, DWORD*, BSTR*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetDllEntry(MEMBERID, INVOKEKIND, BSTR*, BSTR*, WORD*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetRefTypeInfo(HREFTYPE, ITypeInfo**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE AddressOfMember(MEMBERID, INVOKEKIND, void**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown*, REFIID, void**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetMops(MEMBERID, BSTR*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetContainingTypeLib(ITypeLib**, UINT*) override { return E_NOTIMPL; }
            void STDMETHODCALLTYPE ReleaseTypeAttr(TYPEATTR*) override {}
            void STDMETHODCALLTYPE ReleaseFuncDesc(FUNCDESC*) override {}
            void STDMETHODCALLTYPE ReleaseVarDesc(VARDESC*) override {}
        } metadata;
        LONG value = 123;
        IUnknown* inner = nullptr;
        if (FAILED(CreateStdDispatch(nullptr, &value, &metadata, &inner))) return __LINE__;
        IDispatch* dispatch = nullptr;
        const HRESULT queried = inner->QueryInterface(__uuidof(IDispatch), reinterpret_cast<void**>(&dispatch));
        if (FAILED(queried)) { inner->Release(); return __LINE__; }
        wchar_t name[] = L"Value";
        LPOLESTR names[]{name};
        constexpr GUID unused{};
        DISPID member = DISPID_UNKNOWN, direct = DISPID_UNKNOWN;
        DISPPARAMS parameters{};
        VARIANT result{};
        UINT typeCount = 0;
        const bool correct = DispGetIDsOfNames(&metadata, names, 1, &direct) == S_OK &&
            dispatch->GetTypeInfoCount(&typeCount) == S_OK && typeCount == 1 &&
            dispatch->GetIDsOfNames(unused, names, 1, LOCALE_USER_DEFAULT, &member) == S_OK && member == direct &&
            dispatch->Invoke(member, unused, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET,
                &parameters, &result, nullptr, nullptr) == S_OK && result.vt == VT_I4 && result.lVal == value;
        dispatch->Release();
        inner->Release();
        return correct && metadata.refs == 1 ? 0 : __LINE__;
    }

    DWORD WINAPI CheckComErrorInfoOnNewThread(void*)
    {
        IErrorInfo* error = nullptr;
        const HRESULT got = GetErrorInfo(0, &error);
        if (error) error->Release();
        return got == S_FALSE && !error ? 0 : __LINE__;
    }

    int AutomationErrorInfo(HWND)
    {
        struct References
        {
            ICreateErrorInfo* builder = nullptr;
            IErrorInfo* error = nullptr;
            IErrorInfo* taken = nullptr;
            ~References()
            {
                SetErrorInfo(0, nullptr);
                if (taken) taken->Release();
                if (error) error->Release();
                if (builder) builder->Release();
            }
        } refs;
        GUID interfaceId{0x946d3823, 0x82fc, 0x4678, {0x86, 0xec, 0x4b, 0x18, 0xec, 0x34, 0x4f, 0x20}};
        wchar_t expected[] = L"OLE Automation error description";
        if (FAILED(CreateErrorInfo(&refs.builder)) || FAILED(refs.builder->SetGUID(interfaceId)) ||
            FAILED(refs.builder->SetDescription(expected)) || FAILED(refs.builder->SetHelpContext(17)) ||
            FAILED(refs.builder->QueryInterface(__uuidof(IErrorInfo), reinterpret_cast<void**>(&refs.error))) ||
            SetErrorInfo(0, refs.error) != S_OK || SetErrorInfo(0, refs.error) != S_OK) return __LINE__;

        const HANDLE worker = CreateThread(nullptr, 0, CheckComErrorInfoOnNewThread, nullptr, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD workerExit = 0;
        const bool separate = WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &workerExit) && workerExit == 0;
        CloseHandle(worker);
        if (!separate) return __LINE__;

        if (GetErrorInfo(1, &refs.taken) != E_INVALIDARG || refs.taken ||
            GetErrorInfo(0, &refs.taken) != S_OK || refs.taken != refs.error) return __LINE__;
        IErrorInfo* cleared = nullptr;
        if (GetErrorInfo(0, &cleared) != S_FALSE || cleared)
        {
            if (cleared) cleared->Release();
            return __LINE__;
        }
        BSTR text = nullptr;
        GUID actual{};
        DWORD context = 0;
        const bool matching = refs.taken->GetDescription(&text) == S_OK && text &&
            std::wcscmp(text, expected) == 0 && refs.taken->GetGUID(&actual) == S_OK &&
            IsEqualGUID(actual, interfaceId) && refs.taken->GetHelpContext(&context) == S_OK && context == 17;
        SysFreeString(text);
        return matching ? 0 : __LINE__;
    }

    int ComClassRegistration(HWND)
    {
        struct Factory final : IClassFactory
        {
            ULONG references = 1;
            unsigned creations = 0;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
            {
                if (!result) return E_POINTER;
                *result = nullptr;
                if (iid != __uuidof(IClassFactory) && iid != __uuidof(IUnknown)) return E_NOINTERFACE;
                *result = static_cast<IClassFactory*>(this);
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
            ULONG STDMETHODCALLTYPE Release() override { return --references; }
            HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** result) override
            {
                if (outer) return CLASS_E_NOAGGREGATION;
                ++creations;
                return QueryInterface(iid, result);
            }
            HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
        } first, second;
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return __LINE__;
        struct Registration
        {
            DWORD cookie = 0;
            void Revoke()
            {
                if (cookie) CoRevokeClassObject(cookie);
                cookie = 0;
            }
            ~Registration() { Revoke(); }
        } firstRegistration, secondRegistration;
        const int result = [&]() -> int
        {
            CLSID clsid{};
            if (FAILED(CoCreateGuid(&clsid)) ||
                FAILED(CoRegisterClassObject(clsid, &first, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &firstRegistration.cookie)) ||
                FAILED(CoRegisterClassObject(clsid, &second, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &secondRegistration.cookie)) ||
                !firstRegistration.cookie || !secondRegistration.cookie || firstRegistration.cookie == secondRegistration.cookie)
                return __LINE__;
            IClassFactory* factory = nullptr;
            if (FAILED(CoGetClassObject(clsid, CLSCTX_INPROC_SERVER, nullptr, __uuidof(IClassFactory),
                reinterpret_cast<void**>(&factory)))) return __LINE__;
            const bool latest = factory == &second;
            factory->Release();
            if (!latest) return __LINE__;

            if (FAILED(CoRevokeClassObject(secondRegistration.cookie))) return __LINE__;
            secondRegistration.cookie = 0;
            IUnknown* created = nullptr;
            if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUnknown),
                reinterpret_cast<void**>(&created)))) return __LINE__;
            created->Release();
            if (first.creations != 1 || second.creations != 0) return __LINE__;
            firstRegistration.Revoke();
            factory = nullptr;
            const HRESULT removed = CoGetClassObject(clsid, CLSCTX_INPROC_SERVER, nullptr, __uuidof(IClassFactory),
                reinterpret_cast<void**>(&factory));
            if (factory) factory->Release();
            if (removed != REGDB_E_CLASSNOTREG || factory) return __LINE__;

            if (FAILED(CoRegisterClassObject(clsid, &first, CLSCTX_INPROC_SERVER, REGCLS_SINGLEUSE, &firstRegistration.cookie)) ||
                FAILED(CoGetClassObject(clsid, CLSCTX_INPROC_SERVER, nullptr, __uuidof(IClassFactory),
                    reinterpret_cast<void**>(&factory)))) return __LINE__;
            factory->Release();
            factory = nullptr;
            const HRESULT consumed = CoGetClassObject(clsid, CLSCTX_INPROC_SERVER, nullptr, __uuidof(IClassFactory),
                reinterpret_cast<void**>(&factory));
            if (factory) factory->Release();
            return consumed == REGDB_E_CLASSNOTREG && !factory ? 0 : __LINE__;
        }();
        firstRegistration.Revoke();
        secondRegistration.Revoke();
        CoUninitialize();
        return result ? result : (first.references == 1 && second.references == 1 ? 0 : __LINE__);
    }

    DWORD WINAPI CheckComMtaUsageOnNewThread(void* parameter)
    {
        APTTYPE type = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
        if (CoGetApartmentType(&type, &qualifier) != S_OK || type != APTTYPE_MTA ||
            qualifier != APTTYPEQUALIFIER_IMPLICIT_MTA) return __LINE__;
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) return __LINE__;
        const bool explicitMta = CoGetApartmentType(&type, &qualifier) == S_OK &&
            type == APTTYPE_MTA && qualifier == APTTYPEQUALIFIER_NONE;
        CoUninitialize();
        if (!explicitMta) return __LINE__;
        return CoDecrementMTAUsage(static_cast<CO_MTA_USAGE_COOKIE>(parameter)) == S_OK ? 0 : __LINE__;
    }

    int ComApartmentUsage(HWND)
    {
        struct Hold
        {
            CO_MTA_USAGE_COOKIE cookie = nullptr;
            ~Hold() { if (cookie) CoDecrementMTAUsage(cookie); }
        } keep, transferable;
        APTTYPE type = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
        const HRESULT before = CoGetApartmentType(&type, &qualifier);
        if (CoGetApartmentType(nullptr, &qualifier) != E_INVALIDARG ||
            FAILED(CoIncrementMTAUsage(&keep.cookie)) || FAILED(CoIncrementMTAUsage(&transferable.cookie)) ||
            !keep.cookie || !transferable.cookie || keep.cookie == transferable.cookie) return __LINE__;
        if (before == CO_E_NOTINITIALIZED && (CoGetApartmentType(&type, &qualifier) != S_OK ||
            type != APTTYPE_MTA || qualifier != APTTYPEQUALIFIER_IMPLICIT_MTA)) return __LINE__;

        const HANDLE worker = CreateThread(nullptr, 0, CheckComMtaUsageOnNewThread, transferable.cookie, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD exit = 0;
        const bool passed = WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(worker, &exit) && !exit;
        CloseHandle(worker);
        if (!passed) return __LINE__;
        transferable.cookie = nullptr;
        if (CoDecrementMTAUsage(keep.cookie) != S_OK) return __LINE__;
        keep.cookie = nullptr;
        if (before == CO_E_NOTINITIALIZED && (CoGetApartmentType(&type, &qualifier) != CO_E_NOTINITIALIZED ||
            type != APTTYPE_CURRENT || qualifier != APTTYPEQUALIFIER_NONE)) return __LINE__;
        return 0;
    }

    HRESULT CALLBACK CheckComContextCallback(ComCallData* data)
    {
        auto* expected = static_cast<ULONG_PTR*>(data->pUserDefined);
        ULONG_PTR token = 0;
        if (FAILED(CoGetContextToken(&token)) || token != *expected) return E_FAIL;
        data->dwDispid = 42;
        return S_FALSE;
    }

    HRESULT CALLBACK CheckComStaCallbackThread(ComCallData* data)
    {
        const auto owner = *static_cast<const DWORD*>(data->pUserDefined);
        return GetCurrentThreadId() == owner ? S_FALSE : E_FAIL;
    }

    struct ComStaCallbackTest
    {
        IContextCallback* target;
        DWORD owner;
    };

    DWORD WINAPI CallComStaFromWorker(void* argument)
    {
        const auto test = *static_cast<ComStaCallbackTest*>(argument);
        delete static_cast<ComStaCallbackTest*>(argument);
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) { test.target->Release(); return __LINE__; }
        DWORD owner = test.owner;
        ComCallData data{};
        data.pUserDefined = &owner;
        const HRESULT called = test.target->ContextCallback(CheckComStaCallbackThread, &data,
            __uuidof(IContextCallback), 3, nullptr);
        test.target->Release();
        CoUninitialize();
        return called == S_FALSE ? 0 : __LINE__;
    }

    struct ContextProperty;
    struct __declspec(uuid("000001c1-0000-0000-C000-000000000046")) ValidationContextEnumerator : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE Next(ULONG, ContextProperty*, ULONG*) = 0;
        virtual HRESULT STDMETHODCALLTYPE Skip(ULONG) = 0;
        virtual HRESULT STDMETHODCALLTYPE Reset() = 0;
        virtual HRESULT STDMETHODCALLTYPE Clone(ValidationContextEnumerator**) = 0;
        virtual HRESULT STDMETHODCALLTYPE Count(ULONG*) = 0;
    };
    struct __declspec(uuid("000001c0-0000-0000-C000-000000000046")) ValidationContext : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE SetProperty(REFGUID, DWORD, IUnknown*) = 0;
        virtual HRESULT STDMETHODCALLTYPE RemoveProperty(REFGUID) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetProperty(REFGUID, DWORD*, IUnknown**) = 0;
        virtual HRESULT STDMETHODCALLTYPE EnumContextProps(ValidationContextEnumerator**) = 0;
    };

    int ComObjectContext(HWND)
    {
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return __LINE__;
        struct References
        {
            IComThreadingInfo* info = nullptr;
            IContextCallback* callback = nullptr;
            IUnknown* identity = nullptr;
            ValidationContext* properties = nullptr;
            ValidationContextEnumerator* enumerator = nullptr;
            ~References()
            {
                if (enumerator) enumerator->Release();
                if (properties) properties->Release();
                if (identity) identity->Release();
                if (callback) callback->Release();
                if (info) info->Release();
                CoUninitialize();
            }
        } refs;
        ULONG_PTR token = 0;
        if (FAILED(CoGetContextToken(&token)) || !token ||
            FAILED(CoGetObjectContext(__uuidof(IComThreadingInfo), reinterpret_cast<void**>(&refs.info))) ||
            FAILED(CoGetObjectContext(__uuidof(IContextCallback), reinterpret_cast<void**>(&refs.callback))) ||
            FAILED(refs.info->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&refs.identity))) ||
            FAILED(refs.identity->QueryInterface(__uuidof(ValidationContext), reinterpret_cast<void**>(&refs.properties))))
            return __LINE__;
        APTTYPE type = APTTYPE_CURRENT;
        THDTYPE threadType = THDTYPE_BLOCKMESSAGES;
        GUID logical{};
        GUID fromContext{};
        if (refs.info->GetCurrentApartmentType(&type) != S_OK || (type != APTTYPE_STA && type != APTTYPE_MAINSTA) ||
            refs.info->GetCurrentThreadType(&threadType) != S_OK || threadType != THDTYPE_PROCESSMESSAGES ||
            CoGetCurrentLogicalThreadId(&logical) != S_OK || refs.info->GetCurrentLogicalThreadId(&fromContext) != S_OK ||
            !IsEqualGUID(logical, fromContext) || IsEqualGUID(logical, GUID{})) return __LINE__;

        ComCallData data{};
        data.pUserDefined = &token;
        if (refs.callback->ContextCallback(CheckComContextCallback, &data, __uuidof(IContextCallback), 3, nullptr) != S_FALSE ||
            data.dwDispid != 42) return __LINE__;
        ULONG count = 1;
        if (refs.properties->EnumContextProps(&refs.enumerator) != S_OK || refs.enumerator->Count(&count) != S_OK || count)
            return __LINE__;

        auto* test = new (std::nothrow) ComStaCallbackTest{refs.callback, GetCurrentThreadId()};
        if (!test) return __LINE__;
        refs.callback->AddRef();
        const HANDLE worker = CreateThread(nullptr, 0, CallComStaFromWorker, test, 0, nullptr);
        if (!worker)
        {
            refs.callback->Release();
            delete test;
            return __LINE__;
        }
        HANDLE handle = worker;
        DWORD index = 77;
        const HRESULT wait = CoWaitForMultipleHandles(COWAIT_DEFAULT, 5000, 1, &handle, &index);
        DWORD exit = 0;
        const bool passed = wait == S_OK && index == 0 && GetExitCodeThread(worker, &exit) && exit == 0;
        CloseHandle(worker);
        return passed ? 0 : __LINE__;
    }

    int ComWaitHandles(HWND)
    {
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return __LINE__;
        struct Events
        {
            HANDLE handles[2]{CreateEventW(nullptr, FALSE, TRUE, nullptr), CreateEventW(nullptr, FALSE, FALSE, nullptr)};
            ~Events()
            {
                for (HANDLE handle : handles) if (handle) CloseHandle(handle);
                CoUninitialize();
            }
        } events;
        if (!events.handles[0] || !events.handles[1]) return __LINE__;
        DWORD index = 77;
        if (CoWaitForMultipleHandles(COWAIT_WAITALL, 5, 2, events.handles, &index) != RPC_S_CALLPENDING ||
            index != 77 || WaitForSingleObject(events.handles[0], 0) != WAIT_OBJECT_0 ||
            !SetEvent(events.handles[0]) || !SetEvent(events.handles[1])) return __LINE__;
        if (CoWaitForMultipleHandles(COWAIT_WAITALL, 100, 2, events.handles, &index) != S_OK || index != 0 ||
            WaitForSingleObject(events.handles[0], 0) != WAIT_TIMEOUT ||
            WaitForSingleObject(events.handles[1], 0) != WAIT_TIMEOUT) return __LINE__;
        if (!SetEvent(events.handles[1]) ||
            CoWaitForMultipleObjects(CWMO_DEFAULT, 100, 2, events.handles, &index) != S_OK || index != 1)
            return __LINE__;
        return 0;
    }

    int ComMessageFilterAndProxy(HWND)
    {
        struct Filter final : IMessageFilter
        {
            ULONG refs = 1;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
            {
                if (!result) return E_POINTER;
                *result = nullptr;
                if (iid != __uuidof(IUnknown) && iid != __uuidof(IMessageFilter)) return E_NOINTERFACE;
                *result = static_cast<IMessageFilter*>(this);
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override { return --refs; }
            DWORD STDMETHODCALLTYPE HandleInComingCall(DWORD, HTASK, DWORD, LPINTERFACEINFO) override
            { return SERVERCALL_ISHANDLED; }
            DWORD STDMETHODCALLTYPE RetryRejectedCall(HTASK, DWORD, DWORD) override { return MAXDWORD; }
            DWORD STDMETHODCALLTYPE MessagePending(HTASK, DWORD, DWORD) override { return PENDINGMSG_WAITDEFPROCESS; }
        } filter;
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return __LINE__;
        struct Apartment
        {
            ~Apartment() { CoUninitialize(); }
        } apartment;
        IMessageFilter* original = nullptr;
        if (CoRegisterMessageFilter(&filter, &original) != S_OK) return __LINE__;
        const bool retained = filter.refs == 2;
        IMessageFilter* replaced = nullptr;
        const HRESULT restored = CoRegisterMessageFilter(original, &replaced);
        const bool transferred = replaced == &filter && filter.refs == 2;
        if (replaced) replaced->Release();
        if (original) original->Release();
        if (restored != S_OK || !retained || !transferred || filter.refs != 1) return __LINE__;

        IID iid{};
        CLSID first{}, second{}, actual{};
        if (FAILED(CoCreateGuid(&iid)) || FAILED(CoCreateGuid(&first)) || FAILED(CoCreateGuid(&second)) ||
            CoGetPSClsid(iid, &actual) != REGDB_E_IIDNOTREG ||
            CoRegisterPSClsid(iid, first) != S_OK || CoGetPSClsid(iid, &actual) != S_OK || !IsEqualGUID(first, actual) ||
            CoRegisterPSClsid(iid, second) != S_OK || CoGetPSClsid(iid, &actual) != S_OK || !IsEqualGUID(second, actual))
            return __LINE__;
        return CoGetTreatAsClass(first, &actual) == S_FALSE && IsEqualGUID(first, actual) ? 0 : __LINE__;
    }

    int ComFilePersistence(HWND)
    {
        struct PersistentObject final : IClassFactory, IPersistFile
        {
            ULONG refs = 1;
            const wchar_t* path = nullptr;
            HRESULT loadResult = S_OK;
            unsigned loads = 0;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
            {
                if (!result) return E_POINTER;
                *result = nullptr;
                if (iid == __uuidof(IUnknown) || iid == __uuidof(IClassFactory)) *result = static_cast<IClassFactory*>(this);
                else if (iid == __uuidof(IPersistFile)) *result = static_cast<IPersistFile*>(this);
                else return E_NOINTERFACE;
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override { return --refs; }
            HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** result) override
            { return outer ? CLASS_E_NOAGGREGATION : QueryInterface(iid, result); }
            HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE GetClassID(CLSID*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE IsDirty() override { return S_FALSE; }
            HRESULT STDMETHODCALLTYPE Load(LPCOLESTR filename, DWORD mode) override
            {
                ++loads;
                return filename && mode == (STGM_READ | STGM_SHARE_DENY_WRITE) && std::wcscmp(filename, path) == 0
                    ? loadResult : E_INVALIDARG;
            }
            HRESULT STDMETHODCALLTYPE Save(LPCOLESTR, BOOL) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE SaveCompleted(LPCOLESTR) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetCurFile(LPOLESTR*) override { return E_NOTIMPL; }
        } object;
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return __LINE__;
        struct Resources
        {
            wchar_t path[MAX_PATH]{};
            DWORD cookie = 0;
            ~Resources()
            {
                if (cookie) CoRevokeClassObject(cookie);
                if (*path) DeleteFileW(path);
                CoUninitialize();
            }
        } resources;
        wchar_t directory[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(directory), directory);
        CLSID clsid{};
        if (!length || length >= ARRAYSIZE(directory) || !GetTempFileNameW(directory, L"ole", 0, resources.path) ||
            FAILED(CoCreateGuid(&clsid))) return __LINE__;
        object.path = resources.path;
        IStorage* storage = nullptr;
        if (FAILED(StgCreateDocfile(resources.path, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0,
            &storage))) return __LINE__;
        HRESULT stored = WriteClassStg(storage, clsid);
        if (SUCCEEDED(stored)) stored = storage->Commit(STGC_DEFAULT);
        storage->Release();
        CLSID found{};
        if (FAILED(stored) || GetClassFile(resources.path, &found) != S_OK || !IsEqualCLSID(clsid, found) ||
            CoRegisterClassObject(clsid, static_cast<IClassFactory*>(&object), CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE,
                &resources.cookie) != S_OK) return __LINE__;

        constexpr DWORD loadMode = STGM_READ | STGM_SHARE_DENY_WRITE;
        const IID persist = __uuidof(IPersistFile);
        const IID unavailable = __uuidof(IStream);
        MULTI_QI results[]{{&persist, nullptr, S_OK}, {&unavailable, nullptr, S_OK}};
        HRESULT activated = CoGetInstanceFromFile(nullptr, nullptr, nullptr, CLSCTX_INPROC_SERVER, loadMode,
            resources.path, ARRAYSIZE(results), results);
        const bool partial = activated == CO_S_NOTALLINTERFACES && results[0].hr == S_OK && results[0].pItf &&
            results[1].hr == E_NOINTERFACE && !results[1].pItf && object.loads == 1;
        for (auto& result : results)
        {
            if (result.pItf) result.pItf->Release();
            result.pItf = nullptr;
        }
        if (!partial) return __LINE__;
        object.loadResult = STG_E_ACCESSDENIED;
        activated = CoGetInstanceFromFile(nullptr, &clsid, nullptr, CLSCTX_INPROC_SERVER, loadMode,
            resources.path, ARRAYSIZE(results), results);
        const bool failedLoad = activated == STG_E_ACCESSDENIED && object.loads == 2 &&
            results[0].hr == STG_E_ACCESSDENIED && results[1].hr == STG_E_ACCESSDENIED &&
            !results[0].pItf && !results[1].pItf;
        for (auto& result : results) if (result.pItf) result.pItf->Release();
        return failedLoad ? 0 : __LINE__;
    }

    int ComFileTypeSignature(HWND)
    {
        struct Resources
        {
            wchar_t path[MAX_PATH]{};
            std::wstring keyPath;
            HKEY key = nullptr;
            bool created = false;
            ~Resources()
            {
                if (key) RegCloseKey(key);
                if (created) RegDeleteTreeW(HKEY_CURRENT_USER, keyPath.c_str());
                if (*path) DeleteFileW(path);
            }
        } resources;
        wchar_t directory[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(directory), directory);
        CLSID clsid{};
        wchar_t guid[39]{};
        if (!length || length >= ARRAYSIZE(directory) || !GetTempFileNameW(directory, L"sig", 0, resources.path) ||
            FAILED(CoCreateGuid(&clsid)) || !StringFromGUID2(clsid, guid, ARRAYSIZE(guid))) return __LINE__;
        resources.keyPath = std::wstring(L"Software\\Classes\\FileType\\") + guid;
        DWORD disposition = 0;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, resources.keyPath.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_WRITE, nullptr, &resources.key, &disposition) != ERROR_SUCCESS || disposition != REG_CREATED_NEW_KEY)
            return __LINE__;
        resources.created = true;

        constexpr wchar_t header[] = L"0, 4, , ABCD1234";
        if (RegSetValueExW(resources.key, L"0", 0, REG_SZ, reinterpret_cast<const BYTE*>(header),
            sizeof(header)) != ERROR_SUCCESS) return __LINE__;
        constexpr wchar_t trailer[] = L"-0x4, 0x4, F0FF0FF0, C0AF0290";
        HKEY trailerKey = nullptr;
        if (RegCreateKeyExW(resources.key, L"1", 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE,
            nullptr, &trailerKey, nullptr) != ERROR_SUCCESS) return __LINE__;
        const LSTATUS set = RegSetValueExW(trailerKey, nullptr, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(trailer), sizeof(trailer));
        RegCloseKey(trailerKey);
        if (set != ERROR_SUCCESS) return __LINE__;

        BYTE sample[]{0xab, 0xcd, 0x12, 0x34, 0xc5, 0xaf, 0x22, 0x98};
        for (bool matches : {true, false})
        {
            if (!matches) sample[7] = 0xb8;
            const HANDLE file = CreateFileW(resources.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) return __LINE__;
            DWORD written = 0;
            const BOOL saved = WriteFile(file, sample, sizeof(sample), &written, nullptr);
            CloseHandle(file);
            if (!saved || written != sizeof(sample)) return __LINE__;
            CLSID actual{};
            const HRESULT found = GetClassFile(resources.path, &actual);
            if ((found == S_OK && IsEqualCLSID(clsid, actual)) != matches) return __LINE__;
        }
        return 0;
    }

    DWORD WINAPI ReadComThreadId(void*)
    {
        const DWORD first = CoGetCurrentProcess();
        return first == CoGetCurrentProcess() ? first : 0;
    }

    int ComTaskMemory(HWND)
    {
        struct TaskMemory
        {
            IMalloc* allocator = nullptr;
            void* memory = nullptr;
            ~TaskMemory()
            {
                CoTaskMemFree(memory);
                if (allocator) allocator->Release();
            }
        } task;
        if (CoGetMalloc(0, &task.allocator) != E_INVALIDARG || task.allocator ||
            CoGetMalloc(1, &task.allocator) != S_OK || !task.allocator) return __LINE__;
        IUnknown* identity = nullptr;
        if (task.allocator->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&identity)) != S_OK)
            return __LINE__;
        const bool same = identity == task.allocator;
        identity->Release();
        if (!same || task.allocator->GetSize(nullptr) != static_cast<SIZE_T>(-1)) return __LINE__;

        task.memory = CoTaskMemAlloc(19);
        if (!task.memory) return __LINE__;
        const SIZE_T initialSize = task.allocator->GetSize(task.memory);
        if (initialSize < 19 || initialSize == static_cast<SIZE_T>(-1)) return __LINE__;
        static_cast<BYTE*>(task.memory)[0] = 0x5a;
        void* resized = task.allocator->Realloc(task.memory, 63);
        if (!resized) return __LINE__;
        task.memory = resized;
        const SIZE_T bytes = task.allocator->GetSize(task.memory);
        const int provenance = task.allocator->DidAlloc(task.memory);
        if (bytes < 63 || bytes == static_cast<SIZE_T>(-1) || (provenance != 1 && provenance != -1) ||
            static_cast<BYTE*>(task.memory)[0] != 0x5a) return __LINE__;
        task.allocator->Free(task.memory);
        task.memory = task.allocator->Alloc(1);
        if (!task.memory) return __LINE__;
        resized = CoTaskMemRealloc(task.memory, 32);
        if (!resized) return __LINE__;
        task.memory = resized;

        FILETIME time{};
        if (CoFileTimeNow(&time) != S_OK || !time.dwHighDateTime) return __LINE__;
        const DWORD current = CoGetCurrentProcess();
        if (!current) return __LINE__;
        const HANDLE worker = CreateThread(nullptr, 0, ReadComThreadId, nullptr, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD other = 0;
        const bool separate = WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &other) && other && other != current && CoGetCurrentProcess() == current;
        CloseHandle(worker);
        return separate ? 0 : __LINE__;
    }

    DWORD WINAPI CheckComInitializeSpies(void*)
    {
        struct Spy final : IInitializeSpy
        {
            ULONG refs = 1;
            bool replaceSuccess = false;
            DWORD preRefs = MAXDWORD;
            DWORD postRefs = MAXDWORD;
            DWORD preUnRefs = MAXDWORD;
            DWORD postUnRefs = MAXDWORD;
            DWORD calls = 0;
            HRESULT observed = E_FAIL;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
            {
                if (!result) return E_POINTER;
                *result = nullptr;
                if (iid != __uuidof(IUnknown) && iid != __uuidof(IInitializeSpy)) return E_NOINTERFACE;
                *result = static_cast<IInitializeSpy*>(this);
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override { return --refs; }
            HRESULT STDMETHODCALLTYPE PreInitialize(DWORD, DWORD count) override
            { preRefs = count; ++calls; return E_FAIL; }
            HRESULT STDMETHODCALLTYPE PostInitialize(HRESULT status, DWORD, DWORD count) override
            {
                observed = status;
                postRefs = count;
                ++calls;
                return replaceSuccess && status == S_OK ? S_FALSE : status;
            }
            HRESULT STDMETHODCALLTYPE PreUninitialize(DWORD count) override
            { preUnRefs = count; ++calls; return S_OK; }
            HRESULT STDMETHODCALLTYPE PostUninitialize(DWORD count) override
            { postUnRefs = count; ++calls; return S_OK; }
        } earlier, later;
        later.replaceSuccess = true;
        struct Registration
        {
            ULARGE_INTEGER cookie{};
            bool valid = false;
            ~Registration() { if (valid) CoRevokeInitializeSpy(cookie); }
        } first, second;
        if (CoRegisterInitializeSpy(&earlier, &first.cookie) != S_OK) return __LINE__;
        first.valid = true;
        if (CoRegisterInitializeSpy(&later, &second.cookie) != S_OK) return __LINE__;
        second.valid = true;
        if (first.cookie.QuadPart == second.cookie.QuadPart || earlier.refs != 2 || later.refs != 2) return __LINE__;

        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool chain = initialized == S_FALSE && later.observed == S_OK && earlier.observed == S_FALSE &&
            later.preRefs == 0 && earlier.preRefs == 0 && later.postRefs == 1 && earlier.postRefs == 1;
        const HRESULT changed = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool conflict = changed == RPC_E_CHANGED_MODE && later.observed == RPC_E_CHANGED_MODE &&
            earlier.observed == RPC_E_CHANGED_MODE && earlier.preRefs == 1 && earlier.postRefs == 1;
        if (SUCCEEDED(changed)) CoUninitialize();
        if (SUCCEEDED(initialized)) CoUninitialize();
        if (!chain || !conflict || earlier.preUnRefs != 1 || earlier.postUnRefs != 0 || earlier.calls != 6 || later.calls != 6)
            return __LINE__;

        if (CoRevokeInitializeSpy(second.cookie) != S_OK) return __LINE__;
        second.valid = false;
        if (CoRevokeInitializeSpy(second.cookie) != E_INVALIDARG || later.refs != 1 ||
            CoRevokeInitializeSpy(first.cookie) != S_OK) return __LINE__;
        first.valid = false;
        return earlier.refs == 1 ? 0 : __LINE__;
    }

    int ComInitializeSpies(HWND)
    {
        const HANDLE worker = CreateThread(nullptr, 0, CheckComInitializeSpies, nullptr, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD result = 0;
        const bool completed = WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(worker, &result);
        CloseHandle(worker);
        return completed ? static_cast<int>(result) : __LINE__;
    }

    int Stream(HWND)
    {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(init)) return init;
        IStream* stream = SHCreateMemStream(nullptr, 0);
        HRESULT result = E_NOINTERFACE;
        if (stream)
        {
            result = S_OK;
            const char expected[] = "Win32 stream";
            char actual[sizeof(expected)]{};
            ULONG count = 0;
            LARGE_INTEGER origin{};
            if (FAILED(stream->Write(expected, sizeof(expected), &count)) || count != sizeof(expected) ||
                FAILED(stream->Seek(origin, STREAM_SEEK_SET, nullptr)) ||
                FAILED(stream->Read(actual, sizeof(actual), &count)) || count != sizeof(actual) ||
                std::memcmp(expected, actual, sizeof(actual)) != 0) result = E_FAIL;
            stream->Release();
        }
        CoUninitialize();
        return FAILED(result) ? result : 0;
    }

    int GlobalMemoryStream(HWND)
    {
        struct Memory
        {
            HGLOBAL handle = nullptr;
            ~Memory() { if (handle) GlobalFree(handle); }
        } memory{GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 4)};
        if (!memory.handle) return __LINE__;
        const auto resized = GlobalReAlloc(memory.handle, 16, GMEM_MOVEABLE | GMEM_ZEROINIT);
        if (!resized) return __LINE__;
        memory.handle = resized;
        auto* bytes = static_cast<BYTE*>(GlobalLock(memory.handle));
        if (!bytes) return __LINE__;
        const auto* secondLock = static_cast<const BYTE*>(GlobalLock(memory.handle));
        const bool zeroed = bytes[0] == 0 && bytes[15] == 0;
        bytes[0] = 'A';
        const bool firstUnlock = secondLock && GlobalUnlock(memory.handle);
        const bool finalUnlock = !GlobalUnlock(memory.handle) && GetLastError() == ERROR_SUCCESS;
        if (secondLock != bytes || !zeroed || !firstUnlock || !finalUnlock) return __LINE__;

        struct StreamRef
        {
            IStream* value = nullptr;
            ~StreamRef() { if (value) value->Release(); }
        } source, clone;
        if (FAILED(CreateStreamOnHGlobal(memory.handle, FALSE, &source.value)) ||
            FAILED(source.value->Clone(&clone.value))) return __LINE__;
        LARGE_INTEGER position{};
        position.QuadPart = 32;
        ULONG written = 0;
        const char sample = 'B';
        if (FAILED(clone.value->Seek(position, STREAM_SEEK_SET, nullptr)) ||
            FAILED(clone.value->Write(&sample, 1, &written)) || written != 1) return __LINE__;
        HGLOBAL backing = nullptr;
        if (FAILED(GetHGlobalFromStream(source.value, &backing)) || !backing) return __LINE__;
        memory.handle = backing;
        HGLOBAL cloneBacking = nullptr;
        char initial = 0;
        ULONG read = 0;
        if (FAILED(GetHGlobalFromStream(clone.value, &cloneBacking)) || backing != cloneBacking ||
            FAILED(source.value->Read(&initial, 1, &read)) || read != 1 || initial != 'A') return __LINE__;
        const auto* contents = static_cast<const char*>(GlobalLock(backing));
        if (!contents) return __LINE__;
        const bool correct = GlobalSize(backing) >= 33 && contents[32] == sample;
        GlobalUnlock(backing);
        return correct ? 0 : __LINE__;
    }

    int ShellFileStream(HWND)
    {
        struct File
        {
            wchar_t path[MAX_PATH]{};
            IStream* stream = nullptr;
            void Close() { if (stream) stream->Release(); stream = nullptr; }
            ~File() { Close(); if (*path) DeleteFileW(path); }
        } file;
        wchar_t temporary[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(temporary), temporary);
        if (!length || length >= ARRAYSIZE(temporary) ||
            !GetTempFileNameW(temporary, L"shs", 0, file.path) || !DeleteFileW(file.path))
            return __LINE__;

        constexpr DWORD exclusive = STGM_READWRITE | STGM_SHARE_EXCLUSIVE;
        if (SHCreateStreamOnFileW(file.path, exclusive, &file.stream) != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
            FAILED(SHCreateStreamOnFileEx(file.path, exclusive, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &file.stream)))
            return __LINE__;
        const HANDLE peer = CreateFileW(file.path, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (peer != INVALID_HANDLE_VALUE) { CloseHandle(peer); return __LINE__; }
        if (GetLastError() != ERROR_SHARING_VIOLATION) return __LINE__;

        const char sample[] = "shell";
        ULONG count = 0;
        ULARGE_INTEGER start{}, region{};
        region.QuadPart = 1;
        if (FAILED(file.stream->Write(sample, sizeof(sample), &count)) || count != sizeof(sample) ||
            FAILED(file.stream->Commit(STGC_DEFAULT)) ||
            FAILED(file.stream->LockRegion(start, region, LOCK_EXCLUSIVE)) ||
            FAILED(file.stream->UnlockRegion(start, region, LOCK_EXCLUSIVE)))
            return __LINE__;
        STATSTG stat{};
        if (FAILED(file.stream->Stat(&stat, STATFLAG_DEFAULT))) return __LINE__;
        const bool metadata = stat.pwcsName && _wcsicmp(stat.pwcsName, file.path) == 0 &&
            stat.type == STGTY_STREAM && stat.cbSize.QuadPart == sizeof(sample) && stat.grfMode == exclusive;
        CoTaskMemFree(stat.pwcsName);
        if (!metadata) return __LINE__;
        IStream* clone = nullptr;
        const HRESULT cloned = file.stream->Clone(&clone);
        if (clone) clone->Release();
        if (cloned != E_NOTIMPL) return __LINE__;
        file.Close();

        if (SHCreateStreamOnFileEx(file.path, exclusive, 0, TRUE, nullptr, &file.stream) !=
                HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) ||
            FAILED(SHCreateStreamOnFileW(file.path, STGM_READ | STGM_SHARE_DENY_WRITE, &file.stream)))
            return __LINE__;
        char readback[sizeof(sample)]{};
        if (FAILED(file.stream->Read(readback, sizeof(readback), &count)) || count != sizeof(readback) ||
            std::memcmp(sample, readback, sizeof(sample)) ||
            file.stream->Write(sample, sizeof(sample), nullptr) != STG_E_ACCESSDENIED)
            return __LINE__;
        file.Close();

        if (FAILED(SHCreateStreamOnFileW(file.path, exclusive | STGM_CREATE, &file.stream)) ||
            FAILED(file.stream->Stat(&stat, STATFLAG_NONAME)) || stat.pwcsName || stat.cbSize.QuadPart)
            return __LINE__;
        return 0;
    }

    int CompoundStorage(HWND)
    {
        struct TempFile
        {
            wchar_t path[MAX_PATH]{};
            ~TempFile() { if (*path) DeleteFileW(path); }
        } file;
        wchar_t directory[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(directory), directory);
        if (!length || length >= ARRAYSIZE(directory) ||
            !GetTempFileNameW(directory, L"stg", 0, file.path) || StgIsStorageFile(file.path) != S_FALSE)
            return __LINE__;

        struct Storage
        {
            IStorage* document = nullptr;
            ILockBytes* bytes = nullptr;
            void Close() { if (document) document->Release(); document = nullptr; }
            ~Storage() { Close(); if (bytes) bytes->Release(); }
        } disk, memory;
        constexpr DWORD exclusive = STGM_READWRITE | STGM_SHARE_EXCLUSIVE;
        if (StgCreateDocfile(file.path, exclusive, 0, &disk.document) != STG_E_FILEALREADYEXISTS ||
            FAILED(StgCreateDocfile(file.path, exclusive | STGM_CREATE, 0, &disk.document)) ||
            FAILED(CreateILockBytesOnHGlobal(nullptr, TRUE, &memory.bytes)) ||
            FAILED(StgCreateDocfileOnILockBytes(memory.bytes, exclusive | STGM_CREATE, 0, &memory.document)))
            return __LINE__;

        constexpr char payload[] = "compound storage";
        const CLSID expectedClass{0x845dd3cc, 0x3ba2, 0x466b, {0x89, 0x59, 0x07, 0xee, 0x91, 0x6f, 0xb9, 0x20}};
        for (Storage* backing : {&disk, &memory})
        {
            IStream* stream = nullptr;
            if (FAILED(WriteClassStg(backing->document, expectedClass)) ||
                FAILED(backing->document->CreateStream(L"Contents", STGM_CREATE | STGM_WRITE | STGM_SHARE_EXCLUSIVE,
                    0, 0, &stream))) return __LINE__;
            ULONG written = 0;
            const HRESULT write = stream->Write(payload, sizeof(payload), &written);
            stream->Release();
            if (FAILED(write) || written != sizeof(payload) || FAILED(backing->document->Commit(STGC_DEFAULT)))
                return __LINE__;
            backing->Close();
        }

        constexpr DWORD readMode = STGM_READ | STGM_SHARE_DENY_WRITE;
        HGLOBAL handle = nullptr;
        if (StgIsStorageFile(file.path) != S_OK || StgIsStorageILockBytes(memory.bytes) != S_OK ||
            FAILED(GetHGlobalFromILockBytes(memory.bytes, &handle)) || !handle || !GlobalSize(handle) ||
            FAILED(StgOpenStorage(file.path, nullptr, readMode, nullptr, 0, &disk.document)) ||
            FAILED(StgOpenStorageOnILockBytes(memory.bytes, nullptr, readMode, nullptr, 0, &memory.document)))
            return __LINE__;
        for (Storage* backing : {&disk, &memory})
        {
            CLSID actualClass{};
            IStream* stream = nullptr;
            if (FAILED(ReadClassStg(backing->document, &actualClass)) || !IsEqualCLSID(actualClass, expectedClass) ||
                FAILED(backing->document->OpenStream(L"Contents", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE,
                    0, &stream))) return __LINE__;
            char readback[sizeof(payload)]{};
            ULONG read = 0;
            const HRESULT result = stream->Read(readback, sizeof(readback), &read);
            stream->Release();
            if (FAILED(result) || read != sizeof(payload) || std::memcmp(readback, payload, sizeof(payload)))
                return __LINE__;
        }
        return 0;
    }

    int CompoundProperties(HWND)
    {
        struct State
        {
            wchar_t path[MAX_PATH]{};
            IPropertySetStorage* sets = nullptr;
            IPropertyStorage* property = nullptr;
            void Close()
            {
                if (property) property->Release();
                if (sets) sets->Release();
                property = nullptr;
                sets = nullptr;
            }
            ~State() { Close(); if (*path) DeleteFileW(path); }
        } state;
        wchar_t directory[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(directory), directory);
        if (!length || length >= ARRAYSIZE(directory) || !GetTempFileNameW(directory, L"prp", 0, state.path))
            return __LINE__;

        constexpr DWORD create = STGM_CREATE | STGM_SHARE_EXCLUSIVE | STGM_READWRITE;
        constexpr DWORD read = STGM_READ | STGM_SHARE_EXCLUSIVE;
        const FMTID format{0x7d27961f, 0xc302, 0x476b, {0x97, 0xa9, 0x91, 0x86, 0x23, 0xde, 0x7b, 0xe1}};
        wchar_t streamName[CCH_MAX_PROPSTG_NAME + 1]{};
        FMTID parsed{};
        if (FAILED(FmtIdToPropStgName(&format, streamName)) ||
            FAILED(PropStgNameToFmtId(streamName, &parsed)) || !IsEqualGUID(format, parsed)) return __LINE__;

        void* object = nullptr;
        STGOPTIONS options{};
        options.usVersion = 1;
        options.ulSectorSize = 512;
        if (FAILED(StgCreateStorageEx(state.path, create, STGFMT_DOCFILE, 0, &options, nullptr,
            __uuidof(IPropertySetStorage), &object))) return __LINE__;
        state.sets = static_cast<IPropertySetStorage*>(object);
        if (FAILED(state.sets->Create(format, nullptr, PROPSETFLAG_DEFAULT, create, &state.property))) return __LINE__;
        PROPSPEC spec{};
        spec.ulKind = PRSPEC_PROPID;
        spec.propid = PID_FIRST_USABLE;
        wchar_t sample[] = L"Persistent property";
        PROPVARIANT input{};
        input.vt = VT_LPWSTR;
        input.pwszVal = sample;
        if (FAILED(state.property->WriteMultiple(1, &spec, &input, PID_FIRST_USABLE)) ||
            FAILED(state.property->Commit(STGC_DEFAULT))) return __LINE__;
        state.Close();

        options.ulSectorSize = 0;
        object = nullptr;
        if (FAILED(StgOpenStorageEx(state.path, read, STGFMT_DOCFILE, 0, &options, nullptr,
            __uuidof(IPropertySetStorage), &object))) return __LINE__;
        state.sets = static_cast<IPropertySetStorage*>(object);
        if (options.ulSectorSize != 0 || FAILED(state.sets->Open(format, read, &state.property))) return __LINE__;
        PROPVARIANT output{}, copy{};
        const HRESULT loaded = state.property->ReadMultiple(1, &spec, &output);
        const HRESULT copied = SUCCEEDED(loaded) ? PropVariantCopy(&copy, &output) : loaded;
        const HRESULT cleared = PropVariantClear(&output);
        const bool matches = loaded == S_OK && copied == S_OK && cleared == S_OK && copy.vt == VT_LPWSTR &&
            copy.pwszVal && std::wcscmp(copy.pwszVal, sample) == 0;
        const HRESULT freed = FreePropVariantArray(1, &copy);
        if (!matches || FAILED(freed)) return __LINE__;
        state.Close();

        object = nullptr;
        if (FAILED(StgOpenStorageEx(state.path, read, STGFMT_DOCFILE, 0, &options, nullptr,
            __uuidof(IStorage), &object))) return __LINE__;
        static_cast<IStorage*>(object)->Release();
        if (options.ulSectorSize != 512) return __LINE__;


        IStorage* temporary = nullptr;
        if (FAILED(StgCreateDocfile(nullptr, create | STGM_DELETEONRELEASE, 0, &temporary))) return __LINE__;
        temporary->Release();
        return 0;
    }

    int ProcessMemoryHandles(HWND)
    {
        struct Resources
        {
            HANDLE process = nullptr;
            HANDLE limited = nullptr;
            BYTE* base = nullptr;
            ~Resources()
            {
                if (base) VirtualFree(base, 0, MEM_RELEASE);
                if (limited) CloseHandle(limited);
                if (process) CloseHandle(process);
            }
        } resources;
        const DWORD pid = GetCurrentProcessId();
        resources.process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_READ, FALSE, pid);
        resources.limited = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!resources.process || !resources.limited) return __LINE__;
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        const SIZE_T page = system.dwPageSize;
        resources.base = static_cast<BYTE*>(VirtualAllocEx(resources.process, nullptr, 2 * page,
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!resources.base) return __LINE__;

        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQueryEx(resources.limited, resources.base, &info, sizeof(info)) != sizeof(info) ||
            info.AllocationBase != resources.base || info.State != MEM_COMMIT || info.Protect != PAGE_READWRITE ||
            VirtualQueryEx(resources.process, resources.base, &info, sizeof(info) - 1) != 0 ||
            GetLastError() != ERROR_BAD_LENGTH) return __LINE__;
        void* rejected = VirtualAllocEx(resources.limited, nullptr, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (rejected) { VirtualFree(rejected, 0, MEM_RELEASE); return __LINE__; }
        if (GetLastError() != ERROR_ACCESS_DENIED) return __LINE__;

        resources.base[page - 1] = 0x5a;
        BYTE readback[2]{};
        SIZE_T read = 9;
        if (ReadProcessMemory(resources.limited, resources.base + page - 1, readback, 1, &read) ||
            GetLastError() != ERROR_ACCESS_DENIED || read != 0 ||
            !ReadProcessMemory(resources.process, resources.base + page - 1, readback, 1, &read) ||
            read != 1 || readback[0] != 0x5a) return __LINE__;
        DWORD previous = 0;
        if (!VirtualProtectEx(resources.process, resources.base + page, page, PAGE_NOACCESS, &previous) ||
            previous != PAGE_READWRITE ||
            ReadProcessMemory(resources.process, resources.base + page - 1, readback, sizeof(readback), &read) ||
            GetLastError() != ERROR_PARTIAL_COPY || read != 0 ||
            !FlushInstructionCache(resources.process, resources.base, page) ||
            !VirtualFreeEx(resources.process, resources.base, 0, MEM_RELEASE)) return __LINE__;
        resources.base = nullptr;
        return 0;
    }

    int VirtualMemory(HWND)
    {
        auto bytes = static_cast<BYTE*>(VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!bytes) return GetLastError();
        bytes[4096] = 19;
        DWORD prior = 0;
        MEMORY_BASIC_INFORMATION info{};
        const bool correct = VirtualProtect(bytes + 4096, 4096, PAGE_READONLY, &prior) &&
            VirtualQuery(bytes + 4096, &info, sizeof(info)) == sizeof(info) &&
            prior == PAGE_READWRITE && info.Protect == PAGE_READONLY && bytes[4096] == 19;
        const bool released = VirtualFree(bytes, 0, MEM_RELEASE);
        if (!correct || !released) return __LINE__;

        using Allocate = LONG (NTAPI*)(HANDLE, void**, ULONG_PTR, SIZE_T*, ULONG, ULONG);
        using Free = LONG (NTAPI*)(HANDLE, void**, SIZE_T*, ULONG);
        using Protect = LONG (NTAPI*)(HANDLE, void**, SIZE_T*, ULONG, ULONG*);
        using Query = LONG (NTAPI*)(HANDLE, void*, ULONG, void*, SIZE_T, SIZE_T*);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto allocate = reinterpret_cast<Allocate>(GetProcAddress(ntdll, "NtAllocateVirtualMemory"));
        const auto free = reinterpret_cast<Free>(GetProcAddress(ntdll, "ZwFreeVirtualMemory"));
        const auto protect = reinterpret_cast<Protect>(GetProcAddress(ntdll, "NtProtectVirtualMemory"));
        const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "NtQueryVirtualMemory"));
        if (!allocate || !free || !protect || !query) return ERROR_PROC_NOT_FOUND;

        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        struct Cleanup
        {
            void* base = nullptr;
            ~Cleanup() { if (base) VirtualFree(base, 0, MEM_RELEASE); }
        } region;
        const HANDLE process = GetCurrentProcess();
        SIZE_T extent = system.dwPageSize + 1;
        if (allocate(process, &region.base, 0, &extent, MEM_RESERVE, PAGE_NOACCESS) ||
            !region.base || extent != 2 * system.dwPageSize) return __LINE__;
        auto* page = static_cast<BYTE*>(region.base) + system.dwPageSize;
        void* address = page + 1;
        extent = 1;
        if (allocate(process, &address, 0, &extent, MEM_COMMIT, PAGE_READWRITE) ||
            address != page || extent != system.dwPageSize) return __LINE__;
        page[1] = 4;
        address = page + 1;
        extent = 1;
        ULONG previous = 0;
        if (protect(process, &address, &extent, PAGE_READONLY, &previous) ||
            address != page || extent != system.dwPageSize || previous != PAGE_READWRITE) return __LINE__;
        SIZE_T returned = 0;
        if (query(process, page, 0, &info, sizeof(info), &returned) || returned != sizeof(info) ||
            info.AllocationBase != region.base || info.Protect != PAGE_READONLY || page[1] != 4) return __LINE__;
        if (free(process, &address, &extent, MEM_DECOMMIT) ||
            query(process, page, 0, &info, sizeof(info), &returned) || info.State != MEM_RESERVE) return __LINE__;
        if (!VirtualFree(region.base, 0, MEM_RELEASE)) return GetLastError();
        region.base = nullptr;
        return 0;
    }

    int NativeHandles(HWND)
    {
        using Duplicate = LONG (NTAPI*)(HANDLE, HANDLE, HANDLE, HANDLE*, DWORD, ULONG, ULONG);
        using Query = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        using Set = LONG (NTAPI*)(HANDLE, ULONG, const void*, ULONG);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto duplicate = reinterpret_cast<Duplicate>(GetProcAddress(ntdll, "NtDuplicateObject"));
        const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "NtQueryObject"));
        const auto set = reinterpret_cast<Set>(GetProcAddress(ntdll, "NtSetInformationObject"));
        if (!duplicate || !query || !set) return ERROR_PROC_NOT_FOUND;

        struct Cleanup
        {
            HANDLE handle = nullptr;
            ~Cleanup()
            {
                if (!handle) return;
                SetHandleInformation(handle, HANDLE_FLAG_PROTECT_FROM_CLOSE, 0);
                CloseHandle(handle);
            }
        } event, copy;
        event.handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event.handle) return GetLastError();

        struct Flags { BOOLEAN inherit, protect; } flags{TRUE, TRUE};
        constexpr ULONG HandleFlagInformation = 4;
        if (set(event.handle, HandleFlagInformation, &flags, sizeof(flags))) return __LINE__;
        DWORD win32Flags = 0;
        if (!GetHandleInformation(event.handle, &win32Flags) ||
            (win32Flags & (HANDLE_FLAG_INHERIT | HANDLE_FLAG_PROTECT_FROM_CLOSE)) !=
                (HANDLE_FLAG_INHERIT | HANDLE_FLAG_PROTECT_FROM_CLOSE)) return __LINE__;

        constexpr ULONG SameAttributes = 4;
        const auto process = GetCurrentProcess();
        if (duplicate(process, event.handle, process, &copy.handle, SYNCHRONIZE, 0, SameAttributes) ||
            !copy.handle) return __LINE__;
        flags = {};
        ULONG returned = 0;
        if (query(copy.handle, HandleFlagInformation, &flags, sizeof(flags), &returned) ||
            !flags.inherit || !flags.protect) return __LINE__;
        if (!SetEvent(event.handle) || WaitForSingleObject(copy.handle, 5000) != WAIT_OBJECT_0 ||
            SetEvent(copy.handle) || GetLastError() != ERROR_ACCESS_DENIED) return __LINE__;

        struct BasicObject { ULONG attributes, access, handles, references, reserved[10]; } basic{};
        if (query(copy.handle, 0, &basic, sizeof(basic), &returned) ||
            basic.access != SYNCHRONIZE || basic.handles < 2) return __LINE__;
        alignas(8) BYTE type[256]{};
        if (query(copy.handle, 2, type, sizeof(type), &returned)) return __LINE__;
        struct TypeName { USHORT length, maximum; const wchar_t* buffer; } name{};
        memcpy(&name, type, sizeof(name));
        const auto location = reinterpret_cast<ULONG_PTR>(name.buffer);
        const auto start = reinterpret_cast<ULONG_PTR>(type);
        if (name.length != 5 * sizeof(wchar_t) || location < start ||
            location - start > sizeof(type) - name.length ||
            std::wstring_view(name.buffer, 5) != L"Event") return __LINE__;
        return 0;
    }

    int Environment(HWND)
    {
        const wchar_t name[] = L"WIN32BRIDGE_VALIDATION_SESSION";
        wchar_t before[512]{}, expanded[32]{};
        SetLastError(ERROR_SUCCESS);
        const DWORD count = GetEnvironmentVariableW(name, before, ARRAYSIZE(before));
        const bool exists = count || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        if (count >= ARRAYSIZE(before)) return Validation::Skip;
        if (!SetEnvironmentVariableW(name, L"ok")) return GetLastError();
        const DWORD size = ExpandEnvironmentStringsW(L"test:%WIN32BRIDGE_VALIDATION_SESSION%", expanded, ARRAYSIZE(expanded));
        const BOOL restored = SetEnvironmentVariableW(name, exists ? before : nullptr);
        if (!restored || size != 8 || std::wcscmp(expanded, L"test:ok") != 0) return __LINE__;

        using Create = LONG (NTAPI*)(BOOLEAN, wchar_t**);
        using Destroy = LONG (NTAPI*)(wchar_t*);
        using Set = LONG (NTAPI*)(wchar_t**, const wchar_t*, SIZE_T, const wchar_t*, SIZE_T);
        using Expand = LONG (NTAPI*)(const wchar_t*, const wchar_t*, SIZE_T, wchar_t*, SIZE_T, SIZE_T*);
        using GetDirectory = ULONG (NTAPI*)(ULONG, wchar_t*);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto create = reinterpret_cast<Create>(GetProcAddress(ntdll, "RtlCreateEnvironment"));
        const auto destroy = reinterpret_cast<Destroy>(GetProcAddress(ntdll, "RtlDestroyEnvironment"));
        const auto set = reinterpret_cast<Set>(GetProcAddress(ntdll, "RtlSetEnvironmentVar"));
        const auto expand = reinterpret_cast<Expand>(GetProcAddress(ntdll, "RtlExpandEnvironmentStrings"));
        const auto directory = reinterpret_cast<GetDirectory>(GetProcAddress(ntdll, "RtlGetCurrentDirectory_U"));
        if (!create || !destroy || !set || !expand || !directory) return ERROR_PROC_NOT_FOUND;

        struct EnvironmentBlock
        {
            Destroy destroy;
            wchar_t* value = nullptr;
            ~EnvironmentBlock() { if (value) destroy(value); }
        } block{destroy};
        if (create(FALSE, &block.value) || !block.value) return __LINE__;
        if (set(&block.value, name, ARRAYSIZE(name) - 1, L"private", 7)) return __LINE__;
        constexpr wchar_t expression[] = L"%WIN32BRIDGE_VALIDATION_SESSION%";
        SIZE_T needed = 0;
        if (expand(block.value, expression, ARRAYSIZE(expression) - 1, nullptr, 0, &needed) !=
            static_cast<LONG>(0xc0000023u) || needed != 8) return __LINE__;
        if (expand(block.value, expression, ARRAYSIZE(expression) - 1, expanded, ARRAYSIZE(expanded), &needed) ||
            std::wcscmp(expanded, L"private") != 0) return __LINE__;
        wchar_t after[512]{};
        const DWORD current = GetEnvironmentVariableW(name, after, ARRAYSIZE(after));
        if (exists ? (current != count || std::wcscmp(before, after) != 0) :
            (current || GetLastError() != ERROR_ENVVAR_NOT_FOUND)) return __LINE__;

        wchar_t nativeDirectory[MAX_PATH]{}, win32Directory[MAX_PATH]{};
        const DWORD characters = GetCurrentDirectoryW(ARRAYSIZE(win32Directory), win32Directory);
        if (!characters || characters >= ARRAYSIZE(win32Directory)) return Validation::Skip;
        return directory(sizeof(nativeDirectory), nativeDirectory) == characters * sizeof(wchar_t) &&
            std::wcscmp(nativeDirectory, win32Directory) == 0 ? 0 : __LINE__;
    }

    int PrivateProfileContracts(HWND)
    {
        struct ScratchProfile
        {
            wchar_t path[MAX_PATH]{};
            ~ScratchProfile() { if (path[0]) DeleteFileW(path); }
        } profile;
        wchar_t temp[MAX_PATH]{};
        const DWORD length = GetTempPathW(ARRAYSIZE(temp), temp);
        if (!length || length >= ARRAYSIZE(temp) || !GetTempFileNameW(temp, L"ini", 0, profile.path))
            return __LINE__;
        if (!WritePrivateProfileStringW(L"Sample", L"Name", L"old", profile.path) ||
            !WritePrivateProfileStringW(L" sample ", L" NAME ", L"\"updated\"", profile.path))
            return __LINE__;

        wchar_t value[32]{};
        if (GetPrivateProfileStringW(L" SAMPLE ", L" name ", L"", value, ARRAYSIZE(value), profile.path) != 7 ||
            std::wcscmp(value, L"updated") != 0) return __LINE__;
        if (GetPrivateProfileStringW(L"Sample", nullptr, L"", value, ARRAYSIZE(value), profile.path) != 5 ||
            std::wcscmp(value, L"Name") != 0 || value[5] != L'\0') return __LINE__;
        if (GetPrivateProfileStringW(L"Sample", nullptr, L"", value, 3, profile.path) != 1 ||
            value[0] != L'N' || value[1] != L'\0' || value[2] != L'\0' ||
            GetLastError() != ERROR_MORE_DATA) return __LINE__;
        if (GetPrivateProfileStringW(L"Missing", nullptr, L"fallback  ", value, ARRAYSIZE(value), profile.path) != 8 ||
            std::wcscmp(value, L"fallback") != 0 || GetLastError() != ERROR_FILE_NOT_FOUND) return __LINE__;
        if (!DeleteFileW(profile.path) ||
            GetPrivateProfileStringW(nullptr, nullptr, L"fallback  ", value, ARRAYSIZE(value), profile.path) != 8 ||
            std::wcscmp(value, L"fallback") != 0 || GetLastError() != ERROR_FILE_NOT_FOUND) return __LINE__;
        profile.path[0] = L'\0';
        return 0;
    }

    int TemporaryPathPolicy(HWND)
    {
        struct SavedVariable
        {
            LPCWSTR name;
            wchar_t value[MAX_PATH + 1]{};
            bool captured = false;
            bool exists = false;

            bool Save()
            {
                SetLastError(ERROR_SUCCESS);
                const DWORD length = GetEnvironmentVariableW(name, value, ARRAYSIZE(value));
                captured = length < ARRAYSIZE(value);
                exists = length != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
                return captured;
            }

            ~SavedVariable()
            {
                if (captured) SetEnvironmentVariableW(name, exists ? value : nullptr);
            }
        } tmp{L"TMP"}, temp{L"TEMP"}, profile{L"USERPROFILE"};
        if (!tmp.Save() || !temp.Save() || !profile.Save()) return Validation::Skip;

        const auto expect = [](LPCWSTR value)
        {
            wchar_t buffer[MAX_PATH + 1]{};
            const DWORD length = GetTempPathW(ARRAYSIZE(buffer), buffer);
            return length == std::wcslen(value) && std::wcscmp(buffer, value) == 0 &&
                GetTempPathW(0, nullptr) == length + 1;
        };
        wchar_t windows[MAX_PATH + 1]{}, candidate[MAX_PATH + 1]{};
        const UINT count = GetWindowsDirectoryW(windows, ARRAYSIZE(windows));
        if (!count || count >= MAX_PATH) return __LINE__;
        const std::wstring base = std::wstring(windows) + (windows[count - 1] == L'\\' ? L"" : L"\\");
        const auto missing = base + L"Win32Bridge-Validation-Missing";
        const auto profilePath = base + L"Win32Bridge-Validation-Profile";
        const DWORD candidateLength = GetFullPathNameW(L".\\validation-temp\\..\\validation-relative",
            ARRAYSIZE(candidate), candidate, nullptr);
        if (!candidateLength || candidateLength >= MAX_PATH) return Validation::Skip;
        const auto relative = std::wstring(candidate) + L"\\";
        if (!SetEnvironmentVariableW(tmp.name, L".\\validation-temp\\..\\validation-relative") ||
            !SetEnvironmentVariableW(temp.name, missing.c_str()) ||
            !SetEnvironmentVariableW(profile.name, profilePath.c_str()) || !expect(relative.c_str())) return __LINE__;
        char ansi[MAX_PATH + 1]{};
        const DWORD ansiLength = GetTempPathA(ARRAYSIZE(ansi), ansi);
        if (!ansiLength || ansiLength >= ARRAYSIZE(ansi) || ansi[ansiLength - 1] != '\\' ||
            GetTempPathA(0, nullptr) != ansiLength + 1) return __LINE__;
        if (!SetEnvironmentVariableW(tmp.name, nullptr) || !expect((missing + L"\\").c_str()) ||
            !SetEnvironmentVariableW(temp.name, nullptr) || !expect((profilePath + L"\\").c_str()) ||
            !SetEnvironmentVariableW(profile.name, nullptr) || !expect(base.c_str())) return __LINE__;
        return 0;
    }

    int AnsiSystemPaths(HWND)
    {
        char system[MAX_PATH]{}, windows[MAX_PATH]{}, sharedWindows[MAX_PATH]{};
        const UINT systemLength = GetSystemDirectoryA(system, ARRAYSIZE(system));
        if (!systemLength || systemLength >= ARRAYSIZE(system) ||
            GetSystemDirectoryA(nullptr, 0) != systemLength + 1)
            return __LINE__;
        if (!GetWindowsDirectoryA(windows, ARRAYSIZE(windows)) ||
            !GetSystemWindowsDirectoryA(sharedWindows, ARRAYSIZE(sharedWindows)) ||
            std::strcmp(windows, sharedWindows) != 0)
            return __LINE__;
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        if (!GetFileAttributesExA(system, GetFileExInfoStandard, &attributes) ||
            !(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return __LINE__;

        char temp[MAX_PATH]{};
        const DWORD tempLength = GetTempPathA(ARRAYSIZE(temp), temp);
        if (!tempLength || tempLength >= ARRAYSIZE(temp) ||
            GetTempPathA(0, nullptr) != tempLength + 1 || temp[tempLength - 1] != '\\')
            return __LINE__;

        char drives[MAX_PATH]{};
        const DWORD length = GetLogicalDriveStringsA(ARRAYSIZE(drives), drives);
        if (length < 4 || length >= ARRAYSIZE(drives) || drives[length - 1] || drives[length] ||
            GetLogicalDriveStringsA(0, nullptr) != length + 1)
            return __LINE__;
        const char root[] = {system[0], ':', '\\', '\0'};
        ULARGE_INTEGER available{}, total{}, freeBytes{};
        DWORD sectors = 0, bytes = 0, freeClusters = 0, totalClusters = 0;
        return GetDriveTypeA(root) == DRIVE_FIXED &&
            GetDiskFreeSpaceExA(root, &available, &total, &freeBytes) &&
            GetDiskFreeSpaceA(root, &sectors, &bytes, &freeClusters, &totalClusters) &&
            sectors && bytes && totalClusters ? 0 : __LINE__;
    }

    int AnsiPathMetadata(HWND)
    {
        char path[MAX_PATH]{}, *filePart = nullptr;
        const DWORD pathLength = GetFullPathNameA("metadata-check.txt", ARRAYSIZE(path), path, &filePart);
        if (!pathLength || pathLength >= ARRAYSIZE(path) || !filePart ||
            std::strcmp(filePart, "metadata-check.txt") != 0 ||
            GetFullPathNameA("metadata-check.txt", 0, nullptr, nullptr) != pathLength + 1)
            return __LINE__;

        char module[MAX_PATH]{};
        const DWORD moduleLength = GetModuleFileNameA(nullptr, module, ARRAYSIZE(module));
        if (!moduleLength || moduleLength >= ARRAYSIZE(module)) return __LINE__;
        const HANDLE file = CreateFileA(module, FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        const DWORD finalLength = GetFinalPathNameByHandleA(file, path, ARRAYSIZE(path), 0);
        const DWORD needed = GetFinalPathNameByHandleA(file, nullptr, 0, 0);
        CloseHandle(file);
        if (!finalLength || finalLength >= ARRAYSIZE(path) || needed != finalLength ||
            std::strncmp(path, "\\\\?\\", 4) != 0)
            return __LINE__;

        char root[] = {module[0], ':', '\\', '\0'};
        char volume[MAX_PATH]{}, fileSystem[MAX_PATH]{};
        DWORD serial = 0, maxComponent = 0, flags = 0;
        return GetVolumeInformationA(root, volume, ARRAYSIZE(volume), &serial, &maxComponent,
            &flags, fileSystem, ARRAYSIZE(fileSystem)) && fileSystem[0] && maxComponent ? 0 : __LINE__;
    }

    int FileApiEncoding(HWND)
    {
        struct ScratchFiles
        {
            BOOL originalMode = AreFileApisANSI();
            wchar_t seed[MAX_PATH]{};
            std::wstring path;

            ~ScratchFiles()
            {
                if (originalMode) SetFileApisToANSI();
                else SetFileApisToOEM();
                if (!path.empty()) DeleteFileW(path.c_str());
                if (seed[0]) DeleteFileW(seed);
            }
        } scratch;
        wchar_t temp[MAX_PATH]{};
        const DWORD tempSize = GetTempPathW(ARRAYSIZE(temp), temp);
        if (!tempSize || tempSize >= ARRAYSIZE(temp) || !GetTempFileNameW(temp, L"oem", 0, scratch.seed))
            return __LINE__;
        const std::wstring path = std::wstring(scratch.seed) + L"-\u00e9.txt";
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return __LINE__;
        CloseHandle(file);
        scratch.path = path;

        SetFileApisToOEM();
        if (AreFileApisANSI()) return __LINE__;
        for (const UINT codePage : {CP_OEMCP, CP_ACP})
        {
            if (codePage == CP_ACP) SetFileApisToANSI();
            if ((AreFileApisANSI() != FALSE) != (codePage == CP_ACP)) return __LINE__;
            char encoded[MAX_PATH * 4]{};
            wchar_t decoded[MAX_PATH]{};
            if (!WideCharToMultiByte(codePage, 0, path.c_str(), -1, encoded, ARRAYSIZE(encoded), nullptr, nullptr) ||
                !MultiByteToWideChar(codePage, 0, encoded, -1, decoded, ARRAYSIZE(decoded)) || path != decoded)
                continue;
            const HANDLE opened = CreateFileA(encoded, FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, 0, nullptr);
            if (opened == INVALID_HANDLE_VALUE) return __LINE__;
            CloseHandle(opened);
            WIN32_FIND_DATAA found{};
            const HANDLE search = FindFirstFileA(encoded, &found);
            if (search == INVALID_HANDLE_VALUE) return __LINE__;
            FindClose(search);
            const auto nameOffset = path.find_last_of(L'\\') + 1;
            char expectedName[MAX_PATH * 4]{};
            if (!WideCharToMultiByte(codePage, 0, path.c_str() + nameOffset, -1,
                    expectedName, ARRAYSIZE(expectedName), nullptr, nullptr) ||
                std::strcmp(found.cFileName, expectedName) != 0) return __LINE__;

            const DWORD required = GetLongPathNameA(encoded, nullptr, 0);
            char untouched = 'x';
            if (required < 2 || required > ARRAYSIZE(encoded) ||
                GetLongPathNameA(encoded, &untouched, 1) != required || untouched != 'x' ||
                GetLongPathNameA(encoded, encoded, ARRAYSIZE(encoded)) != required - 1)
                return __LINE__;
        }

        wchar_t shortPath[MAX_PATH]{};
        const DWORD length = GetShortPathNameW(path.c_str(), shortPath, ARRAYSIZE(shortPath));
        return length && length < ARRAYSIZE(shortPath) &&
            GetFileAttributesW(shortPath) != INVALID_FILE_ATTRIBUTES ? 0 : __LINE__;
    }

    int ComputerIdentity(HWND)
    {
        char name[256]{}, netBios[256]{};
        DWORD required = 0;
        if (GetComputerNameExA(ComputerNameNetBIOS, nullptr, &required) ||
            GetLastError() != ERROR_MORE_DATA || !required) return __LINE__;
        DWORD size = ARRAYSIZE(name), basicSize = ARRAYSIZE(netBios);
        if (!GetComputerNameExA(ComputerNameNetBIOS, name, &size) ||
            !GetComputerNameA(netBios, &basicSize) ||
            size + 1 != required || basicSize != size || std::strcmp(name, netBios) != 0)
            return __LINE__;
        return 0;
    }

    int VolumeDiscovery(HWND)
    {
        struct ScratchFile
        {
            wchar_t path[MAX_PATH]{};
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~ScratchFile()
            {
                if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
                if (path[0]) DeleteFileW(path);
            }
        } file;
        wchar_t temp[MAX_PATH]{}, volume[MAX_PATH]{}, mount[MAX_PATH]{};
        const auto tempSize = GetTempPathW(ARRAYSIZE(temp), temp);
        if (!tempSize || tempSize >= ARRAYSIZE(temp) || !GetTempFileNameW(temp, L"vol", 0, file.path))
            return __LINE__;
        if (!GetVolumePathNameW(file.path, mount, ARRAYSIZE(mount)) ||
            !GetVolumeNameForVolumeMountPointW(mount, volume, ARRAYSIZE(volume))) return __LINE__;
        DWORD required = 0;
        if (GetVolumePathNamesForVolumeNameW(volume, nullptr, 0, &required) ||
            GetLastError() != ERROR_MORE_DATA || required < 2 || required > 65536) return __LINE__;
        std::vector<wchar_t> paths(required, L'\0');
        if (!GetVolumePathNamesForVolumeNameW(volume, paths.data(), required, &required)) return __LINE__;
        bool hasMount = false;
        for (const auto* root = paths.data(); *root; root += std::wcslen(root) + 1)
            hasMount = hasMount || _wcsicmp(root, mount) == 0;
        if (!hasMount) return __LINE__;

        wchar_t entry[MAX_PATH]{};
        const HANDLE search = FindFirstVolumeW(entry, ARRAYSIZE(entry));
        if (search == INVALID_HANDLE_VALUE) return __LINE__;
        bool found = false;
        do { found = found || _wcsicmp(entry, volume) == 0; }
        while (FindNextVolumeW(search, entry, ARRAYSIZE(entry)));
        const DWORD end = GetLastError();
        if (!FindVolumeClose(search) || !found || end != ERROR_NO_MORE_FILES) return __LINE__;

        file.handle = CreateFileW(file.path, GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.handle == INVALID_HANDLE_VALUE) return __LINE__;
        wchar_t guidPath[2 * MAX_PATH]{};
        const auto length = GetFinalPathNameByHandleW(file.handle, guidPath, ARRAYSIZE(guidPath), 0x1);
        if (!length || length >= ARRAYSIZE(guidPath) ||
            _wcsnicmp(guidPath, volume, std::wcslen(volume)) != 0) return __LINE__;
        if (mount[1] == L':' && mount[2] == L'\\' && mount[3] == 0)
        {
            const wchar_t drive[]{mount[0], L':', 0};
            const char driveA[]{static_cast<char>(mount[0]), ':', 0};
            wchar_t device[MAX_PATH]{}, ntPath[2 * MAX_PATH]{}, guidDevice[MAX_PATH]{};
            wchar_t tooSmall[1]{};
            char deviceA[MAX_PATH]{};
            const DWORD size = QueryDosDeviceW(drive, device, ARRAYSIZE(device));
            if (!size || size > ARRAYSIZE(device) || !*device ||
                !QueryDosDeviceA(driveA, deviceA, ARRAYSIZE(deviceA)) ||
                std::strncmp(deviceA, "\\Device\\", 8) != 0 ||
                QueryDosDeviceW(drive, tooSmall, ARRAYSIZE(tooSmall)) || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
                return __LINE__;
            std::wstring guidName(volume + 4, std::wcslen(volume) - 5);
            if (!QueryDosDeviceW(guidName.c_str(), guidDevice, ARRAYSIZE(guidDevice)) ||
                std::wcscmp(device, guidDevice) != 0 ||
                !GetFinalPathNameByHandleW(file.handle, ntPath, ARRAYSIZE(ntPath), 0x2) ||
                std::wcsncmp(ntPath, device, std::wcslen(device)) != 0 ||
                ntPath[std::wcslen(device)] != L'\\')
                return __LINE__;
            std::vector<wchar_t> devices(32768);
            const DWORD listed = QueryDosDeviceW(nullptr, devices.data(), static_cast<DWORD>(devices.size()));
            if (listed < 2 || listed > devices.size() || devices[listed - 1] || devices[listed - 2])
                return __LINE__;
            bool listedDrive = false, listedGuid = false;
            for (const wchar_t* listedName = devices.data(); *listedName; listedName += std::wcslen(listedName) + 1)
            {
                listedDrive |= _wcsicmp(listedName, drive) == 0;
                listedGuid |= _wcsicmp(listedName, guidName.c_str()) == 0;
            }
            if (!listedDrive || !listedGuid) return __LINE__;
        }
        const HANDLE reopened = CreateFileW(guidPath, GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (reopened == INVALID_HANDLE_VALUE) return __LINE__;
        BY_HANDLE_FILE_INFORMATION original{}, roundTrip{};
        const bool same = GetFileInformationByHandle(file.handle, &original) &&
            GetFileInformationByHandle(reopened, &roundTrip) &&
            original.dwVolumeSerialNumber == roundTrip.dwVolumeSerialNumber &&
            original.nFileIndexHigh == roundTrip.nFileIndexHigh &&
            original.nFileIndexLow == roundTrip.nFileIndexLow;
        CloseHandle(reopened);
        return same ? 0 : __LINE__;
    }

    int DosPathResolution(HWND)
    {
        wchar_t original[MAX_PATH]{}, windows[MAX_PATH]{}, path[MAX_PATH]{};
        const DWORD originalLength = GetCurrentDirectoryW(ARRAYSIZE(original), original);
        const UINT windowsLength = GetWindowsDirectoryW(windows, ARRAYSIZE(windows));
        if (!originalLength || originalLength >= ARRAYSIZE(original) ||
            !windowsLength || windowsLength >= ARRAYSIZE(windows))
            return __LINE__;
        if (!SetCurrentDirectoryW(windows)) return GetLastError();

        const std::wstring expected = std::wstring(windows) + L"\\validation.txt";
        const std::wstring relativeToDrive = std::wstring(windows, 2) + L"validation.txt";
        wchar_t* part = nullptr;
        const auto length = GetFullPathNameW(L".\\subdir\\..\\validation.txt", ARRAYSIZE(path), path, &part);
        const bool relative = length == expected.size() && path == expected &&
            part && std::wcscmp(part, L"validation.txt") == 0;
        const bool driveRelative = GetFullPathNameW(relativeToDrive.c_str(), ARRAYSIZE(path),
            path, nullptr) == expected.size() && path == expected;
        const std::wstring rooted = std::wstring(windows, 2) + L"\\validation.txt";
        const bool rootRelative = GetFullPathNameW(L"\\subdir\\..\\validation.txt", ARRAYSIZE(path),
            path, nullptr) == rooted.size() && path == rooted;

        using RtlFullPath = ULONG (NTAPI*)(PCWSTR, ULONG, PWSTR, PWSTR*);
        using RtlPathType = ULONG (NTAPI*)(PCWSTR);
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto fullPath = reinterpret_cast<RtlFullPath>(GetProcAddress(ntdll, "RtlGetFullPathName_U"));
        const auto pathType = reinterpret_cast<RtlPathType>(GetProcAddress(ntdll, "RtlDetermineDosPathNameType_U"));
        const bool native = fullPath && pathType && pathType(relativeToDrive.c_str()) == 3 &&
            pathType(L"\\\\server\\share") == 1 && pathType(L"\\\\?\\C:\\file") == 6 &&
            fullPath(relativeToDrive.c_str(), sizeof(path), path, nullptr) == expected.size() * sizeof(wchar_t) &&
            path == expected;
        using RtlFullPathEx = LONG (NTAPI*)(PCWSTR, ULONG, PWSTR, PWSTR*, ULONG*);
        using RtlSearch = ULONG (NTAPI*)(PCWSTR, PCWSTR, PCWSTR, ULONG, PWSTR, PWSTR*);
        using RtlExists = BOOLEAN (NTAPI*)(PCWSTR);
        const auto fullPathEx = reinterpret_cast<RtlFullPathEx>(GetProcAddress(ntdll, "RtlGetFullPathName_UEx"));
        const auto search = reinterpret_cast<RtlSearch>(GetProcAddress(ntdll, "RtlDosSearchPath_U"));
        const auto exists = reinterpret_cast<RtlExists>(GetProcAddress(ntdll, "RtlDoesFileExists_U"));
        const auto device = reinterpret_cast<RtlPathType>(GetProcAddress(ntdll, "RtlIsDosDeviceName_U"));
        ULONG bytes = 0;
        const bool extended = fullPathEx && fullPathEx(relativeToDrive.c_str(), 0, nullptr, nullptr, &bytes) == 0 &&
            bytes >= (expected.size() + 1) * sizeof(wchar_t) &&
            fullPathEx(relativeToDrive.c_str(), sizeof(path), path, &part, &bytes) == 0 &&
            bytes == expected.size() * sizeof(wchar_t) && path == expected &&
            part && std::wcscmp(part, L"validation.txt") == 0;
        constexpr wchar_t devicePath[] = L"C:\\temp\\NUL.txt";
        const bool devices = device && device(devicePath) == ((16u << 16) | 6u) && !device(L"ordinary.txt");

        wchar_t temp[MAX_PATH]{}, scratch[MAX_PATH]{};
        const DWORD tempSize = GetTempPathW(ARRAYSIZE(temp), temp);
        bool found = false;
        if (search && exists && tempSize && tempSize < ARRAYSIZE(temp) && GetTempFileNameW(temp, L"rds", 0, scratch))
        {
            const wchar_t* leaf = std::wcsrchr(scratch, L'\\');
            found = leaf && exists(scratch) &&
                search(temp, leaf + 1, nullptr, sizeof(path), path, &part) == std::wcslen(scratch) * sizeof(wchar_t) &&
                part && _wcsicmp(path, scratch) == 0;
            const auto size = SearchPathW(nullptr, scratch, L".exe", 0, nullptr, nullptr);
            found = found && size == std::wcslen(scratch) + 1 &&
                SearchPathW(nullptr, scratch, L".exe", ARRAYSIZE(path), path, &part) + 1 == size &&
                part && _wcsicmp(part, leaf + 1) == 0 && _wcsicmp(path, scratch) == 0;
            DeleteFileW(scratch);
        }
        const BOOL restored = SetCurrentDirectoryW(original);
        return restored && relative && driveRelative && rootRelative && native && extended && devices && found ? 0 : __LINE__;
    }

    DWORD WINAPI CheckErrorModeOnNewThread(void*)
    {
        return (GetErrorMode() & 0x8003) == 0x8001 && GetThreadErrorMode() == 0 ? 0 : __LINE__;
    }

    int ErrorModeContracts(HWND)
    {
        struct ModeScope
        {
            UINT process = GetErrorMode();
            DWORD thread = GetThreadErrorMode();
            ~ModeScope() { SetThreadErrorMode(thread, nullptr); SetErrorMode(process); }
        } restore;
        if (SetErrorMode(0x8001) != restore.process || (GetErrorMode() & 0x8003) != 0x8001) return __LINE__;
        DWORD previous = 0;
        if (!SetThreadErrorMode(0x8000, &previous) || previous != restore.thread) return __LINE__;
        if (SetThreadErrorMode(4, nullptr) || GetLastError() != ERROR_INVALID_PARAMETER ||
            GetThreadErrorMode() != 0x8000) return __LINE__;

        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        using NativeGetThreadMode = DWORD (NTAPI*)();
        using NativeSetThreadMode = LONG (NTAPI*)(DWORD, DWORD*);
        using NativeQueryProcess = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        const auto get = reinterpret_cast<NativeGetThreadMode>(GetProcAddress(ntdll, "RtlGetThreadErrorMode"));
        const auto set = reinterpret_cast<NativeSetThreadMode>(GetProcAddress(ntdll, "RtlSetThreadErrorMode"));
        const auto query = reinterpret_cast<NativeQueryProcess>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
        DWORD nativeProcess = 0;
        if (!get || !set || !query || get() != 0x40 || set(0x20, &previous) != 0 ||
            previous != 0x40 || GetThreadErrorMode() != 2 ||
            query(GetCurrentProcess(), 12, &nativeProcess, sizeof(nativeProcess), nullptr) != 0 ||
            nativeProcess != (GetErrorMode() ^ 1u)) return __LINE__;

        const HANDLE worker = CreateThread(nullptr, 0, CheckErrorModeOnNewThread, nullptr, 0, nullptr);
        if (!worker) return __LINE__;
        DWORD result = 0;
        const bool independent = WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &result) && result == 0 && GetThreadErrorMode() == 2;
        CloseHandle(worker);
        if (!independent) return __LINE__;

        wchar_t image[MAX_PATH]{};
        const auto length = GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
        if (!length || length >= ARRAYSIZE(image)) return __LINE__;
        for (DWORD flags : {0u, 0x04000000u})
        {
            const DWORD expected = flags ? 0 : 0x8001;
            auto command = L"\"" + std::wstring(image) + L"\" " + ErrorModeChildArgument + std::to_wstring(expected);
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION child{};
            if (!CreateProcessW(image, &command[0], nullptr, nullptr, FALSE, flags,
                nullptr, nullptr, &startup, &child)) return __LINE__;
            CloseHandle(child.hThread);
            const bool inherited = WaitForSingleObject(child.hProcess, 15000) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(child.hProcess, &result) && result == 0;
            CloseHandle(child.hProcess);
            if (!inherited || (GetErrorMode() & 0x8003) != 0x8001) return __LINE__;
        }
        return 0;
    }

    int SearchPathContracts(HWND)
    {
        if (SetSearchPathMode(0x00018000) || GetLastError() != ERROR_INVALID_PARAMETER ||
            !SetSearchPathMode(0x00000001)) return __LINE__;

        char temp[MAX_PATH]{}, scratch[MAX_PATH]{}, path[MAX_PATH]{};
        const auto tempSize = GetTempPathA(ARRAYSIZE(temp), temp);
        if (!tempSize || tempSize >= ARRAYSIZE(temp) || !GetTempFileNameA(temp, "spt", 0, scratch))
            return __LINE__;
        const auto* leaf = std::strrchr(scratch, '\\');
        char* part = nullptr;
        const auto required = leaf ? SearchPathA(temp, leaf + 1, nullptr, 0, nullptr, nullptr) : 0;
        const bool valid = required == std::strlen(scratch) + 1 &&
            SearchPathA(temp, leaf + 1, nullptr, ARRAYSIZE(path), path, &part) + 1 == required &&
            part && _stricmp(part, leaf + 1) == 0 && _stricmp(path, scratch) == 0 &&
            NeedCurrentDirectoryForExePathA(".\\validation.exe");
        DeleteFileA(scratch);
        return valid ? 0 : __LINE__;
    }

    struct WaitCallbackState
    {
        HANDLE done;
        volatile LONG result = static_cast<LONG>(WAIT_FAILED);
    };

    void CALLBACK RecordWait(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT result)
    {
        const auto state = static_cast<WaitCallbackState*>(context);
        InterlockedExchange(&state->result, static_cast<LONG>(result));
        SetEvent(state->done);
    }

    int VersionContracts(HWND)
    {
        const auto nt = GetModuleHandleW(L"ntdll.dll");
        const auto get = reinterpret_cast<LONG (NTAPI*)(OSVERSIONINFOW*)>(
            GetProcAddress(nt, "RtlGetVersion"));
        const auto verify = reinterpret_cast<LONG (NTAPI*)(OSVERSIONINFOEXW*, DWORD, ULONGLONG)>(
            GetProcAddress(nt, "RtlVerifyVersionInfo"));
        if (!get || !verify) return ERROR_PROC_NOT_FOUND;
        OSVERSIONINFOEXW v{};
        v.dwOSVersionInfoSize = sizeof(v);
        if (get(reinterpret_cast<OSVERSIONINFOW*>(&v)) || !v.wProductType || !v.dwMajorVersion)
            return ERROR_INVALID_DATA;
        const DWORD types = VER_MAJORVERSION | VER_MINORVERSION;
        const auto mask = VerSetConditionMask(VerSetConditionMask(0, VER_MAJORVERSION,
            VER_GREATER_EQUAL), VER_MINORVERSION, VER_GREATER_EQUAL);
        if (verify(&v, types, mask)) return ERROR_INVALID_DATA;
        ++v.dwMajorVersion;
        if (verify(&v, types, mask) != static_cast<LONG>(0xc0000059) ||
            VerifyVersionInfoW(&v, types, mask) || GetLastError() != ERROR_OLD_WIN_VERSION)
            return ERROR_INVALID_DATA;
        v.dwMajorVersion = 6;
        v.dwMinorVersion = 1;
        return VerifyVersionInfoW(&v, types, mask) ? 0 : ERROR_INVALID_DATA;
    }

    int AtomicLists(HWND)
    {
        const auto nt = GetModuleHandleW(L"ntdll.dll");
        const auto kernel = GetModuleHandleW(L"kernel32.dll");
        if (!nt || !kernel) return ERROR_MOD_NOT_FOUND;
        const auto push = reinterpret_cast<decltype(&InterlockedPushEntrySList)>(
            GetProcAddress(nt, "RtlInterlockedPushEntrySList"));
        const auto batch = reinterpret_cast<PSLIST_ENTRY (WINAPI*)(PSLIST_HEADER,
            PSLIST_ENTRY, PSLIST_ENTRY, ULONG)>(GetProcAddress(kernel, "InterlockedPushListSList"));
        const auto depth = reinterpret_cast<decltype(&QueryDepthSList)>(
            GetProcAddress(nt, "RtlQueryDepthSList"));
        const auto flush = reinterpret_cast<decltype(&InterlockedFlushSList)>(
            GetProcAddress(nt, "RtlInterlockedFlushSList"));
        if (!push || !batch || !depth || !flush) return ERROR_PROC_NOT_FOUND;
        SLIST_HEADER head{};
        SLIST_ENTRY a{}, b{}, c{};
        InitializeSListHead(&head);
        if (push(&head, &a) || QueryDepthSList(&head) != 1) return ERROR_INVALID_DATA;
        b.Next = &c;
        if (batch(&head, &b, &c, 2) != &a || depth(&head) != 3 ||
            InterlockedPopEntrySList(&head) != &b || InterlockedPushEntrySList(&head, &b) != &c ||
            flush(&head) != &b || b.Next != &c || c.Next != &a || a.Next ||
            depth(&head) || InterlockedPopEntrySList(&head)) return ERROR_INVALID_DATA;
        return 0;
    }

    int ThreadpoolWait(HWND)
    {
        WaitCallbackState state{};
        struct Cleanup
        {
            HANDLE target = nullptr;
            HANDLE done = nullptr;
            PTP_WAIT wait = nullptr;
            ~Cleanup()
            {
                if (wait)
                {
                    SetThreadpoolWait(wait, nullptr, nullptr);
                    WaitForThreadpoolWaitCallbacks(wait, TRUE);
                    CloseThreadpoolWait(wait);
                }
                if (done) CloseHandle(done);
                if (target) CloseHandle(target);
            }
        } handles;
        handles.target = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.done = handles.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.target || !handles.done) return GetLastError();
        handles.wait = CreateThreadpoolWait(&RecordWait, &state, nullptr);
        if (!handles.wait) return GetLastError();

        SetThreadpoolWait(handles.wait, handles.target, nullptr);
        if (!SetEvent(handles.target) || WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0 ||
            state.result != WAIT_OBJECT_0 || WaitForSingleObject(handles.target, 0) != WAIT_TIMEOUT)
            return __LINE__;

        ULARGE_INTEGER ticks{};
        ticks.QuadPart = static_cast<ULONGLONG>(-100000ll);
        FILETIME timeout{ticks.LowPart, ticks.HighPart};
        SetThreadpoolWait(handles.wait, handles.target, &timeout);
        if (WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0 || state.result != WAIT_TIMEOUT)
            return __LINE__;

        SetThreadpoolWait(handles.wait, handles.target, nullptr);
        SetThreadpoolWait(handles.wait, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(handles.wait, TRUE);
        if (!SetEvent(handles.target) || WaitForSingleObject(handles.done, 25) != WAIT_TIMEOUT)
            return __LINE__;
        return WaitForSingleObject(handles.target, 0) == WAIT_OBJECT_0 ? 0 : __LINE__;
    }

    void CALLBACK CountThreadpoolWork(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK)
    {
        InterlockedIncrement(static_cast<volatile LONG*>(context));
    }

    DWORD WINAPI SignalThreadpoolWork(void* context)
    {
        const auto done = static_cast<HANDLE>(context);
        const BOOL signaled = SetEvent(done);
        const DWORD result = signaled ? ERROR_SUCCESS : GetLastError();
        CloseHandle(done);
        return result;
    }

    void CALLBACK SignalSimpleThreadpoolWork(PTP_CALLBACK_INSTANCE, void* context)
    {
        SignalThreadpoolWork(context);
    }

    int ThreadpoolWork(HWND)
    {
        volatile LONG calls = 0;
        const PTP_WORK work = CreateThreadpoolWork(&CountThreadpoolWork, const_cast<LONG*>(&calls), nullptr);
        if (!work) return GetLastError();
        for (int index = 0; index < 3; ++index) SubmitThreadpoolWork(work);
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        const LONG firstBatch = InterlockedCompareExchange(&calls, 0, 0);
        SubmitThreadpoolWork(work);
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
        if (firstBatch != 3 || calls != 4) return __LINE__;

        for (const bool simple : {false, true})
        {
            const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!done) return GetLastError();
            HANDLE callbackHandle = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), done, GetCurrentProcess(),
                &callbackHandle, 0, FALSE, DUPLICATE_SAME_ACCESS))
            {
                const DWORD error = GetLastError();
                CloseHandle(done);
                return error;
            }
            const BOOL submitted = simple
                ? TrySubmitThreadpoolCallback(&SignalSimpleThreadpoolWork, callbackHandle, nullptr)
                : QueueUserWorkItem(&SignalThreadpoolWork, callbackHandle, WT_EXECUTEDEFAULT);
            const DWORD result = submitted ? WaitForSingleObject(done, 5000) : GetLastError();
            if (!submitted) CloseHandle(callbackHandle);
            CloseHandle(done);
            if (!submitted) return result;
            if (result != WAIT_OBJECT_0) return __LINE__;
        }
        return 0;
    }

    struct AudioProbe final : IXAudio2VoiceCallback, IXAudio2EngineCallback
    {
        const DWORD process = GetCurrentProcessId();
        const DWORD caller = GetCurrentThreadId();
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        volatile LONG passes = 0;
        volatile LONG failed = 0;
        volatile LONG started = 0;
        volatile LONG ended = 0;
        ~AudioProbe() { if (done) CloseHandle(done); }
        void CheckThread()
        {
            if (GetCurrentProcessId() != process || GetCurrentThreadId() == caller)
                InterlockedExchange(&failed, 1);
        }
        void STDMETHODCALLTYPE OnProcessingPassStart() override
        {
            CheckThread();
            InterlockedIncrement(&passes);
        }
        void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
        void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { InterlockedExchange(&failed, 1); }
        void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
        void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
        void STDMETHODCALLTYPE OnStreamEnd() override {}
        void STDMETHODCALLTYPE OnBufferStart(void* value) override
        {
            CheckThread();
            if (value != this) InterlockedExchange(&failed, 1);
            InterlockedIncrement(&started);
        }
        void STDMETHODCALLTYPE OnBufferEnd(void* value) override
        {
            CheckThread();
            if (value != this) InterlockedExchange(&failed, 1);
            InterlockedIncrement(&ended);
            SetEvent(done);
        }
        void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
        void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT) override { InterlockedExchange(&failed, 1); }
    };

    int AudioPlayback(const wchar_t* library)
    {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(init) && init != RPC_E_CHANGED_MODE) return init;
        HMODULE module = LoadLibraryW(library);
        using Create = HRESULT (WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
        auto create = module ? reinterpret_cast<Create>(GetProcAddress(module, "XAudio2Create")) : nullptr;
        IXAudio2* engine = nullptr;
        IXAudio2MasteringVoice* master = nullptr;
        IXAudio2SourceVoice* source = nullptr;
        HRESULT hr = create ? create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR)
                            : HRESULT_FROM_WIN32(module ? ERROR_PROC_NOT_FOUND : ERROR_MOD_NOT_FOUND);
        if (SUCCEEDED(hr) && !engine) hr = E_UNEXPECTED;
        AudioProbe probe;
        if (SUCCEEDED(hr) && !probe.done) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = engine->CreateMasteringVoice(&master);
        if (SUCCEEDED(hr)) hr = engine->RegisterForCallbacks(&probe);
        const bool registered = SUCCEEDED(hr);
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 1, 48000, 96000, 2, 16, 0};
        if (SUCCEEDED(hr)) hr = engine->CreateSourceVoice(&source, &fmt, 0, XAUDIO2_DEFAULT_FREQ_RATIO, &probe);
        // 250 ms of low-level 480 Hz PCM. Keep the samples alive until DestroyVoice.
        short samples[12000];
        for (unsigned i = 0; i < ARRAYSIZE(samples); ++i) samples[i] = i % 100 < 50 ? 900 : -900;
        XAUDIO2_BUFFER buffer{};
        buffer.Flags = XAUDIO2_END_OF_STREAM;
        buffer.AudioBytes = sizeof(samples);
        buffer.pAudioData = reinterpret_cast<const BYTE*>(samples);
        buffer.pContext = &probe;
        if (SUCCEEDED(hr)) hr = source->SubmitSourceBuffer(&buffer);
        if (SUCCEEDED(hr)) hr = source->Start();
        if (SUCCEEDED(hr))
        {
            const DWORD wait = WaitForSingleObject(probe.done, 2000);
            if (wait != WAIT_OBJECT_0) hr = HRESULT_FROM_WIN32(wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_INVALID_HANDLE);
            else
            {
                XAUDIO2_VOICE_STATE state{};
                source->GetState(&state);
                if (state.BuffersQueued) hr = E_FAIL;
            }
        }
        if (source) source->DestroyVoice();
        if (registered) engine->UnregisterForCallbacks(&probe);
        if (SUCCEEDED(hr) && (probe.failed || !probe.passes || probe.started != 1 || probe.ended != 1)) hr = E_FAIL;
        if (master) master->DestroyVoice();
        if (engine) engine->Release();
        if (module) FreeLibrary(module);
        if (SUCCEEDED(init)) CoUninitialize();
        return FAILED(hr) ? hr : 0;
    }

    int ClockContracts(HWND)
    {
        using NativeCounter = LONG (NTAPI*)(LARGE_INTEGER*, LARGE_INTEGER*);
        using NativeSystemTime = LONG (NTAPI*)(LARGE_INTEGER*);
        using MultimediaTicks = DWORD (WINAPI*)();
        using MultimediaTime = UINT (WINAPI*)(void*, UINT);
        const HMODULE native = GetModuleHandleW(L"ntdll.dll");
        const auto nativeCounter = reinterpret_cast<NativeCounter>(GetProcAddress(native, "NtQueryPerformanceCounter"));
        const auto nativeTime = reinterpret_cast<NativeSystemTime>(GetProcAddress(native, "NtQuerySystemTime"));
        struct Library
        {
            HMODULE handle = LoadLibraryW(L"winmm.dll");
            ~Library() { if (handle) FreeLibrary(handle); }
        } multimedia;
        if (!nativeCounter || !nativeTime || !multimedia.handle) return ERROR_PROC_NOT_FOUND;
        const auto multimediaTicks = reinterpret_cast<MultimediaTicks>(GetProcAddress(multimedia.handle, "timeGetTime"));
        const auto multimediaTime = reinterpret_cast<MultimediaTime>(GetProcAddress(multimedia.handle, "timeGetSystemTime"));
        if (!multimediaTicks || !multimediaTime) return ERROR_PROC_NOT_FOUND;

        LARGE_INTEGER frequency{}, before{}, now{}, rate{}, after{}, systemTime{};
        if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 1000 ||
            !QueryPerformanceCounter(&before) || nativeCounter(&now, &rate) ||
            !QueryPerformanceCounter(&after) || rate.QuadPart != frequency.QuadPart ||
            now.QuadPart < before.QuadPart || now.QuadPart > after.QuadPart ||
            nativeCounter(nullptr, nullptr) != static_cast<LONG>(0xc0000005u) ||
            nativeTime(&systemTime) || systemTime.QuadPart <= 0) return __LINE__;

        DWORD result[] = {0, 0, 0x12345678};
        if (multimediaTime(result, sizeof(result) - 1) != 129 || result[0] || result[1]) return __LINE__;
        const DWORD start = multimediaTicks();
        if (multimediaTime(result, sizeof(result)) || result[0] != 1 || result[2] != 0x12345678 ||
            result[1] - start > multimediaTicks() - start) return __LINE__;
        return 0;
    }

    void CALLBACK SignalThreadpoolTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER)
    {
        SetEvent(static_cast<HANDLE>(context));
    }

    int ThreadpoolTimer(HWND)
    {
        struct Cleanup
        {
            HANDLE done = nullptr;
            PTP_TIMER timer = nullptr;
            ~Cleanup()
            {
                if (timer)
                {
                    SetThreadpoolTimer(timer, nullptr, 0, 0);
                    WaitForThreadpoolTimerCallbacks(timer, TRUE);
                    CloseThreadpoolTimer(timer);
                }
                if (done) CloseHandle(done);
            }
        } handles;
        handles.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.done) return GetLastError();
        handles.timer = CreateThreadpoolTimer(&SignalThreadpoolTimer, handles.done, nullptr);
        if (!handles.timer) return GetLastError();
        if (IsThreadpoolTimerSet(handles.timer)) return __LINE__;

        LARGE_INTEGER delay{};
        delay.QuadPart = -100000;
        FILETIME due{delay.LowPart, static_cast<DWORD>(delay.HighPart)};
        SetThreadpoolTimer(handles.timer, &due, 0, 0);
        if (!IsThreadpoolTimerSet(handles.timer) || WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0)
            return __LINE__;
        WaitForThreadpoolTimerCallbacks(handles.timer, FALSE);
        if (!IsThreadpoolTimerSet(handles.timer) || WaitForSingleObject(handles.done, 30) != WAIT_TIMEOUT)
            return __LINE__;

        SetThreadpoolTimer(handles.timer, &due, 25, 0);
        if (WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0) return __LINE__;
        WaitForThreadpoolTimerCallbacks(handles.timer, TRUE);
        if (WaitForSingleObject(handles.done, 5000) != WAIT_OBJECT_0) return __LINE__;
        SetThreadpoolTimer(handles.timer, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(handles.timer, TRUE);
        if (!ResetEvent(handles.done) || IsThreadpoolTimerSet(handles.timer)) return __LINE__;
        return WaitForSingleObject(handles.done, 100) == WAIT_TIMEOUT ? 0 : __LINE__;
    }

    struct RegisteredWaitState
    {
        HANDLE called;
        HANDLE release;
        volatile LONG timedOut = -1;
    };

    void CALLBACK RecordRegisteredWait(void* context, BOOLEAN timedOut)
    {
        const auto state = static_cast<RegisteredWaitState*>(context);
        InterlockedExchange(&state->timedOut, timedOut);
        SetEvent(state->called);
        WaitForSingleObject(state->release, INFINITE);
    }

    int RegisteredWait(HWND)
    {
        struct Cleanup
        {
            HANDLE target = nullptr, called = nullptr, release = nullptr, completion = nullptr, wait = nullptr;
            ~Cleanup()
            {
                if (release) SetEvent(release);
                if (wait) UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
                for (HANDLE handle : {target, called, release, completion})
                    if (handle) CloseHandle(handle);
            }
        };
        RegisteredWaitState state{};
        Cleanup handles;
        handles.target = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.called = handles.called = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.release = handles.release = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        handles.completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.target || !handles.called || !handles.release || !handles.completion) return __LINE__;
        if (!RegisterWaitForSingleObject(&handles.wait, handles.target,
            &RecordRegisteredWait, &state, INFINITE, WT_EXECUTEDEFAULT)) return __LINE__;
        for (int index = 0; index < 2; ++index)
            if (!SetEvent(handles.target) || WaitForSingleObject(handles.called, 5000) != WAIT_OBJECT_0 ||
                state.timedOut != FALSE) return __LINE__;

        if (!ResetEvent(handles.release) || !SetEvent(handles.target) ||
            WaitForSingleObject(handles.called, 5000) != WAIT_OBJECT_0) return __LINE__;
        if (!UnregisterWaitEx(handles.wait, handles.completion) && GetLastError() != ERROR_IO_PENDING)
            return __LINE__;
        handles.wait = nullptr;
        const bool drainedEarly = WaitForSingleObject(handles.completion, 0) != WAIT_TIMEOUT;
        SetEvent(handles.release);
        if (WaitForSingleObject(handles.completion, 5000) != WAIT_OBJECT_0 || drainedEarly) return __LINE__;

        if (!RegisterWaitForSingleObject(&handles.wait, handles.target,
            &RecordRegisteredWait, &state, 5, WT_EXECUTEONLYONCE) ||
            WaitForSingleObject(handles.called, 5000) != WAIT_OBJECT_0 || state.timedOut != TRUE ||
            !SetEvent(handles.target) || WaitForSingleObject(handles.called, 25) != WAIT_TIMEOUT)
            return __LINE__;
        return 0;
    }

    DWORD WINAPI CheckWorkerPriority(void*)
    {
        BOOL boostDisabled = FALSE;
        return GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_BELOW_NORMAL &&
            GetThreadPriorityBoost(GetCurrentThread(), &boostDisabled) && boostDisabled ? 0 : 1;
    }

    int ThreadScheduling(HWND)
    {
        using QueryThread = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        using SetThread = LONG (NTAPI*)(HANDLE, ULONG, const void*, ULONG);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto queryThread = reinterpret_cast<QueryThread>(GetProcAddress(ntdll, "NtQueryInformationThread"));
        const auto setThread = reinterpret_cast<SetThread>(GetProcAddress(ntdll, "ZwSetInformationThread"));
        if (!queryThread || !setThread) return __LINE__;
        constexpr ULONG startAddressClass = 9;
        constexpr ULONG priorityBoostClass = 14;
        constexpr ULONG terminatedClass = 20;
        constexpr ULONG suspendCountClass = 35;
        constexpr ULONG disableBoost = 1;
        HANDLE worker = CreateThread(nullptr, 0, &CheckWorkerPriority, nullptr, CREATE_SUSPENDED, nullptr);
        if (!worker) return __LINE__;
        HANDLE query = nullptr;
        BOOL disabled = FALSE;
        const BOOL duplicated = DuplicateHandle(GetCurrentProcess(), worker, GetCurrentProcess(),
            &query, THREAD_QUERY_INFORMATION, FALSE, 0);
        ULONG_PTR startAddress = 0;
        ULONG suspendCount = 0, terminated = 0, boost = 0;
        const bool configured = SetThreadPriority(worker, THREAD_PRIORITY_BELOW_NORMAL) &&
            setThread(worker, priorityBoostClass, &disableBoost, sizeof(disableBoost)) >= 0 && duplicated &&
            GetThreadPriority(query) == THREAD_PRIORITY_BELOW_NORMAL &&
            GetThreadPriorityBoost(query, &disabled) && disabled &&
            queryThread(query, priorityBoostClass, &boost, sizeof(boost), nullptr) >= 0 && boost == 1 &&
            queryThread(query, startAddressClass, &startAddress, sizeof(startAddress), nullptr) >= 0 &&
            startAddress == reinterpret_cast<ULONG_PTR>(&CheckWorkerPriority) &&
            queryThread(worker, suspendCountClass, &suspendCount, sizeof(suspendCount), nullptr) >= 0 &&
            suspendCount == 1;
        const bool denied = query && !SetThreadPriority(query, THREAD_PRIORITY_NORMAL) &&
            GetLastError() == ERROR_ACCESS_DENIED;
        if (query) CloseHandle(query);
        SwitchToThread();
        DWORD exitCode = STILL_ACTIVE;
        const bool completed = ResumeThread(worker) != static_cast<DWORD>(-1) &&
            WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0 &&
            GetExitCodeThread(worker, &exitCode) && exitCode == 0 &&
            queryThread(worker, terminatedClass, &terminated, sizeof(terminated), nullptr) >= 0 && terminated != 0;
        CloseHandle(worker);
        return configured && denied && completed ? 0 : __LINE__;
    }

    int TimeZoneConversions(HWND)
    {
        DYNAMIC_TIME_ZONE_INFORMATION zone{};
        if (GetDynamicTimeZoneInformation(&zone) == TIME_ZONE_ID_INVALID) return __LINE__;

        // A named zone makes the test independent of the device's current zone.
        for (DWORD index = 0;; ++index)
        {
            const DWORD status = EnumDynamicTimeZoneInformation(index, &zone);
            if (status != ERROR_SUCCESS) return __LINE__;
            if (std::wcscmp(zone.TimeZoneKeyName, L"Eastern Standard Time") == 0) break;
        }
        DWORD firstYear = 0, lastYear = 0;
        if (GetDynamicTimeZoneInformationEffectiveYears(&zone, &firstYear, &lastYear) != ERROR_SUCCESS ||
            firstYear == 0 || firstYear > lastYear) return __LINE__;

        // US daylight saving time started in April in 2006 and March in 2008.
        const WORD years[] = {2006, 2008};
        for (const WORD year : years)
        {
            TIME_ZONE_INFORMATION annual{};
            if (!GetTimeZoneInformationForYear(year, &zone, &annual)) return __LINE__;

            const SYSTEMTIME utc{year, 3, 0, 20, 12, 0, 0, 0};
            const WORD localHour = year == 2006 ? 7 : 8;
            SYSTEMTIME local{}, roundTrip{};
            if (!SystemTimeToTzSpecificLocalTime(&annual, &utc, &local) ||
                local.wYear != year || local.wMonth != 3 || local.wDay != 20 || local.wHour != localHour ||
                !TzSpecificLocalTimeToSystemTime(&annual, &local, &roundTrip) ||
                roundTrip.wYear != year || roundTrip.wMonth != 3 || roundTrip.wDay != 20 ||
                roundTrip.wHour != utc.wHour) return __LINE__;

            local = {};
            roundTrip = {};
            if (!SystemTimeToTzSpecificLocalTimeEx(&zone, &utc, &local) ||
                local.wYear != year || local.wMonth != 3 || local.wDay != 20 || local.wHour != localHour ||
                !TzSpecificLocalTimeToSystemTimeEx(&zone, &local, &roundTrip) ||
                roundTrip.wYear != year || roundTrip.wMonth != 3 || roundTrip.wDay != 20 ||
                roundTrip.wHour != utc.wHour) return __LINE__;
        }

        const SYSTEMTIME invalid{2008, 13, 0, 20, 12, 0, 0, 0};
        SYSTEMTIME local{};
        SetLastError(ERROR_SUCCESS);
        if (SystemTimeToTzSpecificLocalTimeEx(&zone, &invalid, &local) ||
            GetLastError() != ERROR_INVALID_PARAMETER) return __LINE__;
        return 0;
    }

    int ProcessorTopology(HWND)
    {
        SYSTEM_INFO system{}, native{};
        GetSystemInfo(&system);
        GetNativeSystemInfo(&native);
        if (!system.dwPageSize || system.dwPageSize != native.dwPageSize ||
            !system.dwNumberOfProcessors || !system.dwActiveProcessorMask) return __LINE__;

        const WORD activeGroups = GetActiveProcessorGroupCount();
        if (!activeGroups || GetMaximumProcessorGroupCount() < activeGroups) return __LINE__;
        DWORD activeProcessors = 0;
        for (WORD group = 0; group < activeGroups; ++group)
        {
            const DWORD active = GetActiveProcessorCount(group);
            if (!active || GetMaximumProcessorCount(group) < active) return __LINE__;
            activeProcessors += active;
        }
        if (GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) != activeProcessors ||
            GetMaximumProcessorCount(ALL_PROCESSOR_GROUPS) < activeProcessors) return __LINE__;

        PROCESSOR_NUMBER processor{};
        GetCurrentProcessorNumberEx(&processor);
        if (processor.Group >= activeGroups || processor.Number >= 64) return __LINE__;
        ULONG highestNode = 0;
        USHORT node = MAXWORD;
        if (!GetNumaHighestNodeNumber(&highestNode) ||
            !GetNumaProcessorNodeEx(&processor, &node) || node > highestNode)
            return __LINE__;
        if (activeGroups == 1 && node < 0xff)
        {
            UCHAR legacyNode = 0xff;
            ULONGLONG mask = 0;
            if (!GetNumaProcessorNode(processor.Number, &legacyNode) || legacyNode != node ||
                !GetNumaNodeProcessorMask(legacyNode, &mask) || !(mask & (1ull << processor.Number)))
                return __LINE__;
        }
        UCHAR legacyInvalid = 0;
        PROCESSOR_NUMBER invalid = processor;
        invalid.Number = 0xff;
        if (GetNumaProcessorNodeEx(&invalid, &node) || node != MAXWORD ||
            GetLastError() != ERROR_INVALID_PARAMETER ||
            GetNumaProcessorNode(invalid.Number, &legacyInvalid) || legacyInvalid != 0xff ||
            GetLastError() != ERROR_INVALID_PARAMETER)
            return __LINE__;

        DWORD legacyBytes = 0, groupBytes = 0;
        if (GetLogicalProcessorInformation(nullptr, &legacyBytes) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER || !legacyBytes ||
            GetLogicalProcessorInformationEx(RelationGroup, nullptr, &groupBytes) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER || !groupBytes) return __LINE__;

        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        using Query = LONG (NTAPI*)(ULONG, void*, ULONG, ULONG*);
        using QueryEx = LONG (NTAPI*)(ULONG, const void*, ULONG, void*, ULONG, ULONG*);
        const auto query = reinterpret_cast<Query>(GetProcAddress(ntdll, "NtQuerySystemInformation"));
        const auto queryEx = reinterpret_cast<QueryEx>(GetProcAddress(ntdll, "NtQuerySystemInformationEx"));
        if (!query || !queryEx) return __LINE__;
        constexpr ULONG logicalProcessors = 73;
        constexpr ULONG logicalProcessorsAndGroups = 107;
        constexpr auto relation = RelationGroup;
        if (legacyBytes % sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION) ||
            groupBytes < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group) +
                sizeof(GROUP_RELATIONSHIP)) return __LINE__;
        std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> legacy(
            legacyBytes / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
        if (query(logicalProcessors, legacy.data(), legacyBytes, &legacyBytes) < 0)
            return __LINE__;
        std::vector<ULONG_PTR> groups((groupBytes + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR));
        if (queryEx(logicalProcessorsAndGroups, &relation, sizeof(relation),
            groups.data(), groupBytes, &groupBytes) < 0) return __LINE__;
        const auto* groupInfo = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(groups.data());
        if (groupInfo->Relationship != RelationGroup || groupInfo->Group.ActiveGroupCount != activeGroups)
            return __LINE__;

        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory) || !memory.ullTotalPhys ||
            memory.ullAvailPhys > memory.ullTotalPhys || memory.dwMemoryLoad > 100) return __LINE__;
        return 0;
    }

    int ProcessCommandLineInformation(HWND)
    {
        using QueryProcess = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto queryProcess = reinterpret_cast<QueryProcess>(GetProcAddress(ntdll, "ZwQueryInformationProcess"));
        if (!queryProcess) return __LINE__;
        constexpr ULONG commandLineClass = 60;
        HANDLE query = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(),
            &query, PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0)) return __LINE__;
        struct CloseQuery
        {
            HANDLE handle;
            ~CloseQuery() { CloseHandle(handle); }
        } closeQuery{query};

        struct NativeString { USHORT length; USHORT capacity; wchar_t* text; };
        ULONG bytes = 0;
        if (queryProcess(query, commandLineClass, nullptr, 0, &bytes) >= 0 ||
            bytes < sizeof(NativeString)) return __LINE__;
        std::vector<ULONG_PTR> buffer((bytes + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR));
        if (queryProcess(query, commandLineClass, buffer.data(), bytes, &bytes) < 0 ||
            bytes < sizeof(NativeString) || bytes > buffer.size() * sizeof(ULONG_PTR)) return __LINE__;
        const auto* result = reinterpret_cast<const NativeString*>(buffer.data());
        const auto* text = reinterpret_cast<const wchar_t*>(
            reinterpret_cast<const BYTE*>(buffer.data()) + sizeof(NativeString));
        if (result->text != text || result->length % sizeof(wchar_t) ||
            result->length > bytes - sizeof(NativeString)) return __LINE__;
        return std::wstring_view(text, result->length / sizeof(wchar_t)) == GetCommandLineW() ? 0 : __LINE__;
    }

    int LocaleEnumeration(HWND)
    {
        struct Enumeration
        {
            unsigned count = 0;
            bool foundPortuguese = false;
        } locales;
        if (!EnumSystemLocalesEx([](LPWSTR name, DWORD, LPARAM data) -> BOOL
            {
                auto& result = *reinterpret_cast<Enumeration*>(data);
                ++result.count;
                if (std::wcscmp(name, L"pt-BR") == 0) result.foundPortuguese = true;
                return TRUE;
            }, 0, reinterpret_cast<LPARAM>(&locales), nullptr) ||
            locales.count <= 2 || !locales.foundPortuguese) return __LINE__;

        unsigned dateCallbacks = 0, timeCallbacks = 0;
        if (!EnumDateFormatsExEx([](LPWSTR pattern, CALID calendar, LPARAM data) -> BOOL
            {
                if (*pattern && calendar == CAL_GREGORIAN) ++*reinterpret_cast<unsigned*>(data);
                return FALSE;
            }, L"pt-BR", DATE_SHORTDATE, reinterpret_cast<LPARAM>(&dateCallbacks)) ||
            dateCallbacks != 1) return __LINE__;
        if (!EnumTimeFormatsEx([](LPWSTR pattern, LPARAM data) -> BOOL
            {
                if (*pattern) ++*reinterpret_cast<unsigned*>(data);
                return FALSE;
            }, L"pt-BR", 0, reinterpret_cast<LPARAM>(&timeCallbacks)) ||
            timeCallbacks != 1) return __LINE__;

        wchar_t january[32]{};
        bool matches = false;
        if (!GetCalendarInfoEx(L"pt-BR", CAL_GREGORIAN, nullptr, CAL_SMONTHNAME1,
            january, ARRAYSIZE(january), nullptr) || std::wcscmp(january, L"janeiro") != 0 ||
            !EnumCalendarInfoExEx([](LPWSTR value, CALID calendar, LPWSTR, LPARAM data) -> BOOL
            {
                *reinterpret_cast<bool*>(data) =
                    calendar == CAL_GREGORIAN && std::wcscmp(value, L"janeiro") == 0;
                return FALSE;
            }, L"pt-BR", CAL_GREGORIAN, nullptr, CAL_SMONTHNAME1, reinterpret_cast<LPARAM>(&matches)) ||
            !matches) return __LINE__;

        SetLastError(ERROR_SUCCESS);
        if (EnumSystemLocalesEx(nullptr, 0, 0, nullptr) ||
            GetLastError() != ERROR_INVALID_PARAMETER) return __LINE__;

        static constexpr LCID portuguese = 0x0416;
        static thread_local unsigned legacyCallbacks = 0;
        static thread_local bool legacyMatches = false;
        legacyCallbacks = 0;
        legacyMatches = false;
        if (!EnumDateFormatsExW([](LPWSTR pattern, CALID calendar) -> BOOL
            {
                ++legacyCallbacks;
                if (*pattern && calendar == CAL_GREGORIAN)
                {
                    const BOOL nested = EnumCalendarInfoExA([](LPSTR month, CALID monthCalendar) -> BOOL
                        {
                            legacyMatches = monthCalendar == CAL_GREGORIAN &&
                                std::strcmp(month, "mar\xe7o") == 0;
                            return FALSE;
                        }, portuguese, CAL_GREGORIAN, CAL_SMONTHNAME3);
                    legacyMatches = nested && legacyMatches;
                }
                return FALSE;
            }, portuguese, DATE_SHORTDATE) || legacyCallbacks != 1 || !legacyMatches) return __LINE__;

        SetLastError(ERROR_SUCCESS);
        if (EnumTimeFormatsA([](LPSTR) -> BOOL { return FALSE; }, portuguese, TIME_NOSECONDS) ||
            GetLastError() != ERROR_INVALID_FLAGS) return __LINE__;
        return 0;
    }

    int LocaleContracts(HWND)
    {
        static constexpr LCID portuguese = 0x0416;
        constexpr LCID english = 0x0409;
        wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
        if (!LCIDToLocaleName(portuguese, locale, ARRAYSIZE(locale), 0) ||
            std::wcscmp(locale, L"pt-BR") || LocaleNameToLCID(locale, 0) != portuguese) return __LINE__;

        DWORD codePage = 0;
        if (!GetLocaleInfoW(english, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
            reinterpret_cast<LPWSTR>(&codePage), sizeof(codePage) / sizeof(wchar_t)) || codePage != 1252)
            return __LINE__;

        const SYSTEMTIME date{2026, 6, 0, 13, 0, 0, 0, 0};
        wchar_t dateText[48]{};
        if (!GetDateFormatW(portuguese, 0, &date, L"dd MMMM yyyy", dateText, ARRAYSIZE(dateText)) ||
            std::wcscmp(dateText, L"13 junho 2026")) return __LINE__;

        char separator[] = ":", grouping[] = "_", number[24]{};
        const NUMBERFMTA format{1, 1, 3, separator, grouping, 1};
        if (GetNumberFormatA(english, 0, "1234.5", &format, nullptr, 0) != 8 ||
            GetNumberFormatA(english, 0, "1234.5", &format, number, ARRAYSIZE(number)) != 8 ||
            std::strcmp(number, "1_234:5")) return __LINE__;
        SetLastError(ERROR_SUCCESS);
        if (GetNumberFormatA(english, 0, "1234.5", &format, number, 3) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER) return __LINE__;

        if (CompareStringA(english, NORM_IGNORECASE, "caf\xe9", -1, "CAF\xc9", -1) != CSTR_EQUAL)
            return __LINE__;
        int found = 0;
        if (FindNLSString(portuguese, FIND_FROMSTART | NORM_IGNORECASE | NORM_IGNORENONSPACE,
            L"caf\u00e9", -1, L"CAFE", -1, &found) != 0 || found != 4) return __LINE__;
        const int keySize = LCMapStringW(portuguese, LCMAP_SORTKEY, L"caf\u00e9", -1, nullptr, 0);
        if (keySize <= 1) return __LINE__;
        std::vector<wchar_t> sortKey((keySize + sizeof(wchar_t) - 1) / sizeof(wchar_t));
        if (LCMapStringW(portuguese, LCMAP_SORTKEY, L"caf\u00e9", -1, sortKey.data(), keySize) != keySize)
            return __LINE__;

        struct Module
        {
            HMODULE handle = LoadLibraryW(L"normaliz.dll");
            ~Module() { if (handle) FreeLibrary(handle); }
        } normalization;
        using Normalize = int (WINAPI*)(NORM_FORM, LPCWSTR, int, LPWSTR, int);
        if (!normalization.handle) return __LINE__;
        const auto normalize = reinterpret_cast<Normalize>(GetProcAddress(normalization.handle, "NormalizeString"));
        wchar_t composed[8]{};
        if (!normalize || normalize(NormalizationC, L"e\u0301", -1, composed, ARRAYSIZE(composed)) <= 0 ||
            std::wcscmp(composed, L"\u00e9")) return __LINE__;
        return 0;
    }

    int ProcessDiagnostics(HWND)
    {
        std::vector<DWORD> ids(1024);
        DWORD bytes = 0;
        for (;;)
        {
            const DWORD capacity = static_cast<DWORD>(ids.size() * sizeof(DWORD));
            if (!EnumProcesses(ids.data(), capacity, &bytes) || bytes > capacity || bytes % sizeof(DWORD))
                return __LINE__;
            if (bytes < capacity) break;
            if (ids.size() >= 65536) return __LINE__;
            ids.resize(ids.size() * 2);
        }
        const auto end = ids.begin() + bytes / sizeof(DWORD);
        if (std::find(ids.begin(), end, GetCurrentProcessId()) == end) return __LINE__;

        wchar_t image[MAX_PATH]{}, query[MAX_PATH]{};
        DWORD size = ARRAYSIZE(query);
        const DWORD written = GetProcessImageFileNameW(GetCurrentProcess(), image, ARRAYSIZE(image));
        if (!written || !QueryFullProcessImageNameW(GetCurrentProcess(), PROCESS_NAME_NATIVE, query, &size) ||
            written != size || std::wcscmp(image, query) != 0 || std::wcsncmp(image, L"\\Device\\", 8) != 0)
            return __LINE__;

        FILETIME processStart{}, threadStart{}, threadAgain{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &processStart, &exited, &kernel, &user) ||
            !GetThreadTimes(GetCurrentThread(), &threadStart, &exited, &kernel, &user) ||
            !GetThreadTimes(GetCurrentThread(), &threadAgain, &exited, &kernel, &user) ||
            CompareFileTime(&threadStart, &threadAgain) != 0 ||
            CompareFileTime(&threadStart, &processStart) < 0)
            return __LINE__;
        return 0;
    }

    int ThreadInformationContracts(HWND)
    {
        using QueryInformation = LONG (NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
        using GetDescription = HRESULT (WINAPI*)(HANDLE, PWSTR*);
        using SetDescription = HRESULT (WINAPI*)(HANDLE, PCWSTR);
        const HMODULE native = GetModuleHandleW(L"ntdll.dll");
        const auto queryThread = reinterpret_cast<QueryInformation>(GetProcAddress(native, "NtQueryInformationThread"));
        const auto queryProcess = reinterpret_cast<QueryInformation>(GetProcAddress(native, "NtQueryInformationProcess"));
        if (!queryThread || !queryProcess) return ERROR_PROC_NOT_FOUND;

        constexpr LONG lengthMismatch = static_cast<LONG>(0xc0000004u);
        ULONGLONG times[5]{};
        ULONG returned = 0x1234;
        if (queryThread(GetCurrentThread(), 1, times, sizeof(times), &returned) != lengthMismatch ||
            returned != 0x1234 || queryProcess(GetCurrentProcess(), 4, times, sizeof(times), &returned) != lengthMismatch ||
            returned != 0x1234 || queryThread(GetCurrentThread(), 1, times, 32, &returned) ||
            returned != 32 || !times[0] || queryProcess(GetCurrentProcess(), 4, times, 32, &returned) ||
            returned != 32 || !times[0]) return __LINE__;

        const HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
        const auto get = reinterpret_cast<GetDescription>(GetProcAddress(kernel, "GetThreadDescription"));
        const auto set = reinterpret_cast<SetDescription>(GetProcAddress(kernel, "SetThreadDescription"));
        if (!get || !set) return Validation::Skip;
        struct ThreadName
        {
            SetDescription restore;
            PWSTR value = nullptr;
            ~ThreadName() { if (value) { restore(GetCurrentThread(), value); LocalFree(value); } }
        } original{set};
        if (FAILED(get(GetCurrentThread(), &original.value))) return __LINE__;
        constexpr wchar_t expected[] = L"Validation \u03A9";
        if (FAILED(set(GetCurrentThread(), expected))) return __LINE__;
        PWSTR loaded = nullptr;
        if (FAILED(get(GetCurrentThread(), &loaded)) || !loaded) return __LINE__;
        const bool matches = std::wcscmp(loaded, expected) == 0;
        LocalFree(loaded);
        if (!matches) return __LINE__;

        struct
        {
            USHORT length, capacity;
            wchar_t* buffer;
            wchar_t text[64];
        } name{};
        constexpr ULONG bytes = sizeof(expected) - sizeof(wchar_t);
        if (queryThread(GetCurrentThread(), 38, nullptr, 0, &returned) != static_cast<LONG>(0xc0000023u) ||
            returned != offsetof(decltype(name), text) + bytes ||
            queryThread(GetCurrentThread(), 38, &name, sizeof(name), &returned) ||
            name.length != bytes || name.capacity != bytes || name.buffer != name.text ||
            std::wmemcmp(name.text, expected, ARRAYSIZE(expected) - 1) != 0) return __LINE__;
        const HANDLE waitOnly = OpenThread(SYNCHRONIZE, FALSE, GetCurrentThreadId());
        if (!waitOnly) return __LINE__;
        const HRESULT writeResult = set(waitOnly, L"blocked");
        CloseHandle(waitOnly);
        return FAILED(writeResult) ? 0 : __LINE__;
    }

    int RegistryChild(const wchar_t* arguments)
    {
        wchar_t* suffix = nullptr;
        const auto foreign = reinterpret_cast<HKEY>(static_cast<ULONG_PTR>(std::wcstoull(arguments, &suffix, 10)));
        if (!foreign || !suffix || *suffix != L' ') return __LINE__;
        const auto path = suffix + 1;
        DWORD value = 0, size = sizeof(value);
        if (RegQueryValueExW(foreign, L"Ready", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &size)
            != ERROR_INVALID_HANDLE) return __LINE__;
        size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, path, L"Ready", RRF_RT_REG_DWORD, nullptr, &value, &size) ||
            value != RegistryParentValue) return __LINE__;
        return RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Reply", REG_DWORD,
            &RegistryChildValue, sizeof(RegistryChildValue));
    }

    int KnownFoldersAndPidls(HWND)
    {
        struct ShellLibrary
        {
            HMODULE module = LoadLibraryW(L"shell32.dll");
            ~ShellLibrary() { if (module) FreeLibrary(module); }
        } shell;
        if (!shell.module) return GetLastError();
        using KnownPath = HRESULT (WINAPI*)(REFGUID, DWORD, HANDLE, PWSTR*);
        using LegacyPath = HRESULT (WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
        using KnownIdList = HRESULT (WINAPI*)(REFGUID, DWORD, HANDLE, void**);
        using PathFromIdList = BOOL (WINAPI*)(const void*, LPWSTR, DWORD, DWORD);
        using IdListFromPath = void* (WINAPI*)(LPCWSTR);
        const auto known = reinterpret_cast<KnownPath>(GetProcAddress(shell.module, "SHGetKnownFolderPath"));
        const auto legacy = reinterpret_cast<LegacyPath>(GetProcAddress(shell.module, "SHGetFolderPathW"));
        const auto knownIdList = reinterpret_cast<KnownIdList>(GetProcAddress(shell.module, "SHGetKnownFolderIDList"));
        const auto toPath = reinterpret_cast<PathFromIdList>(GetProcAddress(shell.module, "SHGetPathFromIDListEx"));
        const auto fromPath = reinterpret_cast<IdListFromPath>(GetProcAddress(shell.module, "ILCreateFromPathW"));
        if (!known || !legacy || !knownIdList || !toPath || !fromPath) return __LINE__;

        constexpr GUID programData{0x62ab5d82, 0xfdc1, 0x4dc3, {0xa9, 0xdd, 0x07, 0x0d, 0x1d, 0x49, 0x5d, 0x97}};
        PWSTR knownPath = nullptr;
        wchar_t legacyPath[MAX_PATH]{};
        const HRESULT status = known(programData, 0, nullptr, &knownPath);
        const bool agrees = SUCCEEDED(status) && knownPath &&
            SUCCEEDED(legacy(nullptr, 35, nullptr, 0, legacyPath)) && _wcsicmp(knownPath, legacyPath) == 0;
        CoTaskMemFree(knownPath);
        if (!agrees) return __LINE__;

        void* item = nullptr;
        if (FAILED(knownIdList(programData, 0, nullptr, &item))) return __LINE__;
        wchar_t decoded[MAX_PATH]{}, shortBuffer[2]{};
        const bool decodedKnown = toPath(item, decoded, ARRAYSIZE(decoded), 0) &&
            _wcsicmp(decoded, legacyPath) == 0 && !toPath(item, shortBuffer, ARRAYSIZE(shortBuffer), 0);
        CoTaskMemFree(item);
        if (!decodedKnown) return __LINE__;
        item = fromPath(legacyPath);
        const bool decodedFileSystem = item && toPath(item, decoded, ARRAYSIZE(decoded), 0) &&
            _wcsicmp(decoded, legacyPath) == 0;
        CoTaskMemFree(item);
        return decodedFileSystem ? 0 : __LINE__;
    }

    int RegistryTreeMutation(HWND)
    {
        const std::wstring path = L"Software\\Win32Bridge-registry-tree-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        struct Cleanup
        {
            const std::wstring& path;
            HKEY root = nullptr;
            HKEY source = nullptr;
            HKEY destination = nullptr;
            HKEY child = nullptr;
            ~Cleanup()
            {
                if (child) RegCloseKey(child);
                if (destination) RegCloseKey(destination);
                if (source) RegCloseKey(source);
                if (root) RegCloseKey(root);
                RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            }
        } handles{path};
        constexpr REGSAM access = KEY_READ | KEY_WRITE | DELETE;
        DWORD expected = 42;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, access,
                nullptr, &handles.root, nullptr) ||
            RegCreateKeyExW(handles.root, L"Source", 0, nullptr, 0, access,
                nullptr, &handles.source, nullptr) ||
            RegCreateKeyExW(handles.root, L"Destination", 0, nullptr, 0, access,
                nullptr, &handles.destination, nullptr) ||
            RegSetKeyValueW(handles.source, L"Child", nullptr, REG_DWORD, &expected, sizeof(expected)) ||
            RegSetKeyValueW(handles.destination, nullptr, L"Retained", REG_DWORD, &expected, sizeof(expected)) ||
            RegCopyTreeW(handles.root, L"Source", handles.destination) ||
            RegOpenKeyExW(handles.destination, L"Child", 0, access, &handles.child)) return __LINE__;

        struct UnicodeString { USHORT length; USHORT maximumLength; PWSTR buffer; };
        using Rename = LONG (NTAPI*)(HKEY, const UnicodeString*);
        const auto rename = reinterpret_cast<Rename>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtRenameKey"));
        wchar_t newName[] = L"Renamed";
        const UnicodeString name{sizeof(newName) - sizeof(wchar_t), sizeof(newName), newName};
        if (!rename || rename(handles.destination, &name) < 0) return __LINE__;

        wchar_t childName[32]{};
        DWORD value = 0;
        DWORD size = sizeof(value);
        if (RegGetValueW(handles.child, nullptr, nullptr, RRF_RT_REG_DWORD, nullptr, &value, &size) ||
            value != expected ||
            RegEnumKeyW(handles.destination, 0, childName, ARRAYSIZE(childName)) ||
            lstrcmpW(childName, L"Child") != 0) return __LINE__;
        size = sizeof(value);
        if (RegGetValueW(handles.root, L"Renamed", L"Retained", RRF_RT_REG_DWORD, nullptr, &value, &size) ||
            value != expected) return __LINE__;
        size = sizeof(value);
        return RegGetValueW(handles.root, L"Destination", L"Retained", RRF_RT_REG_DWORD,
            nullptr, &value, &size) == ERROR_FILE_NOT_FOUND ? 0 : __LINE__;
    }

    int RegistryAcrossProcesses(HWND)
    {
        const std::wstring path = L"Software\\Win32Bridge-registry-share-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        struct Cleanup
        {
            const std::wstring& path;
            HKEY user = nullptr;
            HKEY key = nullptr;
            HANDLE event = nullptr;
            HANDLE child = nullptr;
            ~Cleanup()
            {
                if (child) CloseHandle(child);
                if (key) RegCloseKey(key);
                if (user) RegCloseKey(user);
                if (event) CloseHandle(event);
                RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            }
        } handles{path};

        if (RegOpenCurrentUser(KEY_READ, &handles.user) ||
            RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
                KEY_READ | KEY_WRITE, nullptr, &handles.key, nullptr) ||
            RegSetValueExW(handles.key, L"Ready", 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&RegistryParentValue), sizeof(RegistryParentValue))) return __LINE__;
        const HKEY duplicate = SHRegDuplicateHKey(handles.key);
        if (!duplicate || RegCloseKey(duplicate)) return __LINE__;
        handles.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.event || RegNotifyChangeKeyValue(handles.key, FALSE,
            REG_NOTIFY_CHANGE_LAST_SET, handles.event, TRUE)) return __LINE__;

        wchar_t image[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
        if (!length || length >= ARRAYSIZE(image)) return __LINE__;
        std::wstring command = L"\"" + std::wstring(image) + L"\" " + RegistryChildArgument +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(handles.key)) + L" " + path;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(image, &command[0], nullptr, nullptr, FALSE, 0,
            nullptr, nullptr, &startup, &process)) return GetLastError();
        CloseHandle(process.hThread);
        handles.child = process.hProcess;
        if (WaitForSingleObject(handles.child, 15000) != WAIT_OBJECT_0) return __LINE__;
        DWORD childCode = 0;
        if (!GetExitCodeProcess(handles.child, &childCode)) return GetLastError();
        if (childCode) return static_cast<int>(childCode);
        FILETIME starts{}, ends{}, kernel{}, user{};
        if (!GetProcessTimes(handles.child, &starts, &ends, &kernel, &user) ||
            (!ends.dwLowDateTime && !ends.dwHighDateTime) || CompareFileTime(&starts, &ends) > 0)
            return __LINE__;
        DWORD value = 0, size = sizeof(value);
        return WaitForSingleObject(handles.event, 0) == WAIT_OBJECT_0 &&
            !RegGetValueW(handles.user, path.c_str(), L"Reply", RRF_RT_REG_DWORD,
                nullptr, &value, &size) && value == RegistryChildValue ? 0 : __LINE__;
    }

    int RegistryNotifications(HWND)
    {
        const std::wstring path = L"Software\\Win32Bridge-notify-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        struct Cleanup
        {
            const std::wstring& path;
            HKEY root = nullptr;
            HKEY subtree = nullptr;
            HANDLE event = nullptr;
            ~Cleanup()
            {
                if (subtree) RegCloseKey(subtree);
                if (root) RegCloseKey(root);
                if (event) CloseHandle(event);
                RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            }
        } handles{path};
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
            KEY_READ | KEY_WRITE, nullptr, &handles.root, nullptr)) return __LINE__;
        handles.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!handles.event) return GetLastError();
        if (RegNotifyChangeKeyValue(handles.root, FALSE, REG_NOTIFY_CHANGE_LAST_SET,
            handles.event, TRUE)) return __LINE__;

        const DWORD value = 7;
        if (RegSetKeyValueW(handles.root, L"Child", L"Value", REG_DWORD, &value, sizeof(value)) ||
            WaitForSingleObject(handles.event, 0) != WAIT_TIMEOUT ||
            RegSetKeyValueW(handles.root, nullptr, L"Value", REG_DWORD, &value, sizeof(value)) ||
            WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0) return __LINE__;
        if (RegDeleteKeyValueW(handles.root, nullptr, L"Value") ||
            WaitForSingleObject(handles.event, 0) != WAIT_TIMEOUT) return __LINE__;

        if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_NOTIFY, &handles.subtree) ||
            RegNotifyChangeKeyValue(handles.subtree, TRUE, REG_NOTIFY_CHANGE_LAST_SET,
                handles.event, TRUE) ||
            RegDeleteKeyValueW(handles.root, L"Child", L"Value") ||
            WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0) return __LINE__;
        if (RegNotifyChangeKeyValue(handles.subtree, FALSE, 0,
            handles.event, TRUE) || RegCloseKey(handles.subtree)) return __LINE__;
        handles.subtree = nullptr;
        return WaitForSingleObject(handles.event, 1000) == WAIT_OBJECT_0 ? 0 : __LINE__;
    }

    struct RegistryNotifyStatus
    {
        LONG_PTR status = -1;
        ULONG_PTR information = 0;
    };

    void NTAPI RegistryNotifyApc(void* context, RegistryNotifyStatus* io, ULONG)
    {
        *static_cast<LONG*>(context) = static_cast<LONG>(io->status);
    }

    int NativeRegistryNotifications(HWND)
    {
        struct UnicodeName { USHORT length, capacity; PWSTR text; };
        struct KeyAttributes { ULONG length; HANDLE root; UnicodeName* name; ULONG flags; PVOID security, qos; };
        using Notify = LONG (NTAPI*)(HANDLE, HANDLE, decltype(&RegistryNotifyApc), void*,
            RegistryNotifyStatus*, ULONG, BOOLEAN, void*, ULONG, BOOLEAN);
        using NotifyMultiple = LONG (NTAPI*)(HANDLE, ULONG, const KeyAttributes*, HANDLE,
            decltype(&RegistryNotifyApc), void*, RegistryNotifyStatus*, ULONG, BOOLEAN, void*, ULONG, BOOLEAN);
        const HMODULE native = GetModuleHandleW(L"ntdll.dll");
        const auto notify = reinterpret_cast<Notify>(GetProcAddress(native, "NtNotifyChangeKey"));
        const auto notifyMultiple = reinterpret_cast<NotifyMultiple>(GetProcAddress(native, "NtNotifyChangeMultipleKeys"));
        if (!notify || !notifyMultiple) return ERROR_PROC_NOT_FOUND;
        const auto path = L"Software\\Win32Bridge-ntnotify-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64());
        LONG apcResult = -1;
        RegistryNotifyStatus status;
        struct Cleanup
        {
            const std::wstring& path;
            HKEY key = nullptr;
            HKEY child = nullptr;
            HANDLE event = nullptr;
            ~Cleanup()
            {
                if (key) RegCloseKey(key);
                SleepEx(0, TRUE);
                if (child) RegCloseKey(child);
                if (event) CloseHandle(event);
                RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            }
        } handles{path};
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
            KEY_NOTIFY | KEY_SET_VALUE | KEY_CREATE_SUB_KEY | KEY_ENUMERATE_SUB_KEYS,
            nullptr, &handles.key, nullptr)) return __LINE__;
        handles.event = CreateEventW(nullptr, FALSE, TRUE, nullptr);
        if (!handles.event) return __LINE__;

        constexpr LONG pending = 0x103, changed = 0x10c, cleanup = 0x10b;
        const auto write = [&](DWORD value)
        {
            return RegSetValueExW(handles.key, L"Value", 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS;
        };
        if (notify(handles.key, handles.event, nullptr, nullptr, &status, REG_NOTIFY_CHANGE_LAST_SET,
                FALSE, nullptr, 0, TRUE) != pending ||
            status.status != pending || status.information ||
            WaitForSingleObject(handles.event, 0) != WAIT_TIMEOUT ||
            !write(1) || WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0 ||
            status.status != changed || status.information) return __LINE__;

        if (!write(2)) return __LINE__;
        if (notify(handles.key, handles.event, nullptr, nullptr, &status, 0, FALSE, nullptr, 0, TRUE) != 0 ||
            WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0 || status.status != changed)
            return __LINE__;

        if (notify(handles.key, nullptr, &RegistryNotifyApc, &apcResult, &status, 0, FALSE, nullptr, 0, TRUE) != pending ||
            !write(3) || apcResult != -1 || SleepEx(1000, TRUE) != WAIT_IO_COMPLETION || apcResult != changed)
            return __LINE__;

        if (notify(handles.key, nullptr, nullptr, nullptr, &status, 0, FALSE, nullptr, 0, TRUE) != pending ||
            status.status != pending || WaitForSingleObject(handles.key, 0) != WAIT_FAILED ||
            GetLastError() != ERROR_ACCESS_DENIED || !write(4) || status.status != changed)
            return __LINE__;

        constexpr ULONG independent = 0x10000000u;
        status = {-1, 123};
        if (notify(handles.key, nullptr, nullptr, nullptr, &status, independent, FALSE, nullptr, 0, TRUE) !=
                static_cast<LONG>(0xc000000du) ||
            notify(handles.key, handles.event, nullptr, nullptr, &status, independent, FALSE, nullptr, 0, TRUE) != pending ||
            !write(5) || WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0 ||
            status.status != -1 || status.information != 123)
            return __LINE__;

        wchar_t childName[] = L"Child";
        if (RegCreateKeyExW(handles.key, childName, 0, nullptr, 0, KEY_SET_VALUE,
            nullptr, &handles.child, nullptr)) return __LINE__;
        UnicodeName name{sizeof(childName) - sizeof(wchar_t), sizeof(childName), childName};
        const KeyAttributes child{sizeof(KeyAttributes), handles.key, &name, 0x40, nullptr, nullptr};
        const DWORD childValue = 4;
        if (notifyMultiple(handles.key, 1, &child, handles.event, nullptr, nullptr, &status,
                REG_NOTIFY_CHANGE_LAST_SET, FALSE, nullptr, 0, TRUE) != pending ||
            RegSetValueExW(handles.child, L"Value", 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&childValue), sizeof(childValue)) ||
            WaitForSingleObject(handles.event, 1000) != WAIT_OBJECT_0 || status.status != changed)
            return __LINE__;

        if (notify(handles.key, handles.event, nullptr, nullptr, &status, 0, FALSE, nullptr, 0, TRUE) != pending ||
            RegCloseKey(handles.key)) return __LINE__;
        handles.key = nullptr;
        return WaitForSingleObject(handles.event, 1000) == WAIT_OBJECT_0 && status.status == cleanup ? 0 : __LINE__;
    }

    int ShellRegistryValues(HWND)
    {
        const std::string root = "Software\\Win32Bridge-shell-reg-" +
            std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
        struct Cleanup
        {
            const std::string& key;
            HKEY opened = nullptr;
            ~Cleanup()
            {
                if (opened) RegCloseKey(opened);
                SHDeleteKeyA(HKEY_CURRENT_USER, key.c_str());
            }
        } cleanup{root};
        const std::string child = root + "\\Child";
        const char path[] = "%SystemRoot%\\Config";
        if (SHSetValueA(HKEY_CURRENT_USER, child.c_str(), "Path", REG_EXPAND_SZ, path, sizeof(path)))
            return __LINE__;
        if (RegOpenKeyExA(HKEY_CURRENT_USER, child.c_str(), 0, KEY_QUERY_VALUE, &cleanup.opened))
            return __LINE__;

        DWORD type = 0, size = 0;
        if (SHRegGetValueA(cleanup.opened, nullptr, "Path", SRRF_RT_REG_EXPAND_SZ | SRRF_NOEXPAND,
            &type, nullptr, &size) || type != REG_EXPAND_SZ || size != sizeof(path)) return __LINE__;
        char expected[MAX_PATH]{}, expanded[MAX_PATH]{};
        const auto expectedSize = ExpandEnvironmentStringsA(path, expected, ARRAYSIZE(expected));
        size = sizeof(expanded);
        if (!expectedSize || expectedSize > ARRAYSIZE(expected) ||
            SHQueryValueExA(cleanup.opened, "Path", nullptr, &type, expanded, &size) ||
            type != REG_SZ || size != expectedSize || std::strcmp(expanded, expected) != 0)
            return __LINE__;
        char smallBuffer[] = {'x', 'x'};
        size = sizeof(smallBuffer);
        if (RegGetValueA(cleanup.opened, nullptr, "Path", RRF_RT_REG_SZ | RRF_ZEROONFAILURE,
            nullptr, smallBuffer, &size) != ERROR_MORE_DATA || size != expectedSize || smallBuffer[0] || smallBuffer[1])
            return __LINE__;
        if (SHDeleteKeyA(HKEY_CURRENT_USER, root.c_str())) return __LINE__;
        return RegGetValueA(cleanup.opened, nullptr, "Path", RRF_RT_ANY, nullptr, nullptr, nullptr)
            == ERROR_KEY_DELETED ? 0 : __LINE__;
    }

    int ShellStrings(HWND)
    {
        char value[] = "  settings=42  ";
        if (!StrTrimA(value, " ") || std::strcmp(value, "settings=42") != 0 ||
            StrChrA(value, '=') != value + 8 || StrStrIA(value, "TINGS") != value + 3)
            return __LINE__;
        int parsed = -1;
        if (!StrToIntExA(value + 9, STIF_DEFAULT, &parsed) || parsed != 42 ||
            !StrToIntExW(L"4294967319", STIF_DEFAULT, &parsed) || parsed != 23 ||
            StrToIntExW(L"+ 9", STIF_DEFAULT, &parsed) || parsed != 23)
            return __LINE__;
        LONGLONG wide = 0;
        if (!StrToInt64ExW(L"-0x200000004suffix", STIF_SUPPORT_HEX, &wide) || wide != 0x200000004ll ||
            StrCmpLogicalW(L"file2", L"file10") >= 0 || StrCmpNIW(L"Open", L"oPeNing", 4) != 0)
            return __LINE__;

        wchar_t combined[8] = L"file";
        if (StrCatBuffW(combined, L"12345", ARRAYSIZE(combined)) != combined ||
            std::wcscmp(combined, L"file123") != 0) return __LINE__;
        auto local = StrDupW(combined);
        if (!local) return __LINE__;
        const bool copyIsValid = std::wcscmp(local, combined) == 0;
        const auto localFailure = LocalFree(local);
        if (!copyIsValid || localFailure) return __LINE__;
        LPWSTR task = nullptr;
        if (FAILED(SHStrDupA("settings", &task)) || !task) return __LINE__;
        const bool valid = std::wcscmp(task, L"settings") == 0;
        CoTaskMemFree(task);
        return valid ? 0 : __LINE__;
    }

    int ShellPaths(HWND)
    {
        char path[MAX_PATH]{};
        if (PathCombineA(path, "C:\\tool", "data\\..\\config") != path ||
            std::strcmp(path, "C:\\tool\\config") != 0) return __LINE__;
        if (!PathAddExtensionA(path, ".ini") || PathFindExtensionA(path) != path + 14 ||
            std::strcmp(PathFindFileNameA(path), "config.ini") != 0) return __LINE__;
        PathStripPathA(path);
        PathRemoveExtensionA(path);
        if (std::strcmp(path, "config") != 0 || !PathRemoveFileSpecA(path) || *path)
            return __LINE__;

        wchar_t root[MAX_PATH] = L"\\\\server\\share\\dir";
        const auto suffix = PathSkipRootW(root);
        if (!suffix || std::wcscmp(suffix, L"dir") != 0 || !PathStripToRootW(root) ||
            std::wcscmp(root, L"\\\\server\\share") != 0 || !PathIsRootW(root))
            return __LINE__;
        wchar_t command[] = L"\"C:\\Program Files\\app.exe\" /test";
        const auto args = PathGetArgsW(command);
        if (!args || std::wcscmp(args, L"/test") != 0) return __LINE__;
        PathRemoveArgsW(command);
        PathUnquoteSpacesW(command);
        return std::wcscmp(command, L"C:\\Program Files\\app.exe") == 0 && !PathIsRelativeW(L"\\file")
            ? 0 : __LINE__;
    }

    int AnsiFileEnumeration(HWND)
    {
        char temp[MAX_PATH]{};
        const DWORD length = GetTempPathA(ARRAYSIZE(temp), temp);
        if (!length || length >= ARRAYSIZE(temp)) return __LINE__;
        const std::string directory = std::string(temp) + "bridge-find-" +
            std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
        wchar_t widePath[MAX_PATH]{};
        if (!MultiByteToWideChar(CP_ACP, 0, directory.c_str(), -1, widePath, ARRAYSIZE(widePath)))
            return GetLastError();
        const std::wstring wideDirectory(widePath);
        if (!CreateDirectoryW(wideDirectory.c_str(), nullptr)) return GetLastError();
        const bool emptyDirectory = PathIsDirectoryA(directory.c_str()) &&
            PathIsDirectoryEmptyW(wideDirectory.c_str());

        const std::string names[] = {"abc", "abcd", "abc.txt", "abc.tx"};
        bool created = true;
        for (const auto& name : names)
        {
            const std::string path = directory + "\\" + name;
            const auto file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
            if (file == INVALID_HANDLE_VALUE) { created = false; break; }
            CloseHandle(file);
        }

        WIN32_FIND_DATAA data{};
        bool exact = false, pattern = false;
        const bool nonemptyDirectory = created && !PathIsDirectoryEmptyA(directory.c_str());
        if (created)
        {
            const auto file = FindFirstFileA((directory + "\\abc.txt").c_str(), &data);
            if (file != INVALID_HANDLE_VALUE)
            {
                const BOOL closed = FindClose(file);
                exact = closed && std::strcmp(data.cFileName, "abc.txt") == 0;
            }
            const auto search = FindFirstFileExA((directory + "\\abc.???").c_str(), FindExInfoBasic,
                &data, FindExSearchLimitToDirectories, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (search != INVALID_HANDLE_VALUE)
            {
                unsigned found = 0;
                bool valid = true;
                do
                {
                    unsigned bit = 0;
                    if (std::strcmp(data.cFileName, "abc") == 0) bit = 1;
                    else if (std::strcmp(data.cFileName, "abc.tx") == 0) bit = 2;
                    else if (std::strcmp(data.cFileName, "abc.txt") == 0) bit = 4;
                    valid = valid && bit && !(found & bit) && !data.cAlternateFileName[0];
                    found |= bit;
                } while (FindNextFileA(search, &data));
                const DWORD error = GetLastError();
                const BOOL closed = FindClose(search);
                pattern = valid && found == 7 && error == ERROR_NO_MORE_FILES && closed;
            }
        }

        for (const auto& name : names)
            DeleteFileW((wideDirectory + L"\\" + std::wstring(name.begin(), name.end())).c_str());
        const BOOL removed = RemoveDirectoryW(wideDirectory.c_str());
        return removed && exact && pattern && emptyDirectory && nonemptyDirectory ? 0 : __LINE__;
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command, int)
{
    if (command && std::wcsncmp(command, RegistryChildArgument, ARRAYSIZE(RegistryChildArgument) - 1) == 0)
        return RegistryChild(command + ARRAYSIZE(RegistryChildArgument) - 1);
    if (command && std::wcsncmp(command, ErrorModeChildArgument, ARRAYSIZE(ErrorModeChildArgument) - 1) == 0)
    {
        const auto expected = std::wcstoul(command + ARRAYSIZE(ErrorModeChildArgument) - 1, nullptr, 10);
        const bool matches = (GetErrorMode() & 0x8003) == expected && GetThreadErrorMode() == 0;
        SetErrorMode(0);
        return matches ? 0 : __LINE__;
    }
    Validation::Log log(L"SystemValidation");
    registryLog = &log;
    const Validation::Button choices[] = {{L"Registry create / reopen / remove", Registry}, {L"COM memory stream", Stream},
        {L"COM stream on movable HGLOBAL", GlobalMemoryStream},
        {L"Shell file stream", ShellFileStream},
        {L"OLE compound storage in memory and on disk", CompoundStorage},
        {L"OLE persistent property storage", CompoundProperties},
        {L"OLE Automation and BSTR", Automation}, {L"Virtual memory and protection", VirtualMemory},
        {L"Process memory through explicit handles", ProcessMemoryHandles},
        {L"Time zones and historical daylight saving rules", TimeZoneConversions},
        {L"OLE Automation dispatch arguments", AutomationDispatchArguments},
        {L"OLE Automation standard dispatch", AutomationStandardDispatch},
        {L"COM error information per thread", AutomationErrorInfo},
        {L"COM class factory registration and activation", ComClassRegistration},
        {L"COM explicit and implicit apartments", ComApartmentUsage},
        {L"COM context token, threading information and callback", ComObjectContext},
        {L"COM handle waits and atomic wait-all", ComWaitHandles},
        {L"COM message filter and proxy/stub registration", ComMessageFilterAndProxy},
        {L"COM file persistence and interface results", ComFilePersistence},
        {L"COM file class from registered byte signatures", ComFileTypeSignature},
        {L"COM task allocator, clock and thread identity", ComTaskMemory},
        {L"COM apartment initialization notifications", ComInitializeSpies},
        {L"Native handle attributes and access", NativeHandles},
        {L"Private heap and native RTL", PrivateHeap},
        {L"Environment and expansion", Environment}, {L"Temporary path policy", TemporaryPathPolicy},
        {L"Private profile contracts", PrivateProfileContracts},
        {L"ANSI system paths and drives", AnsiSystemPaths},
        {L"Hybrid USER32 and GDI32 geometry", HybridGeometry},
        {L"Hybrid manual events, WAIT_ANY and mixed waits", HybridWait},
        {L"Hybrid auto-reset, semaphore and atomic WAIT_ALL", HybridMixed},
        {L"Hybrid read and copy-on-write views after close", HybridSection},
        {L"Hybrid shared writable sections and duplicate cursor", HybridSharedSection},
        {L"XmlLite DLL and XML entity decoding", XmlLibrary},
        {L"ANSI path and volume metadata", AnsiPathMetadata}, {L"ANSI and OEM file names", FileApiEncoding},
        {L"Computer identity", ComputerIdentity},
        {L"Volume discovery and GUID paths", VolumeDiscovery},
        {L"DOS path resolution", DosPathResolution}, {L"SHLWAPI path helpers", ShellPaths},
        {L"Executable and file search paths", SearchPathContracts},
        {L"Process and thread error modes", ErrorModeContracts},
        {L"SHLWAPI string helpers", ShellStrings}, {L"SHLWAPI registry values", ShellRegistryValues},
        {L"Registry change notifications", RegistryNotifications},
        {L"Native registry notifications and APCs", NativeRegistryNotifications},
        {L"Legacy registry and default values", LegacyRegistry},
        {L"Native registry and Win32 handle sharing", NativeRegistry},
        {L"Registry across guest processes", RegistryAcrossProcesses},
        {L"Registry tree copy and rename", RegistryTreeMutation},
        {L"Known folders and shell PIDLs", KnownFoldersAndPidls},
        {L"Process and thread diagnostics", ProcessDiagnostics},
        {L"Native timing buffers and thread descriptions", ThreadInformationContracts},
        {L"Native command line by process handle", ProcessCommandLineInformation},
        {L"Windows version checks across Win32 and NT", VersionContracts},
        {L"Atomic lists across Kernel32 and NTDLL", AtomicLists},
        {L"Thread pool waits", ThreadpoolWait},
        {L"Thread priority and handle access", ThreadScheduling},
        {L"CPU topology and memory status", ProcessorTopology},
        {L"Locale, formatting and normalization", LocaleContracts},
        {L"Locale, date, time, and calendar enumeration", LocaleEnumeration},
        {L"Thread pool work and one-shot callbacks", ThreadpoolWork},
        {L"Clock and multimedia timing APIs", ClockContracts},
        {L"XAudio2 2.8 playback (short tone)", [](HWND) { return AudioPlayback(L"xaudio2_8.dll"); }},
        {L"XAudio2 2.9 playback (short tone)", [](HWND) { return AudioPlayback(L"xaudio2_9.dll"); }},
        {L"Thread pool timers and cancellation", ThreadpoolTimer},
        {L"Registered waits and cancellation", RegisteredWait},
        {L"ANSI file enumeration", AnsiFileEnumeration}};
    Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"System validation");
    return 0;
}
#endif
