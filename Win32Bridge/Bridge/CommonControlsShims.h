#pragma once

#include "Bridge/CompatibilityCatalog.h"
#include "Bridge\\GDI\\MiniGdi.h"

namespace Win32Bridge
{
namespace Bridge
{
    // comctl32 is not part of the UWP SDK.  These declarations mirror only
    // the pointer-shaped values that cross the guest ABI.
    struct GuestInitCommonControlsEx
    {
        DWORD dwSize;
        DWORD dwICC;
    };

    struct GuestDllVersionInfo
    {
        DWORD cbSize;
        DWORD dwMajorVersion;
        DWORD dwMinorVersion;
        DWORD dwBuildNumber;
        DWORD dwPlatformID;
    };

    using GuestImageList = HANDLE;

    // These tables emulate process-owned comctl32 state.  GuestRuntime calls
    // this at the emulated process boundary so callbacks and HWND keys from a
    // previous PE cannot be observed by the next one.
    void ResetGuestCommonControlState();
    void ForgetFailedProviderSubclasses(ULONG_PTR base, size_t size);
    void ForgetGuestWindowSubclasses(HWND window);
    bool GuestWindowThemeDisabled(HWND window);
    void ForgetGuestWindowTheme(HWND window);
    void ReleaseGuestProcessThemeHandles(DWORD processId);
    void WINAPI BridgeInitCommonControls();
    BOOL WINAPI BridgeInitCommonControlsEx(const GuestInitCommonControlsEx* controls);
    GuestImageList WINAPI BridgeImageListCreate(int width, int height, UINT flags, int initial, int grow);
    BOOL WINAPI BridgeImageListDestroy(GuestImageList imageList);
    int WINAPI BridgeImageListAddMasked(GuestImageList imageList, HBITMAP bitmap, COLORREF mask);
    int WINAPI BridgeImageListGetImageCount(GuestImageList imageList);
    int WINAPI BridgeImageListReplaceIcon(GuestImageList imageList, int index, HICON icon);
    BOOL WINAPI BridgeImageListRemove(GuestImageList imageList, int index);
    BOOL WINAPI BridgeImageListSetIconSize(GuestImageList imageList, int width, int height);
    BOOL WINAPI BridgeImageListGetIconSize(GuestImageList imageList, int* width, int* height);
    HICON WINAPI BridgeImageListGetIcon(GuestImageList imageList, int index, UINT flags);
    BOOL WINAPI BridgeImageListDraw(GuestImageList imageList, int index, HDC dc, int x, int y, UINT style);
    BOOL WINAPI BridgeImageListGetImageInfo(GuestImageList imageList, int index, void* information);
    bool CopyGuestImageListImage(GuestImageList imageList, int index, MiniGdi::Surface* destination);
    HWND WINAPI BridgeCreateToolbarEx(HWND parent, DWORD style, UINT identifier, int bitmapCount, HINSTANCE instance, UINT_PTR bitmapId, const void* buttons, int buttonCount, int buttonWidth, int buttonHeight, int bitmapWidth, int bitmapHeight, UINT structureSize);
    HWND WINAPI BridgeCreateStatusWindowW(LONG style, LPCWSTR text, HWND parent, UINT identifier);
    INT_PTR WINAPI BridgePropertySheetW(const void* header);
    INT_PTR WINAPI BridgePropertySheetA(const void* header);
    HRESULT WINAPI BridgeDllGetVersion(GuestDllVersionInfo* versionInfo);
    HANDLE WINAPI BridgeCreatePropertySheetPageW(const void* page);
    HANDLE WINAPI BridgeCreatePropertySheetPageA(const void* page);
    BOOL WINAPI BridgeDestroyPropertySheetPage(HANDLE page);
    struct GuestPropertyPageDescriptor;
    class GuestModuleLoader;
    bool TakeGuestPropertySheetPage(HANDLE page, GuestPropertyPageDescriptor* descriptor, bool consume = true);
    void ReleaseGuestPropertySheetPages(GuestModuleLoader* owner, bool notify = true);
    ImportResolution ResolveCommonControlsImport(const ImportedSymbol& symbol);
}
}
