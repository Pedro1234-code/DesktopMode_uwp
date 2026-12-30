#include "pch.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge\\User32Shims.h"
#include "Bridge\\Win32Shims.h"

#include "Bridge\\GuestWindow.h"
#include "Bridge\\GDI\\Gdi32Shims.h"
#include "Bridge\\Kernel32Shims.h"
#include "Bridge\\GDI\\MiniGdi.h"
#include "Bridge/GuestMetrics.h"
#include "Bridge/GuestAtoms.h"
#include "Bridge/GuestResources.h"
#include "Bridge/GuestStorage.h"
#include "Bridge/GuestRuntime.h"
#include "Bridge/GuestKernel.h"
#include "Bridge/DialogResources.h"
#include "Bridge/RuntimeDiagnostics.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wincodec.h>
#include <wrl/client.h>

using namespace Win32Bridge::Bridge;

namespace
{
    constexpr DWORD GuestExitException = 0xE0424242u;
    using GuestHookProc = LRESULT (CALLBACK*)(int, WPARAM, LPARAM);

    bool CanSendGuestMessageAsynchronously(UINT message, WPARAM wParam)
    {
        // USER32 rejects system messages that require synchronous dispatch.
        // Private messages carry application-defined values unchanged.
        switch (message)
        {
        case WM_DEVICECHANGE:
            if ((wParam & 0x8000) == 0) return true;
            break;
        case WM_CREATE:
        case WM_SETTEXT:
        case WM_GETTEXT:
        case WM_GETTEXTLENGTH:
        case WM_WININICHANGE:
        case WM_DEVMODECHANGE:
        case WM_GETMINMAXINFO:
        case WM_DRAWITEM:
        case WM_MEASUREITEM:
        case WM_DELETEITEM:
        case WM_COMPAREITEM:
        case WM_WINDOWPOSCHANGING:
        case WM_WINDOWPOSCHANGED:
        case WM_COPYDATA:
        case WM_HELP:
        case WM_STYLECHANGING:
        case WM_STYLECHANGED:
        case WM_NCCREATE:
        case WM_NCCALCSIZE:
        case WM_GETDLGCODE:
        case WM_INITDIALOG:
        case EM_GETSEL:
        case EM_GETRECT:
        case EM_SETRECT:
        case EM_SETRECTNP:
        case EM_REPLACESEL:
        case EM_GETLINE:
        case EM_SETTABSTOPS:
        case SBM_GETRANGE:
        case SBM_SETSCROLLINFO:
        case SBM_GETSCROLLINFO:
        case SBM_GETSCROLLBARINFO:
        case CB_GETEDITSEL:
        case CB_ADDSTRING:
        case CB_DIR:
        case CB_GETLBTEXT:
        case CB_INSERTSTRING:
        case CB_FINDSTRING:
        case CB_SELECTSTRING:
        case CB_GETDROPPEDCONTROLRECT:
        case CB_FINDSTRINGEXACT:
        case CB_GETCOMBOBOXINFO:
        case LB_ADDSTRING:
        case LB_INSERTSTRING:
        case LB_GETTEXT:
        case LB_SELECTSTRING:
        case LB_DIR:
        case LB_FINDSTRING:
        case LB_GETSELITEMS:
        case LB_SETTABSTOPS:
        case LB_ADDFILE:
        case LB_GETITEMRECT:
        case LB_FINDSTRINGEXACT:
        case WM_NEXTMENU:
        case WM_SIZING:
        case WM_MOVING:
        case WM_MDICREATE:
        case WM_MDIGETACTIVE:
        case WM_ASKCBFORMATNAME:
        case WM_GETTITLEBARINFOEX:
            break;
        default:
            return true;
        }
        constexpr DWORD MessageSyncOnlyError = 1159; // ERROR_MESSAGE_SYNC_ONLY.
        BridgeSetLastError(MessageSyncOnlyError);
        return false;
    }

    void ResetGuestHookState();

    constexpr DWORD BitmapCompressionAlphaBitFields = 6;
    constexpr DWORD GuestBitmapV4HeaderSize = 108;
    constexpr size_t GuestBitmapV4RedMaskOffset = 40;
    constexpr UINT DrawIconMask = 0x0001;
    constexpr UINT DrawIconImage = 0x0002;
    constexpr UINT DrawIconNormal = DrawIconMask | DrawIconImage;
    constexpr int MaximumGuestSystemColor = 30;
    constexpr ULONG_PTR GuestCursorToken = 0x7fff1000;
    constexpr ULONG_PTR GuestIconToken = 0x7fff2000;
    ULONG_PTR g_nextGuestCursor = GuestCursorToken + 1;
    ULONG_PTR g_nextGuestIcon = GuestIconToken + 1;
    std::mutex g_iconLock;
    std::unordered_map<ULONG_PTR, MiniGdi::Surface> g_guestIcons;
    struct GuestCursorRecord final
    {
        MiniGdi::Surface image;
        POINT hotspot{};
        DWORD systemIdentifier = 0;
    };
    std::mutex g_cursorLock;
    std::unordered_map<ULONG_PTR, GuestCursorRecord> g_guestCursors;
    thread_local ULONG_PTR g_currentGuestCursor = 0;
    std::mutex g_ansiClassStringLock;
    std::unordered_map<std::wstring, std::string> g_ansiClassStrings;

    // DPI_AWARENESS_CONTEXT is an opaque pseudo-handle on desktop Windows.
    // The UWP SDK does not consistently expose the typedef/constants, so keep
    // the ABI as HANDLE and use the documented pseudo-handle values.
    constexpr LONG_PTR GuestDpiAwarenessSystem = -2;
    // C++/CX forbids dynamically initialized thread-local pointer data. Keep
    // the opaque pseudo-handle as its integral representation and cast only at
    // the ABI boundary.
    thread_local LONG_PTR g_guestThreadDpiAwareness = GuestDpiAwarenessSystem;
    std::atomic<int> g_guestProcessDpiAwareness{ 1 }; // PROCESS_SYSTEM_DPI_AWARE.

#pragma pack(push, 2)
    struct GuestBitmapFileHeader final
    {
        WORD type;
        DWORD size;
        WORD reserved1;
        WORD reserved2;
        DWORD pixelOffset;
    };
#pragma pack(pop)

    struct GuestBitmapCoreHeader final
    {
        DWORD size;
        WORD width;
        WORD height;
        WORD planes;
        WORD bitCount;
    };

    static_assert(sizeof(GuestBitmapFileHeader) == 14, "BITMAPFILEHEADER ABI mismatch");
    static_assert(sizeof(GuestBitmapCoreHeader) == 12, "BITMAPCOREHEADER ABI mismatch");

    bool IsUserLibrary(const std::wstring& library)
    {
        return _wcsicmp(library.c_str(), L"user32.dll") == 0 ||
            _wcsnicmp(library.c_str(), L"api-ms-win-ntuser-", 18) == 0 ||
            _wcsnicmp(library.c_str(), L"ext-ms-win-ntuser-", 18) == 0;
    }

    GuestWindowManager* CurrentManagerOrFail()
    {
        GuestWindowManager* manager = CurrentGuestWindowManager();
        if (!manager)
        {
            BridgeSetLastError(ERROR_INVALID_FUNCTION);
        }
        return manager;
    }

