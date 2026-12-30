#define BRIDGE_USER_ALIASES
#include "user32.h"

// Construct the shared checkerboard lazily. Each mapped copy has its own
// handles, all of which belong to the same guest GDI session.
static void* volatile gray;

HBRUSH UserGetGrayBrush(void)
{
    HBRUSH current = InterlockedCompareExchangePointer(&gray, NULL, NULL);
    if (current) return current;
    const WORD bits[] = {0xaaaa,0x5555,0xaaaa,0x5555,0xaaaa,0x5555,0xaaaa,0x5555};
    HBITMAP image = CreateBitmap(8, 8, 1, 1, bits);
    if (!image) return NULL;
    HBRUSH brush = CreatePatternBrush(image);
    DeleteObject(image);
    if (!brush) return NULL;
    current = InterlockedCompareExchangePointer(&gray, brush, NULL);
    if (current) DeleteObject(brush);
    return current ? current : brush;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void* reserved)
{
    if (reason == DLL_PROCESS_DETACH && !reserved && gray) DeleteObject(gray);
    return TRUE;
}
