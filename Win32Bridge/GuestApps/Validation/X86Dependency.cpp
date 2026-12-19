#include <windows.h>

static HMODULE instance;
static DWORD process;

extern "C" BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        instance = module;
        process = GetCurrentProcessId();
        return instance && process;
    }
    if (reason == DLL_PROCESS_DETACH) instance = nullptr;
    return TRUE;
}

extern "C" HMODULE __cdecl ProbeIdentity() { return instance; }
extern "C" DWORD __cdecl ProbeNumber() { return process; }
