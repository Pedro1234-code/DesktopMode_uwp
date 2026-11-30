namespace
{
    // The catalog drives both the typed entry points and the resolver table.
    // The macro bodies below use the Windows x64 ABI. Opaque objects are passed
    // as pointers and unscoped Windows enums occupy an int.
#define OPTIONAL_API_STUBS(X) \
    X(L"dwmapi.dll", HRESULT, DwmIsCompositionEnabled, (BOOL* enabled), \
        if (!enabled) return E_POINTER; *enabled = FALSE; return S_OK;) \
    X(L"dwmapi.dll", BOOL, DwmDefWindowProc, (HWND, UINT, WPARAM, LPARAM, LRESULT* result), \
        if (result) *result = 0; return FALSE;) \
    X(L"dwmapi.dll", HRESULT, DwmExtendFrameIntoClientArea, (HWND, const void*), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmEnableBlurBehindWindow, (HWND, const void*), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmGetWindowAttribute, (HWND, DWORD, void*, DWORD), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmFlush, (), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmInvalidateIconicBitmaps, (HWND), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmSetIconicThumbnail, (HWND, HBITMAP, DWORD), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmSetIconicLivePreviewBitmap, (HWND, HBITMAP, POINT*, DWORD), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmEnableComposition, (UINT), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmEnableMMCSS, (BOOL), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmGetCompositionTimingInfo, (HWND, void*), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmRegisterThumbnail, (HWND, HWND, HANDLE* thumbnail), \
        if (thumbnail) *thumbnail = nullptr; return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmUnregisterThumbnail, (HANDLE), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmUpdateThumbnailProperties, (HANDLE, const void*), return E_NOTIMPL;) \
    X(L"dwmapi.dll", HRESULT, DwmQueryThumbnailSourceSize, (HANDLE, SIZE* size), \
        if (size) *size = {}; return E_NOTIMPL;) \
    X(L"uxtheme.dll", HRESULT, BufferedPaintInit, (), return E_NOTIMPL;) \
    X(L"uxtheme.dll", HRESULT, BufferedPaintUnInit, (), return E_NOTIMPL;) \
    X(L"uxtheme.dll", HANDLE, BeginBufferedPaint, (HDC, const RECT*, int, void*, HDC* output), \
        if (output) *output = nullptr; BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return nullptr;) \
    X(L"uxtheme.dll", HRESULT, EndBufferedPaint, (HANDLE, BOOL), return E_NOTIMPL;) \
    X(L"uxtheme.dll", HRESULT, BufferedPaintClear, (HANDLE, const RECT*), return E_NOTIMPL;) \
    X(L"uxtheme.dll", HRESULT, BufferedPaintSetAlpha, (HANDLE, const RECT*, BYTE), return E_NOTIMPL;) \
    X(L"uxtheme.dll", HRESULT, GetBufferedPaintBits, (HANDLE, RGBQUAD** bits, int* stride), \
        if (bits) *bits = nullptr; if (stride) *stride = 0; return E_NOTIMPL;) \
    X(L"uxtheme.dll", BOOL, BufferedPaintRenderAnimation, (HWND, HDC), return FALSE;) \
    X(L"uxtheme.dll", HRESULT, BufferedPaintStopAllAnimations, (HWND), return E_NOTIMPL;) \
    X(L"uxtheme.dll", HDC, GetBufferedPaintDC, (HANDLE), return nullptr;) \
    X(L"uxtheme.dll", HDC, GetBufferedPaintTargetDC, (HANDLE), return nullptr;) \
    X(L"uxtheme.dll", HRESULT, GetBufferedPaintTargetRect, (HANDLE, RECT* rect), \
        if (rect) *rect = {}; return E_NOTIMPL;) \
    X(L"uxtheme.dll", HANDLE, BeginBufferedAnimation, (HWND, HDC, const RECT*, int, void*, void*, HDC* from, HDC* to), \
        if (from) *from = nullptr; if (to) *to = nullptr; return nullptr;) \
    X(L"uxtheme.dll", HRESULT, EndBufferedAnimation, (HANDLE, BOOL), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, RegisterApplicationRestart, (LPCWSTR, DWORD), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, UnregisterApplicationRestart, (), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, RegisterApplicationRecoveryCallback, (DWORD (WINAPI*)(void*), void*, DWORD, DWORD), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, UnregisterApplicationRecoveryCallback, (), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, WerRegisterMemoryBlock, (void*, DWORD), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, WerUnregisterMemoryBlock, (void*), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, WerRegisterFile, (LPCWSTR, int, DWORD), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, WerUnregisterFile, (LPCWSTR), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, WerRegisterRuntimeExceptionModule, (LPCWSTR, void*), return E_NOTIMPL;) \
    X(L"kernel32.dll", HRESULT, WerUnregisterRuntimeExceptionModule, (LPCWSTR, void*), return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportCreate, (LPCWSTR, int, void*, HANDLE* report), \
        if (report) *report = nullptr; return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportCloseHandle, (HANDLE), return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportSetParameter, (HANDLE, DWORD, LPCWSTR, LPCWSTR), return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportSubmit, (HANDLE, int, DWORD, int*), return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportAddFile, (HANDLE, LPCWSTR, int, DWORD), return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportAddDump, (HANDLE, HANDLE, HANDLE, int, void*, void*, DWORD), return E_NOTIMPL;) \
    X(L"wer.dll", HRESULT, WerReportSetUIOption, (HANDLE, int, LPCWSTR), return E_NOTIMPL;) \
    X(L"user32.dll", HANDLE, RegisterPowerSettingNotification, (HANDLE, const GUID*, DWORD), \
        BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return nullptr;) \
    X(L"user32.dll", BOOL, UnregisterPowerSettingNotification, (HANDLE), \
        BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED); return FALSE;) \
    X(L"powrprof.dll", DWORD, PowerGetActiveScheme, (HKEY, GUID** scheme), \
        if (scheme) *scheme = nullptr; return ERROR_NOT_SUPPORTED;) \
    X(L"powrprof.dll", DWORD, PowerReadACValueIndex, (HKEY, const GUID*, const GUID*, const GUID*, DWORD* value), \
        if (value) *value = 0; return ERROR_NOT_SUPPORTED;) \
    X(L"powrprof.dll", DWORD, PowerReadDCValueIndex, (HKEY, const GUID*, const GUID*, const GUID*, DWORD* value), \
        if (value) *value = 0; return ERROR_NOT_SUPPORTED;)

