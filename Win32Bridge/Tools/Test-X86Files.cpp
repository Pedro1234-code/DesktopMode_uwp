// Test the actual PE32 adapter with a deterministic storage double. No host I/O.
#include "../Bridge/X86/GuestX86Files.h"
#include <memory>

namespace Win32Bridge { namespace Bridge {
    static HANDLE largeHandle = reinterpret_cast<HANDLE>(0x1234567800001000ull);
    inline unsigned closed, reads;
    inline LONGLONG position;
    DWORD WINAPI BridgeGetLastError() { return ERROR_SUCCESS; }
    HANDLE WINAPI BridgeGetStdHandle(DWORD) { return largeHandle; }
    HANDLE WINAPI BridgeCreateFileW(LPCWSTR path, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE)
    { return wcscmp(path, L"test") == 0 ? largeHandle : INVALID_HANDLE_VALUE; }
    HANDLE WINAPI BridgeCreateFileA(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE)
    { return INVALID_HANDLE_VALUE; }
    BOOL WINAPI BridgeCloseHandle(HANDLE h) { if (h != largeHandle) return FALSE; ++closed; return TRUE; }
    BOOL WINAPI BridgeSetFilePointerEx(HANDLE h, LARGE_INTEGER d, PLARGE_INTEGER out, DWORD method)
    {
        if (h != largeHandle || method != FILE_CURRENT) return FALSE;
        position += d.QuadPart;
        out->QuadPart = position;
        return TRUE;
    }
    BOOL WINAPI BridgeGetFileSizeEx(HANDLE, PLARGE_INTEGER size) { size->QuadPart = 0x1ffffffffll; return TRUE; }
    BOOL WINAPI BridgeReadFile(HANDLE h, LPVOID buffer, DWORD n, LPDWORD done, LPOVERLAPPED)
    {
        ++reads;
        if (h != largeHandle || n != 4) return FALSE;
        memcpy(buffer, "test", 4);
        *done = 4;
        return TRUE;
    }
    DWORD WINAPI BridgeGetFileType(HANDLE) { return FILE_TYPE_DISK; }
    DWORD WINAPI BridgeGetTempPathW(DWORD, LPWSTR) { return 0; }
    BOOL WINAPI BridgeDeleteFileW(LPCWSTR) { return FALSE; }
    DWORD WINAPI BridgeGetFileAttributesW(LPCWSTR) { return MAXDWORD; }
    BOOL WINAPI BridgeFlushFileBuffers(HANDLE) { return FALSE; }
    BOOL WINAPI BridgeSetEndOfFile(HANDLE) { return FALSE; }
    BOOL WINAPI BridgeGetConsoleMode(HANDLE, LPDWORD) { return FALSE; }
    BOOL WINAPI BridgeWriteFile(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) { return FALSE; }
    BOOL WINAPI BridgeWriteConsoleW(HANDLE, LPCVOID, DWORD, LPDWORD, LPVOID) { return FALSE; }
    BOOL WINAPI BridgeWriteConsoleA(HANDLE, LPCVOID, DWORD, LPDWORD, LPVOID) { return FALSE; }
    BOOL WINAPI BridgeReadConsoleW(HANDLE, LPVOID, DWORD, LPDWORD, LPVOID) { return FALSE; }
    BOOL WINAPI BridgeReadConsoleA(HANDLE, LPVOID, DWORD, LPDWORD, LPVOID) { return FALSE; }
}}

static bool CheckFiles()
{
    using namespace Win32Bridge::Bridge;
    using namespace Win32Bridge::Bridge::I386;
    closed = reads = 0;
    position = 0;
    auto cpu = std::make_unique<x86_context>();
    BYTE memory[8192]{};
    cpu->mem.base = memory;
    cpu->mem.map[0] = 2;
    memcpy(memory + 4096, L"test", 10);
    {
        Files files;
        auto call = [&](const wchar_t* name, DWORD h, DWORD b = 0, DWORD c = 0, DWORD d = 0, DWORD e = 0) {
            DWORD a[8] = {0, h, b, c, d, e};
            return FileCall(cpu.get(), files, name, a, 4200);
        };
        auto get = [&](DWORD addr) { return x86_mem_read32(cpu.get(), addr); };
        if (call(L"CreateFileW", 8191) != MAXDWORD || get(4200) != ERROR_NOACCESS) return false;
        DWORD h = call(L"CreateFileW", 4096);
        if (!h || h == MAXDWORD || files.Lookup(h) != largeHandle) return false;
        if (!call(L"SetFilePointerEx", h, 3, 2, 4300, FILE_CURRENT) || get(4300) != 3 || get(4304) != 2) return false;
        if (call(L"SetFilePointer", h, MAXDWORD, 0, FILE_CURRENT) != 2 || position != 0x200000002ll) return false;
        if (call(L"GetFileSize", h, 4300) != MAXDWORD || get(4300) != 1 || get(4200)) return false;
        if (call(L"ReadFile", h, 8190, 4, 4300) || reads || get(4200) != ERROR_NOACCESS) return false;
        if (!call(L"ReadFile", h, 8188, 4, 4300) || reads != 1 || get(4300) != 4 || memcmp(memory + 8188, "test", 4)) return false;
        if (!call(L"CloseHandle", h) || call(L"CloseHandle", h) || get(4200) != ERROR_INVALID_HANDLE) return false;
        if (call(L"CreateFileW", 4096) == h || !call(L"GetStdHandle", STD_OUTPUT_HANDLE)) return false;
    }
    return closed == 2;
}
