#define BRIDGE_SERVICES
#include "services.h"
#include <string.h>

BOOL WINAPI NtGdiAngleArc(HDC dc, int x, int y, DWORD radius, DWORD start, DWORD sweep)
{
    // The internal ABI transports the two floats as integer bit patterns.
    float a, b;
    memcpy(&a, &start, sizeof(a));
    memcpy(&b, &sweep, sizeof(b));
    return AngleArc(dc, x, y, radius, a, b);
}

BOOL WINAPI NtGdiArcInternal(UINT kind, HDC dc, int l, int t, int r, int b,
                            int x1, int y1, int x2, int y2)
{
    switch (kind)
    {
    case GdiTypeArc:   return Arc(dc, l,t,r,b, x1,y1,x2,y2);
    case GdiTypeArcTo: return ArcTo(dc, l,t,r,b, x1,y1,x2,y2);
    case GdiTypeChord: return Chord(dc, l,t,r,b, x1,y1,x2,y2);
    case GdiTypePie:   return Pie(dc, l,t,r,b, x1,y1,x2,y2);
    default: SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
    }
}
