#pragma once
#include <windows.h>
#include <string_view>
#include "Bridge/ApiSet.h"
#include "Tiramisu/x86_cpu.h"

namespace Win32Bridge { namespace Bridge { namespace I386 {
    constexpr DWORD TrapBase = 0xf0000000u;
    constexpr DWORD Kernel32Token = 0x7f000000u;
    constexpr DWORD KernelBaseToken = 0x7f010000u;
    constexpr DWORD MsvcrtToken = 0x7f020000u;
    constexpr DWORD UcrtToken = 0x7f030000u;
    constexpr DWORD UserToken = 0x7f050000u;
    constexpr DWORD GdiToken = 0x7f060000u;
    constexpr DWORD AdvapiToken = 0x7f090000u, ControlsToken = 0x7f0a0000u;
    constexpr DWORD OleToken = 0x7f0b0000u, ShellToken = 0x7f0c0000u;
    constexpr DWORD ComMethod = 0x7f0f0000u;
    constexpr DWORD UcrtOffset = 0x10000u;
    // Fixed guest addresses allow the IAT to bind CRT data before RunX86.
    constexpr DWORD CrtDataBase = 0x71032100u;
    constexpr DWORD StreamBase = 0x71033000u;
    constexpr DWORD StreamSize = 32, StreamCount = 512;
    enum CrtField : DWORD { ArgCount, ArgVector, WideArgVector, EnvironmentVector, WideEnvironmentVector,
        CommandPtr, WideCommandPtr, ProgramPtr, WideProgramPtr, FileMode, CommitMode, AppType };
    inline constexpr const wchar_t* CrtVariables[] = {
        L"__argc", L"__argv", L"__wargv", L"_environ", L"_wenviron", L"_acmdln",
        L"_wcmdln", L"_pgmptr", L"_wpgmptr", L"_fmode", L"_commode"
    };
    inline DWORD CrtAddress(bool ucrt, DWORD field)
    {
        return CrtDataBase + (ucrt ? 64 : 0) + 4 * field;
    }
    constexpr short WindowHandle = -1000, DcHandle = -1001;
    constexpr short OptionalWindowHandle = -1002, OptionalDcHandle = -1003;
    constexpr short ObjectHandle = -1004;
    constexpr unsigned MaxArguments = 12;
    enum class TextOp { Other, FindChar, FindString, Length, Compare, Copy, Append, Parse, Format };
    namespace TextFlags
    {
        constexpr unsigned Wide = 1, Reverse = 2, Secure = 4, Limited = 8,
            Unsigned = 16, LongLong = 32, Decimal = 64;
    }
    struct Entry
    {
        const wchar_t* name;
        unsigned words;
        bool crt = false;
        DWORD module = Kernel32Token;
        bool generated = false;
        short returnKind = 0;
        unsigned short optionalOutputs = 0;
        short layout[MaxArguments]{};
        TextOp text = TextOp::Other;
        unsigned textFlags = 0;
        bool io = false;
        bool desktop = false;
        bool CallerPops() const { return crt || (module == UserToken && !wcsncmp(name, L"wsprintf", 8)); }
        unsigned PopBytes() const { return 4 * (1 + (CallerPops() ? 0 : words)); }
    };
    constexpr Entry DesktopEntry(const wchar_t* name, unsigned words, DWORD module)
    {
        Entry e{name,words,false,module};
        e.desktop=true;
        return e;
    }
    inline constexpr Entry entries[] = {
        {L"ExitProcess",1}, {L"GetCurrentProcessId",0}, {L"GetCurrentThreadId",0},
        {L"TerminateProcess",2}, {L"SetUnhandledExceptionFilter",1},
        {L"UnhandledExceptionFilter",1}, {L"RaiseException",4}, {L"HeapSetInformation",4},
        {L"LocalAlloc",2}, {L"LocalFree",1}, {L"LocalSize",1},
        {L"FormatMessageA",7}, {L"FormatMessageW",7},
        {L"GetTickCount",0}, {L"GetTickCount64",0}, {L"GetLastError",0}, {L"SetLastError",1},
        {L"GetStdHandle",1}, {L"WriteFile",5}, {L"WriteConsoleW",5}, {L"WriteConsoleA",5},
        {L"GetConsoleMode",2}, {L"GetCommandLineW",0}, {L"GetCommandLineA",0},
        {L"GetACP",0}, {L"GetOEMCP",0}, {L"GetConsoleCP",0}, {L"GetConsoleOutputCP",0},
        {L"Sleep",1}, {L"GetCurrentProcess",0}, {L"GetCurrentThread",0},
        {L"TlsAlloc",0}, {L"TlsGetValue",1}, {L"TlsSetValue",2}, {L"TlsFree",1},
        {L"GetModuleHandleA",1}, {L"GetModuleHandleW",1}, {L"GetProcAddress",2},
        {L"LoadLibraryA",1}, {L"LoadLibraryW",1}, {L"FreeLibrary",1},
        {L"LoadLibraryExA",3}, {L"LoadLibraryExW",3},
        {L"GetProcessHeap",0}, {L"HeapAlloc",3}, {L"HeapReAlloc",4}, {L"HeapSize",3},
        {L"HeapFree",3}, {L"HeapValidate",3},
        {L"CreateFileW",7}, {L"CreateFileA",7}, {L"CloseHandle",1}, {L"ReadFile",5},
        {L"GetFileSizeEx",2}, {L"GetFileSize",2}, {L"SetFilePointerEx",5}, {L"SetFilePointer",4},
        {L"SetEndOfFile",1}, {L"FlushFileBuffers",1}, {L"GetTempPathW",2},
        {L"DeleteFileW",1}, {L"GetFileAttributesW",1}, {L"ReadConsoleA",5}, {L"ReadConsoleW",5},
        {L"GetFileType",1},
        {L"FindResourceA",3}, {L"FindResourceW",3}, {L"FindResourceExA",4}, {L"FindResourceExW",4},
        {L"SizeofResource",2}, {L"LoadResource",2}, {L"LockResource",1}, {L"FreeResource",1},
        {L"LoadStringW",4,false,UserToken}, {L"LoadStringA",4,false,UserToken},
        {L"MultiByteToWideChar",6}, {L"WideCharToMultiByte",8},
        {L"RegisterClassA",1,false,UserToken}, {L"RegisterClassExA",1,false,UserToken},
        {L"CreateWindowExA",12,false,UserToken}, {L"DefWindowProcA",4,false,UserToken},
        {L"GetMessageA",4,false,UserToken}, {L"PeekMessageA",5,false,UserToken},
        {L"DispatchMessageA",1,false,UserToken}, {L"PostMessageA",4,false,UserToken},
        {L"SendMessageA",4,false,UserToken}, {L"SendMessageW",4,false,UserToken},
        {L"SendDlgItemMessageA",5,false,UserToken}, {L"SendDlgItemMessageW",5,false,UserToken},
        {L"GetDlgItemTextA",4,false,UserToken}, {L"GetDlgItemTextW",4,false,UserToken},
        {L"SetDlgItemTextA",3,false,UserToken}, {L"SetDlgItemTextW",3,false,UserToken},
        {L"SetWindowTextA",2,false,UserToken}, {L"GetWindowTextA",3,false,UserToken},
        {L"GetWindowTextLengthA",1,false,UserToken}, {L"MessageBoxA",4,false,UserToken},
        {L"LoadCursorA",2,false,UserToken}, {L"LoadIconA",2,false,UserToken},
        {L"DeleteDC",1,false,GdiToken},
        {L"TextOutA",5,false,GdiToken},
        {L"RegisterClassW",1,false,UserToken}, {L"RegisterClassExW",1,false,UserToken},
        {L"CreateWindowExW",12,false,UserToken}, {L"DefWindowProcW",4,false,UserToken},
        {L"DestroyWindow",1,false,UserToken}, {L"ShowWindow",2,false,UserToken},
        {L"GetMessageW",4,false,UserToken}, {L"PeekMessageW",5,false,UserToken},
        {L"PostQuitMessage",1,false,UserToken}, {L"TranslateMessage",1,false,UserToken},
        {L"DispatchMessageW",1,false,UserToken}, {L"PostMessageW",4,false,UserToken},
        {L"UpdateWindow",1,false,UserToken}, {L"InvalidateRect",3,false,UserToken},
        {L"BeginPaint",2,false,UserToken}, {L"EndPaint",2,false,UserToken},
        {L"GetClientRect",2,false,UserToken}, {L"GetWindowRect",2,false,UserToken},
        {L"FillRect",3,false,UserToken}, {L"SetWindowTextW",2,false,UserToken},
        {L"GetWindowTextW",3,false,UserToken}, {L"GetWindowTextLengthW",1,false,UserToken},
        {L"MoveWindow",6,false,UserToken},
        {L"GetDC",1,false,UserToken}, {L"ReleaseDC",2,false,UserToken},
        {L"IsWindow",1,false,UserToken}, {L"MessageBoxW",4,false,UserToken},
        {L"GetSysColor",1,false,UserToken}, {L"GetSysColorBrush",1,false,UserToken},
        {L"LoadCursorW",2,false,UserToken}, {L"LoadIconW",2,false,UserToken},
        {L"TextOutW",5,false,GdiToken}, {L"SetBkMode",2,false,GdiToken},
        {L"SetTextColor",2,false,GdiToken}, {L"SetBkColor",2,false,GdiToken},
        {L"GetStockObject",1,false,GdiToken}, {L"CreateSolidBrush",1,false,GdiToken},
        {L"DeleteObject",1,false,GdiToken}, {L"SelectObject",2,false,GdiToken},
        {L"Rectangle",5,false,GdiToken}, {L"Ellipse",5,false,GdiToken},
        {L"malloc",1,true}, {L"free",1,true}, {L"calloc",2,true}, {L"realloc",2,true},
        {L"_msize",1,true}, {L"_errno",0,true}, {L"memset",3,true}, {L"memcpy",3,true},
        {L"_initterm",2,true}, {L"_initterm_e",2,true},
        {L"_controlfp",2,true}, {L"_controlfp_s",3,true}, {L"_control87",2,true},
        {L"__control87_2",4,true}, {L"_set_controlfp",2,true},
        {L"_statusfp",0,true}, {L"_statusfp2",2,true}, {L"_clearfp",0,true},
        {L"_fpreset",0,true}, {L"fpreset",0,true},
        {L"_amsg_exit",1,true}, {L"?terminate@@YAXXZ",0,true}, {L"abort",0,true},
        {L"__getmainargs",5,true}, {L"__wgetmainargs",5,true},
        {L"_configure_narrow_argv",1,true}, {L"_configure_wide_argv",1,true},
        {L"_initialize_narrow_environment",0,true}, {L"_initialize_wide_environment",0,true},
        {L"_get_initial_narrow_environment",0,true}, {L"_get_initial_wide_environment",0,true},
        {L"_get_narrow_winmain_command_line",0,true}, {L"_get_wide_winmain_command_line",0,true},
        {L"__p___argc",0,true}, {L"__p___argv",0,true}, {L"__p___wargv",0,true},
        {L"__p__environ",0,true}, {L"__p__wenviron",0,true}, {L"__p__acmdln",0,true},
        {L"__p__wcmdln",0,true}, {L"__p__pgmptr",0,true}, {L"__p__wpgmptr",0,true},
        {L"__p__fmode",0,true}, {L"__p__commode",0,true},
        {L"_get_pgmptr",1,true}, {L"_get_wpgmptr",1,true},
        {L"_get_fmode",1,true}, {L"_set_fmode",1,true},
        {L"_set_app_type",1,true}, {L"__set_app_type",1,true}, {L"_query_app_type",0,true},
        {L"atexit",1,true}, {L"_onexit",1,true}, {L"at_quick_exit",1,true},
        {L"_crt_atexit",1,true}, {L"_crt_at_quick_exit",1,true},
        {L"_initialize_onexit_table",1,true}, {L"_register_onexit_function",2,true},
        {L"_execute_onexit_table",1,true}, {L"_cexit",0,true}, {L"_c_exit",0,true},
        {L"exit",1,true}, {L"_exit",1,true}, {L"_Exit",1,true}, {L"quick_exit",1,true},
        {L"memmove",3,true}, {L"memcmp",3,true}, {L"memchr",3,true},
        {L"strlen",1,true}, {L"wcslen",1,true}, {L"strcmp",2,true}, {L"wcscmp",2,true},
        {L"strncmp",3,true}, {L"wcsncmp",3,true},
#define X86_TEXT(label, words, op, flags) {label, words, true, Kernel32Token, false, 0, 0, {}, TextOp::op, flags},
        X86_TEXT(L"strchr", 2, FindChar, 0)
        X86_TEXT(L"strrchr", 2, FindChar, TextFlags::Reverse)
        X86_TEXT(L"strstr", 2, FindString, 0)
        X86_TEXT(L"strnlen", 2, Length, 0)
        X86_TEXT(L"strnlen_s", 2, Length, TextFlags::Secure)
        X86_TEXT(L"_stricmp", 2, Compare, 0)
        X86_TEXT(L"strcpy", 2, Copy, 0)
        X86_TEXT(L"strcpy_s", 3, Copy, TextFlags::Secure)
        X86_TEXT(L"strcat", 2, Append, 0)
        X86_TEXT(L"strcat_s", 3, Append, TextFlags::Secure)
        X86_TEXT(L"_strnicmp", 3, Compare, TextFlags::Limited)
        X86_TEXT(L"strncpy", 3, Copy, TextFlags::Limited)
        X86_TEXT(L"strncpy_s", 4, Copy, TextFlags::Limited | TextFlags::Secure)
        X86_TEXT(L"strncat", 3, Append, TextFlags::Limited)
        X86_TEXT(L"strncat_s", 4, Append, TextFlags::Limited | TextFlags::Secure)
        X86_TEXT(L"strtol", 3, Parse, 0)
        X86_TEXT(L"strtoul", 3, Parse, TextFlags::Unsigned)
        X86_TEXT(L"strtoll", 3, Parse, TextFlags::LongLong)
        X86_TEXT(L"_strtoi64", 3, Parse, TextFlags::LongLong)
        X86_TEXT(L"strtoull", 3, Parse, TextFlags::LongLong | TextFlags::Unsigned)
        X86_TEXT(L"_strtoui64", 3, Parse, TextFlags::LongLong | TextFlags::Unsigned)
        X86_TEXT(L"atoi", 1, Parse, TextFlags::Decimal)
        X86_TEXT(L"atol", 1, Parse, TextFlags::Decimal)
        X86_TEXT(L"atoll", 1, Parse, TextFlags::Decimal | TextFlags::LongLong)
        X86_TEXT(L"_atoi64", 1, Parse, TextFlags::Decimal | TextFlags::LongLong)
        X86_TEXT(L"_itoa", 3, Format, 0)
        X86_TEXT(L"_itoa_s", 4, Format, TextFlags::Secure)
        X86_TEXT(L"_ltoa", 3, Format, 0)
        X86_TEXT(L"_ltoa_s", 4, Format, TextFlags::Secure)
        X86_TEXT(L"_ultoa", 3, Format, TextFlags::Unsigned)
        X86_TEXT(L"_ultoa_s", 4, Format, TextFlags::Unsigned | TextFlags::Secure)
        X86_TEXT(L"_i64toa", 4, Format, TextFlags::LongLong)
        X86_TEXT(L"_i64toa_s", 5, Format, TextFlags::LongLong | TextFlags::Secure)
        X86_TEXT(L"_ui64toa", 4, Format, TextFlags::Unsigned | TextFlags::LongLong)
        X86_TEXT(L"_ui64toa_s", 5, Format, TextFlags::Unsigned | TextFlags::LongLong | TextFlags::Secure)
        X86_TEXT(L"wcschr", 2, FindChar, TextFlags::Wide)
        X86_TEXT(L"wcsrchr", 2, FindChar, TextFlags::Wide | TextFlags::Reverse)
        X86_TEXT(L"wcsstr", 2, FindString, TextFlags::Wide)
        X86_TEXT(L"wcsnlen", 2, Length, TextFlags::Wide)
        X86_TEXT(L"wcsnlen_s", 2, Length, TextFlags::Wide | TextFlags::Secure)
        X86_TEXT(L"_wcsicmp", 2, Compare, TextFlags::Wide)
        X86_TEXT(L"wcscpy", 2, Copy, TextFlags::Wide)
        X86_TEXT(L"wcscpy_s", 3, Copy, TextFlags::Wide | TextFlags::Secure)
        X86_TEXT(L"wcscat", 2, Append, TextFlags::Wide)
        X86_TEXT(L"wcscat_s", 3, Append, TextFlags::Wide | TextFlags::Secure)
        X86_TEXT(L"_wcsnicmp", 3, Compare, TextFlags::Wide | TextFlags::Limited)
        X86_TEXT(L"wcsncpy", 3, Copy, TextFlags::Wide | TextFlags::Limited)
        X86_TEXT(L"wcsncpy_s", 4, Copy, TextFlags::Wide | TextFlags::Limited | TextFlags::Secure)
        X86_TEXT(L"wcsncat", 3, Append, TextFlags::Wide | TextFlags::Limited)
        X86_TEXT(L"wcsncat_s", 4, Append, TextFlags::Wide | TextFlags::Limited | TextFlags::Secure)
        X86_TEXT(L"wcstol", 3, Parse, TextFlags::Wide)
        X86_TEXT(L"wcstoul", 3, Parse, TextFlags::Wide | TextFlags::Unsigned)
        X86_TEXT(L"wcstoll", 3, Parse, TextFlags::Wide | TextFlags::LongLong)
        X86_TEXT(L"_wcstoi64", 3, Parse, TextFlags::Wide | TextFlags::LongLong)
        X86_TEXT(L"wcstoull", 3, Parse, TextFlags::Wide | TextFlags::LongLong | TextFlags::Unsigned)
        X86_TEXT(L"_wcstoui64", 3, Parse, TextFlags::Wide | TextFlags::LongLong | TextFlags::Unsigned)
        X86_TEXT(L"_wtoi", 1, Parse, TextFlags::Wide | TextFlags::Decimal)
        X86_TEXT(L"_wtol", 1, Parse, TextFlags::Wide | TextFlags::Decimal)
        X86_TEXT(L"_wtoll", 1, Parse, TextFlags::Wide | TextFlags::Decimal | TextFlags::LongLong)
        X86_TEXT(L"_wtoi64", 1, Parse, TextFlags::Wide | TextFlags::Decimal | TextFlags::LongLong)
        X86_TEXT(L"_itow", 3, Format, TextFlags::Wide)
        X86_TEXT(L"_itow_s", 4, Format, TextFlags::Wide | TextFlags::Secure)
        X86_TEXT(L"_ltow", 3, Format, TextFlags::Wide)
        X86_TEXT(L"_ltow_s", 4, Format, TextFlags::Wide | TextFlags::Secure)
        X86_TEXT(L"_ultow", 3, Format, TextFlags::Wide | TextFlags::Unsigned)
        X86_TEXT(L"_ultow_s", 4, Format, TextFlags::Wide | TextFlags::Unsigned | TextFlags::Secure)
        X86_TEXT(L"_i64tow", 4, Format, TextFlags::Wide | TextFlags::LongLong)
        X86_TEXT(L"_i64tow_s", 5, Format, TextFlags::Wide | TextFlags::LongLong | TextFlags::Secure)
        X86_TEXT(L"_ui64tow", 4, Format, TextFlags::Wide | TextFlags::Unsigned | TextFlags::LongLong)
        X86_TEXT(L"_ui64tow_s", 5, Format, TextFlags::Wide | TextFlags::Unsigned | TextFlags::LongLong | TextFlags::Secure)
#undef X86_TEXT
#define X86_IO(label, words) {label, words, true, Kernel32Token, false, 0, 0, {}, TextOp::Other, 0, true},
        X86_IO(L"__iob_func", 0)
        X86_IO(L"getchar", 0)
        X86_IO(L"getwchar", 0)
        X86_IO(L"_flushall", 0)
        X86_IO(L"__acrt_iob_func", 1)
        X86_IO(L"_fileno", 1)
        X86_IO(L"fflush", 1)
        X86_IO(L"fclose", 1)
        X86_IO(L"feof", 1)
        X86_IO(L"ferror", 1)
        X86_IO(L"clearerr", 1)
        X86_IO(L"rewind", 1)
        X86_IO(L"ftell", 1)
        X86_IO(L"_ftelli64", 1)
        X86_IO(L"getc", 1)
        X86_IO(L"fgetc", 1)
        X86_IO(L"fgetwc", 1)
        X86_IO(L"getwc", 1)
        X86_IO(L"putchar", 1)
        X86_IO(L"putwchar", 1)
        X86_IO(L"puts", 1)
        X86_IO(L"_putws", 1)
        X86_IO(L"_isatty", 1)
        X86_IO(L"_close", 1)
        X86_IO(L"_commit", 1)
        X86_IO(L"_tell", 1)
        X86_IO(L"_telli64", 1)
        X86_IO(L"_filelength", 1)
        X86_IO(L"_filelengthi64", 1)
        X86_IO(L"_eof", 1)
        X86_IO(L"_dup", 1)
        X86_IO(L"_get_osfhandle", 1)
        X86_IO(L"fopen", 2)
        X86_IO(L"_wfopen", 2)
        X86_IO(L"_fdopen", 2)
        X86_IO(L"_wfdopen", 2)
        X86_IO(L"fputs", 2)
        X86_IO(L"fputws", 2)
        X86_IO(L"putc", 2)
        X86_IO(L"fputc", 2)
        X86_IO(L"putwc", 2)
        X86_IO(L"fputwc", 2)
        X86_IO(L"ungetc", 2)
        X86_IO(L"ungetwc", 2)
        X86_IO(L"fgetpos", 2)
        X86_IO(L"fsetpos", 2)
        X86_IO(L"_setmode", 2)
        X86_IO(L"_dup2", 2)
        X86_IO(L"fopen_s", 3)
        X86_IO(L"_wfopen_s", 3)
        X86_IO(L"fseek", 3)
        X86_IO(L"fgets", 3)
        X86_IO(L"fgetws", 3)
        X86_IO(L"_read", 3)
        X86_IO(L"_write", 3)
        X86_IO(L"_lseek", 3)
        X86_IO(L"fread", 4)
        X86_IO(L"fwrite", 4)
        X86_IO(L"_fseeki64", 4)
        X86_IO(L"_lseeki64", 4)
#undef X86_IO
#define X86_KERNEL(label, words, call, kind, optional, ...) {label, words, false, Kernel32Token, true, kind, optional, {__VA_ARGS__}},
#define X86_GDI(label, words, call, kind, optional, ...) {label, words, false, GdiToken, true, kind, optional, {__VA_ARGS__}},
#define X86_USER(label, words, call, kind, optional, ...) {label, words, false, UserToken, true, kind, optional, {__VA_ARGS__}},
#include "GeneratedScalarAdapters.inl"
#undef X86_GDI
#undef X86_USER
#undef X86_KERNEL
        // Extended desktop ABI, dispatched through Desktop::Call.
        DesktopEntry(L"CopyFileW",3,Kernel32Token),
        DesktopEntry(L"CreateDirectoryW",2,Kernel32Token),
        DesktopEntry(L"CreateProcessW",10,Kernel32Token),
        DesktopEntry(L"CreateThread",6,Kernel32Token),
        {L"ExitThread",1}, {L"GetExitCodeThread",2}, {L"ResumeThread",1},
        DesktopEntry(L"ExpandEnvironmentStringsW",3,Kernel32Token),
        DesktopEntry(L"FindClose",1,Kernel32Token),
        DesktopEntry(L"FindFirstFileW",2,Kernel32Token),
        DesktopEntry(L"FindNextFileW",2,Kernel32Token),
        DesktopEntry(L"GetDiskFreeSpaceW",5,Kernel32Token),
        DesktopEntry(L"GetExitCodeProcess",2,Kernel32Token),
        DesktopEntry(L"GetFullPathNameW",4,Kernel32Token),
        DesktopEntry(L"GetModuleFileNameW",3,Kernel32Token),
        DesktopEntry(L"GetPrivateProfileStringW",6,Kernel32Token),
        DesktopEntry(L"GetShortPathNameW",3,Kernel32Token),
        DesktopEntry(L"GetSystemDirectoryW",2,Kernel32Token),
        DesktopEntry(L"GetTempFileNameW",4,Kernel32Token),
        DesktopEntry(L"GetVersionExW",1,Kernel32Token),
        DesktopEntry(L"GetWindowsDirectoryW",2,Kernel32Token),
        DesktopEntry(L"GlobalAlloc",2,Kernel32Token),
        DesktopEntry(L"GlobalFree",1,Kernel32Token),
        DesktopEntry(L"GlobalLock",1,Kernel32Token),
        DesktopEntry(L"GlobalUnlock",1,Kernel32Token),
        DesktopEntry(L"MoveFileExW",3,Kernel32Token),
        DesktopEntry(L"MoveFileW",2,Kernel32Token),
        DesktopEntry(L"RemoveDirectoryW",1,Kernel32Token),
        DesktopEntry(L"SearchPathW",6,Kernel32Token),
        DesktopEntry(L"SetCurrentDirectoryW",1,Kernel32Token),
        DesktopEntry(L"SetEnvironmentVariableW",2,Kernel32Token),
        DesktopEntry(L"SetFileAttributesW",2,Kernel32Token),
        DesktopEntry(L"SetFileTime",4,Kernel32Token),
        DesktopEntry(L"WaitForSingleObject",2,Kernel32Token),
        DesktopEntry(L"WritePrivateProfileStringW",4,Kernel32Token),
        DesktopEntry(L"lstrcatW",2,Kernel32Token),
        DesktopEntry(L"lstrcmpW",2,Kernel32Token),
        DesktopEntry(L"lstrcmpiA",2,Kernel32Token),
        DesktopEntry(L"lstrcmpiW",2,Kernel32Token),
        DesktopEntry(L"lstrcpyA",2,Kernel32Token),
        DesktopEntry(L"lstrcpynW",3,Kernel32Token),
        DesktopEntry(L"lstrlenA",1,Kernel32Token),
        DesktopEntry(L"lstrlenW",1,Kernel32Token),
        DesktopEntry(L"AdjustTokenPrivileges",6,AdvapiToken),
        DesktopEntry(L"LookupPrivilegeValueW",3,AdvapiToken),
        DesktopEntry(L"OpenProcessToken",3,AdvapiToken),
        DesktopEntry(L"RegCloseKey",1,AdvapiToken),
        DesktopEntry(L"RegCreateKeyExW",9,AdvapiToken),
        DesktopEntry(L"RegDeleteKeyW",2,AdvapiToken),
        DesktopEntry(L"RegDeleteValueW",2,AdvapiToken),
        DesktopEntry(L"RegEnumKeyW",4,AdvapiToken),
        DesktopEntry(L"RegEnumValueW",8,AdvapiToken),
        DesktopEntry(L"RegOpenKeyExW",5,AdvapiToken),
        DesktopEntry(L"RegQueryValueExW",6,AdvapiToken),
        DesktopEntry(L"RegSetValueExW",6,AdvapiToken),
        DesktopEntry(L"ImageList_AddMasked",3,ControlsToken),
        DesktopEntry(L"ImageList_Create",5,ControlsToken),
        DesktopEntry(L"ImageList_Destroy",1,ControlsToken),
        DesktopEntry(L"InitCommonControls",0,ControlsToken),
        DesktopEntry(L"CreateBrushIndirect",1,GdiToken),
        DesktopEntry(L"CreateFontIndirectW",1,GdiToken),
        DesktopEntry(L"CoCreateInstance",5,OleToken),
        DesktopEntry(L"CoTaskMemFree",1,OleToken),
        DesktopEntry(L"IIDFromString",2,OleToken),
        DesktopEntry(L"OleInitialize",1,OleToken),
        DesktopEntry(L"OleUninitialize",0,OleToken),
        DesktopEntry(L"SHBrowseForFolderW",1,ShellToken),
        DesktopEntry(L"SHFileOperationW",1,ShellToken),
        DesktopEntry(L"SHGetFileInfoW",5,ShellToken),
        DesktopEntry(L"SHGetPathFromIDListW",2,ShellToken),
        DesktopEntry(L"ShellExecuteExW",1,ShellToken),
        DesktopEntry(L"AppendMenuW",4,UserToken),
        DesktopEntry(L"CallWindowProcW",5,UserToken),
        DesktopEntry(L"CharNextA",1,UserToken),
        DesktopEntry(L"CharNextW",1,UserToken),
        DesktopEntry(L"CharPrevW",2,UserToken),
        DesktopEntry(L"CloseClipboard",0,UserToken),
        DesktopEntry(L"CreateDialogParamW",5,UserToken),
        DesktopEntry(L"CreatePopupMenu",0,UserToken),
        DesktopEntry(L"DialogBoxParamW",5,UserToken),
        DesktopEntry(L"DrawTextW",5,UserToken),
        DesktopEntry(L"EmptyClipboard",0,UserToken),
        DesktopEntry(L"EnableMenuItem",3,UserToken),
        DesktopEntry(L"EndDialog",2,UserToken),
        DesktopEntry(L"ExitWindowsEx",2,UserToken),
        DesktopEntry(L"FindWindowExW",4,UserToken),
        DesktopEntry(L"GetClassInfoW",3,UserToken),
        DesktopEntry(L"GetSystemMenu",2,UserToken),
        DesktopEntry(L"GetWindowLongW",2,UserToken),
        DesktopEntry(L"LoadImageW",6,UserToken),
        DesktopEntry(L"MessageBoxIndirectW",1,UserToken),
        DesktopEntry(L"OpenClipboard",1,UserToken),
        DesktopEntry(L"SendMessageTimeoutW",7,UserToken),
        DesktopEntry(L"SetClassLongW",3,UserToken),
        DesktopEntry(L"SetClipboardData",2,UserToken),
        DesktopEntry(L"SetCursor",1,UserToken),
        DesktopEntry(L"SetTimer",4,UserToken),
        DesktopEntry(L"KillTimer",2,UserToken),
        DesktopEntry(L"SetWindowLongW",3,UserToken),
        DesktopEntry(L"SetWindowPos",7,UserToken),
        DesktopEntry(L"SystemParametersInfoW",4,UserToken),
        DesktopEntry(L"TrackPopupMenu",7,UserToken),
        DesktopEntry(L"wsprintfA",2,UserToken),
        DesktopEntry(L"wsprintfW",2,UserToken),
        // Internal i386 vtables. IUnknown, IShellLinkW, then IPersistFile.
        DesktopEntry(L"@0",3,ComMethod),
        DesktopEntry(L"@1",1,ComMethod),
        DesktopEntry(L"@2",1,ComMethod),
        DesktopEntry(L"@3",5,ComMethod),
        DesktopEntry(L"@4",2,ComMethod),
        DesktopEntry(L"@5",2,ComMethod),
        DesktopEntry(L"@6",3,ComMethod),
        DesktopEntry(L"@7",2,ComMethod),
        DesktopEntry(L"@8",3,ComMethod),
        DesktopEntry(L"@9",2,ComMethod),
        DesktopEntry(L"@10",3,ComMethod),
        DesktopEntry(L"@11",2,ComMethod),
        DesktopEntry(L"@12",2,ComMethod),
        DesktopEntry(L"@13",2,ComMethod),
        DesktopEntry(L"@14",2,ComMethod),
        DesktopEntry(L"@15",2,ComMethod),
        DesktopEntry(L"@16",4,ComMethod),
        DesktopEntry(L"@17",3,ComMethod),
        DesktopEntry(L"@18",3,ComMethod),
        DesktopEntry(L"@19",3,ComMethod),
        DesktopEntry(L"@20",2,ComMethod),
        DesktopEntry(L"@21",2,ComMethod),
        DesktopEntry(L"@22",1,ComMethod),
        DesktopEntry(L"@23",3,ComMethod),
        DesktopEntry(L"@24",3,ComMethod),
        DesktopEntry(L"@25",2,ComMethod),
        DesktopEntry(L"@26",2,ComMethod),
    };
    constexpr size_t FirstCom = ARRAYSIZE(entries) - 27;
    static_assert(sizeof(entries) / sizeof(Entry) * 4 <= UcrtOffset, "Overlapping x86 import ranges");