#define OPTIONAL_STUB_WIDE(literal) L##literal
#define OPTIONAL_STUB_NAME(name) OPTIONAL_STUB_WIDE(#name)
#define DEFINE_OPTIONAL_STUB_WITH_ORDINAL(library, type, name, ordinal, parameters, body) \
    type WINAPI OptionalStub##name parameters \
    { \
        RuntimeDiagnostics::RecordStubCall(BridgeGetCurrentProcessId(), library, OPTIONAL_STUB_NAME(name), ordinal); \
        body \
    }
#define DEFINE_OPTIONAL_STUB(library, type, name, parameters, body) \
    DEFINE_OPTIONAL_STUB_WITH_ORDINAL(library, type, name, 0, parameters, body)
    OPTIONAL_API_STUBS(DEFINE_OPTIONAL_STUB)
#define X DEFINE_OPTIONAL_STUB_WITH_ORDINAL
#include "Bridge/GeneratedTypedApiStubs.inl"
#undef X
#undef DEFINE_OPTIONAL_STUB
#undef DEFINE_OPTIONAL_STUB_WITH_ORDINAL

    ImportResolution ResolveOptionalApiStub(const ImportedSymbol& symbol)
    {
        if (symbol.importedByOrdinal) return {};
        struct Entry
        {
            const wchar_t* library;
            const wchar_t* name;
            ULONGLONG address;
        };
        static const Entry entries[] = {
#define REGISTER_OPTIONAL_STUB(library, type, name, parameters, body) \
            { library, OPTIONAL_STUB_NAME(name), reinterpret_cast<ULONGLONG>(&OptionalStub##name) },
            OPTIONAL_API_STUBS(REGISTER_OPTIONAL_STUB)
#define X(library, type, name, ordinal, parameters, body) \
            REGISTER_OPTIONAL_STUB(library, type, name, parameters, body)
#include "Bridge/GeneratedTypedApiStubs.inl"
#undef X
#undef REGISTER_OPTIONAL_STUB
        };
        for (const auto& entry : entries)
        {
            if (symbol.name == entry.name && _wcsicmp(symbol.library.c_str(), entry.library) == 0)
                return { ImportDisposition::NeedsBridge, L"Optional stub; runtime logs the first call.", entry.address, true };
        }
        return {};
    }
#undef OPTIONAL_API_STUBS
#undef OPTIONAL_STUB_NAME
#undef OPTIONAL_STUB_WIDE
}
