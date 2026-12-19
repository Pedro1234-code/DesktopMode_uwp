#include <windows.h>
#include <intrin.h>

// Freestanding first-stage probe. No CRT startup or host-side emulation helper.
static_assert(sizeof(void*) == 4, "Build X86Validation for Win32.");
extern "C" __declspec(dllimport) HMODULE __cdecl ProbeIdentity();
extern "C" __declspec(dllimport) DWORD __cdecl ProbeNumber();

static bool CheckDependency()
{
    const auto module = GetModuleHandleW(L"X86Dependency.dll");
    if (!module || ProbeIdentity() != module || ProbeNumber() != GetCurrentProcessId()) return false;
    const auto byName = reinterpret_cast<decltype(&ProbeIdentity)>(GetProcAddress(module, "ProbeIdentity"));
    const auto byNumber = reinterpret_cast<decltype(&ProbeNumber)>(GetProcAddress(module, MAKEINTRESOURCEA(77)));
    return byName && byNumber && byName() == module && byNumber() == GetCurrentProcessId();
}

static bool CheckDynamicLoad()
{
    if (GetModuleHandleW(L"X86DependencyLate.dll")) return false;
    if (LoadLibraryW(L"X86AbsentValidationModule.dll") || GetLastError() != ERROR_MOD_NOT_FOUND) return false;
    auto module = LoadLibraryExW(L"X86DependencyLate.dll", nullptr, 0);
    if (!module) return false;
    auto identity = reinterpret_cast<decltype(&ProbeIdentity)>(GetProcAddress(module, "ProbeIdentity"));
    auto process = reinterpret_cast<decltype(&GetCurrentProcessId)>(GetProcAddress(module, "ProbeProcess"));
    bool ok = identity && identity() == module && module != ProbeIdentity() &&
        process && process() == GetCurrentProcessId() && GetModuleHandleA("X86DependencyLate") == module;
    return FreeLibrary(module) && ok;
}

// Supply the PE32 TLS directory ourselves because this fixture links without
// the CRT. Both Windows and the Bridge must initialize FS:[0x2c] before entry.
static DWORD tlsIndex = MAXDWORD;
static volatile DWORD attached = 0;
static DWORD initialData[] = {0x12345678, 0};
static void NTAPI TlsProbe(void* module, DWORD reason, void*)
{
    if (reason != DLL_PROCESS_ATTACH || !module || tlsIndex == MAXDWORD) return;
    auto vector = reinterpret_cast<DWORD**>(__readfsdword(0x2c));
    if (!vector || !vector[tlsIndex]) return;
    DWORD* data = vector[tlsIndex];
    if (data != initialData && data[0] == initialData[0] && !data[1])
    {
        data[1] = 0x76543210;
        attached = 1;
    }
}
static PIMAGE_TLS_CALLBACK callbacks[] = {TlsProbe, nullptr};
extern "C" const IMAGE_TLS_DIRECTORY32 _tls_used = {
    reinterpret_cast<DWORD>(initialData), reinterpret_cast<DWORD>(initialData + 2),
    reinterpret_cast<DWORD>(&tlsIndex), reinterpret_cast<DWORD>(callbacks), 0, 0
};
#pragma comment(linker, "/include:__tls_used")

static bool CheckProcessHeap()
{
    HANDLE heap = GetProcessHeap();
    auto block = static_cast<BYTE*>(HeapAlloc(heap, HEAP_ZERO_MEMORY, 17));
    if (!block) return false;
    bool ok = !block[0] && !block[16] && HeapSize(heap, 0, block) >= 17;
    block[16] = 0x42;
    auto grown = static_cast<BYTE*>(HeapReAlloc(heap, HEAP_ZERO_MEMORY, block, 8192));
    if (!grown) { HeapFree(heap, 0, block); return false; }
    ok = ok && grown[16] == 0x42 && !grown[8191] && HeapValidate(heap, 0, grown);
    return HeapFree(heap, 0, grown) && ok;
}

static bool CheckCrt(const wchar_t* name)
{
    HMODULE module = LoadLibraryW(name);
    if (!module) return false;
    using Allocate = void* (__cdecl*)(size_t, size_t);
    using Release = void (__cdecl*)(void*);
    using Copy = void* (__cdecl*)(void*, const void*, size_t);
    using Length = size_t (__cdecl*)(const char*);
    auto allocate = reinterpret_cast<Allocate>(GetProcAddress(module, "calloc"));
    auto release = reinterpret_cast<Release>(GetProcAddress(module, "free"));
    auto copy = reinterpret_cast<Copy>(GetProcAddress(module, "memcpy"));
    auto length = reinterpret_cast<Length>(GetProcAddress(module, "strlen"));
    bool ok = false;
    if (allocate && release && copy && length)
    {
        auto text = static_cast<char*>(allocate(32, 1));
        if (text)
        {
            ok = copy(text, "guest", 5) == text && length(text) == 5 && text[4] == 't';
            release(text);
        }
    }
    return FreeLibrary(module) && ok;
}

