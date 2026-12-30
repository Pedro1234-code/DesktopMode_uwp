// The test has no CRT startup of its own. Only the selected guest image
// supplies the CRT imports, including the FILE used to verify disk I/O.
#include <windows.h>
#ifdef TEST_V6_IMPORT
#include <commctrl.h>
#endif
#ifdef TEST_UCRT
#define CRT_NAME L"ucrtbase.dll"
#define LOG_NAME L"LiberNTUcrt.log"
#else
#define CRT_NAME L"msvcrt.dll"
#define LOG_NAME L"LiberNTMsvcrt.log"
#endif

static HANDLE report;
static int check(int condition, const char* label, DWORD size)
{
    DWORD written;
    const char* status = condition ? " PASS " : " FAIL ";
    if (!WriteFile(report, status, 6, &written, NULL) || written != 6 ||
        !WriteFile(report, label, size, &written, NULL) || written != size) return 0;
    return condition;
}
#define TEST(expr, name) if (!check((expr), name "\r\n", sizeof(name "\r\n")-1)) return __LINE__

int WINAPI Probe(void)
{
    CreateDirectoryW(L"C:\\Windows\\test_apps\\logs", NULL);
    report = CreateFileW(L"C:\\Windows\\test_apps\\logs\\" LOG_NAME, GENERIC_WRITE, FILE_SHARE_READ,
        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (report == INVALID_HANDLE_VALUE) return 1;
#ifdef TEST_V6_IMPORT
    HMODULE controls = LoadLibraryW(L"comctl32.dll");
    TEST(controls && GetProcAddress(controls, "TaskDialogIndirect") == (FARPROC)&TaskDialogIndirect &&
        GetProcAddress(controls, "InitCommonControlsEx") == (FARPROC)&InitCommonControlsEx,
        "Whole controls family fallback");
#endif
    HMODULE mod = GetModuleHandleW(CRT_NAME), owner = NULL;
    HMODULE qualified = LoadLibraryW(L"C:\\Windows\\System32\\" CRT_NAME);
    TEST(mod && mod == qualified && GetModuleHandleW(L"C:\\Windows\\System32\\" CRT_NAME) == mod &&
        FreeLibrary(qualified), "Qualified System32 identity");
#ifdef TEST_INTERNAL
    TEST(GetProcAddress(mod, "iswctype") == (FARPROC)&iswctype &&
        iswctype(L'9', 4) && !iswctype(L'X', 4), "Internal CRT fallback");
    CloseHandle(report);
    return 0;
#endif
    TEST(mod && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&iswctype, &owner) && owner == mod &&
        GetProcAddress(mod, "iswctype") == (FARPROC)&iswctype, "Static and dynamic CRT ownership");
#ifdef TEST_UCRT
    HMODULE alias = LoadLibraryW(L"api-ms-win-crt-string-l1-1-0.dll");
    TEST(alias == mod && FreeLibrary(alias), "CRT API set identity");
#endif
    TEST(iswctype(L'9', 4) && !iswctype(L'X', 4), "Unicode digit classification");
    typedef void* (__cdecl *Alloc)(size_t);
    typedef void (__cdecl *Free)(void*);
    typedef int* (__cdecl *Errno)(void);
    Alloc alloc = (Alloc)GetProcAddress(mod, "malloc");
    Free release = (Free)GetProcAddress(mod, "free");
    Errno getError = (Errno)GetProcAddress(mod, "_errno");
    TEST(alloc && release && getError && getError(), "CRT exports and errno");
    volatile unsigned char* p = (unsigned char*)alloc(128);
    TEST(p != NULL, "Heap allocation");
    p[127] = 42;
    TEST(p[127] == 42, "Heap write and read");
    release((void*)p);
    typedef void* (__cdecl *Open)(const wchar_t*, const wchar_t*);
    typedef size_t (__cdecl *Write)(const void*, size_t, size_t, void*);
    typedef int (__cdecl *Close)(void*);
    Open openFile = (Open)GetProcAddress(mod, "_wfopen");
    Write writeFile = (Write)GetProcAddress(mod, "fwrite");
    Close closeFile = (Close)GetProcAddress(mod, "fclose");
    TEST(openFile && writeFile && closeFile, "File exports");
    wchar_t path[MAX_PATH];
    DWORD length = GetTempPathW(MAX_PATH, path);
    wchar_t temp[MAX_PATH];
    TEST(length && length < MAX_PATH && GetTempFileNameW(path, L"crt", 0, temp), "Guest file name");
    void* stream = openFile(temp, L"wb");
    TEST(stream != NULL, "CRT open");
    size_t count = writeFile("test", 1, 4, stream);
    TEST(closeFile(stream) == 0 && count == 4, "CRT write and close");
    HANDLE file = CreateFileW(temp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD value = 0, bytes = 0;
    TEST(file != INVALID_HANDLE_VALUE && ReadFile(file, &value, 4, &bytes, NULL) &&
        bytes == 4 && value == 0x74736574 && CloseHandle(file) && DeleteFileW(temp),
        "Win32 reads bytes from CRT file");
    CloseHandle(report);
    return 0;
}