    LPCSTR PersistentAnsiClassString(LPCWSTR text)
    {
        if (!text) return nullptr;
        if (reinterpret_cast<ULONG_PTR>(text) <= 0xffff)
            return reinterpret_cast<LPCSTR>(text);
        const int count = ::WideCharToMultiByte(
            CP_ACP, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (count <= 0) return nullptr;
        std::string converted(static_cast<size_t>(count), '\0');
        if (::WideCharToMultiByte(CP_ACP, 0, text, -1, &converted[0], count,
            nullptr, nullptr) != count) return nullptr;
        converted.resize(static_cast<size_t>(count - 1));
        std::lock_guard<std::mutex> guard(g_ansiClassStringLock);
        const auto inserted = g_ansiClassStrings.emplace(text, std::move(converted));
        return inserted.first->second.c_str();
    }

    MiniGdi::ObjectHandle FromGuestObject(HGDIOBJ object)
    {
        const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(object);
        if (raw == 0 || raw > static_cast<ULONG_PTR>((std::numeric_limits<MiniGdi::ObjectHandle>::max)()))
        {
            return MiniGdi::InvalidObject;
        }
        return static_cast<MiniGdi::ObjectHandle>(raw);
    }

    // CallWindowProcW is also a guest-to-guest callback. Keep the SEH scope
    // free of C++ objects so a broken subclass procedure cannot terminate the
    // UWP host while handling a navigation/control notification.
    LRESULT InvokeGuestSubclassProcedure(
        GuestAbi::WndProc procedure,
        HWND window,
        UINT message,
        WPARAM wParam,
        LPARAM lParam,
        DWORD* exceptionCode)
    {
        if (exceptionCode)
        {
            *exceptionCode = ERROR_SUCCESS;
        }
        __try
        {
            LRESULT result = 0;
            if (!InvokeCrtFunction(&result, procedure, window, message, wParam, lParam))
            { if (exceptionCode) *exceptionCode = CrtGuestTerminationCode; }
            return result;
        }
        __except (GetExceptionCode() == GuestExitException
            ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER)
        {
            if (exceptionCode)
            {
                *exceptionCode = GetExceptionCode();
            }
            return 0;
        }
    }

    LRESULT InvokeGuestHookProcedure(
        GuestHookProc procedure,
        int code,
        WPARAM wParam,
        LPARAM lParam,
        DWORD* exceptionCode)
    {
        if (exceptionCode) *exceptionCode = ERROR_SUCCESS;
        __try
        {
            LRESULT result = 0;
            if (!InvokeCrtFunction(&result, procedure, code, wParam, lParam))
            { if (exceptionCode) *exceptionCode = CrtGuestTerminationCode; }
            return result;
        }
        __except (GetExceptionCode() == GuestExitException
            ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER)
        {
            if (exceptionCode) *exceptionCode = GetExceptionCode();
            return 0;
        }
    }

    // CallWindowProc can form a cycle without returning to the window
    // manager (for example A -> saved B -> stale A).  ReactOS relies on a
    // valid saved-procedure chain; reject only a repeatedly identical edge so
    // ordinary nested window messages remain legal.
    struct GuestCallWindowProcFrame final
    {
        GuestAbi::WndProc procedure = nullptr;
        HWND window = nullptr;
        UINT message = 0;
        GuestCallWindowProcFrame* previous = nullptr;
    };

    thread_local GuestCallWindowProcFrame* g_guestCallWindowProcFrame = nullptr;
    constexpr unsigned int MaximumGuestCallWindowProcDepth = 64;
    constexpr unsigned int MaximumRepeatedGuestCallWindowProc = 12;

    bool IsRunawayGuestCallWindowProc(
        GuestAbi::WndProc procedure,
        HWND window,
        UINT message)
    {
        unsigned int depth = 0;
        unsigned int repeated = 0;
        for (GuestCallWindowProcFrame* frame = g_guestCallWindowProcFrame;
            frame; frame = frame->previous)
        {
            ++depth;
            if (frame->procedure == procedure && frame->window == window &&
                frame->message == message)
            {
                ++repeated;
            }
        }
        return depth >= MaximumGuestCallWindowProcDepth ||
            repeated >= MaximumRepeatedGuestCallWindowProc;
    }

    class GuestCallWindowProcScope final
    {
    public:
        GuestCallWindowProcScope(
            GuestAbi::WndProc procedure,
            HWND window,
            UINT message)
        {
            m_frame.procedure = procedure;
            m_frame.window = window;
            m_frame.message = message;
            m_frame.previous = g_guestCallWindowProcFrame;
            g_guestCallWindowProcFrame = &m_frame;
        }

        ~GuestCallWindowProcScope()
        {
            g_guestCallWindowProcFrame = m_frame.previous;
        }

        GuestCallWindowProcScope(const GuestCallWindowProcScope&) = delete;
        GuestCallWindowProcScope& operator=(const GuestCallWindowProcScope&) = delete;

    private:
        GuestCallWindowProcFrame m_frame;
    };

    template<typename T>
    bool CopyUser32Value(const T* source, T* destination)
    {
        if (!source || !destination) return false;
        __try
        {
            *destination = *source;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool IsGuestSystemColor(int color)
    {
        return color >= 0 && color <= MaximumGuestSystemColor;
    }

    MiniGdi::Color GuestSystemColor(int color)
    {
        // Stable colors make traditional Win32 code deterministic on Xbox and
        // avoid exposing a host theme object through a guest COLORREF.
        switch (color)
        {
        case 1:  // COLOR_BACKGROUND
        case 6:  // COLOR_WINDOWFRAME
        case 7:  // COLOR_MENUTEXT
        case 8:  // COLOR_WINDOWTEXT
        case 18: // COLOR_BTNTEXT
            return MiniGdi::OpaqueBlack;
        case 9:  // COLOR_CAPTIONTEXT
        case 14: // COLOR_HIGHLIGHTTEXT
        case 20: // COLOR_BTNHIGHLIGHT
            return MiniGdi::OpaqueWhite;
        case 13: // COLOR_HIGHLIGHT
        case 26: // COLOR_HOTLIGHT
            return MiniGdi::MakeColor(0, 120, 215);
        case 16: // COLOR_BTNSHADOW
        case 17: // COLOR_GRAYTEXT
        case 21: // COLOR_3DDKSHADOW
            return MiniGdi::MakeColor(128, 128, 128);
        case 15: // COLOR_BTNFACE / COLOR_3DFACE
        case 22: // COLOR_3DLIGHT
        case 24: // COLOR_INFOBK
            return MiniGdi::MakeColor(240, 240, 240);
        case 0:  // COLOR_SCROLLBAR
        case 2:  // COLOR_ACTIVECAPTION
        case 3:  // COLOR_INACTIVECAPTION
        case 4:  // COLOR_MENU
        case 10: // COLOR_ACTIVEBORDER
        case 11: // COLOR_INACTIVEBORDER
        case 12: // COLOR_APPWORKSPACE
        case 19: // COLOR_INACTIVECAPTIONTEXT
        case 23: // COLOR_3DHILIGHT
        case 25: // COLOR_INFOTEXT
        case 27: // COLOR_GRADIENTACTIVECAPTION
        case 28: // COLOR_GRADIENTINACTIVECAPTION
        case 29: // COLOR_MENUHILIGHT
        case 30: // COLOR_MENUBAR
        case 5:  // COLOR_WINDOW
        default:
            return MiniGdi::OpaqueWhite;
        }
    }

    COLORREF GuestColorRef(int color)
    {
        const MiniGdi::Color value = GuestSystemColor(color);
        return static_cast<COLORREF>(MiniGdi::Red(value)) |
            (static_cast<COLORREF>(MiniGdi::Green(value)) << 8) |
            (static_cast<COLORREF>(MiniGdi::Blue(value)) << 16);
    }

    bool DecodeEncodedImage(
        const BYTE* data,
        size_t size,
        MiniGdi::Surface* image,
        int requestedWidth = 0,
        int requestedHeight = 0)
    {
        using Microsoft::WRL::ComPtr;
        if (!data || !image || size == 0 || size > MAXDWORD)
        {
            return false;
        }
        ComPtr<IWICImagingFactory> factory;
        HRESULT result = ::CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory));
        if (FAILED(result)) return false;
        ComPtr<IWICStream> stream;
        if (FAILED(factory->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size))))
        {
            return false;
        }
        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder))) return false;
        UINT frameCount = 0;
        if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount == 0) return false;
        ComPtr<IWICBitmapFrameDecode> frame;
        int bestDistance = (std::numeric_limits<int>::max)();
        for (UINT index = 0; index < frameCount; ++index)
        {
            ComPtr<IWICBitmapFrameDecode> candidate;
            UINT candidateWidth = 0;
            UINT candidateHeight = 0;
            if (FAILED(decoder->GetFrame(index, &candidate)) ||
                FAILED(candidate->GetSize(&candidateWidth, &candidateHeight)) ||
                candidateWidth == 0 || candidateHeight == 0) continue;
            const int targetWidth = requestedWidth > 0 ? requestedWidth : static_cast<int>(candidateWidth);
            const int targetHeight = requestedHeight > 0 ? requestedHeight : static_cast<int>(candidateHeight);
            const int distance = abs(static_cast<int>(candidateWidth) - targetWidth) +
                abs(static_cast<int>(candidateHeight) - targetHeight);
            if (!frame || distance < bestDistance)
            {
                frame = std::move(candidate);
                bestDistance = distance;
            }
        }
        if (!frame) return false;
        UINT width = 0;
        UINT height = 0;
        if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
            width > 4096 || height > 4096) return false;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
            !image->Resize(static_cast<int>(width), static_cast<int>(height), MiniGdi::Transparent))
        {
            return false;
        }
        const size_t stride = static_cast<size_t>(width) * sizeof(MiniGdi::Color);
        const size_t bytes = stride * height;
        return bytes <= MAXDWORD && SUCCEEDED(converter->CopyPixels(
            nullptr, static_cast<UINT>(stride), static_cast<UINT>(bytes),
            reinterpret_cast<BYTE*>(image->Data())));
    }

    BYTE ExpandMaskedChannel(DWORD value, DWORD mask)
    {
        if (mask == 0) return 0;
        unsigned shift = 0;
        while (((mask >> shift) & 1u) == 0u && shift < 31) ++shift;
        const DWORD normalizedMask = mask >> shift;
        const DWORD component = (value & mask) >> shift;
        return static_cast<BYTE>((component * 255u + normalizedMask / 2u) / normalizedMask);
    }

    bool DecodeBitmapResourceWithWic(
        const BYTE* dib,
        size_t dibSize,
        size_t pixelOffset,
        MiniGdi::Surface* image)
    {
        if (!dib || !image || pixelOffset > dibSize ||
            dibSize > MAXDWORD - sizeof(GuestBitmapFileHeader)) return false;
        std::vector<BYTE> file(sizeof(GuestBitmapFileHeader) + dibSize);
        GuestBitmapFileHeader header{};
        header.type = 0x4d42;
        header.size = static_cast<DWORD>(file.size());
        header.pixelOffset = static_cast<DWORD>(sizeof(header) + pixelOffset);
        memcpy(file.data(), &header, sizeof(header));
        memcpy(file.data() + sizeof(header), dib, dibSize);
        return DecodeEncodedImage(file.data(), file.size(), image);
    }

    bool DecodeDeviceIndependentBitmap(const BYTE* data, size_t size, bool iconBitmap, MiniGdi::Surface* image)
    {
        if (!data || !image || size < sizeof(DWORD)) return false;
        static const BYTE PngSignature[] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
        if (size >= sizeof(PngSignature) && memcmp(data, PngSignature, sizeof(PngSignature)) == 0)
        {
            return DecodeEncodedImage(data, size, image);
        }

        DWORD headerSize = 0;
        memcpy(&headerSize, data, sizeof(headerSize));
        bool coreHeader = headerSize == sizeof(GuestBitmapCoreHeader);
        LONG rawWidth = 0;
        LONG rawHeight = 0;
        WORD bitCount = 0;
        DWORD compression = BI_RGB;
        DWORD colorsUsed = 0;
        bool topDown = false;
        if (coreHeader)
        {
            if (size < sizeof(GuestBitmapCoreHeader)) return false;
            GuestBitmapCoreHeader core{};
            memcpy(&core, data, sizeof(core));
            rawWidth = core.width;
            rawHeight = core.height;
            bitCount = core.bitCount;
        }
        else
        {
            if (headerSize < sizeof(BITMAPINFOHEADER) || headerSize > size) return false;
            BITMAPINFOHEADER header{};
            memcpy(&header, data, sizeof(header));
            rawWidth = header.biWidth;
            rawHeight = header.biHeight;
            bitCount = header.biBitCount;
            compression = header.biCompression;
            colorsUsed = header.biClrUsed;
            topDown = rawHeight < 0;
        }
        if (rawWidth <= 0 || rawHeight == 0 || rawHeight == LONG_MIN ||
            (bitCount != 1 && bitCount != 4 && bitCount != 8 && bitCount != 16 &&
             bitCount != 24 && bitCount != 32) ||
            (compression != BI_RGB && compression != BI_BITFIELDS && compression != BitmapCompressionAlphaBitFields &&
             compression != BI_RLE4 && compression != BI_RLE8 &&
             compression != BI_JPEG && compression != BI_PNG) ||
            (compression == BI_RLE4 && bitCount != 4) ||
            (compression == BI_RLE8 && bitCount != 8))
        {
            return false;
        }

        const int width = rawWidth;
        const int totalHeight = rawHeight < 0 ? -rawHeight : rawHeight;
        const int height = iconBitmap ? totalHeight / 2 : totalHeight;
        if (height <= 0 || width > 4096 || height > 4096 ||
            !image->Resize(width, height, MiniGdi::Transparent)) return false;

        size_t cursor = headerSize;
        DWORD redMask = bitCount == 16 ? 0x7c00u : 0x00ff0000u;
        DWORD greenMask = bitCount == 16 ? 0x03e0u : 0x0000ff00u;
        DWORD blueMask = bitCount == 16 ? 0x001fu : 0x000000ffu;
        DWORD alphaMask = 0;
        if (!coreHeader && (compression == BI_BITFIELDS || compression == BitmapCompressionAlphaBitFields))
        {
            if (headerSize >= GuestBitmapV4HeaderSize)
            {
                memcpy(&redMask, data + GuestBitmapV4RedMaskOffset, sizeof(redMask));
                memcpy(&greenMask, data + GuestBitmapV4RedMaskOffset + sizeof(DWORD), sizeof(greenMask));
                memcpy(&blueMask, data + GuestBitmapV4RedMaskOffset + 2 * sizeof(DWORD), sizeof(blueMask));
                memcpy(&alphaMask, data + GuestBitmapV4RedMaskOffset + 3 * sizeof(DWORD), sizeof(alphaMask));
            }
            else
            {
                const size_t maskCount = compression == BitmapCompressionAlphaBitFields ? 4 : 3;
                if (cursor > size || maskCount * sizeof(DWORD) > size - cursor) return false;
                const DWORD* masks = reinterpret_cast<const DWORD*>(data + cursor);
                redMask = masks[0]; greenMask = masks[1]; blueMask = masks[2];
                if (maskCount == 4) alphaMask = masks[3];
                cursor += maskCount * sizeof(DWORD);
            }
        }

        const size_t paletteEntries = bitCount <= 8
            ? (colorsUsed ? colorsUsed : (static_cast<size_t>(1) << bitCount)) : 0;
        const size_t paletteEntrySize = coreHeader ? sizeof(RGBTRIPLE) : sizeof(RGBQUAD);
        if (paletteEntries > 256 || cursor > size ||
            paletteEntries * paletteEntrySize > size - cursor) return false;
        const BYTE* palette = data + cursor;
        cursor += paletteEntries * paletteEntrySize;

        if (!iconBitmap && (compression == BI_RLE4 || compression == BI_RLE8))
            return DecodeBitmapResourceWithWic(data, size, cursor, image);
        if (!iconBitmap && (compression == BI_JPEG || compression == BI_PNG))
            return cursor < size && DecodeEncodedImage(data + cursor, size - cursor, image);

        const unsigned long long rowBits = static_cast<unsigned long long>(width) * bitCount;
        const size_t xorStride = static_cast<size_t>(((rowBits + 31ull) / 32ull) * 4ull);
        if (xorStride == 0 || static_cast<size_t>(height) > (std::numeric_limits<size_t>::max)() / xorStride) return false;
        const size_t xorBytes = xorStride * static_cast<size_t>(height);
        if (cursor > size || xorBytes > size - cursor) return false;
        const BYTE* bits = data + cursor;
        const size_t andStride = static_cast<size_t>(((static_cast<unsigned long long>(width) + 31ull) / 32ull) * 4ull);
        const size_t andBytes = andStride * static_cast<size_t>(height);
        const BYTE* andBits = iconBitmap && andBytes <= size - cursor - xorBytes
            ? bits + xorBytes : nullptr;

        bool hasMeaningfulAlpha = false;
        if (bitCount == 32 && alphaMask == 0 && iconBitmap)
        {
            for (int y = 0; y < height && !hasMeaningfulAlpha; ++y)
            {
                const BYTE* row = bits + static_cast<size_t>(y) * xorStride;
                for (int x = 0; x < width; ++x)
                {
                    if (row[static_cast<size_t>(x) * 4 + 3] != 0)
                    {
                        hasMeaningfulAlpha = true;
                        break;
                    }
                }
            }
        }

        for (int y = 0; y < height; ++y)
        {
            const int sourceY = topDown ? y : height - 1 - y;
            const BYTE* row = bits + static_cast<size_t>(sourceY) * xorStride;
            for (int x = 0; x < width; ++x)
            {
                BYTE red = 0, green = 0, blue = 0, alpha = 255;
                if (bitCount == 32)
                {
                    DWORD pixel = 0;
                    memcpy(&pixel, row + static_cast<size_t>(x) * 4, sizeof(pixel));
                    red = ExpandMaskedChannel(pixel, redMask);
                    green = ExpandMaskedChannel(pixel, greenMask);
                    blue = ExpandMaskedChannel(pixel, blueMask);
                    alpha = alphaMask ? ExpandMaskedChannel(pixel, alphaMask)
                        : (hasMeaningfulAlpha ? static_cast<BYTE>(pixel >> 24) : 255);
                }
                else if (bitCount == 24)
                {
                    const BYTE* pixel = row + static_cast<size_t>(x) * 3;
                    blue = pixel[0]; green = pixel[1]; red = pixel[2];
                }
                else if (bitCount == 16)
                {
                    WORD packed = 0;
                    memcpy(&packed, row + static_cast<size_t>(x) * 2, sizeof(packed));
                    red = ExpandMaskedChannel(packed, redMask);
                    green = ExpandMaskedChannel(packed, greenMask);
                    blue = ExpandMaskedChannel(packed, blueMask);
                    if (alphaMask) alpha = ExpandMaskedChannel(packed, alphaMask);
                }
                else
                {
                    BYTE index = 0;
                    if (bitCount == 8) index = row[x];
                    else if (bitCount == 4)
                        index = static_cast<BYTE>((row[x / 2] >> ((x & 1) ? 0 : 4)) & 0x0f);
                    else
                        index = static_cast<BYTE>((row[x / 8] >> (7 - (x & 7))) & 1);
                    if (index >= paletteEntries) return false;
                    if (coreHeader)
                    {
                        const RGBTRIPLE* color = reinterpret_cast<const RGBTRIPLE*>(palette) + index;
                        blue = color->rgbtBlue; green = color->rgbtGreen; red = color->rgbtRed;
                    }
                    else
                    {
                        const RGBQUAD* color = reinterpret_cast<const RGBQUAD*>(palette) + index;
                        blue = color->rgbBlue; green = color->rgbGreen; red = color->rgbRed;
                    }
                }
                if (andBits)
                {
                    const BYTE* maskRow = andBits + static_cast<size_t>(sourceY) * andStride;
                    if ((maskRow[x / 8] & (0x80u >> (x & 7))) != 0)
                    {
                        alpha = 0;
                    }
                }
                MiniGdi::Color* output = image->PixelAt(x, y);
                if (!output) return false;
                *output = MiniGdi::MakeColor(red, green, blue, alpha);
            }
        }
        return true;
    }

    bool FindModuleResource(
        HINSTANCE instance,
        WORD typeId,
        LPCWSTR name,
        const BYTE** data,
        size_t* size)
    {
        if (!data || !size)
        {
            return false;
        }
        *data = nullptr;
        *size = 0;
        GuestResourceData resource;
        const LPCWSTR type = reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(typeId));
        if (FindGuestResource(
            reinterpret_cast<HMODULE>(instance), type, name, 0, false, &resource) !=
            GuestResourceStatus::Success)
        {
            return false;
        }
        *data = resource.data;
        *size = resource.size;
        return true;
    }

    bool LoadBitmapResourcePixels(HINSTANCE instance, LPCWSTR resource, MiniGdi::Surface* image)
    {
        const BYTE* data = nullptr;
        size_t size = 0;
        return FindModuleResource(instance, 2 /* RT_BITMAP */, resource, &data, &size) &&
            DecodeDeviceIndependentBitmap(data, size, false, image);
    }

    MiniGdi::Surface ScaleSurface(const MiniGdi::Surface& source, int width, int height)
    {
        if (source.Empty() || width <= 0 || height <= 0 ||
            (width == source.Width() && height == source.Height())) return source;
        MiniGdi::Surface scaled(width, height, MiniGdi::Transparent);
        if (scaled.Empty()) return MiniGdi::Surface{};
        for (int y = 0; y < height; ++y)
        {
            const int sourceY = (std::min)(source.Height() - 1,
                static_cast<int>((static_cast<long long>(y) * source.Height()) / height));
            for (int x = 0; x < width; ++x)
            {
                const int sourceX = (std::min)(source.Width() - 1,
                    static_cast<int>((static_cast<long long>(x) * source.Width()) / width));
                MiniGdi::Color* target = scaled.PixelAt(x, y);
                const MiniGdi::Color* pixel = source.PixelAt(sourceX, sourceY);
                if (target && pixel) *target = *pixel;
            }
        }
        return scaled;
    }

    bool LoadIconResourcePixels(
        HINSTANCE instance,
        LPCWSTR resource,
        int requestedWidth,
        int requestedHeight,
        MiniGdi::Surface* image)
    {
        const BYTE* group = nullptr;
        size_t groupSize = 0;
        if (!FindModuleResource(
            instance, 14 /* RT_GROUP_ICON */, resource, &group, &groupSize) || groupSize < 6)
        {
            return false;
        }
        WORD reserved = 0;
        WORD type = 0;
        WORD count = 0;
        memcpy(&reserved, group, sizeof(reserved));
        memcpy(&type, group + 2, sizeof(type));
        memcpy(&count, group + 4, sizeof(count));
        // GRPICONDIR uses type 1 for icons (type 2 belongs to cursors).
        if (reserved != 0 || type != 1 || count == 0 ||
            groupSize < 6 + static_cast<size_t>(count) * 14) return false;
        const BYTE* best = nullptr;
        int bestDistance = (std::numeric_limits<int>::max)();
        WORD bestDepth = 0;
        const int targetWidth = requestedWidth > 0 ? requestedWidth : 32;
        const int targetHeight = requestedHeight > 0 ? requestedHeight : 32;
        for (WORD index = 0; index < count; ++index)
        {
            const BYTE* entry = group + 6 + static_cast<size_t>(index) * 14;
            const int width = entry[0] ? entry[0] : 256;
            const int height = entry[1] ? entry[1] : 256;
            WORD depth = 0;
            memcpy(&depth, entry + 6, sizeof(depth));
            const int distance = abs(width - targetWidth) + abs(height - targetHeight);
            if (distance < bestDistance || (distance == bestDistance && depth > bestDepth))
            {
                best = entry;
                bestDistance = distance;
                bestDepth = depth;
            }
        }
        if (!best) return false;
        WORD iconId = 0;
        memcpy(&iconId, best + 12, sizeof(iconId));
        const BYTE* icon = nullptr;
        size_t iconSize = 0;
        if (!FindModuleResource(instance, 3 /* RT_ICON */,
            reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(iconId)), &icon, &iconSize)) return false;
        MiniGdi::Surface decoded;
        if (!DecodeDeviceIndependentBitmap(icon, iconSize, true, &decoded)) return false;
        *image = ScaleSurface(decoded, requestedWidth > 0 ? requestedWidth : decoded.Width(),
            requestedHeight > 0 ? requestedHeight : decoded.Height());
        return !image->Empty();
    }

    bool LoadCursorResourcePixels(
        HINSTANCE instance,
        LPCWSTR resource,
        int requestedWidth,
        int requestedHeight,
        MiniGdi::Surface* image,
        POINT* hotspot)
    {
        if (!image || !hotspot) return false;
        const BYTE* group = nullptr;
        size_t groupSize = 0;
        if (!FindModuleResource(
            instance, 12 /* RT_GROUP_CURSOR */, resource, &group, &groupSize) || groupSize < 6)
        {
            return false;
        }
        WORD reserved = 0;
        WORD type = 0;
        WORD count = 0;
        memcpy(&reserved, group, sizeof(reserved));
        memcpy(&type, group + 2, sizeof(type));
        memcpy(&count, group + 4, sizeof(count));
        // GRPCURSORDIR keeps the CUR format type value (2).
        if (reserved != 0 || type != 2 || count == 0 ||
            groupSize < 6 + static_cast<size_t>(count) * 14) return false;
        const int targetWidth = requestedWidth > 0 ? requestedWidth : 32;
        const int targetHeight = requestedHeight > 0 ? requestedHeight : 32;
        const BYTE* best = nullptr;
        int bestDistance = (std::numeric_limits<int>::max)();
        WORD bestDepth = 0;
        for (WORD index = 0; index < count; ++index)
        {
            const BYTE* entry = group + 6 + static_cast<size_t>(index) * 14;
            WORD width = 0;
            WORD height = 0;
            memcpy(&width, entry, sizeof(width));
            memcpy(&height, entry + 2, sizeof(height));
            WORD depth = 0;
            memcpy(&depth, entry + 6, sizeof(depth));
            if (height == width * 2) height /= 2;
            const int distance = abs(static_cast<int>(width) - targetWidth) +
                abs(static_cast<int>(height) - targetHeight);
            if (distance < bestDistance || (distance == bestDistance && depth > bestDepth))
            {
                best = entry;
                bestDistance = distance;
                bestDepth = depth;
            }
        }
        if (!best) return false;
        WORD cursorId = 0;
        memcpy(&cursorId, best + 12, sizeof(cursorId));
        const BYTE* cursor = nullptr;
        size_t cursorSize = 0;
        if (!FindModuleResource(instance, 1 /* RT_CURSOR */,
            reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(cursorId)),
            &cursor, &cursorSize) || cursorSize < 4) return false;
        SHORT x = 0;
        SHORT y = 0;
        memcpy(&x, cursor, sizeof(x));
        memcpy(&y, cursor + sizeof(x), sizeof(y));
        MiniGdi::Surface decoded;
        if (!DecodeDeviceIndependentBitmap(cursor + 4, cursorSize - 4, true, &decoded)) return false;
        const int outputWidth = requestedWidth > 0 ? requestedWidth : decoded.Width();
        const int outputHeight = requestedHeight > 0 ? requestedHeight : decoded.Height();
        *image = ScaleSurface(decoded, outputWidth, outputHeight);
        if (image->Empty()) return false;
        hotspot->x = decoded.Width() > 0 ? x * outputWidth / decoded.Width() : x;
        hotspot->y = decoded.Height() > 0 ? y * outputHeight / decoded.Height() : y;
        return true;
    }

    HICON StoreGuestIcon(MiniGdi::Surface image)
    {
        if (image.Empty()) return nullptr;
        std::lock_guard<std::mutex> guard(g_iconLock);
        const ULONG_PTR token = g_nextGuestIcon++;
        g_guestIcons.emplace(token, std::move(image));
        return reinterpret_cast<HICON>(token);
    }

    HCURSOR StoreGuestCursor(MiniGdi::Surface image, POINT hotspot)
    {
        if (image.Empty()) return nullptr;
        GuestCursorRecord record;
        record.image = std::move(image);
        record.hotspot = hotspot;
        std::lock_guard<std::mutex> guard(g_cursorLock);
        const ULONG_PTR token = g_nextGuestCursor++;
        g_guestCursors.emplace(token, std::move(record));
        return reinterpret_cast<HCURSOR>(token);
    }

    HBITMAP CreateGuestBitmapFromSurface(const MiniGdi::Surface& image)
    {
        GuestWindowManager* manager = CurrentGuestWindowManager();
        if (!manager || image.Empty()) return nullptr;
        const MiniGdi::ObjectHandle bitmap = manager->Gdi().CreateBitmap(
            image.Width(), image.Height(), MiniGdi::Transparent);
        MiniGdi::Surface* target = manager->Gdi().GetBitmapSurface(bitmap);
        if (bitmap == MiniGdi::InvalidObject || !target) return nullptr;
        MiniGdi::CopyRect(*target, {0, 0}, image, image.Bounds());
        return reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(bitmap));
    }

    bool CopyGuestByteRange(const BYTE* source, size_t size, std::vector<BYTE>* copy)
    {
        if (!source || !copy || size == 0 || size > 128u * 1024u * 1024u) return false;
        copy->resize(size);
        __try
        {
            memcpy(copy->data(), source, size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            copy->clear();
            return false;
        }
    }

    bool ConvertAnsiResourceName(LPCSTR source, std::wstring* storage, LPCWSTR* converted)
    {
        if (!source || !storage || !converted) return false;
        const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(source);
        if (raw <= 0xffff)
        {
            *converted = reinterpret_cast<LPCWSTR>(raw);
            return true;
        }
        const int count = BridgeMultiByteToWideChar(CP_ACP, 0, source, -1, nullptr, 0);
        if (count <= 0) return false;
        storage->resize(static_cast<size_t>(count));
        if (BridgeMultiByteToWideChar(CP_ACP, 0, source, -1, &(*storage)[0], count) != count)
        {
            storage->clear();
            return false;
        }
        storage->resize(static_cast<size_t>(count - 1));
        *converted = storage->c_str();
        return true;
    }

    // Wire layout of MENUITEMINFOW.  It belongs to the guest ABI, rather than
    // the UWP SDK, and is deliberately kept local to the menu translator.
    struct GuestMenuItemInfoW
    {
        UINT cbSize;
        UINT fMask;
        UINT fType;
        UINT fState;
        UINT wID;
        HMENU hSubMenu;
        HBITMAP hbmpChecked;
        HBITMAP hbmpUnchecked;
        ULONG_PTR dwItemData;
        LPWSTR dwTypeData;
        UINT cch;
        HBITMAP hbmpItem;
    };

    constexpr size_t GuestMenuItemInfoLegacySize = offsetof(GuestMenuItemInfoW, hbmpItem);

    bool ReadGuestMenuItemInfo(const void* source, GuestMenuItemInfoW* destination)
    {
        if (!source || !destination || reinterpret_cast<ULONG_PTR>(source) <= 0xffff) return false;
        __try
        {
            const UINT size = *static_cast<const UINT*>(source);
            if (size < GuestMenuItemInfoLegacySize) return false;
            memset(destination, 0, sizeof(*destination));
            memcpy(destination, source, (std::min)(static_cast<size_t>(size), sizeof(*destination)));
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool WriteGuestMenuItemInfo(void* destination, const GuestMenuItemInfoW& source)
    {
        if (!destination || reinterpret_cast<ULONG_PTR>(destination) <= 0xffff) return false;
        __try
        {
            const UINT size = *static_cast<const UINT*>(destination);
            if (size < GuestMenuItemInfoLegacySize) return false;
            memcpy(destination, &source,
                (std::min)(static_cast<size_t>(size), sizeof(source)));
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    struct VirtualMenuItem
    {
        UINT identifier = 0;
        UINT type = 0;
        UINT state = 0;
        HMENU subMenu = nullptr;
        HBITMAP checkedBitmap = nullptr;
        HBITMAP uncheckedBitmap = nullptr;
        HBITMAP itemBitmap = nullptr;
        ULONG_PTR itemData = 0;
        std::wstring text;
    };

    struct VirtualMenu
    {
        std::vector<VirtualMenuItem> items;
        bool handleDestroyed = false;
    };

    struct GuestAccel
    {
        BYTE fVirt = 0;
        WORD key = 0;
        WORD cmd = 0;
    };

    struct GuestAcceleratorTable final
    {
        std::vector<GuestAccel> entries;
    };

#pragma pack(push, 1)
    struct PeAcceleratorEntry
    {
        BYTE fVirt;
        BYTE padding0;
        WORD key;
        WORD command;
        WORD padding1;
    };
#pragma pack(pop)
    static_assert(sizeof(PeAcceleratorEntry) == 8, "RT_ACCELERATOR entry layout");

    std::mutex g_acceleratorLock;
    std::unordered_map<ULONG_PTR, std::shared_ptr<GuestAcceleratorTable>> g_accelerators;
    ULONG_PTR g_nextAccelerator = 0x7fff7000;

    HANDLE StoreAcceleratorTable(std::vector<GuestAccel> entries)
    {
        if (entries.empty()) return nullptr;
        auto table = std::make_shared<GuestAcceleratorTable>();
        table->entries = std::move(entries);
        std::lock_guard<std::mutex> guard(g_acceleratorLock);
        ULONG_PTR token = ++g_nextAccelerator;
        if (!token) token = ++g_nextAccelerator;
        g_accelerators.emplace(token, std::move(table));
        return reinterpret_cast<HANDLE>(token);
    }

    std::shared_ptr<GuestAcceleratorTable> FindAcceleratorTable(HANDLE handle)
    {
        std::lock_guard<std::mutex> guard(g_acceleratorLock);
        const auto found = g_accelerators.find(reinterpret_cast<ULONG_PTR>(handle));
        return found == g_accelerators.end() ? nullptr : found->second;
    }

    constexpr UINT kMfByPosition = 0x0400;
    constexpr UINT kMfPopup = 0x0010;
    constexpr UINT kMfGrayed = 0x0001;
    constexpr UINT kMfChecked = 0x0008;
    constexpr UINT kMfDisabled = 0x0002;
    constexpr UINT kMfHighlighted = 0x0080;
    constexpr UINT kMfDefault = 0x1000;
    constexpr UINT kMfSeparator = 0x0800;
    constexpr UINT kMftRadioCheck = 0x0200;
    constexpr UINT kMiimState = 0x0001;
    constexpr UINT kMiimId = 0x0002;
    constexpr UINT kMiimSubmenu = 0x0004;
    constexpr UINT kMiimCheckmarks = 0x0008;
    // Older callers commonly use MIIM_TYPE together with MFT_STRING instead
    // of the newer MIIM_STRING spelling.  Both describe dwTypeData.
    constexpr UINT kMiimType = 0x0010;
    constexpr UINT kMiimFtype = 0x0100;
    constexpr UINT kMiimString = 0x0040;
    constexpr UINT kMiimData = 0x0020;
    constexpr UINT kMiimBitmap = 0x0080;

    bool ProbeGuestMenuText(LPCWSTR source, size_t maximum, size_t* length)
    {
        if (!length)
        {
            return false;
        }
        *length = 0;
        if (!source || reinterpret_cast<ULONG_PTR>(source) <= 0xffff)
        {
            return source == nullptr;
        }
        __try
        {
            while (*length < maximum && source[*length] != L'\0') ++*length;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            *length = 0;
            return false;
        }
        return *length < maximum;
    }

    bool CopyGuestMenuText(LPWSTR destination, size_t capacity, const std::wstring& source)
    {
        if (!destination || capacity == 0 || reinterpret_cast<ULONG_PTR>(destination) <= 0xffff)
        {
            return false;
        }
        const size_t count = (std::min)(source.size(), capacity - 1);
        __try
        {
            if (count) memcpy(destination, source.data(), count * sizeof(wchar_t));
            destination[count] = L'\0';
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    bool CopyGuestMenuCharacters(LPCWSTR source, wchar_t* destination, size_t count)
    {
        if (!source || !destination || reinterpret_cast<ULONG_PTR>(source) <= 0xffff)
        {
            return false;
        }
        __try
        {
            if (count) memcpy(destination, source, count * sizeof(wchar_t));
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        return true;
    }

    std::wstring ReadGuestMenuText(const GuestMenuItemInfoW& source)
    {
        if (!source.dwTypeData)
        {
            return {};
        }

        // cch is a retrieval-buffer size in several otherwise-valid menu
        // construction paths.  A zero value therefore means that dwTypeData
        // is the usual NUL-terminated menu caption, not an empty caption.
        constexpr size_t MaximumMenuTextLength = 32768;
        const size_t requested = source.cch
            ? (std::min)(static_cast<size_t>(source.cch), MaximumMenuTextLength)
            : MaximumMenuTextLength;
        size_t length = 0;
        if (!ProbeGuestMenuText(source.dwTypeData, requested, &length))
        {
            // MIIM_STRING setters may provide cch without a trailing NUL. In
            // that form the explicit count is authoritative, but the memory
            // still has to be readable before it enters std::wstring.
            if (!source.cch || length != requested)
                return {};
        }
        std::vector<wchar_t> characters(length);
        if (characters.empty()) return {};
        if (length && !CopyGuestMenuCharacters(source.dwTypeData, characters.data(), length)) return {};
        return std::wstring(characters.data(), characters.size());
    }

    std::mutex g_menuLock;
    std::unordered_map<ULONG_PTR, VirtualMenu> g_menus;
    std::unordered_map<ULONG_PTR, HMENU> g_windowMenus;
    std::unordered_map<ULONG_PTR, HMENU> g_systemMenus;
    ULONG_PTR g_nextMenu = 0x7fff5000;
    std::mutex g_clipboardLock;
    UINT g_nextClipboardFormat = 0xc000;
    struct ClipboardEntry
    {
        UINT format;
        HANDLE memory;
        bool ownsGlobalMemory;
        bool synthesized;
    };
    std::vector<ClipboardEntry> g_clipboardData;
    std::unordered_map<std::wstring, UINT> g_clipboardFormats;
    std::vector<std::wstring> g_clipboardFormatNames;
    DWORD g_clipboardOpenThread = 0;
    DWORD g_clipboardOpenWindowThread = 0;
    HWND g_clipboardOpenWindow = nullptr;
    HWND g_clipboardOwner = nullptr;
    DWORD g_clipboardOwnerThread = 0;
    std::uint64_t g_clipboardOpenGeneration = 0;
    std::uint64_t g_clipboardRenderGeneration = 0;
    struct ClipboardRenderRequest
    {
        UINT format = 0;
        HWND owner = nullptr;
        DWORD thread = 0;
        std::uint64_t openGeneration = 0;
        std::uint64_t renderGeneration = 0;
    };
    ClipboardRenderRequest g_clipboardRender;
    DWORD g_clipboardSequence = 0;
    bool g_clipboardModified = false;
    std::vector<HWND> g_clipboardListeners;

    bool IsClipboardText(UINT format)
    {
        return format == CF_TEXT || format == CF_OEMTEXT || format == CF_UNICODETEXT;
    }

    auto FindClipboardFormatLocked(UINT format)
    {
        return std::find_if(g_clipboardData.begin(), g_clipboardData.end(),
            [format](const ClipboardEntry& entry) { return entry.format == format; });
    }

    void ReleaseClipboardMemoryIfUnusedLocked(HANDLE memory, bool owned)
    {
        if (!owned) return;
        const auto remaining = std::find_if(g_clipboardData.begin(), g_clipboardData.end(),
            [memory](const ClipboardEntry& entry) { return entry.memory == memory; });
        if (remaining != g_clipboardData.end()) remaining->ownsGlobalMemory = true;
        else ::GlobalFree(static_cast<HGLOBAL>(memory));
    }

    void ClearClipboardDataLocked(bool synthesizedOnly = false)
    {
        for (auto entry = g_clipboardData.begin(); entry != g_clipboardData.end();)
        {
            if (!synthesizedOnly || entry->synthesized)
            {
                const auto removed = *entry;
                entry = g_clipboardData.erase(entry);
                ReleaseClipboardMemoryIfUnusedLocked(removed.memory, removed.ownsGlobalMemory);
            }
            else
                ++entry;
        }
    }

    constexpr UINT ConvertibleClipboardFormats[] = {CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT, CF_LOCALE};

    bool CanSynthesizeClipboardFormatLocked(UINT format)
    {
        if (!IsClipboardText(format) && format != CF_LOCALE) return false;
        return std::any_of(g_clipboardData.begin(), g_clipboardData.end(),
            [](const ClipboardEntry& entry) { return !entry.synthesized && IsClipboardText(entry.format); });
    }

    std::vector<UINT> ClipboardFormatOrderLocked()
    {
        std::vector<UINT> order;
        order.reserve(g_clipboardData.size() + ARRAYSIZE(ConvertibleClipboardFormats));
        for (const auto& entry : g_clipboardData)
            if (!entry.synthesized) order.push_back(entry.format);
        for (UINT format : ConvertibleClipboardFormats)
            if (CanSynthesizeClipboardFormatLocked(format) &&
                std::find(order.begin(), order.end(), format) == order.end())
                order.push_back(format);
        return order;
    }

    auto FindClipboardTextSourceLocked()
    {
        const auto supported = [](const ClipboardEntry& entry)
        {
            return !entry.synthesized && IsClipboardText(entry.format);
        };
        const auto ready = std::find_if(g_clipboardData.begin(), g_clipboardData.end(),
            [&supported](const ClipboardEntry& entry) { return entry.memory && supported(entry); });
        return ready != g_clipboardData.end() ? ready :
            std::find_if(g_clipboardData.begin(), g_clipboardData.end(), supported);
    }

    bool DecodeClipboardText(const ClipboardEntry& entry, std::wstring& text)
    {
        const auto memory = static_cast<HGLOBAL>(entry.memory);
        const auto bytes = BridgeGlobalSize(memory);
        if (!bytes) return false;
        struct ClipboardLock
        {
            HGLOBAL handle;
            const void* data;
            ~ClipboardLock() { if (data) ::GlobalUnlock(handle); }
        } locked{memory, BridgeGlobalLock(memory)};
        if (!locked.data) return false;
        if (entry.format == CF_UNICODETEXT)
        {
            const auto first = static_cast<const wchar_t*>(locked.data);
            const size_t count = bytes / sizeof(wchar_t);
            const auto terminator = std::wmemchr(first, L'\0', count);
            text.assign(first, terminator ? terminator : first + count);
            return true;
        }

        const auto first = static_cast<const char*>(locked.data);
        const auto terminator = static_cast<const char*>(std::memchr(first, '\0', bytes));
        const size_t length = terminator ? static_cast<size_t>(terminator - first) : bytes;
        if (!length) return true;
        if (length > static_cast<size_t>((std::numeric_limits<int>::max)())) return false;
        const UINT codePage = entry.format == CF_OEMTEXT ? CP_OEMCP : CP_ACP;
        const int count = static_cast<int>(length);
        const int needed = BridgeMultiByteToWideChar(codePage, 0, first, count, nullptr, 0);
        if (!needed) return false;
        text.resize(needed);
        return BridgeMultiByteToWideChar(codePage, 0, first, count, text.data(), needed) == needed;
    }

    HGLOBAL SynthesizeClipboardFormatLocked(UINT format)
    {
        if (format == CF_LOCALE)
        {
            const auto memory = BridgeGlobalAlloc(0, sizeof(LCID));
            if (memory) *static_cast<LCID*>(memory) = MAKELCID(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), 0);
            return memory;
        }
        std::wstring text;
        const auto source = FindClipboardTextSourceLocked();
        if (source == g_clipboardData.end() || !source->memory || !DecodeClipboardText(*source, text))
        {
            BridgeSetLastError(ERROR_INVALID_DATA);
            return nullptr;
        }
        if (format == CF_UNICODETEXT)
        {
            const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            const auto memory = BridgeGlobalAlloc(0, bytes);
            if (memory) std::memcpy(memory, text.c_str(), bytes);
            return memory;
        }
        const UINT codePage = format == CF_OEMTEXT ? CP_OEMCP : CP_ACP;
        const int needed = BridgeWideCharToMultiByte(codePage, 0, text.c_str(), -1,
            nullptr, 0, nullptr, nullptr);
        if (!needed) return nullptr;
        const auto memory = BridgeGlobalAlloc(0, needed);
        if (!memory) return nullptr;
        if (BridgeWideCharToMultiByte(codePage, 0, text.c_str(), -1,
            static_cast<LPSTR>(memory), needed, nullptr, nullptr) == needed)
            return memory;
        ::GlobalFree(memory);
        return nullptr;
    }

    VirtualMenu* FindMenuObjectLocked(HMENU menu)
    {
        const auto found = g_menus.find(reinterpret_cast<ULONG_PTR>(menu));
        return found == g_menus.end() ? nullptr : &found->second;
    }

    VirtualMenu* FindMenuLocked(HMENU menu)
    {
        const auto object = FindMenuObjectLocked(menu);
        return object && !object->handleDestroyed ? object : nullptr;
    }

    bool HasWindowMenuReferenceLocked(HMENU menu)
    {
        const auto matches = [menu](const auto& attachment) { return attachment.second == menu; };
        return std::any_of(g_windowMenus.begin(), g_windowMenus.end(), matches) ||
            std::any_of(g_systemMenus.begin(), g_systemMenus.end(), matches);
    }

    void RetireMenuLocked(HMENU menu)
    {
        const auto root = FindMenuObjectLocked(menu);
        if (!root) return;
        if (HasWindowMenuReferenceLocked(menu))
        {
            root->handleDestroyed = true;
            return;
        }
        if (root->items.empty())
        {
            g_menus.erase(reinterpret_cast<ULONG_PTR>(menu));
            return;
        }
        std::vector<HMENU> pending{menu};
        for (size_t index = 0; index < pending.size(); ++index)
        {
            const HMENU handle = pending[index];
            const auto current = FindMenuObjectLocked(handle);
            if (!current || HasWindowMenuReferenceLocked(handle)) continue;
            for (const auto& item : current->items)
                if (item.subMenu && std::find(pending.begin(), pending.end(), item.subMenu) == pending.end())
                    pending.push_back(item.subMenu);
        }
        for (const HMENU handle : pending)
        {
            const auto object = FindMenuObjectLocked(handle);
            if (!object) continue;
            if (HasWindowMenuReferenceLocked(handle)) object->handleDestroyed = true;
            else g_menus.erase(reinterpret_cast<ULONG_PTR>(handle));
        }
    }

    void RetireReleasedMenuLocked(HMENU menu)
    {
        if (const auto object = FindMenuObjectLocked(menu)) object->handleDestroyed = true;
        // Window teardown must finish even if a submenu traversal cannot allocate.
        try { RetireMenuLocked(menu); }
        catch (const std::bad_alloc&) {}
    }

    bool FindMenuCommandStateLocked(HMENU menu, UINT command, UINT* state,
        unsigned depth = 0)
    {
        if (depth > 64) return false;
        const VirtualMenu* source = FindMenuObjectLocked(menu);
        if (!source) return false;
        for (const auto& item : source->items)
        {
            if (!item.subMenu && item.identifier == command)
            {
                if (state) *state = item.state;
                return true;
            }
            if (item.subMenu && FindMenuCommandStateLocked(
                item.subMenu, command, state, depth + 1))
                return true;
        }
        return false;
    }

    VirtualMenuItem* FindMenuItemLocked(VirtualMenu& menu, UINT item, BOOL byPosition)
    {
        if (byPosition)
        {
            return item < menu.items.size() ? &menu.items[item] : nullptr;
        }
        for (auto& candidate : menu.items)
        {
            if (candidate.identifier == item) return &candidate;
        }
        return nullptr;
    }

    constexpr WORD MenuResourceType = 4; // RT_MENU
    constexpr WORD MenuFlagPopup = 0x0010;
    constexpr WORD MenuFlagEnd = 0x0080;

    bool ReadMenuWord(const BYTE* data, size_t size, size_t* offset, WORD* value)
    {
        if (!data || !offset || !value || *offset > size || size - *offset < sizeof(*value))
        {
            return false;
        }
        memcpy(value, data + *offset, sizeof(*value));
        *offset += sizeof(*value);
        return true;
    }

    bool ReadMenuDword(const BYTE* data, size_t size, size_t* offset, DWORD* value)
    {
        if (!data || !offset || !value || *offset > size || size - *offset < sizeof(*value))
        {
            return false;
        }
        memcpy(value, data + *offset, sizeof(*value));
        *offset += sizeof(*value);
        return true;
    }

    bool AlignMenuOffset(size_t* offset, size_t size, size_t alignment)
    {
        if (!offset || alignment == 0)
        {
            return false;
        }
        const size_t aligned = (*offset + alignment - 1) & ~(alignment - 1);
        if (aligned < *offset || aligned > size)
        {
            return false;
        }
        *offset = aligned;
        return true;
    }

    bool ReadMenuString(const BYTE* data, size_t size, size_t* offset, std::wstring* text)
    {
        if (!data || !offset || !text || *offset > size)
        {
            return false;
        }
        text->clear();
        while (*offset <= size && size - *offset >= sizeof(WORD))
        {
            WORD character = 0;
            if (!ReadMenuWord(data, size, offset, &character))
            {
                return false;
            }
            if (character == 0)
            {
                return true;
            }
            text->push_back(static_cast<wchar_t>(character));
        }
        return false;
    }

    bool ParseStandardMenuItems(const BYTE* data, size_t size, size_t* offset, HMENU destination, unsigned depth)
    {
        if (!destination || depth > 16)
        {
            return false;
        }
        for (;;)
        {
            WORD rawFlags = 0;
            if (!ReadMenuWord(data, size, offset, &rawFlags))
            {
                return false;
            }
            const bool end = (rawFlags & MenuFlagEnd) != 0;
            const UINT flags = rawFlags & ~MenuFlagEnd;
            WORD identifier = 0;
            if ((flags & MenuFlagPopup) == 0 && !ReadMenuWord(data, size, offset, &identifier))
            {
                return false;
            }
            std::wstring caption;
            if (!ReadMenuString(data, size, offset, &caption))
            {
                return false;
            }
            if ((flags & MenuFlagPopup) != 0)
            {
                HMENU child = BridgeCreatePopupMenu();
                if (!child || !ParseStandardMenuItems(data, size, offset, child, depth + 1) ||
                    !BridgeAppendMenuW(destination, flags, reinterpret_cast<UINT_PTR>(child), caption.c_str()))
                {
                    if (child) BridgeDestroyMenu(child);
                    return false;
                }
            }
            else if (!BridgeAppendMenuW(destination, flags, identifier, caption.empty() ? nullptr : caption.c_str()))
            {
                return false;
            }
            if (end)
            {
                return true;
            }
        }
    }

    bool ParseExtendedMenuItems(const BYTE* data, size_t size, size_t* offset, HMENU destination, unsigned depth)
    {
        if (!destination || depth > 16)
        {
            return false;
        }
        for (;;)
        {
            DWORD type = 0;
            DWORD state = 0;
            DWORD identifier = 0;
            WORD information = 0;
            if (!ReadMenuDword(data, size, offset, &type) || !ReadMenuDword(data, size, offset, &state) ||
                !ReadMenuDword(data, size, offset, &identifier) || !ReadMenuWord(data, size, offset, &information) ||
                !AlignMenuOffset(offset, size, sizeof(WORD)))
            {
                return false;
            }
            std::wstring caption;
            if (!ReadMenuString(data, size, offset, &caption) || !AlignMenuOffset(offset, size, sizeof(DWORD)))
            {
                return false;
            }
            const bool popup = (information & 0x0001) != 0;
            if (popup)
            {
                DWORD ignoredHelpId = 0;
                HMENU child = nullptr;
                if (!ReadMenuDword(data, size, offset, &ignoredHelpId) || !(child = BridgeCreatePopupMenu()) ||
                    !ParseExtendedMenuItems(data, size, offset, child, depth + 1) ||
                    !BridgeAppendMenuW(destination, static_cast<UINT>(type | MenuFlagPopup | state),
                        reinterpret_cast<UINT_PTR>(child), caption.c_str()))
                {
                    if (child) BridgeDestroyMenu(child);
                    return false;
                }
            }
            else if (!BridgeAppendMenuW(destination, static_cast<UINT>(type | state), identifier,
                caption.empty() ? nullptr : caption.c_str()))
            {
                return false;
            }
            if ((information & MenuFlagEnd) != 0)
            {
                return true;
            }
        }
    }

    HMENU LoadGuestMenuResource(HINSTANCE instance, LPCWSTR resource)
    {
        const BYTE* data = nullptr;
        size_t size = 0;
        if (!FindModuleResource(instance, MenuResourceType, resource, &data, &size) || size < 4)
        {
            return nullptr;
        }
        WORD version = 0;
        WORD offset = 0;
        size_t cursor = 0;
        if (!ReadMenuWord(data, size, &cursor, &version) || !ReadMenuWord(data, size, &cursor, &offset) ||
            offset > size - cursor)
        {
            return nullptr;
        }
        cursor += offset;
        HMENU menu = BridgeCreatePopupMenu();
        const bool parsed = menu && (version == 0
            ? ParseStandardMenuItems(data, size, &cursor, menu, 0)
            : version == 1 && ParseExtendedMenuItems(data, size, &cursor, menu, 0));
        if (!parsed)
        {
            if (menu) BridgeDestroyMenu(menu);
            return nullptr;
        }
        return menu;
    }
}

void Win32Bridge::Bridge::ResetGuestUser32State()
{
    // These are process-owned USER objects on desktop Windows.  The bridge DLL
    // outlives an emulated process, so retaining any of them would allow a new
    // PE to observe stale handles (and, for accelerators/subclasses, stale code
    // addresses) from the previous image.
    {
        std::lock_guard<std::mutex> guard(g_iconLock);
        g_guestIcons.clear();
        g_nextGuestIcon = GuestIconToken + 1;
    }
    {
        std::lock_guard<std::mutex> guard(g_cursorLock);
        g_guestCursors.clear();
        g_nextGuestCursor = GuestCursorToken + 1;
    }
    {
        std::lock_guard<std::mutex> guard(g_ansiClassStringLock);
        g_ansiClassStrings.clear();
    }
    {
        std::lock_guard<std::mutex> guard(g_acceleratorLock);
        g_accelerators.clear();
        g_nextAccelerator = 0x7fff7000;
    }
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        g_menus.clear();
        g_windowMenus.clear();
        g_systemMenus.clear();
        g_nextMenu = 0x7fff5000;
    }
    {
        std::lock_guard<std::mutex> guard(g_clipboardLock);
        g_nextClipboardFormat = 0xc000;
        ClearClipboardDataLocked();
        g_clipboardFormats.clear();
        g_clipboardFormatNames.clear();
        g_clipboardOpenThread = 0;
        g_clipboardOpenWindowThread = 0;
        g_clipboardOpenWindow = nullptr;
        g_clipboardOwner = nullptr;
        g_clipboardOwnerThread = 0;
        ++g_clipboardOpenGeneration;
        g_clipboardRender = {};
        g_clipboardSequence = 0;
        g_clipboardModified = false;
        g_clipboardListeners.clear();
    }
    g_guestThreadDpiAwareness = GuestDpiAwarenessSystem;
    g_guestProcessDpiAwareness.store(1);
    g_guestCallWindowProcFrame = nullptr;
    ResetGuestHookState();
}

ATOM WINAPI Win32Bridge::Bridge::BridgeRegisterClassExW(const GuestAbi::WndClassExW* windowClass)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const ATOM result = manager->RegisterGuestClass(windowClass, &error);
    BridgeSetLastError(error);
    return result;
}

ATOM WINAPI Win32Bridge::Bridge::BridgeRegisterClassW(const GuestAbi::WndClassW* windowClass)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const ATOM result = manager->RegisterGuestClass(windowClass, &error);
    BridgeSetLastError(error);
    return result;
}

ATOM WINAPI Win32Bridge::Bridge::BridgeRegisterClassExA(const GuestAbi::WndClassExA* source)
{
    if (!source || source->cbSize < sizeof(*source))
    { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    std::wstring classStorage, menuStorage;
    LPCWSTR className = nullptr, menuName = nullptr;
    if (!ConvertAnsiResourceName(source->lpszClassName, &classStorage, &className) ||
        (source->lpszMenuName && !ConvertAnsiResourceName(
            source->lpszMenuName, &menuStorage, &menuName)))
    { BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION); return 0; }
    GuestAbi::WndClassExW converted{};
    converted.cbSize = sizeof(converted);
    converted.style = source->style;
    converted.lpfnWndProc = source->lpfnWndProc;
    converted.cbClsExtra = source->cbClsExtra;
    converted.cbWndExtra = source->cbWndExtra;
    converted.hInstance = source->hInstance;
    converted.hIcon = source->hIcon;
    converted.hCursor = source->hCursor;
    converted.hbrBackground = source->hbrBackground;
    converted.lpszMenuName = menuName;
    converted.lpszClassName = className;
    converted.hIconSm = source->hIconSm;
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD error = ERROR_SUCCESS;
    const ATOM result = manager->RegisterGuestClass(&converted, &error, false);
    BridgeSetLastError(error);
    return result;
}

ATOM WINAPI Win32Bridge::Bridge::BridgeRegisterClassA(const GuestAbi::WndClassA* source)
{
    if (!source) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    GuestAbi::WndClassExA converted{};
    converted.cbSize = sizeof(converted);
    converted.style = source->style;
    converted.lpfnWndProc = source->lpfnWndProc;
    converted.cbClsExtra = source->cbClsExtra;
    converted.cbWndExtra = source->cbWndExtra;
    converted.hInstance = source->hInstance;
    converted.hIcon = source->hIcon;
    converted.hCursor = source->hCursor;
    converted.hbrBackground = source->hbrBackground;
    converted.lpszMenuName = source->lpszMenuName;
    converted.lpszClassName = source->lpszClassName;
    return BridgeRegisterClassExA(&converted);
}

HWND WINAPI Win32Bridge::Bridge::BridgeCreateWindowExW(
    DWORD extendedStyle,
    LPCWSTR className,
    LPCWSTR windowName,
    DWORD style,
    int x,
    int y,
    int width,
    int height,
    HWND parent,
    HMENU menu,
    HINSTANCE instance,
    LPVOID parameter)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->CreateGuestWindow(
        extendedStyle,
        className,
        windowName,
        style,
        x,
        y,
        width,
        height,
        parent,
        menu,
        instance,
        parameter,
        &error);
    BridgeSetLastError(error);
    return result;
}

HCURSOR WINAPI Win32Bridge::Bridge::BridgeLoadCursorW(HINSTANCE instance, LPCWSTR cursorName)
{
    if (!cursorName)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    GuestCursorRecord record;
    const ULONG_PTR rawName = reinterpret_cast<ULONG_PTR>(cursorName);
    if (!instance && rawName <= 0xffff)
    {
        record.systemIdentifier = static_cast<DWORD>(rawName);
        std::lock_guard<std::mutex> guard(g_cursorLock);
        for (const auto& existing : g_guestCursors)
        {
            if (existing.second.systemIdentifier == record.systemIdentifier)
            {
                BridgeSetLastError(ERROR_SUCCESS);
                return reinterpret_cast<HCURSOR>(existing.first);
            }
        }
        const ULONG_PTR token = g_nextGuestCursor++;
        g_guestCursors.emplace(token, std::move(record));
        BridgeSetLastError(ERROR_SUCCESS);
        return reinterpret_cast<HCURSOR>(token);
    }

    if (!LoadCursorResourcePixels(instance, cursorName, 0, 0, &record.image, &record.hotspot))
    {
        BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
        return nullptr;
    }
    std::lock_guard<std::mutex> guard(g_cursorLock);
    const ULONG_PTR token = g_nextGuestCursor++;
    g_guestCursors.emplace(token, std::move(record));
    RuntimeDiagnostics::Record(L"CURSOR: decoded RT_GROUP_CURSOR/RT_CURSOR resources.");
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HCURSOR>(token);
}

HCURSOR WINAPI Win32Bridge::Bridge::BridgeLoadCursorA(HINSTANCE instance, LPCSTR cursorName)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(cursorName, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadCursorW(instance, converted);
}

HCURSOR WINAPI Win32Bridge::Bridge::BridgeLoadCursorFromFileW(LPCWSTR fileName)
{
    return reinterpret_cast<HCURSOR>(BridgeLoadImageW(
        nullptr, fileName, IMAGE_CURSOR, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE));
}

HCURSOR WINAPI Win32Bridge::Bridge::BridgeLoadCursorFromFileA(LPCSTR fileName)
{
    return reinterpret_cast<HCURSOR>(BridgeLoadImageA(
        nullptr, fileName, IMAGE_CURSOR, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE));
}

HCURSOR WINAPI Win32Bridge::Bridge::BridgeSetCursor(HCURSOR cursor)
{
    const HCURSOR previous = reinterpret_cast<HCURSOR>(g_currentGuestCursor);
    DWORD systemIdentifier = 0;
    if (cursor)
    {
        std::lock_guard<std::mutex> guard(g_cursorLock);
        const auto found = g_guestCursors.find(reinterpret_cast<ULONG_PTR>(cursor));
        if (found == g_guestCursors.end())
        {
            BridgeSetLastError(ERROR_INVALID_CURSOR_HANDLE);
            return nullptr;
        }
        systemIdentifier = found->second.systemIdentifier;
    }
    g_currentGuestCursor = reinterpret_cast<ULONG_PTR>(cursor);
    try
    {
        using Windows::UI::Core::CoreCursor;
        using Windows::UI::Core::CoreCursorType;
        CoreCursorType type = CoreCursorType::Arrow;
        switch (systemIdentifier)
        {
        case 32513: type = CoreCursorType::IBeam; break;
        case 32514: type = CoreCursorType::Wait; break;
        case 32515: type = CoreCursorType::Cross; break;
        case 32516: type = CoreCursorType::UpArrow; break;
        case 32642: type = CoreCursorType::SizeNorthwestSoutheast; break;
        case 32643: type = CoreCursorType::SizeNortheastSouthwest; break;
        case 32644: type = CoreCursorType::SizeWestEast; break;
        case 32645: type = CoreCursorType::SizeNorthSouth; break;
        case 32646: type = CoreCursorType::SizeAll; break;
        case 32648: type = CoreCursorType::UniversalNo; break;
        case 32649: type = CoreCursorType::Hand; break;
        case 32650: type = CoreCursorType::Wait; break;
        case 32651: type = CoreCursorType::Help; break;
        default: break;
        }
        Windows::UI::Core::CoreWindow^ window = Windows::UI::Core::CoreWindow::GetForCurrentThread();
        if (window) window->PointerCursor = ref new CoreCursor(type, 0);
    }
    catch (Platform::Exception^)
    {
        // Keep the guest cursor state even when the current UWP surface does
        // not expose a mutable hardware cursor (notably controller-only Xbox).
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return previous;
}

HCURSOR WINAPI BridgeGetCursor()
{
    return reinterpret_cast<HCURSOR>(g_currentGuestCursor);
}

bool Win32Bridge::Bridge::CopyGuestExecutableIconPixels(int size, MiniGdi::Surface* destination)
{
    if (!destination) return false;
    constexpr ULONG_PTR GroupIconType = 14;
    std::vector<GuestResourceIdentifier> groups;
    if (EnumerateGuestResourceNames(nullptr, reinterpret_cast<LPCWSTR>(GroupIconType),
        &groups) != GuestResourceStatus::Success)
        return false;

    for (const auto& group : groups)
    {
        const auto name = group.ordinal
            ? reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(group.id))
            : group.text.c_str();
        if (LoadIconResourcePixels(nullptr, name, size, size, destination))
            return true;
    }
    return false;
}

HICON WINAPI Win32Bridge::Bridge::BridgeLoadIconW(HINSTANCE instance, LPCWSTR iconName)
{
    if (!iconName)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    MiniGdi::Surface image;
    if (LoadIconResourcePixels(instance, iconName, 0, 0, &image))
    {
        std::lock_guard<std::mutex> guard(g_iconLock);
        const ULONG_PTR token = g_nextGuestIcon++;
        g_guestIcons.emplace(token, std::move(image));
        RuntimeDiagnostics::Record(L"ICON: decoded a guest RT_GROUP_ICON resource.");
        BridgeSetLastError(ERROR_SUCCESS);
        return reinterpret_cast<HICON>(token);
    }

    // Stock USER icons are not PE resources in the guest. UWP cannot expose
    // desktop HICONs, so retain a real bridge-owned pixel surface instead of
    // an unusable sentinel. The fallback remains independent of any app.
    if (!instance && reinterpret_cast<ULONG_PTR>(iconName) <= 0xffff)
    {
        HICON fallback = CreateGuestShellIcon(false, 32);
        BridgeSetLastError(fallback ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
        return fallback;
    }
    RuntimeDiagnostics::Record(L"ICON: requested RT_GROUP_ICON resource was unavailable.");
    BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
    return nullptr;
}

HICON WINAPI Win32Bridge::Bridge::BridgeLoadIconA(HINSTANCE instance, LPCSTR iconName)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(iconName, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadIconW(instance, converted);
}

HICON WINAPI Win32Bridge::Bridge::BridgeCreateIconFromResourceEx(
    PBYTE bits,
    DWORD size,
    BOOL icon,
    DWORD version,
    int width,
    int height,
    UINT)
{
    if (!bits || size == 0 || (version != 0 && version != 0x00030000))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    std::vector<BYTE> copy;
    if (!CopyGuestByteRange(bits, size, &copy))
    {
        BridgeSetLastError(ERROR_INVALID_DATA);
        return nullptr;
    }
    POINT hotspot{};
    const BYTE* imageBytes = copy.data();
    size_t imageSize = copy.size();
    if (!icon)
    {
        if (imageSize < 4)
        {
            BridgeSetLastError(ERROR_INVALID_DATA);
            return nullptr;
        }
        SHORT x = 0;
        SHORT y = 0;
        memcpy(&x, imageBytes, sizeof(x));
        memcpy(&y, imageBytes + sizeof(x), sizeof(y));
        hotspot.x = x;
        hotspot.y = y;
        imageBytes += 4;
        imageSize -= 4;
    }
    MiniGdi::Surface decoded;
    if (!DecodeDeviceIndependentBitmap(imageBytes, imageSize, true, &decoded))
    {
        BridgeSetLastError(ERROR_INVALID_DATA);
        return nullptr;
    }
    const int outputWidth = width > 0 ? width : decoded.Width();
    const int outputHeight = height > 0 ? height : decoded.Height();
    MiniGdi::Surface scaled = ScaleSurface(decoded, outputWidth, outputHeight);
    if (scaled.Empty())
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    if (icon)
    {
        HICON handle = StoreGuestIcon(std::move(scaled));
        BridgeSetLastError(handle ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
        return handle;
    }
    if (decoded.Width() > 0 && decoded.Height() > 0)
    {
        hotspot.x = hotspot.x * outputWidth / decoded.Width();
        hotspot.y = hotspot.y * outputHeight / decoded.Height();
    }
    HCURSOR handle = StoreGuestCursor(std::move(scaled), hotspot);
    BridgeSetLastError(handle ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return reinterpret_cast<HICON>(handle);
}

HICON WINAPI Win32Bridge::Bridge::BridgeCreateIconFromResource(
    PBYTE bits,
    DWORD size,
    BOOL icon,
    DWORD version)
{
    return BridgeCreateIconFromResourceEx(bits, size, icon, version, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeLoadImageW(
    HINSTANCE instance,
    LPCWSTR name,
    UINT type,
    int width,
    int height,
    UINT flags)
{
    if (!name || (type != IMAGE_BITMAP && type != IMAGE_ICON && type != IMAGE_CURSOR))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    RuntimeDiagnostics::Record(
        L"IMAGE LOAD: type " + std::to_wstring(type) + L", requested " +
        std::to_wstring(width) + L"x" + std::to_wstring(height) +
        L", flags " + std::to_wstring(flags) + L".");
    if ((flags & LR_DEFAULTSIZE) != 0)
    {
        if (width <= 0) width = type == IMAGE_BITMAP ? 0 : 32;
        if (height <= 0) height = type == IMAGE_BITMAP ? 0 : 32;
    }

    MiniGdi::Surface image;
    POINT hotspot{};
    if ((flags & LR_LOADFROMFILE) != 0)
    {
        GuestStorageContext* storage = CurrentGuestStorageContext();
        std::vector<BYTE> bytes;
        DWORD error = ERROR_SUCCESS;
        if (!storage || !storage->ReadAllBytes(name, &bytes, &error) ||
            !DecodeEncodedImage(bytes.data(), bytes.size(), &image, width, height))
        {
            BridgeSetLastError(error == ERROR_SUCCESS ? ERROR_INVALID_DATA : error);
            return nullptr;
        }
        if (width > 0 || height > 0)
        {
            image = ScaleSurface(image, width > 0 ? width : image.Width(),
                height > 0 ? height : image.Height());
        }
        hotspot.x = image.Width() / 2;
        hotspot.y = image.Height() / 2;
    }
    else if (type == IMAGE_BITMAP)
    {
        if (!LoadBitmapResourcePixels(instance, name, &image))
        {
            BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
            return nullptr;
        }
        if (width > 0 || height > 0)
        {
            image = ScaleSurface(image, width > 0 ? width : image.Width(),
                height > 0 ? height : image.Height());
        }
    }
    else if (type == IMAGE_ICON)
    {
        if (!LoadIconResourcePixels(instance, name, width, height, &image))
        {
            BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
            return nullptr;
        }
    }
    else if (!LoadCursorResourcePixels(instance, name, width, height, &image, &hotspot))
    {
        BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
        return nullptr;
    }

    HANDLE result = nullptr;
    if (type == IMAGE_BITMAP) result = CreateGuestBitmapFromSurface(image);
    else if (type == IMAGE_ICON) result = StoreGuestIcon(std::move(image));
    else result = StoreGuestCursor(std::move(image), hotspot);
    BridgeSetLastError(result ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    RuntimeDiagnostics::Record(result
        ? L"IMAGE LOAD: decoded guest image successfully."
        : L"IMAGE LOAD: decoded pixels could not be stored.");
    return result;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeLoadImageA(
    HINSTANCE instance,
    LPCSTR name,
    UINT type,
    int width,
    int height,
    UINT flags)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(name, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadImageW(instance, converted, type, width, height, flags);
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeCopyImage(
    HANDLE source,
    UINT type,
    int width,
    int height,
    UINT flags)
{
    if (!source)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    MiniGdi::Surface image;
    POINT hotspot{};
    if (type == IMAGE_ICON)
    {
        if (!CopyGuestIconPixels(reinterpret_cast<HICON>(source), &image))
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return nullptr;
        }
    }
    else if (type == IMAGE_CURSOR)
    {
        std::lock_guard<std::mutex> guard(g_cursorLock);
        const auto found = g_guestCursors.find(reinterpret_cast<ULONG_PTR>(source));
        if (found == g_guestCursors.end() || found->second.image.Empty())
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return nullptr;
        }
        image = found->second.image;
        hotspot = found->second.hotspot;
    }
    else if (type == IMAGE_BITMAP)
    {
        GuestWindowManager* manager = CurrentGuestWindowManager();
        const MiniGdi::Surface* bitmap = manager ? manager->Gdi().GetBitmapSurface(
            static_cast<MiniGdi::ObjectHandle>(reinterpret_cast<ULONG_PTR>(source))) : nullptr;
        if (!bitmap || bitmap->Empty())
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return nullptr;
        }
        image = *bitmap;
    }
    else
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const int outputWidth = width > 0 ? width : image.Width();
    const int outputHeight = height > 0 ? height : image.Height();
    if (type == IMAGE_CURSOR && image.Width() > 0 && image.Height() > 0)
    {
        hotspot.x = hotspot.x * outputWidth / image.Width();
        hotspot.y = hotspot.y * outputHeight / image.Height();
    }
    image = ScaleSurface(image, outputWidth, outputHeight);
    HANDLE result = type == IMAGE_ICON
        ? reinterpret_cast<HANDLE>(StoreGuestIcon(std::move(image)))
        : type == IMAGE_CURSOR
            ? reinterpret_cast<HANDLE>(StoreGuestCursor(std::move(image), hotspot))
            : reinterpret_cast<HANDLE>(CreateGuestBitmapFromSurface(image));
    if (result && (flags & LR_COPYDELETEORG) != 0)
    {
        if (type == IMAGE_ICON) BridgeDestroyIcon(reinterpret_cast<HICON>(source));
        else if (type == IMAGE_CURSOR) BridgeDestroyCursor(reinterpret_cast<HCURSOR>(source));
        else if (GuestWindowManager* manager = CurrentGuestWindowManager())
            manager->Gdi().DeleteObject(static_cast<MiniGdi::ObjectHandle>(reinterpret_cast<ULONG_PTR>(source)));
    }
    BridgeSetLastError(result ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return result;
}

HICON WINAPI Win32Bridge::Bridge::BridgeCopyIcon(HICON icon)
{
    return reinterpret_cast<HICON>(BridgeCopyImage(icon, IMAGE_ICON, 0, 0, 0));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDrawIconEx(
    HDC dc, int x, int y, HICON icon, int width, int height, UINT step, HBRUSH, UINT flags)
{
    if (!dc || !icon || step != 0 || (flags & (DrawIconMask | DrawIconImage)) == 0)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MiniGdi::Surface source;
    if (!CopyGuestIconPixels(icon, &source))
    {
        std::lock_guard<std::mutex> guard(g_cursorLock);
        const auto found = g_guestCursors.find(reinterpret_cast<ULONG_PTR>(icon));
        if (found == g_guestCursors.end())
        {
            BridgeSetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        source = found->second.image;
    }
    const int outputWidth = width > 0 ? width : source.Width();
    const int outputHeight = height > 0 ? height : source.Height();
    source = ScaleSurface(source, outputWidth, outputHeight);
    return DrawGuestIconPixels(dc, x, y, source, (flags & DrawIconImage) != 0);
}

BOOL Win32Bridge::Bridge::DrawGuestIconPixels(
    HDC dc, int x, int y, const MiniGdi::Surface& source, bool imagePass)
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    const auto guestDc = manager ? manager->GuestDcHandle(dc) : MiniGdi::InvalidDc;
    MiniGdi::Surface* destination = manager ? manager->Gdi().GetSurface(guestDc) : nullptr;
    if (!destination || source.Empty())
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    MiniGdi::Region clip;
    if (!manager->Gdi().GetClipRegion(guestDc, &clip))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    const int right = static_cast<int>((std::min)(static_cast<long long>(destination->Width()),
        static_cast<long long>(x) + source.Width()));
    const int bottom = static_cast<int>((std::min)(static_cast<long long>(destination->Height()),
        static_cast<long long>(y) + source.Height()));
    const MiniGdi::Rect target{ (std::max)(0, x), (std::max)(0, y), right, bottom };
    if (!target.Empty())
    {
        for (const auto& rectangle : MiniGdi::IntersectRegion(clip,
            MiniGdi::RectRegion(target)).rectangles)
        {
            for (int row = rectangle.top; row < rectangle.bottom; ++row)
            {
                const auto* input = source.PixelAt(rectangle.left - x, row - y);
                auto* output = destination->PixelAt(rectangle.left, row);
                for (int column = 0; column < rectangle.right - rectangle.left; ++column)
                {
                    const auto pixel = input[column];
                    output[column] = imagePass ? MiniGdi::BlendSourceOver(pixel, output[column]) :
                        (MiniGdi::Alpha(pixel) == 0 ? MiniGdi::OpaqueWhite : MiniGdi::OpaqueBlack);
                }
            }
        }
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDrawIcon(HDC dc, int x, int y, HICON icon)
{
    return BridgeDrawIconEx(dc, x, y, icon, 0, 0, 0, nullptr, DrawIconNormal);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDestroyCursor(HCURSOR cursor)
{
    if (!cursor)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    std::lock_guard<std::mutex> guard(g_cursorLock);
    if (g_guestCursors.erase(reinterpret_cast<ULONG_PTR>(cursor)) == 0)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDestroyIcon(HICON icon)
{
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(icon);
    if (token == GuestIconToken)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    std::lock_guard<std::mutex> guard(g_iconLock);
    if (g_guestIcons.erase(token) == 0)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

bool Win32Bridge::Bridge::CopyGuestIconPixels(HICON icon, MiniGdi::Surface* destination)
{
    if (!destination) return false;
    std::lock_guard<std::mutex> guard(g_iconLock);
    const auto found = g_guestIcons.find(reinterpret_cast<ULONG_PTR>(icon));
    if (found == g_guestIcons.end()) return false;
    *destination = found->second;
    return true;
}

HICON Win32Bridge::Bridge::StoreGuestIconPixels(const MiniGdi::Surface& source)
{
    if (source.Empty()) return nullptr;
    std::lock_guard<std::mutex> guard(g_iconLock);
    const ULONG_PTR token = g_nextGuestIcon++;
    g_guestIcons.emplace(token, source);
    return reinterpret_cast<HICON>(token);
}

HICON Win32Bridge::Bridge::CreateGuestShellIcon(bool directory, int size)
{
    size = (std::max)(8, (std::min)(size, 256));
    MiniGdi::Surface image(size, size, MiniGdi::Transparent);
    const int margin = (std::max)(1, size / 8);
    if (directory)
    {
        const int tabWidth = (std::max)(3, size * 2 / 5);
        const int tabHeight = (std::max)(2, size / 5);
        MiniGdi::DrawRectangle(image,
            MiniGdi::Rect{ margin, margin + tabHeight / 2, margin + tabWidth, margin + tabHeight + 1 },
            MiniGdi::MakeColor(255, 194, 45), MiniGdi::MakeColor(183, 119, 0));
        MiniGdi::DrawRectangle(image,
            MiniGdi::Rect{ margin, margin + tabHeight, size - margin, size - margin },
            MiniGdi::MakeColor(255, 202, 62), MiniGdi::MakeColor(183, 119, 0));
    }
    else
    {
        const int fold = (std::max)(2, size / 4);
        const MiniGdi::Color border = MiniGdi::MakeColor(105, 114, 125);
        MiniGdi::DrawRectangle(image,
            MiniGdi::Rect{ margin, margin, size - margin, size - margin },
            MiniGdi::OpaqueWhite, border);
        for (int y = margin + fold + 2; y < size - margin - 1; y += (std::max)(2, size / 5))
            MiniGdi::DrawLine(image, { margin + 2, y }, { size - margin - 3, y },
                MiniGdi::MakeColor(145, 154, 165));
        MiniGdi::DrawLine(image, { size - margin - fold, margin },
            { size - margin, margin + fold }, border);
    }
    return StoreGuestIcon(std::move(image));
}

int WINAPI Win32Bridge::Bridge::BridgeGetSystemMetrics(int index)
{
    // The values describe the bridge's virtual desktop rather than the UWP
    // host monitor. Keep common Win32 layout calculations deterministic.
    int value = 0;
    if (!GuestMetrics::TryGetSystemMetric(index, &value))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return value;
}

COLORREF WINAPI Win32Bridge::Bridge::BridgeGetSysColor(int color)
{
    if (!IsGuestSystemColor(color))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return GuestColorRef(color);
}

HBRUSH WINAPI Win32Bridge::Bridge::BridgeGetSysColorBrush(int color)
{
    if (!IsGuestSystemColor(color))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    // COLOR_* + 1 is a shorthand accepted by WNDCLASS and FillRect. A
    // GetSysColorBrush result must also be selectable into a DC by guest DLLs.
    auto* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    auto& gdi = manager->Gdi();
    const unsigned index = MiniGdi::GdiContext::SystemBrushBase + color;
    auto brush = gdi.StockObject(index);
    if (brush == MiniGdi::InvalidObject)
        brush = gdi.CacheStockObject(index, gdi.CreateSolidBrush(GuestSystemColor(color)));
    if (brush == MiniGdi::InvalidObject)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HBRUSH>(static_cast<ULONG_PTR>(brush));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeAdjustWindowRect(LPRECT rect, DWORD, BOOL hasMenu)
{
    if (!rect)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    // Guest windows are client-only surfaces today. Retaining the exact RECT
    // is equivalent to a zero non-client frame and keeps layout arithmetic
    // portable until a title-bar adapter exists.
    BridgeSetLastError(ERROR_SUCCESS);
    if (hasMenu)
    {
        rect->bottom += GuestMetrics::MenuHeight;
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeAdjustWindowRectEx(LPRECT rect, DWORD, BOOL hasMenu, DWORD)
{
    if (!rect)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    if (hasMenu)
    {
        rect->bottom += GuestMetrics::MenuHeight;
    }
    return TRUE;
}

namespace
{
    constexpr UINT GuestDefaultDpi = 96;

    int ScaleMetricForDpi(int value, UINT dpi)
    {
        if (dpi == 0) dpi = GuestDefaultDpi;
        const std::int64_t scaled = static_cast<std::int64_t>(value) * dpi;
        const std::int64_t rounded = scaled >= 0
            ? scaled + GuestDefaultDpi / 2
            : scaled - GuestDefaultDpi / 2;
        const std::int64_t result = rounded / GuestDefaultDpi;
        return static_cast<int>((std::max)(
            static_cast<std::int64_t>((std::numeric_limits<int>::min)()),
            (std::min)(static_cast<std::int64_t>((std::numeric_limits<int>::max)()), result)));
    }

    UINT WINAPI BridgeGetDpiForWindow(HWND window)
    {
        if (window && !BridgeIsWindow(window))
        {
            BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
            return 0;
        }
        BridgeSetLastError(ERROR_SUCCESS);
        return GuestDefaultDpi;
    }

    UINT WINAPI BridgeGetDpiForSystem()
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return GuestDefaultDpi;
    }

    int WINAPI BridgeGetSystemMetricsForDpi(int index, UINT dpi)
    {
        if (dpi == 0)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        const int metric = BridgeGetSystemMetrics(index);
        if (BridgeGetLastError() != ERROR_SUCCESS) return 0;
        BridgeSetLastError(ERROR_SUCCESS);
        return ScaleMetricForDpi(metric, dpi);
    }

    BOOL WINAPI BridgeAdjustWindowRectExForDpi(
        LPRECT rect, DWORD, BOOL hasMenu, DWORD, UINT dpi)
    {
        if (!rect || dpi == 0)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (hasMenu) rect->bottom += ScaleMetricForDpi(GuestMetrics::MenuHeight, dpi);
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    }

    HANDLE WINAPI BridgeSetThreadDpiAwarenessContext(HANDLE awareness)
    {
        if (!awareness)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        const LONG_PTR previous = g_guestThreadDpiAwareness;
        g_guestThreadDpiAwareness = reinterpret_cast<LONG_PTR>(awareness);
        BridgeSetLastError(ERROR_SUCCESS);
        return reinterpret_cast<HANDLE>(previous);
    }

    HANDLE WINAPI BridgeGetWindowDpiAwarenessContext(HWND window)
    {
        if (window && !BridgeIsWindow(window))
        {
            BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        BridgeSetLastError(ERROR_SUCCESS);
        return reinterpret_cast<HANDLE>(GuestDpiAwarenessSystem);
    }

    BOOL WINAPI BridgeAreDpiAwarenessContextsEqual(HANDLE first, HANDLE second)
    {
        BridgeSetLastError(ERROR_SUCCESS);
        return first == second ? TRUE : FALSE;
    }

    HRESULT WINAPI BridgeSetProcessDpiAwareness(int awareness)
    {
        if (awareness < 0 || awareness > 2) return E_INVALIDARG;
        g_guestProcessDpiAwareness.store(awareness);
        return S_OK;
    }

    HRESULT WINAPI BridgeGetProcessDpiAwareness(HANDLE, int* awareness)
    {
        if (!awareness) return E_INVALIDARG;
        __try
        {
            *awareness = g_guestProcessDpiAwareness.load();
            return S_OK;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return E_INVALIDARG;
        }
    }

    HRESULT WINAPI BridgeGetDpiForMonitor(HMONITOR monitor, int dpiType,
        UINT* horizontal, UINT* vertical)
    {
        if (!monitor || dpiType < 0 || dpiType > 2 || !horizontal || !vertical)
            return E_INVALIDARG;
        __try
        {
            *horizontal = GuestDefaultDpi;
            *vertical = GuestDefaultDpi;
            return S_OK;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return E_INVALIDARG;
        }
    }

    HRESULT WINAPI BridgeGetScaleFactorForMonitor(HMONITOR monitor, int* scale)
    {
        if (!monitor || !scale) return E_INVALIDARG;
        __try
        {
            *scale = 100; // DEVICE_SCALE_FACTOR::SCALE_100_PERCENT.
            return S_OK;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return E_INVALIDARG;
        }
    }

    UINT_PTR WINAPI BridgeSetCoalescableTimer(
        HWND window, UINT_PTR timerId, UINT elapseMilliseconds,
        GuestAbi::TimerProc timerProcedure, ULONG)
    {
        return BridgeSetTimer(window, timerId, elapseMilliseconds, timerProcedure);
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDestroyWindow(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const DWORD ownerThread = manager->GetGuestWindowThreadId(window, &error);
    if (!ownerThread || ownerThread != BridgeGetCurrentThreadId())
    {
        BridgeSetLastError(ownerThread ? ERROR_ACCESS_DENIED : error);
        return FALSE;
    }
    const BOOL result = manager->DestroyGuestWindow(window, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeShowWindow(HWND window, int command)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->ShowGuestWindow(window, command, &error);
    BridgeSetLastError(error);
    return result;
}

static BOOL WINAPI BridgeShowWindowAsync(HWND window, int command)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL queued = manager->ShowGuestWindowAsync(window, command, &error);
    if (!queued) BridgeSetLastError(error);
    return queued;
}

static BOOL WINAPI BridgeShowOwnedPopups(HWND owner, BOOL show)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL changed = manager->ShowGuestOwnedPopups(owner, show != FALSE, &error);
    if (!changed) BridgeSetLastError(error);
    return changed;
}

static BOOL ChangeGuestIconicState(HWND window, bool minimize)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const auto style = static_cast<DWORD>(manager->GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, &error));
    if (!error && ((style & GuestAbi::WindowStyleMinimized) != 0) != minimize)
    {
        // OpenIcon restores the normal size, even when SW_RESTORE would maximize.
        manager->ShowGuestWindow(window, minimize ? SW_MINIMIZE : SW_SHOWNORMAL, &error);
    }
    if (error) BridgeSetLastError(error);
    return error == ERROR_SUCCESS;
}

static BOOL WINAPI BridgeCloseWindow(HWND window)
{
    return ChangeGuestIconicState(window, true);
}

static BOOL WINAPI BridgeOpenIcon(HWND window)
{
    return ChangeGuestIconicState(window, false);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeExitWindowsEx(UINT flags, DWORD reason)
{
    constexpr UINT ExitWindowsShutdown = 0x00000001;
    constexpr UINT ExitWindowsReboot = 0x00000002;
    constexpr UINT ExitWindowsForce = 0x00000004;
    constexpr UINT ExitWindowsPowerOff = 0x00000008;
    constexpr UINT ExitWindowsForceIfHung = 0x00000010;
    constexpr UINT ExitWindowsRestartApps = 0x00000040;
    constexpr LPARAM EndSessionCloseApp = 0x00000001;
    constexpr LPARAM EndSessionLogoff = static_cast<LPARAM>(0x80000000u);

    const UINT action = flags &
        (ExitWindowsShutdown | ExitWindowsReboot | ExitWindowsPowerOff);
    if (action != 0 && (action & (action - 1)) != 0)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    LPARAM endSessionFlags = action == 0 ? EndSessionLogoff : 0;
    if ((flags & ExitWindowsRestartApps) != 0)
    {
        endSessionFlags |= EndSessionCloseApp;
    }

    const bool forced = (flags & (ExitWindowsForce | ExitWindowsForceIfHung)) != 0;
    const std::vector<HWND> windows = manager->SnapshotGuestWindows(nullptr, false);
    if (!forced)
    {
        for (HWND window : windows)
        {
            DWORD error = ERROR_SUCCESS;
            if (manager->SendGuestMessage(window, GuestAbi::WmQueryEndSession,
                0, endSessionFlags, &error) == FALSE)
            {
                BridgeSetLastError(error == ERROR_SUCCESS ? ERROR_CANCELLED : error);
                return FALSE;
            }
        }
    }

    for (HWND window : windows)
    {
        DWORD ignored = ERROR_SUCCESS;
        manager->SendGuestMessage(window, GuestAbi::WmEndSession,
            TRUE, endSessionFlags, &ignored);
    }

    RuntimeDiagnostics::Record(
        L"USER32: ExitWindowsEx completed a virtual guest session transition "
        L"(flags=" + std::to_wstring(flags) + L", reason=" +
        std::to_wstring(reason) + L"); the UWP host session was not affected.");
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetClientRect(HWND window, LPRECT rect)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->GetGuestClientRect(window, rect, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetWindowRect(HWND window, LPRECT rect)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->GetGuestWindowRect(window, rect, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetWindowTextW(HWND window, LPCWSTR text)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    DWORD process = 0;
    if (!manager->GetGuestWindowThreadId(window, &error, &process))
    {
        BridgeSetLastError(error);
        return FALSE;
    }
    const BOOL result = process == BridgeGetCurrentProcessId()
        ? manager->SetGuestWindowText(window, text, &error)
        : manager->SetGuestWindowCaption(window, text, &error);
    if (error) BridgeSetLastError(error);
    return result;
}

static int QueryGuestWindowText(HWND window, LPWSTR buffer, int count, bool lengthOnly)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD error = ERROR_SUCCESS;
    DWORD process = 0;
    if (!manager->GetGuestWindowThreadId(window, &error, &process))
    {
        BridgeSetLastError(error);
        return 0;
    }
    int result = 0;
    if (process == BridgeGetCurrentProcessId())
    {
        const UINT message = lengthOnly ? GuestAbi::WmGetTextLength : GuestAbi::WmGetText;
        result = static_cast<int>(manager->SendGuestMessage(window, message, count,
            reinterpret_cast<LPARAM>(buffer), &error));
    }
    else
    {
        result = lengthOnly ? manager->GetGuestWindowTextLength(window, &error) :
            manager->GetGuestWindowText(window, buffer, count, &error);
    }
    if (error) BridgeSetLastError(error);
    return result > 0 ? result : 0;
}

int WINAPI Win32Bridge::Bridge::BridgeGetWindowTextW(HWND window, LPWSTR buffer, int count)
{
    if (!buffer || count <= 0) return 0;
    constexpr wchar_t terminator = L'\0';
    if (!CopyUser32Value(&terminator, buffer))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return 0;
    }
    return QueryGuestWindowText(window, buffer, count, false);
}

int WINAPI Win32Bridge::Bridge::BridgeGetWindowTextLengthW(HWND window)
{
    return QueryGuestWindowText(window, nullptr, 0, true);
}

static int WINAPI BridgeInternalGetWindowText(HWND window, LPWSTR buffer, int count)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return 0;
    DWORD error = ERROR_SUCCESS;
    const int result = manager->GetGuestWindowText(window, buffer, count, &error);
    if (error) BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeGetDlgItem(HWND parent, int identifier)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->GetGuestDlgItem(parent, identifier, &error);
    if (error) BridgeSetLastError(error);
    return result;
}

static bool ValidateGuestDialogNavigationHandles(HWND dialog, HWND current)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return false;
    if (!manager->IsGuestWindow(dialog) || (current && !manager->IsGuestWindow(current)))
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }
    return true;
}

HWND WINAPI Win32Bridge::Bridge::BridgeGetNextDlgGroupItem(HWND dialog, HWND current, BOOL previous)
{
    return ValidateGuestDialogNavigationHandles(dialog, current)
        ? FindNextGuestDialogGroupItem(dialog, current, previous) : nullptr;
}

HWND WINAPI Win32Bridge::Bridge::BridgeGetNextDlgTabItem(HWND dialog, HWND current, BOOL previous)
{
    return ValidateGuestDialogNavigationHandles(dialog, current)
        ? FindNextGuestDialogTabItem(dialog, current, previous) : nullptr;
}

int WINAPI Win32Bridge::Bridge::BridgeGetDlgCtrlID(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LONG_PTR identifier = manager->GetGuestWindowLongPtr(window, GuestAbi::GwlpId, &error);
    BridgeSetLastError(error);
    return error == ERROR_SUCCESS ? static_cast<int>(identifier) : 0;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetDlgItemTextW(HWND parent, int identifier, LPCWSTR text)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND child = manager->GetGuestDlgItem(parent, identifier, &error);
    if (!child)
    {
        BridgeSetLastError(error == ERROR_SUCCESS ? ERROR_NOT_FOUND : error);
        return FALSE;
    }

    const BOOL result = manager->SetGuestWindowText(child, text, &error);
    BridgeSetLastError(error);
    return result;
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetDlgItemTextW(HWND parent, int identifier, LPWSTR buffer, int count)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND child = manager->GetGuestDlgItem(parent, identifier, &error);
    if (!child)
    {
        constexpr wchar_t terminator = L'\0';
        if (buffer && count != 0 && !CopyUser32Value(&terminator, buffer)) error = ERROR_NOACCESS;
        BridgeSetLastError(error);
        return 0;
    }

    if (!buffer || count <= 0) return 0;
    const auto result = manager->SendGuestMessage(child, GuestAbi::WmGetText, count,
        reinterpret_cast<LPARAM>(buffer), &error);
    if (error) BridgeSetLastError(error);
    return result > 0 ? static_cast<UINT>(result) : 0;
}

LRESULT WINAPI Win32Bridge::Bridge::BridgeSendDlgItemMessageW(
    HWND parent,
    int identifier,
    UINT message,
    WPARAM wParam,
    LPARAM lParam)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND child = manager->GetGuestDlgItem(parent, identifier, &error);
    if (!child)
    {
        BridgeSetLastError(error == ERROR_SUCCESS ? ERROR_NOT_FOUND : error);
        return 0;
    }

    const LRESULT result = manager->SendGuestMessage(child, message, wParam, lParam, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsWindow(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    const BOOL result = manager->IsGuestWindow(window);
    BridgeSetLastError(result ? ERROR_SUCCESS : ERROR_INVALID_WINDOW_HANDLE);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsWindowVisible(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->IsGuestWindowVisible(window, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsWindowEnabled(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->IsGuestWindowEnabled(window, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsZoomed(HWND window)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const auto style = static_cast<DWORD>(manager->GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, &error));
    BridgeSetLastError(error);
    return (style & GuestAbi::WindowStyleMaximized) != 0;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEnableWindow(HWND window, BOOL enable)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->EnableGuestWindow(window, enable, &error);
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeSetFocus(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->SetGuestFocus(window, &error);
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeGetFocus()
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->GetGuestFocus(&error);
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeSetCapture(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->SetGuestCapture(window, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeReleaseCapture()
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->ReleaseGuestCapture(&error);
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeGetCapture()
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->GetGuestCapture(&error);
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeGetParent(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->GetGuestParent(window, &error);
    BridgeSetLastError(error);
    return result;
}

LONG WINAPI Win32Bridge::Bridge::BridgeGetWindowLongW(HWND window, int index)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LONG result = manager->GetGuestWindowLong(window, index, &error);
    BridgeSetLastError(error);
    return result;
}

LONG WINAPI Win32Bridge::Bridge::BridgeSetWindowLongW(HWND window, int index, LONG value)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LONG result = manager->SetGuestWindowLong(window, index, value, &error);
    BridgeSetLastError(error);
    return result;
}

LONG_PTR WINAPI Win32Bridge::Bridge::BridgeGetWindowLongPtrW(HWND window, int index)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LONG_PTR result = manager->GetGuestWindowLongPtr(window, index, &error);
    BridgeSetLastError(error);
    return result;
}

LONG_PTR WINAPI Win32Bridge::Bridge::BridgeSetWindowLongPtrW(HWND window, int index, LONG_PTR value)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LONG_PTR result = manager->SetGuestWindowLongPtr(window, index, value, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetWindowPos(
    HWND window,
    HWND insertAfter,
    int x,
    int y,
    int width,
    int height,
    UINT flags)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->SetGuestWindowPos(
        window,
        insertAfter,
        x,
        y,
        width,
        height,
        flags,
        &error);
    BridgeSetLastError(error);
    return result;
}

UINT_PTR WINAPI Win32Bridge::Bridge::BridgeSetTimer(
    HWND window,
    UINT_PTR timerId,
    UINT elapseMilliseconds,
    GuestAbi::TimerProc timerProcedure)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const UINT_PTR result = manager->SetGuestTimer(
        window,
        timerId,
        elapseMilliseconds,
        timerProcedure,
        &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeKillTimer(HWND window, UINT_PTR timerId)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->KillGuestTimer(window, timerId, &error);
    BridgeSetLastError(error);
    return result;
}

LRESULT WINAPI Win32Bridge::Bridge::BridgeDefWindowProcW(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return manager->DefaultGuestWindowProcedure(window, message, wParam, lParam);
}

BOOL WINAPI Win32Bridge::Bridge::BridgePostMessageW(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (!CanSendGuestMessageAsynchronously(message, wParam)) return FALSE;

    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->PostGuestMessage(window, message, wParam, lParam, &error);
    BridgeSetLastError(error);
    return result;
}

LRESULT WINAPI Win32Bridge::Bridge::BridgeSendMessageW(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LRESULT result = manager->SendGuestMessage(window, message, wParam, lParam, &error);
    BridgeSetLastError(error);
    return result;
}

void WINAPI Win32Bridge::Bridge::BridgePostQuitMessage(int exitCode)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (manager)
    {
        manager->PostGuestQuitMessage(exitCode);
        BridgeSetLastError(ERROR_SUCCESS);
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetMessageW(
    GuestAbi::Message* message,
    HWND window,
    UINT minimumMessage,
    UINT maximumMessage)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return static_cast<BOOL>(-1);
    }
    if (!message)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return static_cast<BOOL>(-1);
    }

    DWORD error = ERROR_INVALID_PARAMETER;
    const auto result = manager->GetGuestMessage(message, window, minimumMessage, maximumMessage, &error);
    ExitGuestThreadOnShutdown();
    switch (result)
    {
    case GuestGetMessageResult::Message:
        DispatchGuestHook(WH_GETMESSAGE, HC_ACTION, PM_REMOVE,
            reinterpret_cast<LPARAM>(message), BridgeGetCurrentThreadId());
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    case GuestGetMessageResult::Quit:
        BridgeSetLastError(ERROR_SUCCESS);
        return FALSE;
    default:
        BridgeSetLastError(error);
        return static_cast<BOOL>(-1);
    }
}

BOOL WINAPI Win32Bridge::Bridge::BridgePeekMessageW(
    GuestAbi::Message* message,
    HWND window,
    UINT minimumMessage,
    UINT maximumMessage,
    UINT removeMessage)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }
    if (!message)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if ((removeMessage & ~GuestAbi::PeekValidFlags) != 0)
    {
        BridgeSetLastError(ERROR_INVALID_FLAGS);
        return FALSE;
    }

    ExitGuestThreadOnShutdown();
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->PeekGuestMessage(
        message, window, minimumMessage, maximumMessage, removeMessage, &error);
    if (result)
    {
        DispatchGuestHook(WH_GETMESSAGE, HC_ACTION,
            (removeMessage & GuestAbi::PeekRemove) != 0 ? PM_REMOVE : PM_NOREMOVE,
            reinterpret_cast<LPARAM>(message), BridgeGetCurrentThreadId());
        BridgeSetLastError(ERROR_SUCCESS);
    }
    else if (error != ERROR_SUCCESS)
    {
        BridgeSetLastError(error);
    }
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeTranslateMessage(const GuestAbi::Message* message)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }
    if (!message)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const BOOL result = manager->TranslateGuestMessage(message);
    BridgeSetLastError(ERROR_SUCCESS);
    return result;
}

LRESULT WINAPI Win32Bridge::Bridge::BridgeDispatchMessageW(const GuestAbi::Message* message)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const LRESULT result = manager->DispatchGuestMessage(message, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeInvalidateRect(HWND window, const RECT* rect, BOOL erase)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->InvalidateGuestRect(window, rect, erase, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeUpdateWindow(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->UpdateGuestWindow(window, &error);
    BridgeSetLastError(error);
    return result;
}

HDC WINAPI Win32Bridge::Bridge::BridgeBeginPaint(HWND window, GuestAbi::PaintStruct* paint)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HDC result = manager->BeginGuestPaint(window, paint, &error);
    BridgeSetLastError(error);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEndPaint(HWND window, const GuestAbi::PaintStruct* paint)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return FALSE;
    }

    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->EndGuestPaint(window, paint, &error);
    BridgeSetLastError(error);
    return result;
}

HDC WINAPI Win32Bridge::Bridge::BridgeGetDC(HWND window)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return nullptr;
    }

    DWORD error = ERROR_SUCCESS;
    const HDC result = manager->GetGuestDC(window, &error);
    BridgeSetLastError(error);
    return result;
}

int WINAPI Win32Bridge::Bridge::BridgeReleaseDC(HWND window, HDC dc)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }

    DWORD error = ERROR_SUCCESS;
    const int result = manager->ReleaseGuestDC(window, dc, &error);
    BridgeSetLastError(error);
    return result;
}

int WINAPI Win32Bridge::Bridge::BridgeFillRect(HDC dc, const RECT* rect, HBRUSH brush)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }
    if (!rect)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    const MiniGdi::DcHandle guestDc = manager->GuestDcHandle(dc);
    const ULONG_PTR rawBrush = reinterpret_cast<ULONG_PTR>(brush);
    MiniGdi::ObjectHandle guestBrush = MiniGdi::InvalidObject;
    bool temporarySystemBrush = false;
    if (rawBrush >= 1 && rawBrush <= static_cast<ULONG_PTR>(MaximumGuestSystemColor + 1))
    {
        guestBrush = manager->Gdi().CreateSolidBrush(GuestSystemColor(static_cast<int>(rawBrush - 1)));
        temporarySystemBrush = true;
    }
    else
    {
        guestBrush = FromGuestObject(brush);
    }

    MiniGdi::ObjectKind kind;
    if (guestDc == MiniGdi::InvalidDc || guestBrush == MiniGdi::InvalidObject ||
        !manager->Gdi().ObjectType(guestBrush, &kind) || kind != MiniGdi::ObjectKind::Brush)
    {
        if (temporarySystemBrush && guestBrush != MiniGdi::InvalidObject)
        {
            manager->Gdi().DeleteObject(guestBrush);
        }
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }

    MiniGdi::ObjectHandle previous = MiniGdi::InvalidObject;
    if (!manager->Gdi().SelectBrush(guestDc, guestBrush, &previous))
    {
        if (temporarySystemBrush)
        {
            manager->Gdi().DeleteObject(guestBrush);
        }
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }

    manager->Gdi().FillRect(guestDc, MiniGdi::Rect{ rect->left, rect->top, rect->right, rect->bottom });
    manager->Gdi().SelectBrush(guestDc, previous, nullptr);
    if (temporarySystemBrush)
    {
        manager->Gdi().DeleteObject(guestBrush);
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return 1;
}

int WINAPI Win32Bridge::Bridge::BridgeDrawTextW(HDC dc, LPWSTR text, int characterCount, LPRECT rect, UINT format)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager)
    {
        return 0;
    }
    if (!rect || !text || characterCount < -1)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    constexpr size_t MaximumDrawTextCharacters = 1024 * 1024;
    size_t count = static_cast<size_t>(characterCount);
    if (characterCount == -1)
    {
        count = 0;
        while (count < MaximumDrawTextCharacters && text[count] != L'\0')
        {
            ++count;
        }
        if (count == MaximumDrawTextCharacters)
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
    }

    const MiniGdi::DcHandle guestDc = manager->GuestDcHandle(dc);
    if (guestDc == MiniGdi::InvalidDc)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }

    const bool processPrefix = (format & GuestAbi::DrawTextNoPrefix) == 0;
    const bool singleLine = (format & GuestAbi::DrawTextSingleLine) != 0;
    const auto prepareDisplayText = [processPrefix, singleLine](
        const std::wstring& source, std::size_t* mnemonicPosition)
    {
        std::wstring prepared;
        prepared.reserve(source.size());
        if (mnemonicPosition)
            *mnemonicPosition = static_cast<std::size_t>(-1);
        for (std::size_t index = 0; index < source.size(); ++index)
        {
            wchar_t character = source[index];
            if (singleLine && (character == L'\r' || character == L'\n'))
            {
                if (character == L'\r' && index + 1 < source.size() &&
                    source[index + 1] == L'\n') ++index;
                prepared.push_back(L' ');
                continue;
            }
            if (processPrefix && character == L'&')
            {
                if (index + 1 < source.size() && source[index + 1] == L'&')
                {
                    prepared.push_back(L'&');
                    ++index;
                }
                else if (index + 1 < source.size() && mnemonicPosition &&
                    *mnemonicPosition == static_cast<std::size_t>(-1))
                {
                    *mnemonicPosition = prepared.size();
                }
                continue;
            }
            prepared.push_back(character);
        }
        return prepared;
    };

    std::wstring sourceText(text, text + count);
    std::wstring displayText = prepareDisplayText(sourceText, nullptr);
    bool modifiedByEllipsis = false;
    const bool calculate = (format & GuestAbi::DrawTextCalcRect) != 0;
    const bool mayModify = (format & GuestAbi::DrawTextModifyString) != 0 &&
        (format & (GuestAbi::DrawTextEndEllipsis |
            GuestAbi::DrawTextPathEllipsis |
            GuestAbi::DrawTextWordEllipsis)) != 0;
    const auto boundedRectExtent = [](LONG end, LONG start)
    {
        const std::int64_t extent = static_cast<std::int64_t>(end) - start;
        if (extent <= 0) return 0;
        if (extent > (std::numeric_limits<int>::max)())
            return (std::numeric_limits<int>::max)();
        return static_cast<int>(extent);
    };
    const int availableWidth = boundedRectExtent(rect->right, rect->left);
    const int availableHeight = calculate
        ? 1024 * 1024
        : boundedRectExtent(rect->bottom, rect->top);
    const auto measuredWidth = [manager, guestDc](const std::wstring& value)
    {
        MiniGdi::Size measured{};
        if (!manager->Gdi().GetTextExtentW(
            guestDc, value.data(), value.size(), &measured))
            return (std::numeric_limits<int>::max)();
        return measured.width;
    };
    MiniGdi::TextLayoutOptions fitOptions;
    fitOptions.wordWrap = !singleLine &&
        (format & GuestAbi::DrawTextWordBreak) != 0;
    fitOptions.includeExternalLeading =
        (format & GuestAbi::DrawTextExternalLeading) != 0;
    fitOptions.clipToLayout = false;
    if ((format & GuestAbi::DrawTextExpandTabs) != 0)
    {
        unsigned tabCharacters = 8;
        if ((format & GuestAbi::DrawTextTabStop) != 0)
        {
            const unsigned requested = (format >> 8) & 0xffu;
            if (requested != 0) tabCharacters = requested;
        }
        MiniGdi::FontMetrics fontMetrics{};
        if (manager->Gdi().GetSelectedFontMetrics(guestDc, &fontMetrics))
            fitOptions.tabStop = static_cast<float>((std::max)(1,
                fontMetrics.averageWidth) * tabCharacters);
    }
    const auto fitsInLayout = [manager, guestDc, availableWidth, availableHeight,
        &fitOptions](const std::wstring& value)
    {
        MiniGdi::Size measured{};
        if (!manager->Gdi().DrawTextW(guestDc,
            MiniGdi::Rect{ 0, 0, availableWidth, availableHeight },
            value.data(), value.size(), fitOptions, false, &measured)) return false;
        return measured.width <= availableWidth && measured.height <= availableHeight;
    };
    const auto endEllipsify = [&fitsInLayout](
        const std::wstring& value, bool atWordBoundary)
    {
        static const std::wstring ellipsis = L"...";
        if (fitsInLayout(value)) return value;
        std::size_t low = 0;
        std::size_t high = value.size();
        while (low < high)
        {
            const std::size_t middle = low + (high - low + 1) / 2;
            if (fitsInLayout(value.substr(0, middle) + ellipsis))
                low = middle;
            else
                high = middle - 1;
        }
        std::size_t prefix = low;
        if (atWordBoundary && prefix < value.size())
        {
            while (prefix > 0 && !std::iswspace(value[prefix - 1])) --prefix;
            while (prefix > 0 && std::iswspace(value[prefix - 1])) --prefix;
        }
        return value.substr(0, prefix) + ellipsis;
    };
    const auto pathEllipsify = [&measuredWidth, &endEllipsify, availableWidth](
        const std::wstring& value)
    {
        static const std::wstring ellipsis = L"...";
        if (measuredWidth(value) <= availableWidth) return value;
        const std::size_t slash = value.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return endEllipsify(value, false);
        const std::wstring suffix = value.substr(slash);
        std::size_t low = 0;
        std::size_t high = slash;
        while (low < high)
        {
            const std::size_t middle = low + (high - low + 1) / 2;
            if (measuredWidth(value.substr(0, middle) + ellipsis + suffix) <=
                availableWidth)
                low = middle;
            else
                high = middle - 1;
        }
        return value.substr(0, low) + ellipsis + suffix;
    };

    if (mayModify && !fitsInLayout(displayText))
    {
        std::wstring modified = displayText;
        if ((format & GuestAbi::DrawTextPathEllipsis) != 0)
            modified = pathEllipsify(modified);
        if ((format & GuestAbi::DrawTextEndEllipsis) != 0 &&
            !fitsInLayout(modified))
            modified = endEllipsify(modified, false);
        else if ((format & GuestAbi::DrawTextWordEllipsis) != 0 &&
            !fitsInLayout(modified))
            modified = endEllipsify(modified, true);
        if (modified != displayText)
        {
            // Win32 documents DT_MODIFYSTRING as requiring room for four
            // additional WCHARs: at most three dots plus the terminator.
            // Never exceed that contract even when the input count names a
            // buffer that was not originally null-terminated.
            const std::size_t maximumResult = count + 3;
            if (modified.size() > maximumResult) modified.resize(maximumResult);
            for (std::size_t index = 0; index < modified.size(); ++index)
                text[index] = modified[index];
            text[modified.size()] = L'\0';
            displayText = std::move(modified);
            modifiedByEllipsis = true;
        }
    }

    std::size_t mnemonic = static_cast<std::size_t>(-1);
    std::wstring layoutText = modifiedByEllipsis
        ? displayText
        : prepareDisplayText(sourceText, &mnemonic);
    if ((format & GuestAbi::DrawTextHidePrefix) != 0)
        mnemonic = static_cast<std::size_t>(-1);

    MiniGdi::TextLayoutOptions options;
    if ((format & GuestAbi::DrawTextCenter) != 0)
        options.horizontal = MiniGdi::TextHorizontalAlignment::Center;
    else if ((format & GuestAbi::DrawTextRight) != 0)
        options.horizontal = MiniGdi::TextHorizontalAlignment::Right;
    if (singleLine && (format & GuestAbi::DrawTextVCenter) != 0)
        options.vertical = MiniGdi::TextVerticalAlignment::Center;
    else if (singleLine && (format & GuestAbi::DrawTextBottom) != 0)
        options.vertical = MiniGdi::TextVerticalAlignment::Bottom;
    options.wordWrap = !singleLine &&
        (format & GuestAbi::DrawTextWordBreak) != 0;
    options.rightToLeft = (format & GuestAbi::DrawTextRtlReading) != 0;
    options.clipToLayout = (format & GuestAbi::DrawTextNoClip) == 0;
    options.includeExternalLeading =
        (format & GuestAbi::DrawTextExternalLeading) != 0;
    options.renderGlyphs = (format & GuestAbi::DrawTextPrefixOnly) == 0;
    options.mnemonicStart = mnemonic;
    if (!modifiedByEllipsis)
    {
        if ((format & GuestAbi::DrawTextPathEllipsis) != 0)
            options.trimming = MiniGdi::TextTrimming::Path;
        else if ((format & GuestAbi::DrawTextWordEllipsis) != 0)
            options.trimming = MiniGdi::TextTrimming::Word;
        else if ((format & GuestAbi::DrawTextEndEllipsis) != 0)
            options.trimming = MiniGdi::TextTrimming::Character;
    }
    options.tabStop = fitOptions.tabStop;

    constexpr int MaximumLayoutDimension = 1024 * 1024;
    MiniGdi::Rect layoutRect{ rect->left, rect->top, rect->right, rect->bottom };
    if (calculate)
    {
        if (!options.wordWrap)
            layoutRect.right = rect->left + MaximumLayoutDimension;
        layoutRect.bottom = rect->top + MaximumLayoutDimension;
    }
    MiniGdi::Size extent{};
    if (!manager->Gdi().DrawTextW(guestDc, layoutRect,
        layoutText.data(), layoutText.size(), options, !calculate, &extent))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (calculate)
    {
        rect->right = rect->left + extent.width;
        rect->bottom = rect->top + extent.height;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return extent.height;
}

int WINAPI Win32Bridge::Bridge::BridgeLoadStringW(HINSTANCE instance, UINT identifier, LPWSTR buffer, int bufferCount)
{
    const int result = LoadGuestStringResource(instance, identifier, buffer, bufferCount);
    BridgeSetLastError(result >= 0 ? ERROR_SUCCESS : ERROR_RESOURCE_NAME_NOT_FOUND);
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeScreenToClient(HWND window, LPPOINT point)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !point)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    POINT origin{};
    DWORD error = ERROR_SUCCESS;
    if (!manager->GetGuestClientOrigin(window, &origin, &error))
    {
        BridgeSetLastError(error);
        return FALSE;
    }
    point->x -= origin.x;
    point->y -= origin.y;
    BridgeSetLastError(error);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeMoveWindow(HWND window, int x, int y, int width, int height, BOOL repaint)
{
    return BridgeSetWindowPos(window, nullptr, x, y, width, height,
        repaint ? SWP_NOZORDER : (SWP_NOZORDER | SWP_NOREDRAW));
}

LPWSTR WINAPI Win32Bridge::Bridge::BridgeCharUpperW(LPWSTR text)
{
    if (!text) return nullptr;
    if (reinterpret_cast<ULONG_PTR>(text) <= 0xffff)
    {
        const wchar_t character = static_cast<wchar_t>(reinterpret_cast<ULONG_PTR>(text));
        return reinterpret_cast<LPWSTR>(static_cast<ULONG_PTR>(towupper(character)));
    }
    for (wchar_t* current = text; *current; ++current) *current = towupper(*current);
    return text;
}

LPSTR WINAPI Win32Bridge::Bridge::BridgeCharPrevExA(UINT, LPCSTR textStart, LPCSTR current, DWORD)
{
    if (!textStart || !current || current <= textStart) return const_cast<LPSTR>(textStart);
    return const_cast<LPSTR>(current - 1);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetDlgItemTextA(HWND parent, int identifier, LPCSTR text)
{
    if (!text) return BridgeSetDlgItemTextW(parent, identifier, nullptr);
    const int count = BridgeMultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
    if (count <= 0) return FALSE;
    std::vector<wchar_t> wide(static_cast<size_t>(count));
    if (BridgeMultiByteToWideChar(CP_ACP, 0, text, -1, wide.data(), count) != count) return FALSE;
    return BridgeSetDlgItemTextW(parent, identifier, wide.data());
}

BOOL WINAPI Win32Bridge::Bridge::BridgeMapDialogRect(HWND dialog, LPRECT rect)
{
    if (!rect || !BridgeIsWindow(dialog))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!MapGuestDialogRect(dialog, rect))
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCheckDlgButton(HWND dialog, int identifier, UINT check)
{
    return BridgeSendDlgItemMessageW(dialog, identifier, BM_SETCHECK, check, 0) != 0 || BridgeGetLastError() == ERROR_SUCCESS;
}

UINT WINAPI Win32Bridge::Bridge::BridgeIsDlgButtonChecked(HWND dialog, int identifier)
{
    return static_cast<UINT>(BridgeSendDlgItemMessageW(dialog, identifier, BM_GETCHECK, 0, 0));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCheckRadioButton(HWND dialog, int first, int last, int selected)
{
    if (first > last || selected < first || selected > last)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    for (int identifier = first; identifier <= last; ++identifier)
        BridgeSendDlgItemMessageW(dialog, identifier, BM_SETCHECK, identifier == selected ? BST_CHECKED : BST_UNCHECKED, 0);
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEndDialog(HWND dialog, INT_PTR result)
{
    return EndGuestResourceDialog(dialog, result);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSystemParametersInfoW(
    UINT action, UINT parameter, PVOID value, UINT)
{
    if (action == 0x001fu) // SPI_GETICONTITLELOGFONT, including uiParam == 0
        return QueryGuestIconTitleFont(value, false);
    if (action == SPI_SETDOUBLECLICKTIME)
    {
        const auto manager = CurrentManagerOrFail();
        if (!manager) return FALSE;
        manager->SetGuestDoubleClickTime(parameter);
        return TRUE;
    }
    if (action == SPI_GETWORKAREA && value)
    {
        *static_cast<RECT*>(value) = { 0, 0,
            BridgeGetSystemMetrics(SM_CXSCREEN),
            BridgeGetSystemMetrics(SM_CYSCREEN) };
        BridgeSetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    // These scalar queries are frequently used by controls to choose input
    // and animation behavior. They are process-independent policy values in
    // the virtual desktop and must not expose host settings.
    constexpr UINT GetFocusBorderWidth = 0x200e, GetFocusBorderHeight = 0x2010;
    if (value && (action == GetFocusBorderWidth || action == GetFocusBorderHeight))
        *static_cast<UINT*>(value) = GuestMetrics::Border;
    else if (value && action == SPI_GETWHEELSCROLLLINES)
        *static_cast<UINT*>(value) = 3;
    else if (value && action == SPI_GETWHEELSCROLLCHARS)
        *static_cast<UINT*>(value) = 3;
    else if (value && (action == SPI_GETMOUSEHOVERWIDTH || action == SPI_GETMOUSEHOVERHEIGHT))
        *static_cast<UINT*>(value) = GuestMetrics::MouseHoverExtent;
    else if (value && action == SPI_GETMOUSEHOVERTIME)
        *static_cast<UINT*>(value) = GuestMetrics::MouseHoverTime;
    else if (value && action == SPI_GETKEYBOARDSPEED)
        *static_cast<UINT*>(value) = 31;
    else if (value && action == SPI_GETKEYBOARDDELAY)
        *static_cast<UINT*>(value) = 1;
    else if (value && action == SPI_GETCARETWIDTH)
        *static_cast<UINT*>(value) = 1;
    else if (value && action == SPI_GETFONTSMOOTHING)
        *static_cast<BOOL*>(value) = TRUE;
    else if (action == SPI_GETBEEP || action == SPI_GETMENUANIMATION ||
        action == SPI_GETCOMBOBOXANIMATION || action == SPI_GETLISTBOXSMOOTHSCROLLING)
    {
        if (!value) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        *static_cast<BOOL*>(value) = TRUE;
    }
    else
    {
        (void)parameter;
        BridgeSetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HMONITOR WINAPI Win32Bridge::Bridge::BridgeMonitorFromWindow(HWND, DWORD)
{
    return reinterpret_cast<HMONITOR>(static_cast<ULONG_PTR>(1));
}

namespace
{
    // MONITORINFO is a desktop-SDK type.  This layout is the guest ABI used by
    // GetMonitorInfoA and keeps the UWP translation unit desktop-header free.
    struct GuestMonitorInfo
    {
        DWORD cbSize;
        RECT rcMonitor;
        RECT rcWork;
        DWORD dwFlags;
    };
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetMonitorInfoA(HMONITOR monitor, PVOID monitorInfo)
{
    auto info = static_cast<GuestMonitorInfo*>(monitorInfo);
    if (monitor != reinterpret_cast<HMONITOR>(static_cast<ULONG_PTR>(1)) || !info || info->cbSize < sizeof(GuestMonitorInfo))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    info->rcMonitor = { 0, 0,
        GuestMetrics::CurrentScreenWidth(), GuestMetrics::CurrentScreenHeight() };
    info->rcWork = info->rcMonitor;
    info->dwFlags = 1; // MONITORINFOF_PRIMARY
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeOpenClipboard(HWND window)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    const DWORD windowThread = window ? manager->GetGuestWindowThreadId(window, nullptr) : 0;
    if (window && !windowThread)
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    const DWORD thread = BridgeGetCurrentThreadId();
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (g_clipboardOpenThread &&
        (g_clipboardOpenThread != thread || g_clipboardOpenWindow != window))
    {
        BridgeSetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (!g_clipboardOpenThread) ++g_clipboardOpenGeneration;
    g_clipboardOpenThread = thread;
    g_clipboardOpenWindow = window;
    g_clipboardOpenWindowThread = windowThread;
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCloseClipboard()
{
    const DWORD thread = BridgeGetCurrentThreadId();
    std::vector<HWND> listeners;
    {
        std::lock_guard<std::mutex> guard(g_clipboardLock);
        if (g_clipboardOpenThread != thread)
        {
            BridgeSetLastError(ERROR_CLIPBOARD_NOT_OPEN);
            return FALSE;
        }
        g_clipboardOpenThread = 0;
        g_clipboardOpenWindowThread = 0;
        g_clipboardOpenWindow = nullptr;
        g_clipboardRender = {};
        ++g_clipboardOpenGeneration;
        if (std::exchange(g_clipboardModified, false))
        {
            try { listeners = g_clipboardListeners; }
            catch (const std::bad_alloc&) {}
        }
    }
    const DWORD lastError = BridgeGetLastError();
    for (const HWND listener : listeners)
        BridgePostMessageW(listener, WM_CLIPBOARDUPDATE, 0, 0);
    BridgeSetLastError(lastError);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeEmptyClipboard()
{
    const DWORD thread = BridgeGetCurrentThreadId();
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (g_clipboardOpenThread != thread)
    {
        BridgeSetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return FALSE;
    }
    ClearClipboardDataLocked();
    g_clipboardOwner = g_clipboardOpenWindow;
    g_clipboardOwnerThread = g_clipboardOpenWindowThread;
    g_clipboardRender = {};
    ++g_clipboardSequence;
    g_clipboardModified = true;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeSetClipboardData(UINT format, HANDLE memory)
{
    const DWORD thread = BridgeGetCurrentThreadId();
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    const bool rendering = memory && g_clipboardRender.format == format &&
        thread == g_clipboardRender.thread && g_clipboardOwner == g_clipboardRender.owner &&
        g_clipboardOpenGeneration == g_clipboardRender.openGeneration;
    if (!rendering && g_clipboardOpenThread != thread)
    {
        BridgeSetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return nullptr;
    }
    if (!g_clipboardOwner || (!rendering && g_clipboardOwner != g_clipboardOpenWindow))
    {
        BridgeSetLastError(ERROR_ACCESS_DENIED);
        return nullptr;
    }
    if (!format)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const bool globalMemory = IsClipboardText(format) || format == CF_LOCALE ||
        format == CF_HDROP || format == CF_DIB || format == CF_DIBV5 || format >= 0xc000;
    if (memory && globalMemory && !BridgeGlobalSize(static_cast<HGLOBAL>(memory)))
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    const ClipboardEntry replacement{format, memory, memory && globalMemory, false};
    const auto existing = FindClipboardFormatLocked(format);
    if (existing == g_clipboardData.end())
    {
        try { g_clipboardData.push_back(replacement); }
        catch (const std::bad_alloc&)
        {
            BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    else
    {
        const auto previous = *existing;
        *existing = replacement;
        ReleaseClipboardMemoryIfUnusedLocked(previous.memory, previous.ownsGlobalMemory);
    }
    if (IsClipboardText(format) || format == CF_LOCALE) ClearClipboardDataLocked(true);
    if (memory) ++g_clipboardSequence;
    g_clipboardModified = true;
    BridgeSetLastError(ERROR_SUCCESS);
    return memory;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeGetClipboardData(UINT format)
{
    const DWORD thread = BridgeGetCurrentThreadId();
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if (g_clipboardOpenThread != thread)
    {
        BridgeSetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return nullptr;
    }
    const auto found = FindClipboardFormatLocked(format);
    if (found != g_clipboardData.end()) return found->memory;
    if (!CanSynthesizeClipboardFormatLocked(format))
    {
        BridgeSetLastError(ERROR_NOT_FOUND);
        return nullptr;
    }
    try
    {
        g_clipboardData.reserve(g_clipboardData.size() + 1);
        const auto memory = SynthesizeClipboardFormatLocked(format);
        if (memory) g_clipboardData.push_back({format, memory, true, true});
        return memory;
    }
    catch (const std::bad_alloc&)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

void Win32Bridge::Bridge::ClearGuestClipboardAssociations(HWND window, DWORD threadId)
{
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    if ((window && g_clipboardOpenWindow == window) ||
        (threadId && g_clipboardOpenThread == threadId))
    {
        g_clipboardOpenThread = 0;
        g_clipboardOpenWindow = nullptr;
        g_clipboardModified = false;
    }
    if (window)
        g_clipboardListeners.erase(std::remove(g_clipboardListeners.begin(),
            g_clipboardListeners.end(), window), g_clipboardListeners.end());
    if (window && g_clipboardOwner == window) g_clipboardOwner = nullptr;
}

UINT WINAPI Win32Bridge::Bridge::BridgeRegisterClipboardFormatW(LPCWSTR name)
{
    if (!name || !*name) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return 0; }
    const std::wstring displayName(name);
    std::wstring key(name);
    std::transform(key.begin(), key.end(), key.begin(), [](wchar_t value)
    {
        return static_cast<wchar_t>(towlower(value));
    });
    std::lock_guard<std::mutex> guard(g_clipboardLock);
    const auto found = g_clipboardFormats.find(key);
    if (found != g_clipboardFormats.end()) return found->second;
    if (g_nextClipboardFormat > 0xffffu)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    const UINT format = g_nextClipboardFormat;
    try
    {
        g_clipboardFormatNames.push_back(displayName);
        try { g_clipboardFormats.emplace(std::move(key), format); }
        catch (...) { g_clipboardFormatNames.pop_back(); throw; }
    }
    catch (const std::bad_alloc&)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    ++g_nextClipboardFormat;
    BridgeSetLastError(ERROR_SUCCESS);
    return format;
}

HMENU WINAPI Win32Bridge::Bridge::BridgeCreateMenu()
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    const ULONG_PTR handle = g_nextMenu++;
    g_menus.emplace(handle, VirtualMenu{});
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HMENU>(handle);
}

HMENU WINAPI Win32Bridge::Bridge::BridgeCreatePopupMenu()
{
    return BridgeCreateMenu();
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDestroyMenu(HMENU menu)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    if (!FindMenuLocked(menu))
    {
        BridgeSetLastError(ERROR_INVALID_MENU_HANDLE);
        return FALSE;
    }
    try
    {
        RetireMenuLocked(menu);
    }
    catch (const std::bad_alloc&)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

void Win32Bridge::Bridge::ReleaseGuestWindowMenus(HWND window)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    const auto key = reinterpret_cast<ULONG_PTR>(window);
    const auto menu = g_windowMenus.extract(key);
    const auto system = g_systemMenus.extract(key);
    if (!menu.empty()) RetireReleasedMenuLocked(menu.mapped());
    if (!system.empty()) RetireReleasedMenuLocked(system.mapped());
}

BOOL WINAPI Win32Bridge::Bridge::BridgeAppendMenuW(HMENU menu, UINT flags, UINT_PTR identifier, LPCWSTR text)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    if (!destination)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    VirtualMenuItem item;
    item.identifier = (flags & kMfPopup) ? 0 : static_cast<UINT>(identifier);
    item.type = flags;
    item.state = flags & (kMfGrayed | kMfDisabled | kMfChecked | kMfHighlighted | kMfDefault);
    item.subMenu = (flags & kMfPopup) ? reinterpret_cast<HMENU>(identifier) : nullptr;
    if (flags & MF_OWNERDRAW)
        item.itemData = reinterpret_cast<ULONG_PTR>(text);
    else if (flags & MF_BITMAP)
        item.itemBitmap = reinterpret_cast<HBITMAP>(const_cast<LPWSTR>(text));
    else if (text && !(flags & MF_SEPARATOR))
    {
        GuestMenuItemInfoW source = {};
        source.dwTypeData = const_cast<LPWSTR>(text);
        item.text = ReadGuestMenuText(source);
    }
    destination->items.push_back(std::move(item));
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeInsertMenuItemW(HMENU menu, UINT item, BOOL byPosition, const void* itemInfo)
{
    GuestMenuItemInfoW sourceValue = {};
    if (!ReadGuestMenuItemInfo(itemInfo, &sourceValue) ||
        sourceValue.cbSize < GuestMenuItemInfoLegacySize)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto* source = &sourceValue;
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    if (!destination)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    VirtualMenuItem entry;
    if (source->fMask & kMiimId) entry.identifier = source->wID;
    if (source->fMask & (kMiimFtype | kMiimType)) entry.type = source->fType;
    if (source->fMask & kMiimState) entry.state = source->fState;
    if (source->fMask & kMiimSubmenu) entry.subMenu = source->hSubMenu;
    if (source->fMask & kMiimCheckmarks)
    {
        entry.checkedBitmap = source->hbmpChecked;
        entry.uncheckedBitmap = source->hbmpUnchecked;
    }
    if (source->fMask & kMiimBitmap) entry.itemBitmap = source->hbmpItem;
    if (source->fMask & kMiimData) entry.itemData = source->dwItemData;
    if (source->fMask & (kMiimString | kMiimType)) entry.text = ReadGuestMenuText(*source);
    size_t insertion = destination->items.size();
    if (byPosition)
    {
        insertion = (std::min)(static_cast<size_t>(item), destination->items.size());
    }
    else if (item != static_cast<UINT>(-1))
    {
        const auto before = std::find_if(destination->items.begin(), destination->items.end(),
            [item](const VirtualMenuItem& candidate) { return candidate.identifier == item; });
        if (before == destination->items.end()) return FALSE;
        insertion = static_cast<size_t>(before - destination->items.begin());
    }
    destination->items.insert(destination->items.begin() + insertion, std::move(entry));
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

int WINAPI Win32Bridge::Bridge::BridgeGetMenuItemCount(HMENU menu)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* found = FindMenuLocked(menu);
    if (!found) return -1;
    return static_cast<int>(found->items.size());
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetMenuItemInfoW(HMENU menu, UINT item, BOOL byPosition, void* itemInfo)
{
    GuestMenuItemInfoW resultValue = {};
    if (!ReadGuestMenuItemInfo(itemInfo, &resultValue) ||
        resultValue.cbSize < GuestMenuItemInfoLegacySize) return FALSE;
    auto* result = &resultValue;
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* source = FindMenuLocked(menu);
    VirtualMenuItem* entry = source ? FindMenuItemLocked(*source, item, byPosition) : nullptr;
    if (!entry) return FALSE;
    if (result->fMask & kMiimState) result->fState = entry->state;
    if (result->fMask & kMiimId) result->wID = entry->identifier;
    if (result->fMask & kMiimSubmenu) result->hSubMenu = entry->subMenu;
    if (result->fMask & kMiimCheckmarks)
    {
        result->hbmpChecked = entry->checkedBitmap;
        result->hbmpUnchecked = entry->uncheckedBitmap;
    }
    if (result->fMask & kMiimBitmap) result->hbmpItem = entry->itemBitmap;
    if (result->fMask & kMiimData) result->dwItemData = entry->itemData;
    if (result->fMask & (kMiimFtype | kMiimType)) result->fType = entry->type;
    if (result->fMask & (kMiimString | kMiimType))
    {
        if (result->dwTypeData && result->cch)
        {
            if (!CopyGuestMenuText(result->dwTypeData, result->cch, entry->text)) return FALSE;
        }
        result->cch = static_cast<UINT>(entry->text.size());
    }
    return WriteGuestMenuItemInfo(itemInfo, resultValue) ? TRUE : FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetMenuItemInfoW(HMENU menu, UINT item, BOOL byPosition, const void* itemInfo)
{
    GuestMenuItemInfoW updateValue = {};
    if (!ReadGuestMenuItemInfo(itemInfo, &updateValue) ||
        updateValue.cbSize < GuestMenuItemInfoLegacySize) return FALSE;
    const auto* update = &updateValue;
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    VirtualMenuItem* entry = destination ? FindMenuItemLocked(*destination, item, byPosition) : nullptr;
    if (!entry) return FALSE;
    if (update->fMask & kMiimState) entry->state = update->fState;
    if (update->fMask & kMiimId) entry->identifier = update->wID;
    if (update->fMask & kMiimSubmenu) entry->subMenu = update->hSubMenu;
    if (update->fMask & kMiimCheckmarks)
    {
        entry->checkedBitmap = update->hbmpChecked;
        entry->uncheckedBitmap = update->hbmpUnchecked;
    }
    if (update->fMask & kMiimBitmap) entry->itemBitmap = update->hbmpItem;
    if (update->fMask & kMiimData) entry->itemData = update->dwItemData;
    if (update->fMask & (kMiimFtype | kMiimType)) entry->type = update->fType;
    if (update->fMask & (kMiimString | kMiimType)) entry->text = ReadGuestMenuText(*update);
    return TRUE;
}

UINT WINAPI Win32Bridge::Bridge::BridgeEnableMenuItem(HMENU menu, UINT item, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    VirtualMenuItem* entry = destination ? FindMenuItemLocked(*destination, item, (flags & kMfByPosition) != 0) : nullptr;
    if (!entry) return static_cast<UINT>(-1);
    const UINT previous = entry->state;
    entry->state = (entry->state & ~(kMfGrayed | kMfDisabled)) |
        (flags & (kMfGrayed | kMfDisabled));
    return previous;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeCheckMenuItem(HMENU menu, UINT item, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    VirtualMenuItem* entry = destination ? FindMenuItemLocked(*destination, item, (flags & kMfByPosition) != 0) : nullptr;
    if (!entry) return static_cast<DWORD>(-1);
    const DWORD previous = entry->state;
    entry->state = (entry->state & ~kMfChecked) | (flags & kMfChecked);
    return previous;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeCheckMenuRadioItem(HMENU menu, UINT first, UINT last, UINT selected, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    if (!destination) return FALSE;
    for (UINT index = first; index <= last; ++index)
    {
        VirtualMenuItem* entry = FindMenuItemLocked(*destination, index, (flags & kMfByPosition) != 0);
        if (entry)
        {
            entry->type |= kMftRadioCheck;
            entry->state = (entry->state & ~kMfChecked) | (index == selected ? kMfChecked : 0);
        }
    }
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeRemoveMenu(HMENU menu, UINT item, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    if (!destination) return FALSE;
    for (auto iterator = destination->items.begin(); iterator != destination->items.end(); ++iterator)
    {
        const bool match = (flags & kMfByPosition) ? static_cast<UINT>(iterator - destination->items.begin()) == item : iterator->identifier == item;
        if (match) { destination->items.erase(iterator); return TRUE; }
    }
    return FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDeleteMenu(HMENU menu, UINT item, UINT flags)
{
    HMENU child = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        VirtualMenu* destination = FindMenuLocked(menu);
        VirtualMenuItem* entry = destination ? FindMenuItemLocked(
            *destination, item, (flags & kMfByPosition) != 0) : nullptr;
        if (!entry) return FALSE;
        child = entry->subMenu;
    }
    if (!BridgeRemoveMenu(menu, item, flags)) return FALSE;
    return !child || BridgeDestroyMenu(child);
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetMenuItemID(HMENU menu, int position)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* source = FindMenuLocked(menu);
    if (!source || position < 0 || static_cast<size_t>(position) >= source->items.size())
        return static_cast<UINT>(-1);
    const VirtualMenuItem& entry = source->items[static_cast<size_t>(position)];
    return entry.subMenu ? static_cast<UINT>(-1) : entry.identifier;
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetMenuState(HMENU menu, UINT item, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* source = FindMenuLocked(menu);
    VirtualMenuItem* entry = source ? FindMenuItemLocked(
        *source, item, (flags & kMfByPosition) != 0) : nullptr;
    if (!entry) return static_cast<UINT>(-1);
    UINT result = entry->type | entry->state | (entry->subMenu ? kMfPopup : 0);
    if (entry->subMenu)
    {
        const VirtualMenu* child = FindMenuLocked(entry->subMenu);
        if (child) result |= (static_cast<UINT>((std::min)(child->items.size(),
            static_cast<size_t>(0xff))) << 8);
    }
    return result;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeWaitMessage()
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    const bool ready = manager->WaitForGuestMessage(INFINITE);
    ExitGuestThreadOnShutdown();
    if (!ready) return FALSE;
    BridgeSetLastError(ERROR_SUCCESS);
    return TRUE;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeMsgWaitForMultipleObjectsEx(
    DWORD count, const HANDLE* handles, DWORD milliseconds, DWORD wakeMask, DWORD flags)
{
    constexpr DWORD supportedFlags = MWMO_WAITALL | MWMO_ALERTABLE | MWMO_INPUTAVAILABLE;
    if (count > MAXIMUM_WAIT_OBJECTS - 1 || (count != 0 && !handles) ||
        (flags & ~supportedFlags) != 0)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return WAIT_FAILED;
    const auto queue = manager->CurrentGuestMessageQueue();
    if (!queue)
    {
        BridgeSetLastError(ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> captured;
    if (count && !CaptureGuestWaitHandles(count, handles, captured.data())) return WAIT_FAILED;

    const auto inputReady = [&]()
    {
        const DWORD queueStatus = queue->GetStatus(wakeMask, false);
        return (flags & MWMO_INPUTAVAILABLE)
            ? HIWORD(queueStatus) != 0 : LOWORD(queueStatus) != 0;
    };
    return WaitForGuestObjectsWithInput(count, captured.data(), (flags & MWMO_WAITALL) != 0,
        milliseconds, (flags & MWMO_ALERTABLE) != 0, inputReady);
}

DWORD WINAPI Win32Bridge::Bridge::BridgeMsgWaitForMultipleObjects(
    DWORD count, const HANDLE* handles, BOOL waitAll, DWORD milliseconds, DWORD wakeMask)
{
    return BridgeMsgWaitForMultipleObjectsEx(count, handles, milliseconds, wakeMask,
        waitAll ? MWMO_WAITALL : 0);
}

int WINAPI Win32Bridge::Bridge::BridgeGetMenuStringW(
    HMENU menu, UINT item, LPWSTR text, int count, UINT flags)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* source = FindMenuLocked(menu);
    VirtualMenuItem* entry = source ? FindMenuItemLocked(
        *source, item, (flags & kMfByPosition) != 0) : nullptr;
    if (!entry) return 0;
    if (!text || count <= 0) return static_cast<int>(entry->text.size());
    if (!CopyGuestMenuText(text, static_cast<size_t>(count), entry->text)) return 0;
    return static_cast<int>((std::min)(entry->text.size(), static_cast<size_t>(count - 1)));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetMenuDefaultItem(HMENU menu, UINT item, UINT byPosition)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* destination = FindMenuLocked(menu);
    if (!destination) return FALSE;
    for (auto& entry : destination->items) entry.state &= ~kMfDefault;
    if (item == static_cast<UINT>(-1)) return TRUE;
    VirtualMenuItem* selected = FindMenuItemLocked(*destination, item, byPosition != FALSE);
    if (!selected) return FALSE;
    selected->state |= kMfDefault;
    return TRUE;
}

UINT WINAPI Win32Bridge::Bridge::BridgeGetMenuDefaultItem(HMENU menu, UINT byPosition, UINT)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* source = FindMenuLocked(menu);
    if (!source) return static_cast<UINT>(-1);
    for (size_t index = 0; index < source->items.size(); ++index)
        if (source->items[index].state & kMfDefault)
            return byPosition ? static_cast<UINT>(index) : source->items[index].identifier;
    return static_cast<UINT>(-1);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsMenu(HMENU menu)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    return FindMenuLocked(menu) ? TRUE : FALSE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeHiliteMenuItem(HWND window, HMENU menu, UINT item, UINT flags)
{
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        VirtualMenu* destination = FindMenuLocked(menu);
        VirtualMenuItem* entry = destination ? FindMenuItemLocked(
            *destination, item, (flags & kMfByPosition) != 0) : nullptr;
        if (!entry) return FALSE;
        entry->state = (entry->state & ~kMfHighlighted) | (flags & kMfHighlighted);
    }
    if (GuestWindowManager* manager = CurrentGuestWindowManager())
        manager->InvalidateGuestRect(window, nullptr, FALSE, nullptr);
    return TRUE;
}

HMENU WINAPI Win32Bridge::Bridge::BridgeGetSubMenu(HMENU menu, int position)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    VirtualMenu* source = FindMenuLocked(menu);
    return source && position >= 0 && static_cast<size_t>(position) < source->items.size() ? source->items[position].subMenu : nullptr;
}

HMENU WINAPI Win32Bridge::Bridge::BridgeGetMenu(HWND window)
{
    std::lock_guard<std::mutex> guard(g_menuLock);
    const auto found = g_windowMenus.find(reinterpret_cast<ULONG_PTR>(window));
    return found == g_windowMenus.end() ? nullptr : found->second;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetMenu(HWND window, HMENU menu)
{
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const auto style = manager->GetGuestWindowLongPtr(window, GuestAbi::GwlStyle, &error);
    if (error || (style & WS_CHILD))
    {
        BridgeSetLastError(error ? error : ERROR_CHILD_WINDOW_MENU);
        return FALSE;
    }
    try
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        const bool alive = manager->IsGuestWindow(window) != FALSE;
        if (!alive || (menu && !FindMenuLocked(menu)))
        {
            BridgeSetLastError(alive ? ERROR_INVALID_MENU_HANDLE : ERROR_INVALID_WINDOW_HANDLE);
            return FALSE;
        }
        const auto key = reinterpret_cast<ULONG_PTR>(window);
        const auto found = g_windowMenus.find(key);
        const HMENU previous = found == g_windowMenus.end() ? nullptr : found->second;
        if (menu) g_windowMenus[key] = menu;
        else g_windowMenus.erase(key);
        const auto previousMenu = FindMenuObjectLocked(previous);
        if (previousMenu && previousMenu->handleDestroyed) RetireReleasedMenuLocked(previous);
    }
    catch (const std::bad_alloc&)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    manager->SetGuestWindowMenuBar(window, menu ? TRUE : FALSE, nullptr);
    return TRUE;
}

std::vector<Win32Bridge::Bridge::GuestMenuVisualItem>
Win32Bridge::Bridge::GetGuestMenuItems(HMENU menuHandle)
{
    std::vector<GuestMenuVisualItem> result;
    std::lock_guard<std::mutex> guard(g_menuLock);
    const VirtualMenu* menu = FindMenuObjectLocked(menuHandle);
    if (!menu)
    {
        return result;
    }
    result.reserve(menu->items.size());
    for (const auto& item : menu->items)
    {
        GuestMenuVisualItem visual;
        visual.identifier = item.identifier;
        visual.type = item.type;
        visual.state = item.state;
        visual.subMenu = item.subMenu;
        visual.checkedBitmap = item.checkedBitmap;
        visual.uncheckedBitmap = item.uncheckedBitmap;
        visual.itemBitmap = item.itemBitmap;
        visual.itemData = item.itemData;
        visual.text = item.text;
        result.push_back(std::move(visual));
    }
    return result;
}

std::vector<Win32Bridge::Bridge::GuestMenuVisualItem>
Win32Bridge::Bridge::GetGuestMenuBarItems(HWND window)
{
    HMENU menu = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        const auto found = g_windowMenus.find(reinterpret_cast<ULONG_PTR>(window));
        if (found == g_windowMenus.end())
        {
            return {};
        }
        menu = found->second;
    }
    return GetGuestMenuItems(menu);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeDrawMenuBar(HWND window)
{
    if (!BridgeIsWindow(window)) return FALSE;
    if (GuestWindowManager* manager = CurrentGuestWindowManager())
    {
        DWORD ignored = ERROR_SUCCESS;
        manager->SetGuestWindowMenuBar(window, BridgeGetMenu(window) ? TRUE : FALSE, &ignored);
        manager->InvalidateGuestRect(window, nullptr, TRUE, &ignored);
    }
    return TRUE;
}
HMENU WINAPI Win32Bridge::Bridge::BridgeLoadMenuW(HINSTANCE instance, LPCWSTR resource)
{
    const HMENU menu = LoadGuestMenuResource(instance, resource);
    BridgeSetLastError(menu ? ERROR_SUCCESS : ERROR_RESOURCE_NAME_NOT_FOUND);
    if (menu)
    {
        RuntimeDiagnostics::Record(L"MENU: loaded MENU resource into virtual menu model.");
    }
    else
    {
        RuntimeDiagnostics::Record(L"MENU: requested resource was unavailable or malformed.");
    }
    return menu;
}
UINT WINAPI Win32Bridge::Bridge::BridgeTrackPopupMenuEx(HMENU menu, UINT flags, int x, int y, HWND owner, const RECT* excludeRect)
{
    {
        std::lock_guard<std::mutex> guard(g_menuLock);
        if (!FindMenuLocked(menu))
        {
            BridgeSetLastError(ERROR_INVALID_MENU_HANDLE);
            return 0;
        }
    }
    GuestWindowManager* manager = CurrentGuestWindowManager();
    if (!manager)
    {
        BridgeSetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    DWORD error = ERROR_SUCCESS;
    const UINT result = manager->TrackGuestPopupMenu(menu, flags, x, y, owner, excludeRect, &error);
    BridgeSetLastError(error);
    return result;
}
HANDLE WINAPI Win32Bridge::Bridge::BridgeLoadAcceleratorsW(
    HINSTANCE instance, LPCWSTR resource)
{
    const BYTE* bytes = nullptr;
    size_t size = 0;
    if (!resource || !FindModuleResource(instance, 9 /* RT_ACCELERATOR */,
        resource, &bytes, &size) || !bytes || size == 0 ||
        size % sizeof(PeAcceleratorEntry) != 0)
    {
        BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
        return nullptr;
    }
    const size_t count = size / sizeof(PeAcceleratorEntry);
    if (count > 0xffffu)
    {
        BridgeSetLastError(ERROR_INVALID_DATA);
        return nullptr;
    }
    std::vector<GuestAccel> entries;
    try
    {
        entries.reserve(count);
        for (size_t index = 0; index < count; ++index)
        {
            PeAcceleratorEntry source{};
            memcpy(&source, bytes + index * sizeof(source), sizeof(source));
            GuestAccel converted{};
            converted.fVirt = static_cast<BYTE>(source.fVirt & 0x7fu);
            converted.key = source.key;
            converted.cmd = source.command;
            entries.push_back(converted);
        }
    }
    catch (...)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    HANDLE table = nullptr;
    try { table = StoreAcceleratorTable(std::move(entries)); }
    catch (...) { table = nullptr; }
    BridgeSetLastError(table ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY);
    return table;
}

HANDLE WINAPI Win32Bridge::Bridge::BridgeLoadAcceleratorsA(
    HINSTANCE instance, LPCSTR resource)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(resource, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadAcceleratorsW(instance, converted);
}

int WINAPI Win32Bridge::Bridge::BridgeTranslateAcceleratorW(
    HWND window, HANDLE accelerators, const GuestAbi::Message* message)
{
    constexpr BYTE FVirtKey = 0x01u;
    constexpr BYTE FShift = 0x04u;
    constexpr BYTE FControl = 0x08u;
    constexpr BYTE FAlt = 0x10u;
    constexpr UINT MenuDisabled = 0x0001u | 0x0002u;
    const auto table = FindAcceleratorTable(accelerators);
    if (!BridgeIsWindow(window) || !message || !table)
    {
        BridgeSetLastError(table ? ERROR_INVALID_PARAMETER : 1403u);
        return 0;
    }
    BYTE modifiers = 0;
    if (BridgeGetKeyState(VK_SHIFT) & 0x8000) modifiers |= FShift;
    if (BridgeGetKeyState(VK_CONTROL) & 0x8000) modifiers |= FControl;
    if (BridgeGetKeyState(VK_MENU) & 0x8000) modifiers |= FAlt;

    for (const GuestAccel& entry : table->entries)
    {
        bool matched = false;
        if (entry.fVirt & FVirtKey)
        {
            matched = (message->message == WM_KEYDOWN ||
                message->message == WM_SYSKEYDOWN) &&
                message->wParam == entry.key &&
                modifiers == (entry.fVirt & (FShift | FControl | FAlt));
        }
        else
        {
            matched = (message->message == WM_CHAR ||
                message->message == WM_SYSCHAR) &&
                message->wParam == entry.key &&
                (modifiers & FAlt) == (entry.fVirt & FAlt);
        }
        if (!matched) continue;

        bool systemCommand = false;
        bool menuCommand = false;
        UINT menuState = 0;
        HMENU menu = BridgeGetMenu(window);
        HMENU systemMenu = nullptr;
        {
            std::lock_guard<std::mutex> guard(g_menuLock);
            const auto system = g_systemMenus.find(reinterpret_cast<ULONG_PTR>(window));
            if (system != g_systemMenus.end()) systemMenu = system->second;
        }
        if (menu) BridgeSendMessageW(window, WM_INITMENU,
            reinterpret_cast<WPARAM>(menu), 0);
        else if (systemMenu) BridgeSendMessageW(window, WM_INITMENU,
            reinterpret_cast<WPARAM>(systemMenu), 0);
        {
            std::lock_guard<std::mutex> guard(g_menuLock);
            menuCommand = FindMenuCommandStateLocked(menu, entry.cmd, &menuState);
            if (!menuCommand && systemMenu)
                systemCommand = FindMenuCommandStateLocked(
                    systemMenu, entry.cmd, &menuState);
        }
        if (!menuCommand && !systemCommand && (entry.cmd & 0xf000u) == 0xf000u)
            systemCommand = true;
        if (BridgeIsWindowEnabled(window) && (menuState & MenuDisabled) == 0)
        {
            if (systemCommand)
                BridgeSendMessageW(window, WM_SYSCOMMAND, entry.cmd, 0x00010000L);
            else
                BridgeSendMessageW(window, WM_COMMAND,
                    MAKEWPARAM(entry.cmd, 1), 0);
        }
        BridgeSetLastError(ERROR_SUCCESS);
        return 1;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return 0;
}

int WINAPI Win32Bridge::Bridge::BridgeTranslateAcceleratorA(
    HWND window, HANDLE accelerators, const GuestAbi::Message* message)
{
    return BridgeTranslateAcceleratorW(window, accelerators, message);
}
UINT WINAPI Win32Bridge::Bridge::BridgeGetDialogBaseUnits()
{
    return static_cast<UINT>(GuestMetrics::TextWidth) |
        (static_cast<UINT>(GuestMetrics::TextHeight) << 16);
}

HWND WINAPI Win32Bridge::Bridge::BridgeChildWindowFromPointEx(HWND parent, POINT point, UINT flags)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->ChildGuestWindowFromPoint(parent, point, flags, &error);
    BridgeSetLastError(error);
    return result;
}
BOOL WINAPI Win32Bridge::Bridge::BridgeTrackPopupMenu(
    HMENU menu, UINT flags, int x, int y, int, HWND owner, const RECT*)
{
    return static_cast<BOOL>(BridgeTrackPopupMenuEx(menu, flags, x, y, owner, nullptr));
}
BOOL WINAPI Win32Bridge::Bridge::BridgeEndMenu()
{
    GuestWindowManager* manager = CurrentGuestWindowManager();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL result = manager->EndGuestMenu(&error);
    BridgeSetLastError(error);
    return result;
}

HWND WINAPI Win32Bridge::Bridge::BridgeWindowFromPoint(POINT point)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HWND result = manager->GuestWindowFromPoint(point, &error);
    BridgeSetLastError(error);
    return result;
}
UINT WINAPI Win32Bridge::Bridge::BridgeMapVirtualKeyW(UINT code, UINT mapType)
{
    return MouseInput().MapVirtualKey(code, mapType);
}
int WINAPI Win32Bridge::Bridge::BridgeMapWindowPoints(
    HWND from,
    HWND to,
    LPPOINT points,
    UINT count)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || (count != 0 && !points))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    POINT fromOrigin{};
    POINT toOrigin{};
    DWORD error = ERROR_SUCCESS;
    if (from && !manager->GetGuestClientOrigin(from, &fromOrigin, &error))
    {
        BridgeSetLastError(error);
        return 0;
    }
    if (to && !manager->GetGuestClientOrigin(to, &toOrigin, &error))
    {
        BridgeSetLastError(error);
        return 0;
    }

    const int deltaX = fromOrigin.x - toOrigin.x;
    const int deltaY = fromOrigin.y - toOrigin.y;
    for (UINT index = 0; index < count; ++index)
    {
        points[index].x += deltaX;
        points[index].y += deltaY;
    }

    BridgeSetLastError(ERROR_SUCCESS);
    return static_cast<int>(MAKELONG(LOWORD(deltaX), LOWORD(deltaY)));
}

BOOL WINAPI Win32Bridge::Bridge::BridgeClientToScreen(HWND window, LPPOINT point)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !point)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    POINT origin{};
    DWORD error = ERROR_SUCCESS;
    if (!manager->GetGuestClientOrigin(window, &origin, &error))
    {
        BridgeSetLastError(error);
        return FALSE;
    }
    point->x += origin.x;
    point->y += origin.y;
    BridgeSetLastError(error);
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetWindowPlacement(HWND window, void* placement)
{
    auto* result = static_cast<GuestAbi::WindowPlacement*>(placement);
    UINT length = 0;
    if (result && !CopyUser32Value(&result->length, &length))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
    if (length != sizeof(*result))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    GuestAbi::WindowPlacement value{};
    const BOOL copied = manager->GetGuestWindowPlacement(window, &value, &error);
    if (copied && !CopyUser32Value(&value, result))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
    BridgeSetLastError(error);
    return copied;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeSetWindowPlacement(HWND window, const void* placement)
{
    const auto* source = static_cast<const GuestAbi::WindowPlacement*>(placement);
    GuestAbi::WindowPlacement value{};
    if (source && !CopyUser32Value(source, &value))
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
    if (value.length != sizeof(value))
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    DWORD error = ERROR_SUCCESS;
    const BOOL applied = manager->SetGuestWindowPlacement(window, value, &error);
    BridgeSetLastError(error);
    return applied;
}

HBITMAP WINAPI Win32Bridge::Bridge::BridgeLoadBitmapW(HINSTANCE instance, LPCWSTR resource)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    MiniGdi::Surface image;
    if (!manager || !resource || !LoadBitmapResourcePixels(instance, resource, &image))
    {
        BridgeSetLastError(ERROR_RESOURCE_NAME_NOT_FOUND);
        return nullptr;
    }
    const MiniGdi::ObjectHandle bitmap = manager->Gdi().CreateBitmap(
        image.Width(), image.Height(), MiniGdi::Transparent);
    MiniGdi::Surface* target = manager->Gdi().GetBitmapSurface(bitmap);
    if (bitmap == MiniGdi::InvalidObject || !target)
    {
        BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    target->Pixels() = image.Pixels();
    RuntimeDiagnostics::Record(L"BITMAP: decoded a guest RT_BITMAP resource.");
    BridgeSetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HBITMAP>(static_cast<ULONG_PTR>(bitmap));
}
HBITMAP WINAPI Win32Bridge::Bridge::BridgeLoadBitmapA(HINSTANCE instance, LPCSTR resource)
{
    std::wstring storage;
    LPCWSTR converted = nullptr;
    if (!ConvertAnsiResourceName(resource, &storage, &converted))
    {
        BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return nullptr;
    }
    return BridgeLoadBitmapW(instance, converted);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetClassInfoExW(
    HINSTANCE instance, LPCWSTR className, GuestAbi::WndClassExW* result)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    if (!manager || !result) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD error = ERROR_SUCCESS;
    const BOOL found = manager->GetGuestClassInfo(instance, className, result, &error);
    BridgeSetLastError(error);
    return found;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetClassInfoW(
    HINSTANCE instance, LPCWSTR className, GuestAbi::WndClassW* result)
{
    if (!result) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestAbi::WndClassExW extended{};
    if (!BridgeGetClassInfoExW(instance, className, &extended)) return FALSE;
    result->style = extended.style;
    result->lpfnWndProc = extended.lpfnWndProc;
    result->cbClsExtra = extended.cbClsExtra;
    result->cbWndExtra = extended.cbWndExtra;
    result->hInstance = extended.hInstance;
    result->hIcon = extended.hIcon;
    result->hCursor = extended.hCursor;
    result->hbrBackground = extended.hbrBackground;
    result->lpszMenuName = extended.lpszMenuName;
    result->lpszClassName = extended.lpszClassName;
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetClassInfoExA(
    HINSTANCE instance, LPCSTR className, GuestAbi::WndClassExA* result)
{
    if (!result) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    std::wstring storage;
    LPCWSTR wideName = nullptr;
    if (!ConvertAnsiResourceName(className, &storage, &wideName))
    { BridgeSetLastError(ERROR_NO_UNICODE_TRANSLATION); return FALSE; }
    GuestAbi::WndClassExW wide{};
    if (!BridgeGetClassInfoExW(instance, wideName, &wide)) return FALSE;
    result->cbSize = sizeof(*result);
    result->style = wide.style;
    result->lpfnWndProc = wide.lpfnWndProc;
    result->cbClsExtra = wide.cbClsExtra;
    result->cbWndExtra = wide.cbWndExtra;
    result->hInstance = wide.hInstance;
    result->hIcon = wide.hIcon;
    result->hCursor = wide.hCursor;
    result->hbrBackground = wide.hbrBackground;
    result->lpszMenuName = PersistentAnsiClassString(wide.lpszMenuName);
    result->lpszClassName = reinterpret_cast<ULONG_PTR>(className) <= 0xffff
        ? className : PersistentAnsiClassString(wide.lpszClassName);
    result->hIconSm = wide.hIconSm;
    return TRUE;
}

BOOL WINAPI Win32Bridge::Bridge::BridgeGetClassInfoA(
    HINSTANCE instance, LPCSTR className, GuestAbi::WndClassA* result)
{
    if (!result) { BridgeSetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestAbi::WndClassExA extended{};
    if (!BridgeGetClassInfoExA(instance, className, &extended)) return FALSE;
    result->style = extended.style;
    result->lpfnWndProc = extended.lpfnWndProc;
    result->cbClsExtra = extended.cbClsExtra;
    result->cbWndExtra = extended.cbWndExtra;
    result->hInstance = extended.hInstance;
    result->hIcon = extended.hIcon;
    result->hCursor = extended.hCursor;
    result->hbrBackground = extended.hbrBackground;
    result->lpszMenuName = extended.lpszMenuName;
    result->lpszClassName = extended.lpszClassName;
    return TRUE;
}

ULONG_PTR WINAPI Win32Bridge::Bridge::BridgeGetClassLongPtrW(HWND window, int index)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const ULONG_PTR result = manager ? manager->GetGuestClassLongPtr(window, index, &error) : 0;
    BridgeSetLastError(error);
    return result;
}

ULONG_PTR WINAPI Win32Bridge::Bridge::BridgeSetClassLongPtrW(HWND window, int index, LONG_PTR value)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const ULONG_PTR result = manager ? manager->SetGuestClassLongPtr(window, index, value, &error) : 0;
    BridgeSetLastError(error);
    return result;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeGetClassLongW(HWND window, int index)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const DWORD result = manager ? static_cast<DWORD>(manager->GetGuestClassLong(window, index, &error)) : 0;
    BridgeSetLastError(error);
    return result;
}

DWORD WINAPI Win32Bridge::Bridge::BridgeSetClassLongW(HWND window, int index, LONG value)
{
    GuestWindowManager* manager = CurrentManagerOrFail();
    DWORD error = ERROR_SUCCESS;
    const DWORD result = manager ? static_cast<DWORD>(manager->SetGuestClassLong(window, index, value, &error)) : 0;
    BridgeSetLastError(error);
    return result;
}
namespace
{
LRESULT WINAPI BridgeDefWindowProcA(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

LRESULT CallGuestWindowProcedure(GuestAbi::WndProc procedure, HWND window, UINT message,
    WPARAM wParam, LPARAM lParam, bool inputUnicode, bool targetUnicode)
{
    if (!procedure)
    {
        BridgeSetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }

    if (IsRunawayGuestCallWindowProc(procedure, window, message))
    {
        RuntimeDiagnostics::Record(
            L"CALL WINDOW PROC: recursive chain was stopped for handle " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) +
            L", message " + std::to_wstring(message) +
            L", procedure " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(procedure)) + L".");
        const LRESULT result = (inputUnicode ? BridgeDefWindowProcW : BridgeDefWindowProcA)(
            window, message, wParam, lParam);
        BridgeSetLastError(ERROR_STACK_OVERFLOW);
        return result;
    }

    GuestCallWindowProcScope callScope(procedure, window, message);
    DWORD guestException = ERROR_SUCCESS;
    const LRESULT result = (inputUnicode && !targetUnicode
        ? InvokeGuestAnsiWindowProcedure : InvokeGuestSubclassProcedure)(
        procedure,
        window,
        message,
        wParam,
        lParam,
        &guestException);
    if (guestException != ERROR_SUCCESS)
    {
        RuntimeDiagnostics::Record(
            L"GUEST SUBCLASS EXCEPTION: code " +
            std::to_wstring(static_cast<unsigned long>(guestException)) +
            L", message " + std::to_wstring(message) +
            L", window " + std::to_wstring(reinterpret_cast<ULONG_PTR>(window)) + L".");
        BridgeSetLastError(ERROR_EXCEPTION_IN_SERVICE);
        return 0;
    }
    BridgeSetLastError(ERROR_SUCCESS);
    return result;
}
}

LRESULT WINAPI Win32Bridge::Bridge::BridgeCallWindowProcW(GuestAbi::WndProc procedure, HWND window,
    UINT message, WPARAM wParam, LPARAM lParam)
{
    bool targetUnicode = true;
    const auto target = DecodeGuestWindowProcedure(procedure, targetUnicode);
    return CallGuestWindowProcedure(target, window, message, wParam, lParam, true, targetUnicode);
}

INT_PTR WINAPI Win32Bridge::Bridge::BridgeDialogBoxParamW(HINSTANCE instance, LPCWSTR templateName, HWND parent, DLGPROC dialogProcedure, LPARAM initParameter)
{
    return ShowGuestDialogFromResource(instance, templateName, parent, dialogProcedure, initParameter);
}

#include "Bridge/User32CompatibilityShims.inl"

BOOL WINAPI Win32Bridge::Bridge::BridgeTrackMouseEvent(GuestAbi::TrackMouseEvent* event)
{
    GuestAbi::TrackMouseEvent request{};
    __try
    {
        if (!event || event->cbSize != sizeof(request))
        {
            BridgeSetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        request = *event;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        BridgeSetLastError(ERROR_NOACCESS);
        return FALSE;
    }
    const auto manager = CurrentManagerOrFail();
    if (!manager) return FALSE;
    const bool query = (request.dwFlags & GuestAbi::TrackQuery) != 0;
    DWORD error = ERROR_SUCCESS;
    if (!manager->TrackGuestMouseEvent(request, &error))
    {
        BridgeSetLastError(error);
        return FALSE;
    }
    if (query)
    {
        __try { *event = request; }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            BridgeSetLastError(ERROR_NOACCESS);
            return FALSE;
        }
    }
    return TRUE;
}

#include "Bridge/ClassicControlShims.inl"

LRESULT Win32Bridge::Bridge::DispatchGuestHook(
    int hookType, int code, WPARAM wParam, LPARAM lParam, DWORD targetThreadId)
{
    return InvokeGuestHookChain(hookType, code, wParam, lParam, targetThreadId);
}

BOOL Win32Bridge::Bridge::FilterGuestMessage(const GuestAbi::Message& message, int code) try
{
    const DWORD thread = BridgeGetCurrentThreadId();
    // The hook can inspect a mutable MSG. Changes do not rewrite the caller's
    // message or the one the dialog will dispatch if the hook declines it.
    GuestAbi::Message copy = message;
    if (DispatchGuestHook(WH_SYSMSGFILTER, code, 0, reinterpret_cast<LPARAM>(&copy), thread))
        return TRUE;
    copy = message;
    return DispatchGuestHook(WH_MSGFILTER, code, 0, reinterpret_cast<LPARAM>(&copy), thread) != 0;
}
catch (const std::bad_alloc&)
{
    BridgeSetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

static BOOL WINAPI BridgeCallMsgFilter(const GuestAbi::Message* message, int code)
{
    GuestAbi::Message copy{};
    if (!message || !CopyUser32Value(message, &copy)) return FALSE;
    return FilterGuestMessage(copy, code);
}

BOOL WINAPI Win32Bridge::Bridge::BridgeIsDialogMessageW(
    HWND dialog,
    const GuestAbi::Message* message)
{
    if (!message) return FALSE;
    GuestAbi::Message copy{};
    if (!CopyUser32Value(message, &copy)) return FALSE;
    MSG native{};
    native.hwnd = copy.hwnd;
    native.message = copy.message;
    native.wParam = copy.wParam;
    native.lParam = copy.lParam;
    native.time = copy.time;
    native.pt = copy.pt;
    return HandleGuestDialogMessage(dialog, &native);
}

bool Win32Bridge::Bridge::InvokeX86UserAdapter(LPCWSTR name, const DWORD* a, void* const* buffers, ULONG_PTR& result)
{
#define X86_USER(label, words, call, ...) \
    if (wcscmp(name, label) == 0) { result = static_cast<ULONG_PTR>(call); return true; }
#include "Bridge/X86/GeneratedScalarAdapters.inl"
#undef X86_USER
    return false;
}

ImportResolution Win32Bridge::Bridge::ResolveUser32Import(const ImportedSymbol& symbol)
{
    ImportResolution resolution = CompatibilityCatalog::Resolve(symbol);
    if (!symbol.importedByOrdinal &&
        _wcsicmp(symbol.library.c_str(), L"shcore.dll") == 0)
    {
        if (_wcsicmp(symbol.name.c_str(), L"setprocessdpiawareness") == 0)
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetProcessDpiAwareness);
        else if (_wcsicmp(symbol.name.c_str(), L"getprocessdpiawareness") == 0)
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetProcessDpiAwareness);
        else if (_wcsicmp(symbol.name.c_str(), L"getdpiformonitor") == 0)
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDpiForMonitor);
        else if (_wcsicmp(symbol.name.c_str(), L"getscalefactorformonitor") == 0)
            resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetScaleFactorForMonitor);
        if (resolution.targetAddress)
        {
            resolution.disposition = ImportDisposition::NeedsBridge;
            resolution.note = L"SHCORE DPI adapter backed by the guest monitor metrics.";
        }
        return resolution;
    }
    if (symbol.importedByOrdinal || !IsUserLibrary(symbol.library))
    {
        return resolution;
    }

    if (_wcsicmp(symbol.name.c_str(), L"registerclassexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterClassExW);
    else if (_wcsicmp(symbol.name.c_str(), L"registerclassexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterClassExA);
    else if (_wcsicmp(symbol.name.c_str(), L"registerclassw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterClassW);
    else if (_wcsicmp(symbol.name.c_str(), L"registerclassa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterClassA);
    else if (_wcsicmp(symbol.name.c_str(), L"createwindowexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateWindowExW);
    else if (_wcsicmp(symbol.name.c_str(), L"createwindowexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateWindowExA);
    else if (_wcsicmp(symbol.name.c_str(), L"loadcursorw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadCursorW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadcursora") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadCursorA);
    else if (_wcsicmp(symbol.name.c_str(), L"loadcursorfromfilew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadCursorFromFileW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadcursorfromfilea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadCursorFromFileA);
    else if (_wcsicmp(symbol.name.c_str(), L"loadiconw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadIconW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadicona") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadIconA);
    else if (_wcsicmp(symbol.name.c_str(), L"loadimagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadImageW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadimagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadImageA);
    else if (_wcsicmp(symbol.name.c_str(), L"createiconfromresourceex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateIconFromResourceEx);
    else if (_wcsicmp(symbol.name.c_str(), L"createiconfromresource") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateIconFromResource);
    else if (_wcsicmp(symbol.name.c_str(), L"copyimage") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyImage);
    else if (_wcsicmp(symbol.name.c_str(), L"copyicon") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyIcon);
    else if (_wcsicmp(symbol.name.c_str(), L"drawicon") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawIcon);
    else if (_wcsicmp(symbol.name.c_str(), L"drawiconex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawIconEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setcursor") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCursor);
    else if (_wcsicmp(symbol.name.c_str(), L"getcursor") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCursor);
    else if (_wcsicmp(symbol.name.c_str(), L"destroycursor") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyCursor);
    else if (_wcsicmp(symbol.name.c_str(), L"destroyicon") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyIcon);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemmetrics") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemMetrics);
    else if (_wcsicmp(symbol.name.c_str(), L"getdpiforwindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDpiForWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"getdpiforsystem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDpiForSystem);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemmetricsfordpi") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemMetricsForDpi);
    else if (_wcsicmp(symbol.name.c_str(), L"adjustwindowrectexfordpi") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAdjustWindowRectExForDpi);
    else if (_wcsicmp(symbol.name.c_str(), L"setthreaddpiawarenesscontext") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetThreadDpiAwarenessContext);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowdpiawarenesscontext") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowDpiAwarenessContext);
    else if (_wcsicmp(symbol.name.c_str(), L"aredpiawarenesscontextsequal") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAreDpiAwarenessContextsEqual);
    else if (_wcsicmp(symbol.name.c_str(), L"getsyscolor") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSysColor);
    else if (_wcsicmp(symbol.name.c_str(), L"getsyscolorbrush") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSysColorBrush);
    else if (_wcsicmp(symbol.name.c_str(), L"adjustwindowrect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAdjustWindowRect);
    else if (_wcsicmp(symbol.name.c_str(), L"adjustwindowrectex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAdjustWindowRectEx);
    if (_wcsicmp(symbol.name.c_str(), L"destroywindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"showwindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShowWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"showwindowasync") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShowWindowAsync);
    else if (_wcsicmp(symbol.name.c_str(), L"showownedpopups") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShowOwnedPopups);
    else if (_wcsicmp(symbol.name.c_str(), L"closewindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"openicon") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenIcon);
    else if (_wcsicmp(symbol.name.c_str(), L"exitwindowsex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExitWindowsEx);
    else if (_wcsicmp(symbol.name.c_str(), L"getclientrect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClientRect);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowrect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowRect);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowtextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowTextW);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowtexta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowTextA);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowtextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowTextW);
    else if (_wcsicmp(symbol.name.c_str(), L"internalgetwindowtext") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInternalGetWindowText);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowtextlengthw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowTextLengthW);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowtextlengtha") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowTextLengthA);
    // Break the resolver into independent chains to keep C++/CX below its
    // nested-block compiler limit. Export names are mutually exclusive.
    if (_wcsicmp(symbol.name.c_str(), L"getdlgitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDlgItem);
    else if (_wcsicmp(symbol.name.c_str(), L"getnextdlggroupitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetNextDlgGroupItem);
    else if (_wcsicmp(symbol.name.c_str(), L"getnextdlgtabitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetNextDlgTabItem);
    else if (_wcsicmp(symbol.name.c_str(), L"getdlgctrlid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDlgCtrlID);
    else if (_wcsicmp(symbol.name.c_str(), L"setdlgitemtextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDlgItemTextW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdlgitemtextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDlgItemTextW);
    else if (_wcsicmp(symbol.name.c_str(), L"senddlgitemmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendDlgItemMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"senddlgitemmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendDlgItemMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"iswindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"iswindowvisible") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsWindowVisible);
    else if (_wcsicmp(symbol.name.c_str(), L"iswindowenabled") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsWindowEnabled);
    else if (_wcsicmp(symbol.name.c_str(), L"iszoomed") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsZoomed);
    else if (_wcsicmp(symbol.name.c_str(), L"enablewindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnableWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"setfocus") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetFocus);
    else if (_wcsicmp(symbol.name.c_str(), L"getfocus") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetFocus);
    else if (_wcsicmp(symbol.name.c_str(), L"setcapture") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCapture);
    else if (_wcsicmp(symbol.name.c_str(), L"releasecapture") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseCapture);
    else if (_wcsicmp(symbol.name.c_str(), L"getcapture") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCapture);
    if (_wcsicmp(symbol.name.c_str(), L"getparent") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetParent);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowlongw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowLongW);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowlonga") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowLongA);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowlongw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowLongW);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowlonga") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowLongA);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowlongptrw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowLongPtrW);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowlongptra") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowLongPtrA);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowlongptrw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowLongPtrW);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowlongptra") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowLongPtrA);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowpos") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowPos);
    else if (_wcsicmp(symbol.name.c_str(), L"settimer") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetTimer);
    else if (_wcsicmp(symbol.name.c_str(), L"setcoalescabletimer") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCoalescableTimer);
    else if (_wcsicmp(symbol.name.c_str(), L"killtimer") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeKillTimer);
    else if (_wcsicmp(symbol.name.c_str(), L"defwindowprocw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDefWindowProcW);
    else if (_wcsicmp(symbol.name.c_str(), L"defwindowproca") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDefWindowProcA);
    else if (_wcsicmp(symbol.name.c_str(), L"postmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePostMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"postmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePostMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"postthreadmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePostThreadMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"postthreadmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePostThreadMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"sendmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"sendmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"sendmessagetimeoutw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendMessageTimeoutW);
    else if (_wcsicmp(symbol.name.c_str(), L"sendmessagetimeouta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendMessageTimeoutA);
    else if (_wcsicmp(symbol.name.c_str(), L"sendnotifymessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendNotifyMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"sendnotifymessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendNotifyMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"sendmessagecallbackw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendMessageCallbackW);
    else if (_wcsicmp(symbol.name.c_str(), L"sendmessagecallbacka") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSendMessageCallbackA);
    else if (_wcsicmp(symbol.name.c_str(), L"insendmessage") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInSendMessage);
    else if (_wcsicmp(symbol.name.c_str(), L"insendmessageex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInSendMessageEx);
    else if (_wcsicmp(symbol.name.c_str(), L"postquitmessage") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePostQuitMessage);
    if (_wcsicmp(symbol.name.c_str(), L"getmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"getmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"peekmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePeekMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"peekmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePeekMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"waitmessage") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWaitMessage);
    else if (_wcsicmp(symbol.name.c_str(), L"msgwaitformultipleobjectsex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMsgWaitForMultipleObjectsEx);
    else if (_wcsicmp(symbol.name.c_str(), L"msgwaitformultipleobjects") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMsgWaitForMultipleObjects);
    else if (_wcsicmp(symbol.name.c_str(), L"translatemessage") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTranslateMessage);
    else if (_wcsicmp(symbol.name.c_str(), L"dispatchmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDispatchMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"dispatchmessagea") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDispatchMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"invalidaterect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInvalidateRect);
    else if (_wcsicmp(symbol.name.c_str(), L"updatewindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUpdateWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"beginpaint") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBeginPaint);
    else if (_wcsicmp(symbol.name.c_str(), L"endpaint") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndPaint);
    if (_wcsicmp(symbol.name.c_str(), L"getdc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDC);
    else if (_wcsicmp(symbol.name.c_str(), L"releasedc") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeReleaseDC);
    else if (_wcsicmp(symbol.name.c_str(), L"fillrect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFillRect);
    else if (_wcsicmp(symbol.name.c_str(), L"drawtextw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawTextW);
    else if (_wcsicmp(symbol.name.c_str(), L"drawtexta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawTextA);
    else if (_wcsicmp(symbol.name.c_str(), L"loadstringw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadStringW);
    else if (_wcsicmp(symbol.name.c_str(), L"screentoclient") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeScreenToClient);
    else if (_wcsicmp(symbol.name.c_str(), L"mapwindowpoints") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMapWindowPoints);
    else if (_wcsicmp(symbol.name.c_str(), L"movewindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMoveWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"charupperw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCharUpperW);
    else if (_wcsicmp(symbol.name.c_str(), L"charprevexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCharPrevExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getkeystate") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetKeyState);
    else if (_wcsicmp(symbol.name.c_str(), L"setdlgitemtexta") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDlgItemTextA);
    if (_wcsicmp(symbol.name.c_str(), L"mapdialogrect") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMapDialogRect);
    else if (_wcsicmp(symbol.name.c_str(), L"checkdlgbutton") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCheckDlgButton);
    else if (_wcsicmp(symbol.name.c_str(), L"isdlgbuttonchecked") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsDlgButtonChecked);
    else if (_wcsicmp(symbol.name.c_str(), L"checkradiobutton") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCheckRadioButton);
    else if (_wcsicmp(symbol.name.c_str(), L"enddialog") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndDialog);
    else if (_wcsicmp(symbol.name.c_str(), L"systemparametersinfow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSystemParametersInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"monitorfromwindow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMonitorFromWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"getmonitorinfoa") == 0 || _wcsicmp(symbol.name.c_str(), L"getmonitorinfow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMonitorInfoA);
    if (_wcsicmp(symbol.name.c_str(), L"openclipboard") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOpenClipboard);
    else if (_wcsicmp(symbol.name.c_str(), L"closeclipboard") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCloseClipboard);
    else if (_wcsicmp(symbol.name.c_str(), L"emptyclipboard") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEmptyClipboard);
    else if (_wcsicmp(symbol.name.c_str(), L"setclipboarddata") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetClipboardData);
    else if (_wcsicmp(symbol.name.c_str(), L"registerclipboardformatw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterClipboardFormatW);
    else if (_wcsicmp(symbol.name.c_str(), L"createmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"createpopupmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreatePopupMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"destroymenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"appendmenuw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAppendMenuW);
    if (_wcsicmp(symbol.name.c_str(), L"insertmenuitemw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInsertMenuItemW);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenuitemcount") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuItemCount);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenuiteminfow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuItemInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"setmenuiteminfow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetMenuItemInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"enablemenuitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnableMenuItem);
    else if (_wcsicmp(symbol.name.c_str(), L"checkmenuitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCheckMenuItem);
    else if (_wcsicmp(symbol.name.c_str(), L"checkmenuradioitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCheckMenuRadioItem);
    else if (_wcsicmp(symbol.name.c_str(), L"removemenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemoveMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"deletemenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeleteMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenuitemid") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuItemID);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenustate") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuState);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenustringw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuStringW);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenustringa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuStringA);
    else if (_wcsicmp(symbol.name.c_str(), L"setmenudefaultitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetMenuDefaultItem);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenudefaultitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuDefaultItem);
    else if (_wcsicmp(symbol.name.c_str(), L"ismenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"hilitemenuitem") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHiliteMenuItem);
    else if (_wcsicmp(symbol.name.c_str(), L"getsubmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSubMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"setmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"drawmenubar") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawMenuBar);
    else if (_wcsicmp(symbol.name.c_str(), L"loadmenuw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadMenuW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadmenua") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadMenuA);
    else if (_wcsicmp(symbol.name.c_str(), L"trackpopupmenuex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTrackPopupMenuEx);
    else if (_wcsicmp(symbol.name.c_str(), L"trackpopupmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTrackPopupMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"endmenu") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndMenu);
    if (_wcsicmp(symbol.name.c_str(), L"loadacceleratorsw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadAcceleratorsW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadacceleratorsa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadAcceleratorsA);
    else if (_wcsicmp(symbol.name.c_str(), L"translateacceleratorw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTranslateAcceleratorW);
    else if (_wcsicmp(symbol.name.c_str(), L"translateacceleratora") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTranslateAcceleratorA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdialogbaseunits") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDialogBaseUnits);
    else if (_wcsicmp(symbol.name.c_str(), L"childwindowfrompointex") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeChildWindowFromPointEx);
    else if (_wcsicmp(symbol.name.c_str(), L"windowfrompoint") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWindowFromPoint);
    else if (_wcsicmp(symbol.name.c_str(), L"getkeynametextw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetKeyNameTextW);
    else if (_wcsicmp(symbol.name.c_str(), L"mapvirtualkeyw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMapVirtualKeyW);
    else if (_wcsicmp(symbol.name.c_str(), L"clienttoscreen") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeClientToScreen);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowplacement") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowPlacement);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowplacement") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowPlacement);
    else if (_wcsicmp(symbol.name.c_str(), L"loadbitmapw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadBitmapW);
    else if (_wcsicmp(symbol.name.c_str(), L"loadbitmapa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadBitmapA);
    if (_wcsicmp(symbol.name.c_str(), L"getclassinfow") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassInfoW);
    else if (_wcsicmp(symbol.name.c_str(), L"getclassinfoa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassInfoA);
    else if (_wcsicmp(symbol.name.c_str(), L"getclassinfoexw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassInfoExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getclassinfoexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassInfoExA);
    else if (_wcsicmp(symbol.name.c_str(), L"getclasslongptrw") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"getclasslongptra") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassLongPtrW);
    else if (_wcsicmp(symbol.name.c_str(), L"setclasslongptrw") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"setclasslongptra") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetClassLongPtrW);
    else if (_wcsicmp(symbol.name.c_str(), L"getclasslongw") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"getclasslonga") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassLongW);
    else if (_wcsicmp(symbol.name.c_str(), L"setclasslongw") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"setclasslonga") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetClassLongW);
    else if (_wcsicmp(symbol.name.c_str(), L"callwindowprocw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCallWindowProcW);
    else if (_wcsicmp(symbol.name.c_str(), L"callwindowproca") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCallWindowProcA);
    else if (_wcsicmp(symbol.name.c_str(), L"dialogboxparamw") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDialogBoxParamW);
    else if (_wcsicmp(symbol.name.c_str(), L"dialogboxparama") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDialogBoxParamA);
    else if (_wcsicmp(symbol.name.c_str(), L"isdialogmessagew") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsDialogMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"isdialogmessagea") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"isdialogmessage") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsDialogMessageA);

    if (_wcsicmp(symbol.name.c_str(), L"winhelpw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWinHelpW);
    else if (_wcsicmp(symbol.name.c_str(), L"childwindowfrompoint") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeChildWindowFromPoint);
    else if (_wcsicmp(symbol.name.c_str(), L"getsystemmenu") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetSystemMenu);
    else if (_wcsicmp(symbol.name.c_str(), L"registerwindowmessagew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterWindowMessageW);
    else if (_wcsicmp(symbol.name.c_str(), L"registerwindowmessagea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterWindowMessageA);
    else if (_wcsicmp(symbol.name.c_str(), L"setscrollpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetScrollPos);
    else if (_wcsicmp(symbol.name.c_str(), L"createdialogparamw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDialogParamW);
    else if (_wcsicmp(symbol.name.c_str(), L"createdialogparama") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDialogParamA);
    else if (_wcsicmp(symbol.name.c_str(), L"drawtextexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawTextExW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdesktopwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDesktopWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"getancestor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetAncestor);
    else if (_wcsicmp(symbol.name.c_str(), L"findwindoww") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindWindowW);
    else if (_wcsicmp(symbol.name.c_str(), L"findwindowa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindWindowA);
    else if (_wcsicmp(symbol.name.c_str(), L"iswindowunicode") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsWindowUnicode);
    else if (_wcsicmp(symbol.name.c_str(), L"setforegroundwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetForegroundWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"setwineventhook") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWinEventHook);
    else if (_wcsicmp(symbol.name.c_str(), L"unhookwinevent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnhookWinEvent);
    else if (_wcsicmp(symbol.name.c_str(), L"charnextw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCharNextW);
    else if (_wcsicmp(symbol.name.c_str(), L"getkeyboardlayout") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetKeyboardLayout);
    else if (_wcsicmp(symbol.name.c_str(), L"getforegroundwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetForegroundWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"messagebeep") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMessageBeep);
    else if (_wcsicmp(symbol.name.c_str(), L"isiconic") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsIconic);
    else if (_wcsicmp(symbol.name.c_str(), L"setactivewindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetActiveWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"equalrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEqualRect);
    else if (_wcsicmp(symbol.name.c_str(), L"setrectempty") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetRectEmpty);
    else if (_wcsicmp(symbol.name.c_str(), L"setrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetRect);
    else if (_wcsicmp(symbol.name.c_str(), L"copyrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyRect);
    else if (_wcsicmp(symbol.name.c_str(), L"isrectempty") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsRectEmpty);
    else if (_wcsicmp(symbol.name.c_str(), L"unionrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnionRect);
    else if (_wcsicmp(symbol.name.c_str(), L"subtractrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSubtractRect);
    else if (_wcsicmp(symbol.name.c_str(), L"inflaterect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInflateRect);
    else if (_wcsicmp(symbol.name.c_str(), L"offsetrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeOffsetRect);
    else if (_wcsicmp(symbol.name.c_str(), L"ptinrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgePtInRect);
    else if (_wcsicmp(symbol.name.c_str(), L"intersectrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIntersectRect);
    else if (_wcsicmp(symbol.name.c_str(), L"charlowerw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCharLowerW);
    else if (_wcsicmp(symbol.name.c_str(), L"ischaralphaw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsCharAlphaW);
    else if (_wcsicmp(symbol.name.c_str(), L"ischaralphanumericw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsCharAlphaNumericW);
    else if (_wcsicmp(symbol.name.c_str(), L"ischarlowerw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsCharLowerW);
    else if (_wcsicmp(symbol.name.c_str(), L"getdoubleclicktime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDoubleClickTime);
    else if (_wcsicmp(symbol.name.c_str(), L"setdoubleclicktime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDoubleClickTime);
    else if (_wcsicmp(symbol.name.c_str(), L"registerhotkey") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterHotKey);
    else if (_wcsicmp(symbol.name.c_str(), L"unregisterhotkey") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnregisterHotKey);
    else if (_wcsicmp(symbol.name.c_str(), L"getcaretblinktime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCaretBlinkTime);
    else if (_wcsicmp(symbol.name.c_str(), L"setcaretblinktime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCaretBlinkTime);
    else if (_wcsicmp(symbol.name.c_str(), L"getcaretpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetCaretPos);
    else if (_wcsicmp(symbol.name.c_str(), L"getguithreadinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetGUIThreadInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowcontexthelpid") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowContextHelpId);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowcontexthelpid") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowContextHelpId);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowtexta") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowTextA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdlgitemtexta") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDlgItemTextA);
    else if (_wcsicmp(symbol.name.c_str(), L"getdlgitemint") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDlgItemInt);
    else if (_wcsicmp(symbol.name.c_str(), L"setdlgitemint") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetDlgItemInt);
    else if (_wcsicmp(symbol.name.c_str(), L"loadstringa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLoadStringA);
    else if (_wcsicmp(symbol.name.c_str(), L"messageboxa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMessageBoxA);
    else if (_wcsicmp(symbol.name.c_str(), L"appendmenua") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAppendMenuA);
    else if (_wcsicmp(symbol.name.c_str(), L"wsprintfw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeWsPrintfW);
    else if (_wcsicmp(symbol.name.c_str(), L"getclassnamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getclassnamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClassNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"findwindowexw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindWindowExW);
    else if (_wcsicmp(symbol.name.c_str(), L"findwindowexa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFindWindowExA);
    else if (_wcsicmp(symbol.name.c_str(), L"ischild") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsChild);
    else if (_wcsicmp(symbol.name.c_str(), L"setparent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetParent);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"enumchildwindows") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumChildWindows);
    else if (_wcsicmp(symbol.name.c_str(), L"enumwindows") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumWindows);
    else if (_wcsicmp(symbol.name.c_str(), L"enumthreadwindows") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumThreadWindows);
    else if (_wcsicmp(symbol.name.c_str(), L"gettopwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetTopWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getactivewindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetActiveWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"getlastactivepopup") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetLastActivePopup);
    else if (_wcsicmp(symbol.name.c_str(), L"bringwindowtotop") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBringWindowToTop);
    if (_wcsicmp(symbol.name.c_str(), L"getwindowthreadprocessid") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowThreadProcessId);
    else if (_wcsicmp(symbol.name.c_str(), L"setpropw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPropW);
    else if (_wcsicmp(symbol.name.c_str(), L"setpropa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetPropA);
    else if (_wcsicmp(symbol.name.c_str(), L"getpropw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPropW);
    else if (_wcsicmp(symbol.name.c_str(), L"getpropa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPropA);
    else if (_wcsicmp(symbol.name.c_str(), L"removepropw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemovePropW);
    else if (_wcsicmp(symbol.name.c_str(), L"removepropa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemovePropA);
    else if (_wcsicmp(symbol.name.c_str(), L"createcaret") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateCaret);
    else if (_wcsicmp(symbol.name.c_str(), L"destroycaret") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyCaret);
    else if (_wcsicmp(symbol.name.c_str(), L"setcaretpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetCaretPos);
    else if (_wcsicmp(symbol.name.c_str(), L"showcaret") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShowCaret);
    else if (_wcsicmp(symbol.name.c_str(), L"hidecaret") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeHideCaret);
    else if (_wcsicmp(symbol.name.c_str(), L"showcursor") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShowCursor);
    else if (_wcsicmp(symbol.name.c_str(), L"getkeyboardstate") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetKeyboardState);
    else if (_wcsicmp(symbol.name.c_str(), L"getmessagetime") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMessageTime);
    else if (_wcsicmp(symbol.name.c_str(), L"getmessagepos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMessagePos);
    else if (_wcsicmp(symbol.name.c_str(), L"getmessageextrainfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMessageExtraInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"setmessageextrainfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetMessageExtraInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getqueuestatus") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetQueueStatus);
    else if (_wcsicmp(symbol.name.c_str(), L"getinputstate") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetInputState);
    else if (_wcsicmp(symbol.name.c_str(), L"getclipboarddata") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipboardData);
    else if (_wcsicmp(symbol.name.c_str(), L"registerclipboardformata") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRegisterClipboardFormatA);
    else if (_wcsicmp(symbol.name.c_str(), L"isclipboardformatavailable") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeIsClipboardFormatAvailable);
    else if (_wcsicmp(symbol.name.c_str(), L"countclipboardformats") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCountClipboardFormats);
    else if (_wcsicmp(symbol.name.c_str(), L"enumclipboardformats") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumClipboardFormats);
    else if (_wcsicmp(symbol.name.c_str(), L"getclipboardsequencenumber") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipboardSequenceNumber);
    else if (_wcsicmp(symbol.name.c_str(), L"getclipboardowner") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipboardOwner);
    else if (_wcsicmp(symbol.name.c_str(), L"getopenclipboardwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetOpenClipboardWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"getpriorityclipboardformat") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetPriorityClipboardFormat);
    else if (_wcsicmp(symbol.name.c_str(), L"getclipboardformatnamew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipboardFormatNameW);
    else if (_wcsicmp(symbol.name.c_str(), L"getclipboardformatnamea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetClipboardFormatNameA);
    else if (_wcsicmp(symbol.name.c_str(), L"addclipboardformatlistener") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeAddClipboardFormatListener);
    else if (_wcsicmp(symbol.name.c_str(), L"removeclipboardformatlistener") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRemoveClipboardFormatListener);
    else if (_wcsicmp(symbol.name.c_str(), L"setclipboardviewer") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetClipboardViewer);
    else if (_wcsicmp(symbol.name.c_str(), L"changeclipboardchain") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeChangeClipboardChain);
    else if (_wcsicmp(symbol.name.c_str(), L"monitorfrompoint") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMonitorFromPoint);
    else if (_wcsicmp(symbol.name.c_str(), L"monitorfromrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMonitorFromRect);
    else if (_wcsicmp(symbol.name.c_str(), L"enumdisplaymonitors") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnumDisplayMonitors);
    else if (_wcsicmp(symbol.name.c_str(), L"systemparametersinfoa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSystemParametersInfoA);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowdc") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowDC);
    else if (_wcsicmp(symbol.name.c_str(), L"getdcex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetDCEx);
    else if (_wcsicmp(symbol.name.c_str(), L"validaterect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeValidateRect);
    else if (_wcsicmp(symbol.name.c_str(), L"invalidatergn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInvalidateRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"validatergn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeValidateRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"getupdaterect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetUpdateRect);
    else if (_wcsicmp(symbol.name.c_str(), L"redrawwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeRedrawWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"trackmouseevent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeTrackMouseEvent);
    else if (_wcsicmp(symbol.name.c_str(), L"notifywinevent") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeNotifyWinEvent);
    else if (_wcsicmp(symbol.name.c_str(), L"begindeferwindowpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeBeginDeferWindowPos);
    else if (_wcsicmp(symbol.name.c_str(), L"deferwindowpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDeferWindowPos);
    else if (_wcsicmp(symbol.name.c_str(), L"enddeferwindowpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEndDeferWindowPos);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowshookexw") == 0 ||
        _wcsicmp(symbol.name.c_str(), L"setwindowshookexa") == 0)
        resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowsHookExW);
    else if (_wcsicmp(symbol.name.c_str(), L"unhookwindowshookex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnhookWindowsHookEx);
    else if (_wcsicmp(symbol.name.c_str(), L"callnexthookex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCallNextHookEx);
    else if (_wcsicmp(symbol.name.c_str(), L"callmsgfilterw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCallMsgFilter);
    else if (_wcsicmp(symbol.name.c_str(), L"callmsgfiltera") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCallMsgFilter);
    else if (_wcsicmp(symbol.name.c_str(), L"setscrollinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetScrollInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getscrollinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetScrollInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getscrollpos") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetScrollPos);
    else if (_wcsicmp(symbol.name.c_str(), L"getscrollrange") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetScrollRange);
    else if (_wcsicmp(symbol.name.c_str(), L"setscrollrange") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetScrollRange);
    else if (_wcsicmp(symbol.name.c_str(), L"enablescrollbar") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeEnableScrollBar);
    else if (_wcsicmp(symbol.name.c_str(), L"showscrollbar") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeShowScrollBar);
    else if (_wcsicmp(symbol.name.c_str(), L"scrollwindow") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeScrollWindow);
    else if (_wcsicmp(symbol.name.c_str(), L"scrollwindowex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeScrollWindowEx);
    else if (_wcsicmp(symbol.name.c_str(), L"setlayeredwindowattributes") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetLayeredWindowAttributes);
    else if (_wcsicmp(symbol.name.c_str(), L"lockwindowupdate") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeLockWindowUpdate);
    else if (_wcsicmp(symbol.name.c_str(), L"flashwindowex") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFlashWindowEx);
    else if (_wcsicmp(symbol.name.c_str(), L"insertmenuw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInsertMenuW);
    else if (_wcsicmp(symbol.name.c_str(), L"insertmenua") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeInsertMenuA);
    else if (_wcsicmp(symbol.name.c_str(), L"modifymenuw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModifyMenuW);
    else if (_wcsicmp(symbol.name.c_str(), L"modifymenua") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeModifyMenuA);
    else if (_wcsicmp(symbol.name.c_str(), L"setmenuitembitmaps") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetMenuItemBitmaps);
    else if (_wcsicmp(symbol.name.c_str(), L"framerect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeFrameRect);
    else if (_wcsicmp(symbol.name.c_str(), L"drawfocusrect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawFocusRect);
    else if (_wcsicmp(symbol.name.c_str(), L"drawedge") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawEdge);
    else if (_wcsicmp(symbol.name.c_str(), L"drawframecontrol") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDrawFrameControl);
    else if (_wcsicmp(symbol.name.c_str(), L"toascii") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeToAscii);
    else if (_wcsicmp(symbol.name.c_str(), L"dialogboxindirectparamw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDialogBoxIndirectParamW);
    else if (_wcsicmp(symbol.name.c_str(), L"dialogboxindirectparama") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDialogBoxIndirectParamA);
    else if (_wcsicmp(symbol.name.c_str(), L"createdialogindirectparamw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDialogIndirectParamW);
    else if (_wcsicmp(symbol.name.c_str(), L"createdialogindirectparama") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateDialogIndirectParamA);
    else if (_wcsicmp(symbol.name.c_str(), L"createacceleratortablew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateAcceleratorTableW);
    else if (_wcsicmp(symbol.name.c_str(), L"createacceleratortablea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateAcceleratorTableA);
    else if (_wcsicmp(symbol.name.c_str(), L"destroyacceleratortable") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeDestroyAcceleratorTable);
    else if (_wcsicmp(symbol.name.c_str(), L"copyacceleratortablew") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyAcceleratorTableW);
    else if (_wcsicmp(symbol.name.c_str(), L"copyacceleratortablea") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCopyAcceleratorTableA);
    else if (_wcsicmp(symbol.name.c_str(), L"getcomboboxinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetComboBoxInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getmenubarinfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetMenuBarInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"getwindowrgnbox") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetWindowRgnBox);
    else if (_wcsicmp(symbol.name.c_str(), L"setwindowrgn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSetWindowRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"getupdatergn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetUpdateRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"excludeupdatergn") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeExcludeUpdateRgn);
    else if (_wcsicmp(symbol.name.c_str(), L"mouse_event") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeMouseEvent);
    else if (_wcsicmp(symbol.name.c_str(), L"createiconindirect") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeCreateIconIndirect);
    else if (_wcsicmp(symbol.name.c_str(), L"geticoninfo") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeGetIconInfo);
    else if (_wcsicmp(symbol.name.c_str(), L"unregisterclassw") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnregisterClassW);
    else if (_wcsicmp(symbol.name.c_str(), L"unregisterclassa") == 0) resolution.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeUnregisterClassA);

    if (resolution.targetAddress != 0)
    {
        resolution.disposition = ImportDisposition::NeedsBridge;
        if (_wcsicmp(symbol.name.c_str(), L"settimer") == 0 ||
            _wcsicmp(symbol.name.c_str(), L"killtimer") == 0)
        {
            resolution.note = L"USER32 timer adapter: bounded UWP timers post coalesced WM_TIMER; TIMERPROC callbacks are not invoked.";
        }
        else
        {
            resolution.note = L"USER32 adapter: guest windows, queued messages, painting, and virtual device contexts.";
        }
    }
    return resolution;
}