static bool CheckFile()
{
    wchar_t path[MAX_PATH];
    const DWORD length = GetTempPathW(MAX_PATH, path);
    if (!length || length > MAX_PATH - 13) return false;
    const DWORD seed = GetTickCount() ^ GetCurrentProcessId();
    for (unsigned i = 0; i < 8; ++i)
        path[length + i] = L"0123456789abcdef"[(seed >> (i * 4)) & 15];
    for (unsigned i = 0; i < 5; ++i) path[length + 8 + i] = L".tmp"[i];
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD count = 0, data = 0, expected = 0x12345678;
    LARGE_INTEGER size{}, offset{};
    offset.QuadPart = -4;
    bool ok = GetFileType(file) == FILE_TYPE_DISK &&
        WriteFile(file, &expected, 4, &count, nullptr) && count == 4 &&
        FlushFileBuffers(file) && GetFileSizeEx(file, &size) && size.QuadPart == 4 &&
        SetFilePointerEx(file, offset, &size, FILE_CURRENT) && !size.QuadPart &&
        ReadFile(file, &data, 4, &count, nullptr) && count == 4 && data == expected &&
        SetFilePointer(file, 2, nullptr, FILE_BEGIN) == 2 && SetEndOfFile(file) && GetFileSize(file, nullptr) == 2;
    const BOOL closed = CloseHandle(file);
    return DeleteFileW(path) && closed && ok;
}

extern "C" void __cdecl GuestMain()
{
    const DWORD pid = GetCurrentProcessId();
    const DWORD tid = GetCurrentThreadId();
    SetLastError(0x13579246);
    bool ok = GetLastError() == 0x13579246 && pid && tid;
    if (!CheckProcessHeap()) ExitProcess(3);
    if (!CheckCrt(L"msvcrt.dll")) ExitProcess(4);
    if (!CheckCrt(L"ucrtbase.dll")) ExitProcess(5);
    if (!CheckFile()) ExitProcess(6);
    if (!CheckDependency()) ExitProcess(7);
    if (!CheckDynamicLoad()) ExitProcess(8);
    SetLastError(0x1234);
    if (MulDiv(-12, 5, 3) != -20 || GetLastError() != 0x1234 || !IsValidCodePage(CP_UTF8))
        ExitProcess(9);
    LARGE_INTEGER frequency, counter;
    SYSTEMTIME utc, roundTrip;
    FILETIME fileTime;
    GetSystemTime(&utc);
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        !QueryPerformanceCounter(&counter) || !SystemTimeToFileTime(&utc, &fileTime) ||
        !FileTimeToSystemTime(&fileTime, &roundTrip) || utc.wYear != roundTrip.wYear ||
        utc.wMilliseconds != roundTrip.wMilliseconds) ExitProcess(10);
    HMODULE core = LoadLibraryW(L"kernel32.dll");
    if (!core) ok = false;
    else
    {
        using Clock = ULONGLONG (WINAPI*)();
        auto now = reinterpret_cast<Clock>(GetProcAddress(core, "GetTickCount64"));
        if (!now || !now() || GetModuleHandleA("kernel32") != core || !GetModuleHandleW(nullptr)) ok = false;
        if (GetProcAddress(core, "Win32Bridge_MissingExport") || GetLastError() != ERROR_PROC_NOT_FOUND) ok = false;
        if (!FreeLibrary(core)) ok = false;
    }
    auto vector = reinterpret_cast<DWORD**>(__readfsdword(0x2c));
    ok = ok && attached == 1 && vector && vector[tlsIndex][1] == 0x76543210;
    const DWORD slot = TlsAlloc();
    if (slot == TLS_OUT_OF_INDEXES) ok = false;
    else
    {
        SetLastError(ERROR_INVALID_DATA);
        const bool empty = TlsGetValue(slot) == nullptr && GetLastError() == ERROR_SUCCESS;
        const bool stored = TlsSetValue(slot, &tlsIndex) && TlsGetValue(slot) == &tlsIndex;
        const bool released = !!TlsFree(slot);
        ok = ok && empty && stored && released;
    }
    volatile DWORD sum = 0;
    for (DWORD i = 1; i <= 1000; ++i) sum += i;
    ok = ok && sum == 500500 && GetCommandLineW()[0] && GetCommandLineA()[0];
    static const char pass[] = "PE32 x86 PASS\r\n";
    static const char fail[] = "PE32 x86 FAIL\r\n";
    DWORD written = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), ok ? pass : fail, sizeof(pass) - 1, &written, nullptr) ||
        written != sizeof(pass) - 1) ExitProcess(2);
    ExitProcess(ok ? 0 : 1);
}
