// Build glue for dll/win32/winmm/mmio.c. All kernel imports are guest imports.
// The HFILE values exposed by MMIOINFO are 32-bit. GuestStorage allocates
// tokens below 0x40000000 and native Win32 kernel handles fit in LONG.
#pragma once
#define _WINMM_
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
typedef const char* HPCSTR;
#define TRACE(...) ((void)0)
#define WARN(...) ((void)0)
#define ERR(...) ((void)0)
#define FIXME(...) ((void)0)
#define ARRAY_SIZE(a) ARRAYSIZE(a)
#define RtlUpperChar(c) ((char)toupper((unsigned char)(c)))

static CRITICAL_SECTION WINMM_cs;

static LONG ReadLegacy(HFILE file, void* data, LONG count)
{
    DWORD read = 0;
    return count >= 0 && ReadFile(LongToHandle(file), data, count, &read, NULL) ? (LONG)read : -1;
}

static LONG WriteLegacy(HFILE file, const void* data, LONG count)
{
    DWORD written = 0;
    if (!count) return SetEndOfFile(LongToHandle(file)) ? 0 : -1;
    return count > 0 && WriteFile(LongToHandle(file), data, count, &written, NULL) ? (LONG)written : -1;
}

#define _lread ReadLegacy
#define _hwrite WriteLegacy
#define _lclose(file) CloseHandle(LongToHandle(file))
#define _llseek(file,offset,origin) ((LONG)SetFilePointer(LongToHandle(file),offset,NULL,origin))

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void* reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        InitializeCriticalSection(&WINMM_cs);
        DisableThreadLibraryCalls(instance);
    }
    else if (reason == DLL_PROCESS_DETACH)
        DeleteCriticalSection(&WINMM_cs);
    return TRUE;
}
