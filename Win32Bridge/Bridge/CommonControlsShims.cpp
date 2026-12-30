#include "pch.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge/GuestModule.h"
#include "Bridge/CommonControlsShims.h"
#include "Bridge/ActivationContext.h"
#include "Bridge/GuestMetrics.h"
#include "Bridge/GuestWindow.h"
#include "Bridge/GDI/Gdi32Shims.h"
#include "Bridge/Kernel32Shims.h"
#include "Bridge/User32Shims.h"
#include "Bridge/DialogResources.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge\\GDI\\MiniGdi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

// Keep the private image-list backing store consistent with the other bridge
// shims: MiniGdi is nested under this namespace, while the backing store below
// itself remains translation-unit private.
using namespace Win32Bridge::Bridge;

namespace
{
    constexpr DWORD GuestExitException = 0xE0424242u;

    struct ThemeWindowState
    {
        HANDLE latest = nullptr;
        bool disabled = false;
    };

    struct GuestThemeHandle
    {
        HWND window;
        DWORD processId;
    };

    std::mutex g_guestThemesLock;
    std::unordered_map<HWND, ThemeWindowState> g_themeWindows;
    std::unordered_map<HANDLE, GuestThemeHandle> g_guestThemes;
    ULONG_PTR g_nextGuestTheme = static_cast<ULONG_PTR>(0x5742544875440001ull);

    bool ValidGuestTheme(HANDLE theme)
    {
        const auto processId = BridgeGetCurrentProcessId();
        std::lock_guard<std::mutex> lock(g_guestThemesLock);
        const auto entry = g_guestThemes.find(theme);
        return entry != g_guestThemes.end() && entry->second.processId == processId;
    }

    HANDLE WINAPI BridgeOpenThemeData(HWND window, LPCWSTR classes)
    {
        if (!classes || !*classes)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        const auto manager = CurrentGuestWindowManager();
        if (window && (!manager || !manager->IsGuestWindow(window)))
        {
            BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        if (!CurrentGuestUsesVisualStyles()) return nullptr;
        const auto processId = BridgeGetCurrentProcessId();
        try
        {
            std::lock_guard<std::mutex> lock(g_guestThemesLock);
            auto* state = window ? &g_themeWindows[window] : nullptr;
            if (state && state->disabled) return nullptr;
            const auto handle = reinterpret_cast<HANDLE>(g_nextGuestTheme++);
            g_guestThemes.emplace(handle, GuestThemeHandle{window, processId});
            if (state) state->latest = handle;
            return handle;
        }
        catch (const std::bad_alloc&) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    }

    HANDLE WINAPI BridgeOpenThemeDataEx(HWND window, LPCWSTR classes, DWORD flags)
    {
        if (flags)
        {
            BridgeSetLastError(ERROR_NOT_SUPPORTED);
            return nullptr;
        }
        return BridgeOpenThemeData(window, classes);
    }

    HRESULT WINAPI BridgeCloseThemeData(HANDLE theme)
    {
        const auto processId = BridgeGetCurrentProcessId();
        std::lock_guard<std::mutex> lock(g_guestThemesLock);
        const auto found = g_guestThemes.find(theme);
        if (found == g_guestThemes.end() || found->second.processId != processId) return E_HANDLE;
        const auto window = g_themeWindows.find(found->second.window);
        if (window != g_themeWindows.end() && window->second.latest == theme)
            window->second.latest = nullptr;
        g_guestThemes.erase(found);
        return S_OK;
    }

    HANDLE WINAPI BridgeGetWindowTheme(HWND window)
    {
        const auto processId = BridgeGetCurrentProcessId();
        std::lock_guard<std::mutex> lock(g_guestThemesLock);
        const auto state = g_themeWindows.find(window);
        if (state == g_themeWindows.end() || state->second.disabled) return nullptr;
        const auto theme = g_guestThemes.find(state->second.latest);
        return theme != g_guestThemes.end() && theme->second.processId == processId ? theme->first : nullptr;
    }

    BOOL WINAPI BridgeIsThemeActive() { return CurrentGuestUsesVisualStyles() ? TRUE : FALSE; }
    BOOL WINAPI BridgeIsAppThemed() { return BridgeIsThemeActive(); }
    BOOL WINAPI BridgeIsThemePartDefined(HANDLE theme, int part, int state)
    {
        // The current renderer has the generic, opaque background only.
        // A control should use its own fallback for part-specific artwork.
        return ValidGuestTheme(theme) && part == 0 && state == 0;
    }
    BOOL WINAPI BridgeIsThemeBackgroundPartiallyTransparent(HANDLE theme, int, int)
    {
        if (!ValidGuestTheme(theme)) BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    HRESULT WINAPI BridgeSetWindowTheme(HWND window, LPCWSTR subApp, LPCWSTR subIds)
    {
        const auto manager = CurrentGuestWindowManager();
        if (!manager || !manager->IsGuestWindow(window)) return E_HANDLE;
        try
        {
            std::lock_guard<std::mutex> lock(g_guestThemesLock);
            auto& state = g_themeWindows[window];
            state.disabled = (subApp && !*subApp) || (subIds && !*subIds);
            state.latest = nullptr;
        }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        BridgeSendMessageW(window, 0x031a /* WM_THEMECHANGED */, 0, 0);
        BridgeInvalidateRect(window, nullptr, TRUE);
        return S_OK;
    }

    HRESULT WINAPI BridgeDrawThemeBackground(
        HANDLE theme, HDC dc, int part, int state, const RECT* bounds, const RECT* clip)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!dc || !bounds) return E_INVALIDARG;
        // Custom/subclassed controls also call this API on memory DCs. Their
        // buffer is later blitted into the HWND, so the retained control
        // renderer cannot supply this background on their behalf. Use the
        // solid background exposed by GetThemeColor until theme-part artwork
        // is available; never claim success with an untouched black bitmap.
        RECT output = *bounds;
        if (clip)
        {
            output.left = (std::max)(output.left, clip->left);
            output.top = (std::max)(output.top, clip->top);
            output.right = (std::min)(output.right, clip->right);
            output.bottom = (std::min)(output.bottom, clip->bottom);
        }
        if (output.right <= output.left || output.bottom <= output.top) return S_OK;
        const HRESULT result = BridgeFillRect(dc, &output, BridgeGetSysColorBrush(15))
            ? S_OK : E_FAIL;
        RuntimeDiagnostics::RecordChanged(
            L"theme-background:" + std::to_wstring(reinterpret_cast<ULONG_PTR>(dc)),
            L"THEME BACKGROUND: theme=" + std::to_wstring(reinterpret_cast<ULONG_PTR>(theme)) +
            L" dc=" + std::to_wstring(reinterpret_cast<ULONG_PTR>(dc)) +
            L" part=" + std::to_wstring(part) + L" state=" + std::to_wstring(state) +
            L" rect=" + std::to_wstring(output.left) + L"," + std::to_wstring(output.top) +
            L"," + std::to_wstring(output.right) + L"," + std::to_wstring(output.bottom) +
            L" HRESULT=" + std::to_wstring(static_cast<unsigned long>(result)));
        return result;
    }

    HRESULT WINAPI BridgeGetThemeColor(HANDLE theme, int, int, int property, COLORREF* color)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!color) return E_POINTER;
        *color = property == 3803 /* TMT_TEXTCOLOR */ ? RGB(0, 0, 0) : RGB(240, 240, 240);
        return S_OK;
    }

    COLORREF WINAPI BridgeGetThemeSysColor(HANDLE, int color) { return BridgeGetSysColor(color); }
    HBRUSH WINAPI BridgeGetThemeSysColorBrush(HANDLE, int color) { return BridgeGetSysColorBrush(color); }

    struct GuestThemeBackgroundOptions
    {
        DWORD size;
        DWORD flags;
        RECT clip;
    };

    HRESULT WINAPI BridgeDrawThemeBackgroundEx(
        HANDLE theme, HDC dc, int part, int state, const RECT* bounds, const GuestThemeBackgroundOptions* options)
    {
        constexpr DWORD clipRect = 0x1;
        if (options && options->size != sizeof(*options)) return E_INVALIDARG;
        if (options && (options->flags & ~clipRect)) return E_NOTIMPL;
        return BridgeDrawThemeBackground(theme, dc, part, state, bounds,
            options && (options->flags & clipRect) ? &options->clip : nullptr);
    }

    HANDLE WINAPI BridgeBeginBufferedAnimation(
        HWND, HDC target, const RECT*, int, const void*, const void*, HDC* from, HDC* to)
    {
        if (from) *from = target;
        if (to) *to = target;
        return target ? reinterpret_cast<HANDLE>(target) : nullptr;
    }

    HRESULT WINAPI BridgeEndBufferedAnimation(HANDLE buffer, BOOL)
    {
        return buffer ? S_OK : E_INVALIDARG;
    }

    BOOL WINAPI BridgeBufferedPaintRenderAnimation(HWND, HDC) { return FALSE; }
    HRESULT WINAPI BridgeBufferedPaintStopAllAnimations(HWND) { return S_OK; }
    HRESULT WINAPI BridgeDrawThemeParentBackground(HWND window, HDC, RECT*)
    {
        return window ? S_OK : E_INVALIDARG;
    }
    HRESULT WINAPI BridgeDrawThemeTextEx(
        HANDLE theme, HDC dc, int, int, LPCWSTR text, int count,
        DWORD flags, LPRECT rect, const void*)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!dc || !text || !rect) return E_INVALIDARG;
        return BridgeDrawTextW(dc, const_cast<LPWSTR>(text), count, rect, flags & ~DT_MODIFYSTRING) ? S_OK : E_FAIL;
    }
    HRESULT WINAPI BridgeDrawThemeText(HANDLE theme, HDC dc, int part, int state, LPCWSTR text,
        int count, DWORD flags, DWORD extraFlags, const RECT* bounds)
    {
        if (!bounds) return E_INVALIDARG;
        if (extraFlags) return E_NOTIMPL;
        RECT output = *bounds;
        return BridgeDrawThemeTextEx(theme, dc, part, state, text, count, flags, &output, nullptr);
    }
    HRESULT WINAPI BridgeGetThemeTextExtent(HANDLE theme, HDC dc, int part, int state, LPCWSTR text,
        int count, DWORD flags, const RECT* bounds, RECT* output)
    {
        if (!output) return E_INVALIDARG;
        RECT measured = bounds ? *bounds : RECT{0, 0, 0xffff, 0xffff};
        const bool acquired = !dc;
        if (acquired) dc = BridgeGetDC(nullptr);
        if (!dc) return E_FAIL;
        const HRESULT result = BridgeDrawThemeTextEx(theme, dc, part, state, text, count,
            flags | DT_CALCRECT, &measured, nullptr);
        if (acquired) BridgeReleaseDC(nullptr, dc);
        if (SUCCEEDED(result)) *output = measured;
        return result;
    }
    HRESULT WINAPI BridgeEnableThemeDialogTexture(HWND window, DWORD)
    {
        return window ? S_OK : E_INVALIDARG;
    }
    HRESULT WINAPI BridgeGetThemeBackgroundContentRect(
        HANDLE theme, HDC, int, int, const RECT* bounding, RECT* content)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!bounding || !content) return E_INVALIDARG;
        *content = *bounding;
        return S_OK;
    }
    HRESULT WINAPI BridgeGetThemeFont(
        HANDLE theme, HDC, int, int, int, LOGFONTW* font)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!font) return E_INVALIDARG;
        ZeroMemory(font, sizeof(*font));
        font->lfHeight = -12;
        font->lfWeight = FW_NORMAL;
        wcscpy_s(font->lfFaceName, L"Segoe UI");
        return S_OK;
    }
    HRESULT WINAPI BridgeGetThemePartSize(
        HANDLE theme, HDC, int, int, const RECT* bounds, int, SIZE* size)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!size) return E_INVALIDARG;
        size->cx = bounds ? (std::max)(0L, bounds->right - bounds->left) : 16;
        size->cy = bounds ? (std::max)(0L, bounds->bottom - bounds->top) : 16;
        return S_OK;
    }
    HRESULT WINAPI BridgeGetThemeTransitionDuration(
        HANDLE theme, int, int, int, int, DWORD* duration)
    {
        if (!ValidGuestTheme(theme)) return E_HANDLE;
        if (!duration) return E_INVALIDARG;
        *duration = 0;
        return S_OK;
    }

    BOOL WINAPI BridgeMakeDragList(HWND list)
    {
        GuestWindowManager* manager = CurrentGuestWindowManager();
        return manager && manager->IsGuestWindow(list) ? TRUE : FALSE;
    }

    void WINAPI BridgeDrawInsert(HWND, HWND list, int)
    {
        if (GuestWindowManager* manager = CurrentGuestWindowManager())
            manager->InvalidateGuestRect(list, nullptr, FALSE, nullptr);
    }

    int WINAPI BridgeListBoxItemFromPoint(HWND list, POINT point, BOOL)
    {
        GuestWindowManager* manager = CurrentGuestWindowManager();
        if (!manager || !manager->IsGuestWindow(list)) return -1;
        RECT bounds{};
        if (!manager->GetGuestWindowRect(list, &bounds, nullptr)) return -1;
        const int x = point.x - bounds.left;
        const int y = point.y - bounds.top;
        const LRESULT hit = manager->SendGuestMessage(list, 0x01a9, 0,
            MAKELPARAM(static_cast<SHORT>(x), static_cast<SHORT>(y)), nullptr);
        return HIWORD(hit) ? -1 : static_cast<int>(LOWORD(hit));
    }
}

