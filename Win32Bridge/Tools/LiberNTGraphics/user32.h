#pragma once
#define _USER32_
#include "services.h"
#define WINE_DEFAULT_DEBUG_CHANNEL(channel)
#define ERR(...) ((void)0)
#define DFCS_MENUARROWUP 0x0008
#define DFCS_MENUARROWDOWN 0x0010
HBRUSH UserGetGrayBrush(void);
