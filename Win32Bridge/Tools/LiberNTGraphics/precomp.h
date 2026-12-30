#pragma once
#define _GDI32_
#include "services.h"
#include <string.h>

// The Bridge tracks DC types by handle, without the LiberNT packed handle
// layout. Reject metafile DCs until the recording protocol can be preserved.
#define GDI_HANDLE_GET_TYPE(hdc) GetObjectType(hdc)
#define GDI_OBJECT_TYPE_METADC OBJ_METADC
static HDC GdiConvertAndCheckDC(HDC dc)
{
    DWORD type = GetObjectType(dc);
    if (type == OBJ_DC || type == OBJ_MEMDC) return dc;
    SetLastError(type ? ERROR_NOT_SUPPORTED : ERROR_INVALID_HANDLE);
    return NULL;
}
#define HANDLE_METADC0P(type, name, failure, dc) do { if (!GdiConvertAndCheckDC(dc)) return failure; } while (0)
#define HANDLE_METADC(type, name, failure, dc, ...) HANDLE_METADC0P(type, name, failure, dc)
#define HANDLE_EMETAFDC HANDLE_METADC
static DWORD BridgeFloatBits(float value)
{
    DWORD bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}
#define RCAST(type, value) BridgeFloatBits(value)