    struct CallFrame
    {
        DWORD args[MaxArguments + 1]{};
        bool ucrt = false;

        const Entry* Decode(x86_context* cpu)
        {
            auto& r = cpu->regs;
            if (r.eip < TrapBase || (r.eip & 3)) return nullptr;
            ucrt = r.eip >= TrapBase + UcrtOffset;
            const DWORD index = (r.eip - TrapBase - (ucrt ? UcrtOffset : 0)) / 4;
            if (index >= ARRAYSIZE(entries)) return nullptr;
            const auto& entry = entries[index];
            if ((ucrt && !entry.crt) || entry.words >= ARRAYSIZE(args)) return nullptr;
            const unsigned bytes = 4 * (1 + entry.words);
            if (!x86_span_mapped(cpu, r.esp, bytes)) return nullptr;
            memcpy(args, cpu->mem.base + r.esp, bytes);
            r.esp += entry.PopBytes();
            r.eip = args[0];
            return &entry;
        }
    };

    inline DWORD SystemModule(const std::wstring& requested)
    {
        if (requested.empty() || requested.find_first_of(L"\\/:") != std::wstring::npos) return 0;
        auto host = ApiSetHostLibrary(requested);
        if (host.find(L'.') == std::wstring::npos) host += L".dll";
        if (_wcsicmp(host.c_str(), L"kernel32.dll") == 0) return Kernel32Token;
        if (_wcsicmp(host.c_str(), L"kernelbase.dll") == 0) return KernelBaseToken;
        if (_wcsicmp(host.c_str(), L"msvcrt.dll") == 0) return MsvcrtToken;
        if (_wcsicmp(host.c_str(), L"ucrtbase.dll") == 0) return UcrtToken;
        if (_wcsicmp(host.c_str(), L"user32.dll") == 0) return UserToken;
        if (_wcsicmp(host.c_str(), L"gdi32.dll") == 0) return GdiToken;
        if (_wcsicmp(host.c_str(), L"advapi32.dll") == 0) return AdvapiToken;
        if (_wcsicmp(host.c_str(), L"comctl32.dll") == 0) return ControlsToken;
        if (_wcsicmp(host.c_str(), L"ole32.dll") == 0) return OleToken;
        if (_wcsicmp(host.c_str(), L"shell32.dll") == 0) return ShellToken;
        return 0;
    }

    inline DWORD Gate(DWORD module, const std::wstring& name)
    {
        const bool crt = module == MsvcrtToken || module == UcrtToken;
        if (module == MsvcrtToken && name == L"_iob") return StreamBase;
        if (crt)
            for (DWORD i = 0; i < ARRAYSIZE(CrtVariables); ++i)
                if (name == CrtVariables[i]) return CrtAddress(module == UcrtToken, i);
        if (module == KernelBaseToken) module = Kernel32Token;
        for (size_t i = 0; i < ARRAYSIZE(entries); ++i)
            if (entries[i].crt == crt && (crt || entries[i].module == module) && name == entries[i].name)
                return TrapBase + (module == UcrtToken ? UcrtOffset : 0) + static_cast<DWORD>(i * 4);
        return 0;
    }
} } }