void WINAPI Win32Bridge::Bridge::BridgeInitCommonControls()
{
    // GuestWindowManager owns the controls implemented by the bridge; no host
    // DLL registration is necessary.  The call still succeeds as on Win32.
}

namespace
{
    struct GuestPropertySheetPageW final
    {
        DWORD size;
        DWORD flags;
        HINSTANCE instance;
        LPCWSTR templateName;
        HICON icon;
        LPCWSTR title;
        DLGPROC dialogProcedure;
        LPARAM parameter;
        PVOID callback;
        UINT* referenceCount;
    };

    struct GuestPropertySheetHeaderW final
    {
        DWORD size;
        DWORD flags;
        HWND parent;
        HINSTANCE instance;
        HICON icon;
        LPCWSTR caption;
        UINT pageCount;
        // PROPSHEETHEADERW declares this field as a union of UINT and
        // LPCWSTR.  Store the whole pointer-sized union so the following
        // fields retain their native x64 offsets.
        ULONG_PTR startPage;
        const GuestPropertySheetPageW* pages;
        PVOID callback;
    };

    static_assert(sizeof(GuestPropertySheetPageW) == 72, "PROPSHEETPAGE V1 x64 ABI");
    static_assert(offsetof(GuestPropertySheetPageW, callback) == 56, "PSP callback ABI");
    static_assert(offsetof(GuestPropertySheetHeaderW, pages) == 56, "PSH page union ABI");
    static_assert(sizeof(GuestPropertySheetHeaderW) == 72, "PROPSHEETHEADER V1 x64 ABI");
    struct GuestTaskDialogButton final
    {
        int identifier;
        LPCWSTR text;
    };

    struct GuestTaskDialogConfig final
    {
        UINT size;
        HWND parent;
        HINSTANCE instance;
        DWORD flags;
        DWORD commonButtons;
        LPCWSTR windowTitle;
        ULONG_PTR mainIcon;
        LPCWSTR mainInstruction;
        LPCWSTR content;
        UINT buttonCount;
        const GuestTaskDialogButton* buttons;
        int defaultButton;
        UINT radioButtonCount;
        const GuestTaskDialogButton* radioButtons;
        int defaultRadioButton;
        LPCWSTR verificationText;
        LPCWSTR expandedInformation;
        LPCWSTR expandedControlText;
        LPCWSTR collapsedControlText;
        ULONG_PTR footerIcon;
        LPCWSTR footer;
        GuestTaskDialogCallback callback;
        LONG_PTR callbackData;
        UINT width;
    };
    static_assert(sizeof(GuestTaskDialogButton) == 16,
        "TASKDIALOG_BUTTON x64 ABI drifted.");
    static_assert(sizeof(GuestTaskDialogConfig) == 176,
        "TASKDIALOGCONFIG x64 ABI drifted.");

    constexpr DWORD TaskDialogCommonOk = 0x0001;
    constexpr DWORD TaskDialogCommonYes = 0x0002;
    constexpr DWORD TaskDialogCommonNo = 0x0004;
    constexpr DWORD TaskDialogCommonCancel = 0x0008;
    constexpr DWORD TaskDialogCommonRetry = 0x0010;
    constexpr DWORD TaskDialogCommonClose = 0x0020;
    constexpr DWORD TaskDialogVerificationChecked = 0x0100;
    constexpr DWORD TaskDialogNoDefaultRadioButton = 0x4000;

    constexpr DWORD PropertySheetHeaderPagesAreStructures = 0x00000008;
    constexpr DWORD PropertySheetHeaderUsesStartPageName = 0x00000040;

    template<class Character> bool BoundedPropertyTextLength(const Character* source, size_t* length)
    {
        if (!source || reinterpret_cast<ULONG_PTR>(source) <= 0xffff) return false;
        __try
        {
            size_t count = 0;
            while (count < 4096 && source[count]) ++count;
            if (count == 4096) return false;
            *length = count; return true;
        }
        __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool ReadBoundedGuestString(LPCWSTR source, std::wstring* result)
    {
        if (!result) return false;
        result->clear(); size_t length = 0;
        if (!BoundedPropertyTextLength(source, &length)) return false;
        // Allocation failures are C++ errors, not invalid guest pointers.
        result->assign(source, length); return true;
    }
    bool ResolveTaskDialogText(HINSTANCE instance, LPCWSTR source,
        std::wstring* result)
    {
        if (!result) return false;
        result->clear();
        if (!source) return true;
        if (reinterpret_cast<ULONG_PTR>(source) <= 0xffff)
        {
            wchar_t buffer[4096] = {};
            const int length = LoadGuestStringResource(instance,
                static_cast<UINT>(reinterpret_cast<ULONG_PTR>(source)),
                buffer, ARRAYSIZE(buffer));
            if (length <= 0) return false;
            result->assign(buffer, buffer + length);
            return true;
        }
        return ReadBoundedGuestString(source, result);
    }

    bool ReadTaskDialogConfig(const GuestTaskDialogConfig* source,
        GuestTaskDialogConfig* result)
    {
        if (!source || !result || reinterpret_cast<ULONG_PTR>(source) <= 0xffff)
            return false;
        __try
        {
            if (source->size != sizeof(*result)) return false;
            *result = *source;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool ReadTaskDialogButtonEntry(const GuestTaskDialogButton* source,
        UINT index, GuestTaskDialogButton* result) noexcept
    {
        if (!source || !result) return false;
        __try
        {
            *result = source[index];
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool ReadTaskDialogButtons(const GuestTaskDialogButton* source, UINT count,
        HINSTANCE instance, std::vector<GuestTaskDialogButtonDescriptor>* buttons,
        std::vector<std::wstring>* labels)
    {
        if (!buttons || !labels || count > 64 || (count && !source)) return false;
        buttons->clear();
        labels->clear();
        buttons->reserve(count);
        labels->reserve(count);
        for (UINT index = 0; index < count; ++index)
        {
            GuestTaskDialogButton entry{};
            if (!ReadTaskDialogButtonEntry(source, index, &entry)) return false;
            std::wstring label;
            if (!ResolveTaskDialogText(instance, entry.text, &label)) return false;
            labels->push_back(std::move(label));
            GuestTaskDialogButtonDescriptor descriptor;
            descriptor.identifier = entry.identifier;
            buttons->push_back(descriptor);
        }
        for (UINT index = 0; index < count; ++index)
            (*buttons)[index].text = (*labels)[index].c_str();
        return true;
    }

    bool WriteTaskDialogIntResult(int* destination, int value) noexcept
    {
        if (!destination) return true;
        __try { *destination = value; return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool WriteTaskDialogBooleanResult(BOOL* destination, BOOL value) noexcept
    {
        if (!destination) return true;
        __try { *destination = value; return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool ReadPropertySheetHeader(const void* source, GuestPropertySheetHeaderW* result)
    {
        if (!source || !result || reinterpret_cast<ULONG_PTR>(source) <= 0xffff) return false;
        __try
        {
            const DWORD size = *static_cast<const DWORD*>(source);
            if (size < sizeof(GuestPropertySheetHeaderW)) return false;
            ZeroMemory(result, sizeof(*result));
            memcpy(result, source, (std::min)(static_cast<size_t>(size), sizeof(*result)));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool ReadPropertySheetPage(const BYTE* source, GuestPropertySheetPageW* result, DWORD* size)
    {
        if (!source || !result || !size) return false;
        __try
        {
            *size = *reinterpret_cast<const DWORD*>(source);
            if (*size < sizeof(GuestPropertySheetPageW) || *size > 4096) return false;
            ZeroMemory(result, sizeof(*result));
            memcpy(result, source, (std::min)(static_cast<size_t>(*size), sizeof(*result)));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    constexpr COLORREF NoMaskColor = 0xffffffffu; // CLR_NONE without desktop commctrl headers.
    constexpr COLORREF DefaultImageListColor = 0xff000000u; // CLR_DEFAULT
    struct ImageListRecord
    {
        int width = 16;
        int height = 16;
        UINT flags = 0;
        COLORREF background = NoMaskColor;
        std::array<int, 15> overlays;
        std::vector<MiniGdi::Surface> images;

        ImageListRecord() { overlays.fill(-1); }
    };
    std::mutex g_imageListsLock;
    std::unordered_map<ULONG_PTR, ImageListRecord> g_imageLists;
    ULONG_PTR g_nextImageList = 0x60000000;

    struct GuestImageInfo final
    {
        HBITMAP image;
        HBITMAP mask;
        int unused1;
        int unused2;
        RECT imageRect;
    };

    struct ImageListDragState final
    {
        GuestImageList imageList = nullptr;
        int image = -1;
        POINT hotspot{};
        POINT position{};
        HWND owner = nullptr;
        bool visible = false;
    };
    ImageListDragState g_dragState;

    using GuestSubclassProc = LRESULT(CALLBACK*)(
        HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    struct SubclassEntry final
    {
        GuestSubclassProc procedure = nullptr;
        UINT_PTR identifier = 0;
        DWORD_PTR referenceData = 0;
        bool removed = false;
        SubclassEntry* next = nullptr;
    };
    struct SubclassWindow final
    {
        HWND window = nullptr;
        GuestAbi::WndProc original = nullptr;
        SubclassEntry* first = nullptr;
        unsigned int running = 0;
        bool retired = false;
        SubclassWindow* next = nullptr;
    };
    // Keep the subclass registry independent from the C++ runtime's heap-backed
    // mutex implementation.  Guest callbacks execute arbitrary PE code and may
    // terminate/re-enter the runtime; an SRW lock has process-lifetime storage
    // and no separately allocated _Mtx_t state that can become stale across a
    // callback boundary.
    SRWLOCK g_subclassLock = SRWLOCK_INIT;
    struct SubclassRegistryLock final
    {
        SubclassRegistryLock() noexcept { ::AcquireSRWLockExclusive(&g_subclassLock); }
        ~SubclassRegistryLock() noexcept { ::ReleaseSRWLockExclusive(&g_subclassLock); }
        SubclassRegistryLock(const SubclassRegistryLock&) = delete;
        SubclassRegistryLock& operator=(const SubclassRegistryLock&) = delete;
    };
    // Keep the subclass stack in the same deliberately simple form used by
    // comctl32: one window record and a linked list of procedures.  This path
    // is entered from arbitrary guest callbacks and must not depend on a C++
    // hash container remaining internally consistent after SEH/re-entry.
    SubclassWindow* g_subclasses = nullptr;

    SubclassWindow* FindSubclassWindowUnlocked(HWND window) noexcept
    {
        for (SubclassWindow* state = g_subclasses; state; state = state->next)
        {
            if (state->window == window) return state;
        }
        return nullptr;
    }

    SubclassWindow** FindSubclassWindowLinkUnlocked(HWND window) noexcept
    {
        SubclassWindow** link = &g_subclasses;
        while (*link && (*link)->window != window) link = &(*link)->next;
        return link;
    }

    void PurgeRemovedSubclassEntriesUnlocked(SubclassWindow* state) noexcept
    {
        if (!state || state->running != 0) return;
        SubclassEntry** link = &state->first;
        while (*link)
        {
            SubclassEntry* entry = *link;
            if (!entry->removed)
            {
                link = &entry->next;
                continue;
            }
            *link = entry->next;
            delete entry;
        }
    }

    void DeleteSubclassWindowUnlocked(SubclassWindow* state) noexcept
    {
        if (!state) return;
        SubclassEntry* entry = state->first;
        while (entry)
        {
            SubclassEntry* next = entry->next;
            delete entry;
            entry = next;
        }
        delete state;
    }

    void RetireSubclassWindowUnlocked(SubclassWindow* state) noexcept
    {
        state->retired = true;
        for (SubclassEntry* entry = state->first; entry; entry = entry->next)
            entry->removed = true;
    }

    bool TryWriteSubclassReference(DWORD_PTR* destination, DWORD_PTR value) noexcept
    {
        if (!destination) return true;
        __try
        {
            *destination = value;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }
    struct SubclassFrame final
    {
        HWND window = nullptr;
        UINT message = 0;
        WPARAM wParam = 0;
        LPARAM lParam = 0;
        // A subclass callback may synchronously destroy its HWND, remove the
        // final subclass, or dispatch WM_NCDESTROY before returning.  The
        // original procedure is therefore part of the active call frame.
        // Snapshot it before entering guest code so DefSubclassProc never has
        // to follow mutable registry storage after a re-entrant callback.
        GuestAbi::WndProc original = nullptr;
        SubclassEntry* next = nullptr;
        SubclassFrame* previous = nullptr;
    };
    thread_local SubclassFrame* g_subclassFrame = nullptr;
    thread_local unsigned int g_subclassDispatchDepth = 0;
    // Reserve stack space for fault reporting during recursive dispatch.
    constexpr unsigned int MaximumSubclassDispatchDepth = 32;

    LRESULT InvokeSubclassEntry(
        SubclassFrame* frame,
        GuestSubclassProc procedure,
        UINT_PTR identifier,
        DWORD_PTR referenceData)
    {
        g_subclassFrame = frame;
        __try
        {
            __try
            {
                LRESULT result = 0;
                InvokeCrtFunction(&result, procedure, frame->window, frame->message,
                    frame->wParam, frame->lParam, identifier, referenceData);
                return result;
            }
            __except (GetExceptionCode() == GuestExitException
                ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }
        __finally
        {
            g_subclassFrame = frame->previous;
        }
    }

    LRESULT WINAPI BridgeDefSubclassProc(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam);

    LRESULT CALLBACK SubclassDispatcher(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

    void FinishSubclassDispatch(HWND window, bool destroying)
    {
        GuestAbi::WndProc restore = nullptr;
        bool restoreProcedure = false;
        {
            SubclassRegistryLock guard;
            SubclassWindow** stateLink = FindSubclassWindowLinkUnlocked(window);
            SubclassWindow* state = *stateLink;
            if (state)
            {
                if (state->running != 0)
                    --state->running;
                if (destroying)
                    RetireSubclassWindowUnlocked(state);

                PurgeRemovedSubclassEntriesUnlocked(state);
                if (!state->first && state->running == 0)
                {
                    restore = state->original;
                    restoreProcedure = !state->retired;
                    *stateLink = state->next;
                    DeleteSubclassWindowUnlocked(state);
                }
            }
        }
        if (restoreProcedure &&
            reinterpret_cast<GuestAbi::WndProc>(BridgeGetWindowLongPtrW(window, -4)) ==
                &SubclassDispatcher)
        {
            BridgeSetWindowLongPtrW(window, -4, reinterpret_cast<LONG_PTR>(restore));
        }
    }

    LRESULT RunSubclassDispatch(SubclassFrame* frame)
    {
        g_subclassFrame = frame;
        ++g_subclassDispatchDepth;
        __try
        {
            return BridgeDefSubclassProc(frame->window, frame->message, frame->wParam, frame->lParam);
        }
        __finally
        {
            --g_subclassDispatchDepth;
            g_subclassFrame = frame->previous;
            FinishSubclassDispatch(frame->window, frame->message == 0x0082); // WM_NCDESTROY
        }
    }

    LRESULT CALLBACK SubclassDispatcher(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (g_subclassDispatchDepth >= MaximumSubclassDispatchDepth)
        {
            RuntimeDiagnostics::Record(
                L"CONTROL SUBCLASS: recursive dispatch was stopped for handle " +
                std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) + L".");
            return BridgeDefWindowProcW(window, message, wParam, lParam);
        }

        SubclassFrame frame;
        frame.window = window;
        frame.message = message;
        frame.wParam = wParam;
        frame.lParam = lParam;
        frame.previous = g_subclassFrame;
        bool dispatch = false;
        {
            SubclassRegistryLock guard;
            SubclassWindow* state = FindSubclassWindowUnlocked(window);
            if (state && !state->retired)
            {
                frame.original = state->original;
                frame.next = state->first;
                ++state->running;
                dispatch = true;
            }
        }
        return dispatch ? RunSubclassDispatch(&frame) : BridgeDefWindowProcW(window, message, wParam, lParam);
    }

    BOOL WINAPI BridgeSetWindowSubclass(
        HWND window, GuestSubclassProc procedure, UINT_PTR identifier, DWORD_PTR referenceData)
    {
        if (!window || !procedure) return FALSE;
        GuestAbi::WndProc rollback = nullptr;
        bool createdWindowState = false;
        bool updated = false;
        bool registered = false;
        {
            SubclassRegistryLock guard;
            SubclassWindow* state = FindSubclassWindowUnlocked(window);
            if (state && state->retired) return FALSE;
            if (!state)
            {
                state = new (std::nothrow) SubclassWindow();
                if (!state) return FALSE;
                state->window = window;
                state->original = reinterpret_cast<GuestAbi::WndProc>(
                    BridgeSetWindowLongPtrW(window, -4,
                        reinterpret_cast<LONG_PTR>(&SubclassDispatcher)));
                if (!state->original)
                {
                    delete state;
                    RuntimeDiagnostics::Record(
                        L"CONTROL SUBCLASS FAILED: the original procedure for handle " +
                        std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) +
                        L" could not be obtained.");
                    return FALSE;
                }
                rollback = state->original;
                state->next = g_subclasses;
                g_subclasses = state;
                createdWindowState = true;
            }

            for (SubclassEntry* entry = state->first; entry; entry = entry->next)
            {
                if (!entry->removed && entry->procedure == procedure &&
                    entry->identifier == identifier)
                {
                    entry->referenceData = referenceData;
                    updated = true;
                    break;
                }
            }

            if (!updated)
            {
                // COMCTL32 inserts new procedures at the head of the chain.
                SubclassEntry* entry = new (std::nothrow) SubclassEntry();
                if (entry)
                {
                    entry->procedure = procedure;
                    entry->identifier = identifier;
                    entry->referenceData = referenceData;
                    entry->next = state->first;
                    state->first = entry;
                    registered = true;
                }
                else if (createdWindowState)
                {
                    g_subclasses = state->next;
                    DeleteSubclassWindowUnlocked(state);
                }
            }
        }

        if (!updated && !registered)
        {
            if (createdWindowState && rollback)
                BridgeSetWindowLongPtrW(window, -4, reinterpret_cast<LONG_PTR>(rollback));
            RuntimeDiagnostics::Record(
                L"CONTROL SUBCLASS FAILED: allocation failed for handle " +
                std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) + L".");
            return FALSE;
        }

        if (auto* loader = CurrentGuestModuleLoader())
            loader->RetainProcedureProvider(reinterpret_cast<ULONG_PTR>(procedure), L"SetWindowSubclass");
        RuntimeDiagnostics::Record(
            L"CONTROL SUBCLASS: " + std::wstring(updated ? L"updated" : L"registered") +
            L" handle " + std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) +
            L", identifier " + std::to_wstring(identifier) + L", procedure " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(procedure)) + L".");
        return TRUE;
    }

    BOOL WINAPI BridgeGetWindowSubclass(
        HWND window, GuestSubclassProc procedure, UINT_PTR identifier, DWORD_PTR* referenceData)
    {
        if (!TryWriteSubclassReference(referenceData, 0)) return FALSE;
        if (!window || !procedure) return FALSE;
        SubclassRegistryLock guard;
        const SubclassWindow* state = FindSubclassWindowUnlocked(window);
        if (!state) return FALSE;
        for (const SubclassEntry* entry = state->first; entry; entry = entry->next)
        {
            if (!entry->removed && entry->procedure == procedure &&
                entry->identifier == identifier)
            {
                return TryWriteSubclassReference(referenceData, entry->referenceData)
                    ? TRUE : FALSE;
            }
        }
        return FALSE;
    }

    BOOL WINAPI BridgeRemoveWindowSubclass(
        HWND window, GuestSubclassProc procedure, UINT_PTR identifier)
    {
        GuestAbi::WndProc restore = nullptr;
        bool removed = false;
        {
            SubclassRegistryLock guard;
            SubclassWindow** stateLink = FindSubclassWindowLinkUnlocked(window);
            SubclassWindow* state = *stateLink;
            if (!state) return FALSE;
            SubclassEntry** link = &state->first;
            while (*link)
            {
                SubclassEntry* entry = *link;
                if (!entry->removed && entry->procedure == procedure &&
                    entry->identifier == identifier)
                {
                    if (state->running != 0)
                        entry->removed = true;
                    else
                    {
                        *link = entry->next;
                        delete entry;
                    }
                    removed = true;
                    break;
                }
                link = &entry->next;
            }
            PurgeRemovedSubclassEntriesUnlocked(state);
            if (!state->first && state->running == 0)
            {
                restore = state->original;
                *stateLink = state->next;
                DeleteSubclassWindowUnlocked(state);
            }
        }

        if (!removed)
            return FALSE;
        if (restore &&
            reinterpret_cast<GuestAbi::WndProc>(BridgeGetWindowLongPtrW(window, -4)) ==
                &SubclassDispatcher)
        {
            BridgeSetWindowLongPtrW(window, -4, reinterpret_cast<LONG_PTR>(restore));
        }
        return TRUE;
    }

    LRESULT WINAPI BridgeDefSubclassProc(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        SubclassFrame* frame = g_subclassFrame;
        if (!frame || frame->window != window)
            return BridgeDefWindowProcW(window, message, wParam, lParam);
        SubclassFrame invocation = *frame;
        invocation.message = message;
        invocation.wParam = wParam;
        invocation.lParam = lParam;
        invocation.previous = frame;

        GuestSubclassProc procedure = nullptr;
        UINT_PTR identifier = 0;
        DWORD_PTR referenceData = 0;
        {
            SubclassRegistryLock guard;
            while (invocation.next && invocation.next->removed)
                invocation.next = invocation.next->next;
            if (invocation.next)
            {
                const SubclassEntry* entry = invocation.next;
                invocation.next = entry->next;
                procedure = entry->procedure;
                identifier = entry->identifier;
                referenceData = entry->referenceData;
            }
        }
        if (procedure)
            return InvokeSubclassEntry(&invocation, procedure, identifier, referenceData);

        const GuestAbi::WndProc original = frame->original;
        return original && original != &SubclassDispatcher
            ? BridgeCallWindowProcW(original, window, message, wParam, lParam)
            : BridgeDefWindowProcW(window, message, wParam, lParam);
    }

    int WINAPI BridgeDrawShadowText(HDC dc, LPCWSTR text, UINT count, RECT* rect,
        DWORD format, COLORREF textColor, COLORREF shadowColor, int offsetX, int offsetY)
    {
        if (!dc || !text || !rect) return 0;
        RECT shadow = *rect;
        shadow.left += offsetX;
        shadow.right += offsetX;
        shadow.top += offsetY;
        shadow.bottom += offsetY;
        const COLORREF previous = BridgeSetTextColor(dc, shadowColor);
        BridgeDrawTextW(dc, const_cast<LPWSTR>(text), static_cast<int>(count), &shadow, format);
        BridgeSetTextColor(dc, textColor);
        const int result = BridgeDrawTextW(
            dc, const_cast<LPWSTR>(text), static_cast<int>(count), rect, format);
        BridgeSetTextColor(dc, previous);
        return result;
    }

    bool TryWriteGuestIcon(HICON* destination, HICON value) noexcept
    {
        if (!destination || reinterpret_cast<ULONG_PTR>(destination) <= 0xffff)
            return false;
        __try
        {
            *destination = value;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    HRESULT WINAPI BridgeLoadIconWithScaleDown(
        HINSTANCE instance, LPCWSTR name, int width, int height, HICON* icon)
    {
        // COMCTL32 v6 ordinal 381.  The output pointer belongs to the guest,
        // so clear it defensively before validating the remaining arguments.
        if (!TryWriteGuestIcon(icon, nullptr))
            return E_INVALIDARG;
        if (!name)
            return E_INVALIDARG;

        const bool integerResource = reinterpret_cast<ULONG_PTR>(name) <= 0xffff;
        const UINT flags = (instance || integerResource) ? 0u : LR_LOADFROMFILE;
        const HICON loaded = reinterpret_cast<HICON>(BridgeLoadImageW(
            instance, name, IMAGE_ICON, width, height, flags));
        if (!loaded)
        {
            DWORD error = BridgeGetLastError();
            if (error == ERROR_SUCCESS) error = ERROR_RESOURCE_NAME_NOT_FOUND;
            return HRESULT_FROM_WIN32(error);
        }

        if (!TryWriteGuestIcon(icon, loaded))
        {
            BridgeDestroyIcon(loaded);
            return E_INVALIDARG;
        }
        return S_OK;
    }

    HRESULT WINAPI BridgeLoadIconMetric(
        HINSTANCE instance, LPCWSTR name, int size, HICON* icon)
    {
        // LIM_SMALL and LIM_LARGE are part of the comctl32 ABI.  Keep their
        // numeric values local so this UWP target does not depend on desktop
        // commctrl headers exposing them.
        constexpr int LoadIconMetricSmall = 0;
        constexpr int LoadIconMetricLarge = 1;

        int width = 0;
        int height = 0;
        if (size == LoadIconMetricSmall)
        {
            width = BridgeGetSystemMetrics(SM_CXSMICON);
            height = BridgeGetSystemMetrics(SM_CYSMICON);
        }
        else if (size == LoadIconMetricLarge)
        {
            width = BridgeGetSystemMetrics(SM_CXICON);
            height = BridgeGetSystemMetrics(SM_CYICON);
        }
        else
        {
            if (!TryWriteGuestIcon(icon, nullptr)) return E_INVALIDARG;
            return E_INVALIDARG;
        }

        return BridgeLoadIconWithScaleDown(instance, name, width, height, icon);
    }

    MiniGdi::Surface ScaleImage(const MiniGdi::Surface& source, int width, int height)
    {
        MiniGdi::Surface result(width, height, MiniGdi::Transparent);
        if (source.Empty() || result.Empty()) return result;
        for (int y = 0; y < height; ++y)
        {
            const int sourceY = (std::min)(source.Height() - 1, y * source.Height() / height);
            for (int x = 0; x < width; ++x)
            {
                const int sourceX = (std::min)(source.Width() - 1, x * source.Width() / width);
                MiniGdi::Color* target = result.PixelAt(x, y);
                const MiniGdi::Color* pixel = source.PixelAt(sourceX, sourceY);
                if (target && pixel) *target = *pixel;
            }
        }
        return result;
    }
}

void Win32Bridge::Bridge::ForgetFailedProviderSubclasses(ULONG_PTR base, size_t size)
{
    SubclassRegistryLock guard;
    for (auto* state = g_subclasses; state; state = state->next)
    {
        const auto original = reinterpret_cast<ULONG_PTR>(state->original);
        if (original >= base && original - base < size) state->original = nullptr;
        for (auto* entry = state->first; entry; entry = entry->next)
        {
            const auto address = reinterpret_cast<ULONG_PTR>(entry->procedure);
            if (address >= base && address - base < size) entry->removed = true;
        }
        PurgeRemovedSubclassEntriesUnlocked(state);
    }
}

void Win32Bridge::Bridge::ForgetGuestWindowSubclasses(HWND window)
{
    SubclassRegistryLock guard;
    SubclassWindow** stateLink = FindSubclassWindowLinkUnlocked(window);
    SubclassWindow* state = *stateLink;
    if (!state) return;
    RetireSubclassWindowUnlocked(state);
    if (state->running == 0)
    {
        *stateLink = state->next;
        DeleteSubclassWindowUnlocked(state);
    }
}

void Win32Bridge::Bridge::ResetGuestCommonControlState()
{
    // No guest callback is made here.  A failed PE may have already unloaded
    // the module that owned a subclass procedure, so cleanup must only discard
    // bridge-owned bookkeeping.
    {
        SubclassRegistryLock guard;
        SubclassWindow* state = g_subclasses;
        g_subclasses = nullptr;
        while (state)
        {
            SubclassWindow* next = state->next;
            DeleteSubclassWindowUnlocked(state);
            state = next;
        }
    }
    {
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        g_imageLists.clear();
        g_nextImageList = 0x60000000;
        g_dragState = ImageListDragState{};
    }
    {
        std::lock_guard<std::mutex> lock(g_guestThemesLock);
        g_guestThemes.clear();
        g_themeWindows.clear();
    }
    g_subclassFrame = nullptr;
    g_subclassDispatchDepth = 0;
}

bool Win32Bridge::Bridge::GuestWindowThemeDisabled(HWND window)
{
    std::lock_guard<std::mutex> lock(g_guestThemesLock);
    const auto found = g_themeWindows.find(window);
    return found != g_themeWindows.end() && found->second.disabled;
}

void Win32Bridge::Bridge::ForgetGuestWindowTheme(HWND window)
{
    std::lock_guard<std::mutex> lock(g_guestThemesLock);
    g_themeWindows.erase(window);
}

void Win32Bridge::Bridge::ReleaseGuestProcessThemeHandles(DWORD processId)
{
    std::lock_guard<std::mutex> lock(g_guestThemesLock);
    for (auto entry = g_guestThemes.begin(); entry != g_guestThemes.end();)
    {
        if (entry->second.processId == processId) entry = g_guestThemes.erase(entry);
        else ++entry;
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeInitCommonControlsEx(const GuestInitCommonControlsEx*) { return TRUE; }
Win32Bridge::Bridge::GuestImageList WINAPI Win32Bridge::Bridge::BridgeImageListCreate(int width, int height, UINT flags, int, int)
{
    if (width <= 0 || height <= 0 || width > 256 || height > 256) return nullptr;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const ULONG_PTR token = g_nextImageList++;
    ImageListRecord record;
    record.width = width;
    record.height = height;
    record.flags = flags;
    g_imageLists.emplace(token, std::move(record));
    RuntimeDiagnostics::Record(
        L"IMAGELIST: created " + std::to_wstring(width) + L"x" +
        std::to_wstring(height) + L" list " + std::to_wstring(token) + L".");
    return reinterpret_cast<GuestImageList>(token);
}
BOOL WINAPI Win32Bridge::Bridge::BridgeImageListDestroy(GuestImageList imageList)
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    return g_imageLists.erase(reinterpret_cast<ULONG_PTR>(imageList)) ? TRUE : FALSE;
}
namespace
{
    constexpr UINT ImageListMask = 0x1; // ILC_MASK

    void ApplyImageListMask(MiniGdi::Surface& image, const MiniGdi::Surface& mask, int left)
    {
        for (int y = 0; y < image.Height(); ++y)
        {
            for (int x = 0; x < image.Width(); ++x)
            {
                const auto* value = mask.PixelAt(left + x, y);
                if (value && (*value & 0x00ffffffu)) *image.PixelAt(x, y) = MiniGdi::Transparent;
            }
        }
    }

    int AppendImageListStrip(ImageListRecord& list, const MiniGdi::Surface& source,
        const MiniGdi::Surface& mask, COLORREF colorKey)
    {
        if (source.Empty()) return -1;
        const int count = source.Width() / list.width;
        const size_t limit = (std::min)(static_cast<size_t>(INT_MAX), list.images.max_size());
        if (!count || static_cast<size_t>(count) > limit - list.images.size()) return -1;

        const auto key = colorKey == DefaultImageListColor ? (*source.PixelAt(0, 0) & 0x00ffffffu)
            : (MiniGdi::MakeColor(GetRValue(colorKey), GetGValue(colorKey), GetBValue(colorKey)) & 0x00ffffffu);
        const auto first = static_cast<int>(list.images.size());
        try
        {
            std::vector<MiniGdi::Surface> tiles;
            tiles.reserve(count);
            for (int index = 0; index < count; ++index)
            {
                MiniGdi::Surface tile(list.width, list.height, MiniGdi::Transparent);
                if (tile.Empty()) return -1;
                const int left = index * list.width;
                if (!MiniGdi::CopyRect(tile, {0, 0}, source,
                    {left, 0, left + list.width, (std::min)(source.Height(), list.height)})) return -1;
                if (!mask.Empty()) ApplyImageListMask(tile, mask, left);
                if (colorKey != NoMaskColor)
                    for (auto& pixel : tile.Pixels())
                        if ((pixel & 0x00ffffffu) == key) pixel = MiniGdi::Transparent;
                tiles.push_back(std::move(tile));
            }
            list.images.reserve(list.images.size() + tiles.size());
            for (auto& tile : tiles) list.images.push_back(std::move(tile));
        }
        catch (const std::bad_alloc&) { return -1; }
        return first;
    }

    int AddImageListStrip(GuestImageList imageList, HBITMAP bitmap, HBITMAP maskBitmap, COLORREF colorKey)
    {
        MiniGdi::Surface source;
        if (!CopyGuestBitmapPixels(bitmap, &source) || source.Empty()) return -1;
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        if (found == g_imageLists.end()) return -1;
        auto& list = found->second;
        MiniGdi::Surface mask;
        if (maskBitmap && (list.flags & ImageListMask) &&
            (!CopyGuestBitmapPixels(maskBitmap, &mask) || mask.Empty())) return -1;
        return AppendImageListStrip(list, source, mask, colorKey);
    }

    GuestImageList CreateImageListFromLoadedBitmap(HANDLE loaded, int width, COLORREF colorKey, UINT flags)
    {
        if (!loaded) return nullptr;
        const auto bitmap = reinterpret_cast<HBITMAP>(loaded);
        MiniGdi::Surface source;
        const bool copied = CopyGuestBitmapPixels(bitmap, &source);
        BridgeDeleteObject(reinterpret_cast<HGDIOBJ>(bitmap));
        if (!copied || source.Empty())
        {
            BridgeSetLastError(ERROR_INVALID_DATA);
            return nullptr;
        }
        if (!width)
            width = (flags & LR_DEFAULTSIZE) ? BridgeGetSystemMetrics(11 /* SM_CXICON */) : source.Height();
        if (width <= 0 || width > 256 || width > source.Width() || source.Height() > 256)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        ImageListRecord list;
        list.width = width;
        list.height = source.Height();
        list.flags = 0x20 | (colorKey == NoMaskColor ? 0 : ImageListMask); // ILC_COLOR32
        if (AppendImageListStrip(list, source, {}, colorKey) < 0)
        {
            BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        try
        {
            std::lock_guard<std::mutex> guard(g_imageListsLock);
            const auto token = g_nextImageList++;
            g_imageLists.emplace(token, std::move(list));
            BridgeSetLastError(ERROR_SUCCESS);
            return reinterpret_cast<GuestImageList>(token);
        }
        catch (const std::bad_alloc&) { BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    }

    bool ValidateImageListLoad(ULONG_PTR name, int width, UINT type, UINT flags)
    {
        if (type != IMAGE_BITMAP)
        {
            BridgeSetLastError(ERROR_NOT_SUPPORTED);
            return false;
        }
        if (!name || width < 0 || ((flags & LR_LOADFROMFILE) && name <= 0xffff))
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        return true;
    }

    GuestImageList WINAPI BridgeImageListLoadImageW(HINSTANCE instance, LPCWSTR name, int width,
        int, COLORREF colorKey, UINT type, UINT flags)
    {
        if (!ValidateImageListLoad(reinterpret_cast<ULONG_PTR>(name), width, type, flags)) return nullptr;
        // Load the full strip at its original dimensions. Width applies to each tile.
        return CreateImageListFromLoadedBitmap(
            BridgeLoadImageW(instance, name, type, 0, 0, flags & ~LR_SHARED), width, colorKey, flags);
    }

    GuestImageList WINAPI BridgeImageListLoadImageA(HINSTANCE instance, LPCSTR name, int width,
        int, COLORREF colorKey, UINT type, UINT flags)
    {
        if (!ValidateImageListLoad(reinterpret_cast<ULONG_PTR>(name), width, type, flags)) return nullptr;
        return CreateImageListFromLoadedBitmap(
            BridgeLoadImageA(instance, name, type, 0, 0, flags & ~LR_SHARED), width, colorKey, flags);
    }

    int WINAPI BridgeImageListAdd(GuestImageList imageList, HBITMAP bitmap, HBITMAP mask)
    {
        return AddImageListStrip(imageList, bitmap, mask, NoMaskColor);
    }

    BOOL WINAPI BridgeImageListReplace(GuestImageList imageList, int index, HBITMAP bitmap, HBITMAP maskBitmap)
    {
        if (index < 0) return FALSE;
        MiniGdi::Surface source;
        if (!CopyGuestBitmapPixels(bitmap, &source) || source.Empty()) return FALSE;
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        if (found == g_imageLists.end() || static_cast<size_t>(index) >= found->second.images.size()) return FALSE;
        auto& list = found->second;
        auto tile = ScaleImage(source, list.width, list.height);
        if (tile.Empty()) return FALSE;
        if (maskBitmap && (list.flags & ImageListMask))
        {
            MiniGdi::Surface mask;
            if (!CopyGuestBitmapPixels(maskBitmap, &mask) || mask.Empty()) return FALSE;
            auto scaled = ScaleImage(mask, list.width, list.height);
            if (scaled.Empty()) return FALSE;
            ApplyImageListMask(tile, scaled, 0);
        }
        list.images[index] = std::move(tile);
        return TRUE;
    }

    BOOL WINAPI BridgeImageListSetImageCount(GuestImageList imageList, UINT count)
    {
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        if (found == g_imageLists.end() || count > INT_MAX || count > found->second.images.max_size()) return FALSE;
        try { found->second.images.resize(count); }
        catch (const std::bad_alloc&) { return FALSE; }
        for (auto& overlay : found->second.overlays)
            if (overlay >= 0 && static_cast<UINT>(overlay) >= count) overlay = -1;
        return TRUE;
    }

    GuestImageList WINAPI BridgeImageListDuplicate(GuestImageList imageList)
    {
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        if (found == g_imageLists.end()) return nullptr;
        try
        {
            const auto token = g_nextImageList++;
            g_imageLists.emplace(token, found->second);
            return reinterpret_cast<GuestImageList>(token);
        }
        catch (const std::bad_alloc&) { return nullptr; }
    }

    BOOL WINAPI BridgeImageListCopy(GuestImageList destination, int destinationIndex,
        GuestImageList source, int sourceIndex, UINT flags)
    {
        constexpr UINT swapImages = 1; // ILCF_SWAP
        if (destinationIndex < 0 || sourceIndex < 0 || flags > swapImages) return FALSE;
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto outgoing = g_imageLists.find(reinterpret_cast<ULONG_PTR>(source));
        const auto incoming = g_imageLists.find(reinterpret_cast<ULONG_PTR>(destination));
        if (outgoing == g_imageLists.end() || incoming == g_imageLists.end() ||
            static_cast<size_t>(sourceIndex) >= outgoing->second.images.size() ||
            static_cast<size_t>(destinationIndex) >= incoming->second.images.size()) return FALSE;
        auto& sourceTile = outgoing->second.images[sourceIndex];
        auto& destinationTile = incoming->second.images[destinationIndex];
        if (&sourceTile == &destinationTile) return TRUE;
        auto newDestination = ScaleImage(sourceTile, incoming->second.width, incoming->second.height);
        if (newDestination.Empty()) return FALSE;
        if (flags == swapImages)
        {
            auto newSource = ScaleImage(destinationTile, outgoing->second.width, outgoing->second.height);
            if (newSource.Empty()) return FALSE;
            sourceTile = std::move(newSource);
        }
        destinationTile = std::move(newDestination);
        return TRUE;
    }
}

int WINAPI Win32Bridge::Bridge::BridgeImageListAddMasked(GuestImageList imageList, HBITMAP bitmap, COLORREF mask)
{
    return AddImageListStrip(imageList, bitmap, nullptr, mask);
}
int WINAPI Win32Bridge::Bridge::BridgeImageListGetImageCount(GuestImageList imageList)
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    return found == g_imageLists.end() ? 0 : static_cast<int>(found->second.images.size());
}
int WINAPI Win32Bridge::Bridge::BridgeImageListReplaceIcon(GuestImageList imageList, int index, HICON icon)
{
    if (index < -1) return -1;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    if (found == g_imageLists.end()) return -1;
    MiniGdi::Surface source;
    if (!CopyGuestIconPixels(icon, &source) || source.Empty())
    {
        RuntimeDiagnostics::Record(
            L"IMAGELIST: rejected an invalid icon for list " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(imageList)) + L".");
        return -1;
    }
    ImageListRecord& list = found->second;
    MiniGdi::Surface tile = ScaleImage(source, list.width, list.height);
    if (tile.Empty()) return -1;
    if (index < 0)
    {
        if (list.images.size() >= INT_MAX) return -1;
        try { list.images.push_back(std::move(tile)); }
        catch (const std::bad_alloc&) { return -1; }
        RuntimeDiagnostics::Record(L"IMAGELIST: appended a decoded icon resource.");
        return static_cast<int>(list.images.size()) - 1;
    }
    if (static_cast<size_t>(index) >= list.images.size()) return -1;
    list.images[static_cast<size_t>(index)] = std::move(tile);
    RuntimeDiagnostics::Record(L"IMAGELIST: replaced an icon resource.");
    return index;
}

static int WINAPI BridgeImageListAddIcon(GuestImageList imageList, HICON icon)
{
    return BridgeImageListReplaceIcon(imageList, -1, icon);
}

bool Win32Bridge::Bridge::CopyGuestImageListImage(GuestImageList imageList, int index, MiniGdi::Surface* destination)
{
    if (!destination || index < 0) return false;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    if (found == g_imageLists.end() || static_cast<size_t>(index) >= found->second.images.size()) return false;
    const auto& list = found->second;
    const auto& image = list.images[static_cast<size_t>(index)];
    if (image.Empty()) return destination->Resize(list.width, list.height, MiniGdi::Transparent);
    try { *destination = image; return true; }
    catch (const std::bad_alloc&) { return false; }
}
HWND WINAPI Win32Bridge::Bridge::BridgeCreateToolbarEx(
    HWND parent,
    DWORD style,
    UINT identifier,
    int bitmapCount,
    HINSTANCE instance,
    UINT_PTR bitmapId,
    const void* buttons,
    int buttonCount,
    int buttonWidth,
    int buttonHeight,
    int bitmapWidth,
    int bitmapHeight,
    UINT structureSize)
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    DWORD error = ERROR_SUCCESS;
    if (!manager)
    {
        return nullptr;
    }
    const HWND toolbar = manager->CreateGuestWindow(0, L"ToolbarWindow32", L"",
        style | WS_CHILD, 0, 0, 100, GuestMetrics::ToolbarHeight, parent,
        reinterpret_cast<HMENU>(static_cast<ULONG_PTR>(identifier)), instance, nullptr, &error);
    if (!toolbar)
    {
        return nullptr;
    }
    manager->SendGuestMessage(toolbar, 0x041e, structureSize, 0, nullptr); // TB_BUTTONSTRUCTSIZE
    if (buttonWidth > 0 && buttonHeight > 0)
    {
        manager->SendGuestMessage(toolbar, 0x041f, 0,
            MAKELPARAM(buttonWidth, buttonHeight), nullptr); // TB_SETBUTTONSIZE
    }
    if (bitmapWidth > 0 && bitmapHeight > 0)
    {
        manager->SendGuestMessage(toolbar, 0x0420, 0,
            MAKELPARAM(bitmapWidth, bitmapHeight), nullptr); // TB_SETBITMAPSIZE
    }
    // CreateToolbarEx is also responsible for loading the caller's bitmap
    // strip.  Keeping only the button records leaves a correctly-sized but
    // visually empty toolbar, even though every command is present.  Model
    // the native TB_ADDBITMAP path with a bridge-owned image list so this
    // remains useful for any guest that uses the legacy helper.
    if (bitmapCount > 0 && bitmapId != 0)
    {
        const int imageWidth = bitmapWidth > 0
            ? bitmapWidth : GuestMetrics::DefaultBitmapExtent;
        const int imageHeight = bitmapHeight > 0
            ? bitmapHeight : GuestMetrics::DefaultBitmapExtent;
        const HBITMAP bitmap = BridgeLoadBitmapW(
            instance, reinterpret_cast<LPCWSTR>(bitmapId));
        if (bitmap)
        {
            const GuestImageList imageList = BridgeImageListCreate(
                imageWidth, imageHeight, 0, bitmapCount, 1);
            const int firstImage = imageList
                ? BridgeImageListAddMasked(imageList, bitmap, RGB(192, 192, 192))
                : -1;
            manager->Gdi().DeleteObject(
                static_cast<MiniGdi::ObjectHandle>(reinterpret_cast<ULONG_PTR>(bitmap)));
            if (firstImage >= 0)
            {
                manager->SendGuestMessage(toolbar, 0x0430, 0,
                    reinterpret_cast<LPARAM>(imageList), nullptr); // TB_SETIMAGELIST
            }
            else if (imageList)
            {
                BridgeImageListDestroy(imageList);
            }
        }
    }
    if (buttons && buttonCount > 0)
    {
        manager->SendGuestMessage(toolbar, 0x0444,
            static_cast<WPARAM>(buttonCount), reinterpret_cast<LPARAM>(buttons), nullptr); // TB_ADDBUTTONSW
    }
    manager->SendGuestMessage(toolbar, 0x0421, 0, 0, nullptr); // TB_AUTOSIZE
    return toolbar;
}
HWND WINAPI Win32Bridge::Bridge::BridgeCreateStatusWindowW(LONG style, LPCWSTR text, HWND parent, UINT identifier)
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    DWORD error = ERROR_SUCCESS;
    return manager ? manager->CreateGuestWindow(0, L"msctls_statusbar32", text ? text : L"",
        static_cast<DWORD>(style) | WS_CHILD | WS_VISIBLE,
        0, 0, 100, GuestMetrics::StatusBarHeight, parent,
        reinterpret_cast<HMENU>(static_cast<ULONG_PTR>(identifier)), nullptr, nullptr, &error) : nullptr;
}
#include "Bridge/PropertySheetShims.inl"

BOOL WINAPI Win32Bridge::Bridge::BridgeImageListRemove(GuestImageList imageList, int index)
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    if (found == g_imageLists.end()) return FALSE;
    auto& list = found->second;
    auto& images = list.images;
    if (index == -1)
    {
        images.clear();
        list.overlays.fill(-1);
        return TRUE;
    }
    if (index < 0 || static_cast<size_t>(index) >= images.size()) return FALSE;
    images.erase(images.begin() + index);
    for (auto& overlay : list.overlays)
    {
        if (overlay == index) overlay = -1;
        else if (overlay > index) --overlay;
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeImageListSetIconSize(
    GuestImageList imageList, int width, int height)
{
    if (width <= 0 || height <= 0 || width > 256 || height > 256) return FALSE;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    if (found == g_imageLists.end()) return FALSE;
    found->second.width = width;
    found->second.height = height;
    // Native ImageList_SetIconSize removes existing images.
    found->second.images.clear();
    found->second.overlays.fill(-1);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeImageListGetIconSize(
    GuestImageList imageList, int* width, int* height)
{
    if (!width || !height) return FALSE;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    if (found == g_imageLists.end()) return FALSE;
    *width = found->second.width;
    *height = found->second.height;
    return TRUE;
}

static BOOL WINAPI BridgeImageListGetImageRect(GuestImageList imageList, int index, RECT* output)
{
    if (!output || index < 0) return FALSE;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
    if (found == g_imageLists.end() || static_cast<size_t>(index) >= found->second.images.size()) return FALSE;
    *output = RECT{0, 0, found->second.width, found->second.height};
    return TRUE;
}

HICON WINAPI Win32Bridge::Bridge::BridgeImageListGetIcon(
    GuestImageList imageList, int index, UINT)
{
    MiniGdi::Surface image;
    return CopyGuestImageListImage(imageList, index, &image)
        ? StoreGuestIconPixels(image) : nullptr;
}

namespace
{
    COLORREF WINAPI BridgeImageListGetBkColor(GuestImageList imageList)
    {
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        return found == g_imageLists.end() ? NoMaskColor : found->second.background;
    }

    COLORREF WINAPI BridgeImageListSetBkColor(GuestImageList imageList, COLORREF color)
    {
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        if (found == g_imageLists.end()) return NoMaskColor;
        const auto previous = found->second.background;
        found->second.background = color;
        return previous;
    }

    BOOL WINAPI BridgeImageListSetOverlayImage(GuestImageList imageList, int index, int slot)
    {
        std::lock_guard<std::mutex> guard(g_imageListsLock);
        const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(imageList));
        if (found == g_imageLists.end()) return FALSE;
        auto& list = found->second;
        if (slot < 1 || static_cast<size_t>(slot) > list.overlays.size() ||
            index < -1 || (index >= 0 && static_cast<size_t>(index) >= list.images.size())) return FALSE;
        list.overlays[slot - 1] = index;
        return TRUE;
    }

    struct GuestImageListDraw
    {
        DWORD size;
        GuestImageList imageList;
        int image;
        HDC dc;
        int x, y, width, height;
        int sourceX, sourceY;
        COLORREF background, foreground;
        UINT style;
        DWORD rasterOp;
        DWORD state, frame;
        COLORREF effect;
    };
#if defined(_WIN64)
    static_assert(sizeof(GuestImageListDraw) == 88 && offsetof(GuestImageListDraw, state) == 72,
        "IMAGELISTDRAWPARAMS x64 ABI");
#endif

    bool ReadImageListDraw(const GuestImageListDraw* input, GuestImageListDraw* draw)
    {
        if (!input) return false;
        __try
        {
            const auto bytes = input->size;
            constexpr size_t legacySize = offsetof(GuestImageListDraw, state);
            if (bytes < legacySize) return false;
            memcpy(draw, input, bytes >= sizeof(*draw) ? sizeof(*draw) : legacySize);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    BOOL DrawImageList(const GuestImageListDraw& draw)
    {
        constexpr UINT transparent = 0x1, blend25 = 0x2, blend50 = 0x4, mask = 0x10;
        constexpr UINT rasterOperation = 0x40, overlayMask = 0xf00, scale = 0x2000, dpiScale = 0x4000;
        constexpr DWORD stateAlpha = 0x8;
        if (draw.image < 0 || draw.width < 0 || draw.height < 0 || draw.sourceX < 0 || draw.sourceY < 0 ||
            (draw.state & ~stateAlpha) || (draw.style & (rasterOperation | scale | dpiScale))) return FALSE;

        MiniGdi::Surface image, overlay;
        COLORREF listBackground = NoMaskColor;
        UINT listFlags = 0;
        try
        {
            std::lock_guard<std::mutex> guard(g_imageListsLock);
            const auto found = g_imageLists.find(reinterpret_cast<ULONG_PTR>(draw.imageList));
            if (found == g_imageLists.end() || static_cast<size_t>(draw.image) >= found->second.images.size()) return FALSE;
            const auto& list = found->second;
            listBackground = list.background;
            listFlags = list.flags;
            image = list.images[draw.image];
            if (image.Empty() && !image.Resize(list.width, list.height, MiniGdi::Transparent)) return FALSE;
            const auto slot = (draw.style & overlayMask) >> 8;
            if (slot && list.overlays[slot - 1] >= 0) overlay = list.images[list.overlays[slot - 1]];
        }
        catch (const std::bad_alloc&) { return FALSE; }

        const int availableWidth = image.Width() - draw.sourceX;
        const int availableHeight = image.Height() - draw.sourceY;
        const int width = draw.width ? (std::min)(draw.width, availableWidth) : availableWidth;
        const int height = draw.height ? (std::min)(draw.height, availableHeight) : availableHeight;
        if (width <= 0 || height <= 0) return FALSE;

        const bool imagePass = !(draw.style & mask);
        auto background = draw.background == DefaultImageListColor ? listBackground : draw.background;
        if (!imagePass || (draw.style & transparent)) background = NoMaskColor;
        const int tintPercent = !imagePass || !(listFlags & ImageListMask) ? 0
            : (draw.style & blend50) ? 50 : (draw.style & blend25) ? 25 : 0;
        const auto opacity = (draw.state & stateAlpha) ? (std::min<DWORD>)(draw.frame, 255) : 255u;
        if (!draw.sourceX && !draw.sourceY && width == image.Width() && height == image.Height() &&
            overlay.Empty() && background == NoMaskColor && !tintPercent && opacity == 255)
            return DrawGuestIconPixels(draw.dc, draw.x, draw.y, image, imagePass);

        MiniGdi::Surface output(width, height, MiniGdi::Transparent);
        if (output.Empty()) return FALSE;
        const auto asColor = [](COLORREF value)
        {
            return MiniGdi::MakeColor(GetRValue(value), GetGValue(value), GetBValue(value));
        };
        const auto backdrop = background == NoMaskColor ? MiniGdi::Transparent : asColor(background);
        const auto tint = draw.foreground == DefaultImageListColor ? BridgeGetSysColor(13 /* COLOR_HIGHLIGHT */)
            : draw.foreground;
        const auto mix = [tintPercent](std::uint8_t value, std::uint8_t color)
        {
            return static_cast<std::uint8_t>((value * (100 - tintPercent) + color * tintPercent + 50) / 100);
        };
        for (int row = 0; row < height; ++row)
        {
            for (int col = 0; col < width; ++col)
            {
                const int sourceX = draw.sourceX + col;
                const int sourceY = draw.sourceY + row;
                auto pixel = *image.PixelAt(sourceX, sourceY);
                if (const auto* extra = overlay.PixelAt(sourceX, sourceY))
                    pixel = MiniGdi::BlendSourceOver(*extra, pixel);
                auto alpha = static_cast<std::uint8_t>((MiniGdi::Alpha(pixel) * opacity + 127) / 255);
                if (tintPercent && tint != NoMaskColor)
                    pixel = MiniGdi::MakeColor(mix(MiniGdi::Red(pixel), GetRValue(tint)),
                        mix(MiniGdi::Green(pixel), GetGValue(tint)), mix(MiniGdi::Blue(pixel), GetBValue(tint)), alpha);
                else
                {
                    if (tintPercent) alpha = mix(alpha, 0);
                    pixel = (pixel & 0x00ffffffu) | (static_cast<MiniGdi::Color>(alpha) << 24);
                }
                *output.PixelAt(col, row) = MiniGdi::BlendSourceOver(pixel, backdrop);
            }
        }
        return DrawGuestIconPixels(draw.dc, draw.x, draw.y, output, imagePass);
    }

    BOOL WINAPI BridgeImageListDrawIndirect(const GuestImageListDraw* input)
    {
        GuestImageListDraw draw{};
        return ReadImageListDraw(input, &draw) && DrawImageList(draw);
    }

    BOOL WINAPI BridgeImageListDrawEx(GuestImageList imageList, int index, HDC dc, int x, int y,
        int width, int height, COLORREF background, COLORREF foreground, UINT style)
    {
        return DrawImageList({sizeof(GuestImageListDraw), imageList, index, dc, x, y, width, height,
            0, 0, background, foreground, style, 0, 0, 0, 0});
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeImageListDraw(
    GuestImageList imageList, int index, HDC dc, int x, int y, UINT style)
{
    return BridgeImageListDrawEx(imageList, index, dc, x, y, 0, 0,
        DefaultImageListColor, DefaultImageListColor, style);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeImageListGetImageInfo(
    GuestImageList imageList, int index, void* information)
{
    if (!information) return FALSE;
    MiniGdi::Surface image;
    if (!CopyGuestImageListImage(imageList, index, &image)) return FALSE;
    GuestWindowManager* manager = CurrentGuestWindowManager();
    if (!manager) return FALSE;
    const MiniGdi::BitmapHandle bitmap = manager->Gdi().CreateBitmap(
        image.Width(), image.Height(), MiniGdi::Transparent);
    MiniGdi::Surface* copy = manager->Gdi().GetBitmapSurface(bitmap);
    if (!bitmap || !copy) return FALSE;
    *copy = image;
    GuestImageInfo result{};
    result.image = reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(bitmap));
    result.imageRect = RECT{ 0, 0, image.Width(), image.Height() };
    *static_cast<GuestImageInfo*>(information) = result;
    return TRUE;
}

BOOL WINAPI BridgeImageListBeginDrag(GuestImageList imageList, int index, int x, int y)
{
    MiniGdi::Surface ignored;
    if (!CopyGuestImageListImage(imageList, index, &ignored)) return FALSE;
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    g_dragState = ImageListDragState{};
    g_dragState.imageList = imageList;
    g_dragState.image = index;
    g_dragState.hotspot = POINT{ x, y };
    g_dragState.visible = true;
    return TRUE;
}

void WINAPI BridgeImageListEndDrag()
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    g_dragState = ImageListDragState{};
}

BOOL WINAPI BridgeImageListDragEnter(HWND owner, int x, int y)
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    if (!g_dragState.imageList) return FALSE;
    g_dragState.owner = owner;
    g_dragState.position = POINT{ x, y };
    return TRUE;
}

BOOL WINAPI BridgeImageListDragMove(int x, int y)
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    if (!g_dragState.imageList) return FALSE;
    g_dragState.position = POINT{ x, y };
    return TRUE;
}

BOOL WINAPI BridgeImageListDragShowNolock(BOOL visible)
{
    std::lock_guard<std::mutex> guard(g_imageListsLock);
    if (!g_dragState.imageList) return FALSE;
    g_dragState.visible = visible != FALSE;
    return TRUE;
}

HRESULT WINAPI Win32Bridge::Bridge::BridgeDllGetVersion(GuestDllVersionInfo* versionInfo)
{
    if (!versionInfo || versionInfo->cbSize < sizeof(GuestDllVersionInfo))
    {
        return E_INVALIDARG;
    }
    versionInfo->dwMajorVersion = 6;
    versionInfo->dwMinorVersion = 0;
    versionInfo->dwBuildNumber = 0;
    versionInfo->dwPlatformID = VER_PLATFORM_WIN32_NT;
    return S_OK;
}

HRESULT WINAPI BridgeTaskDialogIndirect(const GuestTaskDialogConfig* source,
    int* selectedButton, int* selectedRadioButton, BOOL* verificationChecked)
{
    GuestTaskDialogConfig config{};
    if (!ReadTaskDialogConfig(source, &config)) return E_INVALIDARG;

    std::wstring title;
    std::wstring instruction;
    std::wstring content;
    std::wstring verification;
    std::wstring expanded;
    std::wstring footer;
    if (!ResolveTaskDialogText(config.instance, config.windowTitle, &title) ||
        !ResolveTaskDialogText(config.instance, config.mainInstruction, &instruction) ||
        !ResolveTaskDialogText(config.instance, config.content, &content) ||
        !ResolveTaskDialogText(config.instance, config.verificationText, &verification) ||
        !ResolveTaskDialogText(config.instance, config.expandedInformation, &expanded) ||
        !ResolveTaskDialogText(config.instance, config.footer, &footer))
    {
        return HRESULT_FROM_WIN32(ERROR_RESOURCE_NAME_NOT_FOUND);
    }
    if (!expanded.empty())
    {
        if (!content.empty()) content.append(L"\n\n");
        content.append(expanded);
    }
    if (!footer.empty())
    {
        if (!content.empty()) content.append(L"\n\n");
        content.append(footer);
    }

    std::vector<GuestTaskDialogButtonDescriptor> buttons;
    std::vector<std::wstring> buttonLabels;
    if (!ReadTaskDialogButtons(config.buttons, config.buttonCount,
        config.instance, &buttons, &buttonLabels)) return E_INVALIDARG;
    buttons.reserve(static_cast<size_t>(config.buttonCount) + 6);
    buttonLabels.reserve(static_cast<size_t>(config.buttonCount) + 6);
    auto containsButton = [&buttons](int identifier)
    {
        return std::any_of(buttons.begin(), buttons.end(),
            [identifier](const GuestTaskDialogButtonDescriptor& candidate)
            { return candidate.identifier == identifier; });
    };
    auto addCommonButton = [&](DWORD flag, int identifier, LPCWSTR label)
    {
        if ((config.commonButtons & flag) == 0 || containsButton(identifier)) return;
        buttonLabels.emplace_back(label);
        GuestTaskDialogButtonDescriptor button;
        button.identifier = identifier;
        buttons.push_back(button);
    };
    addCommonButton(TaskDialogCommonOk, IDOK, L"OK");
    addCommonButton(TaskDialogCommonYes, IDYES, L"Yes");
    addCommonButton(TaskDialogCommonNo, IDNO, L"No");
    addCommonButton(TaskDialogCommonCancel, IDCANCEL, L"Cancel");
    addCommonButton(TaskDialogCommonRetry, IDRETRY, L"Retry");
    addCommonButton(TaskDialogCommonClose, 8 /* IDCLOSE */, L"Close");
    if (buttons.empty())
    {
        buttonLabels.emplace_back(L"OK");
        GuestTaskDialogButtonDescriptor button;
        button.identifier = IDOK;
        buttons.push_back(button);
    }
    for (size_t index = 0; index < buttons.size(); ++index)
        buttons[index].text = buttonLabels[index].c_str();

    std::vector<GuestTaskDialogButtonDescriptor> radioButtons;
    std::vector<std::wstring> radioLabels;
    if (!ReadTaskDialogButtons(config.radioButtons, config.radioButtonCount,
        config.instance, &radioButtons, &radioLabels)) return E_INVALIDARG;

    GuestTaskDialogDescriptor descriptor;
    descriptor.owner = config.parent;
    descriptor.instance = config.instance;
    descriptor.title = title.empty() ? nullptr : title.c_str();
    descriptor.mainInstruction = instruction.empty() ? nullptr : instruction.c_str();
    descriptor.content = content.empty() ? nullptr : content.c_str();
    descriptor.buttons = buttons.data();
    descriptor.buttonCount = static_cast<UINT>(buttons.size());
    descriptor.defaultButton = config.defaultButton;
    descriptor.radioButtons = radioButtons.empty() ? nullptr : radioButtons.data();
    descriptor.radioButtonCount = static_cast<UINT>(radioButtons.size());
    descriptor.defaultRadioButton = config.defaultRadioButton;
    if ((config.flags & TaskDialogNoDefaultRadioButton) != 0)
    {
        descriptor.defaultRadioButton = 0;
    }
    else if (!radioButtons.empty() &&
        std::none_of(radioButtons.begin(), radioButtons.end(),
            [&descriptor](const GuestTaskDialogButtonDescriptor& candidate)
            { return candidate.identifier == descriptor.defaultRadioButton; }))
    {
        descriptor.defaultRadioButton = radioButtons[0].identifier;
    }
    descriptor.verificationText = verification.empty() ? nullptr : verification.c_str();
    descriptor.verificationChecked =
        (config.flags & TaskDialogVerificationChecked) != 0;
    descriptor.callback = config.callback;
    descriptor.callbackData = config.callbackData;

    int button = 0;
    int radio = 0;
    BOOL checked = FALSE;
    const HRESULT result = ShowGuestTaskDialog(descriptor, &button, &radio, &checked);
    if (FAILED(result)) return result;
    if (!WriteTaskDialogIntResult(selectedButton, button) ||
        !WriteTaskDialogIntResult(selectedRadioButton, radio) ||
        !WriteTaskDialogBooleanResult(verificationChecked, checked))
        return E_INVALIDARG;
    return S_OK;
}

HRESULT WINAPI BridgeTaskDialog(HWND parent, HINSTANCE instance,
    LPCWSTR windowTitle, LPCWSTR mainInstruction, LPCWSTR content,
    DWORD commonButtons, LPCWSTR, int* selectedButton)
{
    GuestTaskDialogConfig config{};
    config.size = sizeof(config);
    config.parent = parent;
    config.instance = instance;
    config.windowTitle = windowTitle;
    config.mainInstruction = mainInstruction;
    config.content = content;
    config.commonButtons = commonButtons;
    return BridgeTaskDialogIndirect(&config, selectedButton, nullptr, nullptr);
}

Win32Bridge::Bridge::ImportResolution Win32Bridge::Bridge::ResolveCommonControlsImport(const ImportedSymbol& symbol)
{
    auto resolution = CompatibilityCatalog::Resolve(symbol);
    if (_wcsicmp(symbol.library.c_str(), L"comctl32.dll") == 0 &&
        symbol.importedByOrdinal && (symbol.ordinal == 17 || symbol.ordinal == 345 ||
            (symbol.ordinal >= 380 && symbol.ordinal <= 381) ||
            (symbol.ordinal >= 410 && symbol.ordinal <= 413)))
    {
        switch (symbol.ordinal)
        {
        case 17: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitCommonControls); break;
        case 380: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadIconMetric); break;
        case 381: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadIconWithScaleDown); break;
        case 410: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowSubclass); break;
        case 411: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowSubclass); break;
        case 412: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemoveWindowSubclass); break;
        case 413: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDefSubclassProc); break;
        default: resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTaskDialogIndirect); break;
        }
        resolution.disposition = ImportDisposition::NeedsBridge;
        if (symbol.ordinal == 345)
            resolution.note = L"COMCTL32 v6 TaskDialogIndirect: virtual modal dialog with custom/common buttons and callbacks.";
        else if (symbol.ordinal == 380 || symbol.ordinal == 381)
            resolution.note = L"COMCTL32 v6 icon loader: resolves resource/file icons through the guest image pipeline.";
        else if (symbol.ordinal >= 410 && symbol.ordinal <= 413)
            resolution.note = L"COMCTL32 subclass chain with re-entrant DefSubclassProc semantics.";
        else
            resolution.note = L"Common-controls bootstrap: uses bridge-owned controls rather than a desktop DLL.";
    }
    else if (_wcsicmp(symbol.library.c_str(), L"uxtheme.dll") == 0 && !symbol.importedByOrdinal)
    {
        if (_wcsicmp(symbol.name.c_str(), L"openthemedata") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenThemeData);
        else if (_wcsicmp(symbol.name.c_str(), L"openthemedataex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenThemeDataEx);
        else if (_wcsicmp(symbol.name.c_str(), L"closethemedata") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseThemeData);
        else if (_wcsicmp(symbol.name.c_str(), L"isthemepartdefined") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsThemePartDefined);
        else if (_wcsicmp(symbol.name.c_str(), L"isthemebackgroundpartiallytransparent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsThemeBackgroundPartiallyTransparent);
        else if (_wcsicmp(symbol.name.c_str(), L"getwindowtheme") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowTheme);
        else if (_wcsicmp(symbol.name.c_str(), L"isthemeactive") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsThemeActive);
        else if (_wcsicmp(symbol.name.c_str(), L"isappthemed") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsAppThemed);
        else if (_wcsicmp(symbol.name.c_str(), L"setwindowtheme") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowTheme);
        else if (_wcsicmp(symbol.name.c_str(), L"drawthemebackground") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawThemeBackground);
        else if (_wcsicmp(symbol.name.c_str(), L"drawthemebackgroundex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawThemeBackgroundEx);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemecolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeColor);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemesyscolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeSysColor);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemesyscolorbrush") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeSysColorBrush);
        else if (_wcsicmp(symbol.name.c_str(), L"beginbufferedanimation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBeginBufferedAnimation);
        else if (_wcsicmp(symbol.name.c_str(), L"endbufferedanimation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndBufferedAnimation);
        else if (_wcsicmp(symbol.name.c_str(), L"bufferedpaintrenderanimation") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBufferedPaintRenderAnimation);
        else if (_wcsicmp(symbol.name.c_str(), L"bufferedpaintstopallanimations") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBufferedPaintStopAllAnimations);
        else if (_wcsicmp(symbol.name.c_str(), L"drawthemeparentbackground") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawThemeParentBackground);
        else if (_wcsicmp(symbol.name.c_str(), L"drawthemetextex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawThemeTextEx);
        else if (_wcsicmp(symbol.name.c_str(), L"drawthemetext") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawThemeText);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemetextextent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeTextExtent);
        else if (_wcsicmp(symbol.name.c_str(), L"enablethemedialogtexture") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnableThemeDialogTexture);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemebackgroundcontentrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeBackgroundContentRect);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemefont") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeFont);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemepartsize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemePartSize);
        else if (_wcsicmp(symbol.name.c_str(), L"getthemetransitionduration") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetThemeTransitionDuration);
        if (resolution.targetAddress)
        {
            resolution.disposition = ImportDisposition::NeedsBridge;
            resolution.note = L"Activation-context-aware virtual theme API.";
        }
    }
    else if (_wcsicmp(symbol.library.c_str(), L"comctl32.dll") == 0 && !symbol.importedByOrdinal)
    {
        if (_wcsicmp(symbol.name.c_str(), L"initcommoncontrolsex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInitCommonControlsEx);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_create") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListCreate);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_destroy") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDestroy);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_addmasked") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListAddMasked);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_add") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListAdd);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_addicon") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListAddIcon);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_replace") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListReplace);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_copy") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListCopy);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_duplicate") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDuplicate);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_setimagecount") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListSetImageCount);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_getimagerect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListGetImageRect);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_loadimage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListLoadImageA);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_loadimagea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListLoadImageA);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_loadimagew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListLoadImageW);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_getbkcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListGetBkColor);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_setbkcolor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListSetBkColor);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_setoverlayimage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListSetOverlayImage);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_drawex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDrawEx);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_drawindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDrawIndirect);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_getimagecount") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListGetImageCount);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_replaceicon") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListReplaceIcon);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_remove") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListRemove);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_seticonsize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListSetIconSize);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_geticonsize") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListGetIconSize);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_geticon") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListGetIcon);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_draw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDraw);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_getimageinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListGetImageInfo);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_begindrag") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListBeginDrag);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_enddrag") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListEndDrag);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_dragenter") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDragEnter);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_dragmove") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDragMove);
        else if (_wcsicmp(symbol.name.c_str(), L"imagelist_dragshownolock") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeImageListDragShowNolock);
        else if (_wcsicmp(symbol.name.c_str(), L"_trackmouseevent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTrackMouseEvent);
        else if (_wcsicmp(symbol.name.c_str(), L"createtoolbarex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateToolbarEx);
        else if (_wcsicmp(symbol.name.c_str(), L"createstatuswindoww") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateStatusWindowW);
        else if (_wcsicmp(symbol.name.c_str(), L"makedraglist") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMakeDragList);
        else if (_wcsicmp(symbol.name.c_str(), L"drawinsert") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawInsert);
        else if (_wcsicmp(symbol.name.c_str(), L"lbitemfrompt") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeListBoxItemFromPoint);
        else if (_wcsicmp(symbol.name.c_str(), L"propertysheetw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePropertySheetW);
        else if (_wcsicmp(symbol.name.c_str(), L"propertysheeta") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePropertySheetA);
        else if (_wcsicmp(symbol.name.c_str(), L"createpropertysheetpagea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePropertySheetPageA);
        else if (_wcsicmp(symbol.name.c_str(), L"destroypropertysheetpage") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyPropertySheetPage);
        else if (_wcsicmp(symbol.name.c_str(), L"createpropertysheetpagew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePropertySheetPageW);
        else if (_wcsicmp(symbol.name.c_str(), L"dllgetversion") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDllGetVersion);
        else if (_wcsicmp(symbol.name.c_str(), L"drawshadowtext") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawShadowText);
        else if (_wcsicmp(symbol.name.c_str(), L"loadiconmetric") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadIconMetric);
        else if (_wcsicmp(symbol.name.c_str(), L"loadiconwithscaledown") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadIconWithScaleDown);
        else if (_wcsicmp(symbol.name.c_str(), L"taskdialog") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTaskDialog);
        else if (_wcsicmp(symbol.name.c_str(), L"taskdialogindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTaskDialogIndirect);
        if (resolution.targetAddress)
        {
            resolution.disposition = ImportDisposition::NeedsBridge;
            resolution.note = L"Common-controls adapter: guest-owned image lists and virtual toolbar/status controls.";
        }
    }
    return resolution;
}
