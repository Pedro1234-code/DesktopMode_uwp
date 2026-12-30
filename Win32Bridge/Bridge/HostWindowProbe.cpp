#include "HostWindowProbe.h"
#include "HostControls.h"
#include "GuestWin32Abi.h"
#include "RuntimeDiagnostics.h"

#include <fileapifromapp.h>
#include <libloaderapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <type_traits>

#if defined(_M_X64)
namespace
{
    namespace Abi = Win32Bridge::Bridge::GuestAbi;
    namespace HostControls = Win32Bridge::Bridge::HostControls;
    using Win32Bridge::Bridge::RuntimeDiagnostics;

    constexpr DWORD OverlappedWindow = 0x00cf0000;
    constexpr DWORD ClipChildren = 0x02000000;
    constexpr DWORD Visible = 0x10000000;
    constexpr UINT ShowWithoutActivation = 4;
    constexpr UINT ResizeOnly = 0x0002 | 0x0004 | 0x0010; // NOMOVE | NOZORDER | NOACTIVATE
    constexpr UINT ButtonClick = 0x00f5;
    constexpr UINT PrintWindowMessage = 0x0317;
    constexpr UINT PrintClientMessage = 0x0318;
    constexpr LPARAM PrintClientAndChildren = 0x0004 | 0x0010;
    constexpr WORD ButtonId = 101;
    constexpr ULONGLONG InteractionMs = 5000;
    constexpr ULONGLONG CloseTimeoutMs = 2000;

    // Log before entering the host as well as after returning. If a call never
    // returns, the last checkpoint is still available from LocalState.
    class Report final
    {
        HANDLE file = INVALID_HANDLE_VALUE;
        DWORD fileError = ERROR_SUCCESS;
        ULONGLONG start = ::GetTickCount64();
        wchar_t firstFailure[192]{};

    public:
        explicit Report(const std::wstring& path)
        {
            if (!RuntimeDiagnostics::Enabled()) return;
            file = ::CreateFile2FromAppW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                CREATE_ALWAYS, nullptr);
            if (file == INVALID_HANDLE_VALUE) fileError = ::GetLastError();
            else Write(L"\xfeff");
        }

        ~Report()
        {
            if (file != INVALID_HANDLE_VALUE) ::CloseHandle(file);
        }

        void Write(const wchar_t* text) noexcept
        {
            if (file == INVALID_HANDLE_VALUE || fileError || !RuntimeDiagnostics::Enabled()) return;
            const auto bytes = static_cast<DWORD>(wcslen(text) * sizeof(wchar_t));
            DWORD written = 0;
            if (!::WriteFile(file, text, bytes, &written, nullptr) || !::FlushFileBuffers(file))
                fileError = ::GetLastError();
            else if (written != bytes)
                fileError = ERROR_WRITE_FAULT;
        }

        template<typename... Args>
        void Log(const wchar_t* format, Args... args) noexcept
        {
            const DWORD saved = ::GetLastError();
            wchar_t message[512]{}, line[560]{};
            _snwprintf_s(message, _countof(message), _TRUNCATE, format, args...);
            _snwprintf_s(line, _countof(line), _TRUNCATE, L"[%llums] %ls\r\n",
                ::GetTickCount64() - start, message);
            Write(line);
            ::SetLastError(saved);
        }

        void Begin(const wchar_t* stage) noexcept
        {
            Log(L"BEGIN %ls", stage);
            ::SetLastError(ERROR_SUCCESS);
        }

        bool Fail(const wchar_t* stage, DWORD error = ERROR_SUCCESS) noexcept
        {
            wchar_t reason[192]{};
            if (error)
                _snwprintf_s(reason, _countof(reason), _TRUNCATE, L"%ls (Win32 %lu)", stage, error);
            else
                _snwprintf_s(reason, _countof(reason), _TRUNCATE, L"%ls", stage);
            Log(L"FAIL %ls", reason);
            if (!firstFailure[0]) wcscpy_s(firstFailure, reason);
            return false;
        }

        std::wstring Finish()
        {
            std::wstring result = firstFailure[0] ? std::wstring(L"FAIL - ") + firstFailure :
                L"PASS - HWND, GDI, resize, button and teardown";
            Log(L"RESULT %ls", result.c_str());
            if (fileError)
                result += L"\nLog error " + std::to_wstring(fileError);
            else if (file == INVALID_HANDLE_VALUE || !RuntimeDiagnostics::Enabled())
                result += L"\nLogging disabled";
            else
                result += L"\nLocalState\\Win32Bridge-host-window.log";
            return result;
        }
    };

    // UWP headers omit the desktop declarations. Use the existing x64 ABI
    // layouts and bind only to the two system modules, outside guest resolution.
    struct Api final
    {
        HMODULE user = nullptr;
        HMODULE gdi = nullptr;
        ATOM (WINAPI *registerClass)(const Abi::WndClassExW*) = nullptr;
        BOOL (WINAPI *unregisterClass)(LPCWSTR, HINSTANCE) = nullptr;
        HWND (WINAPI *createWindow)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int,
            HWND, HMENU, HINSTANCE, LPVOID) = nullptr;
        Abi::WndProc defaultProc = nullptr;
        BOOL (WINAPI *destroyWindow)(HWND) = nullptr;
        BOOL (WINAPI *isWindow)(HWND) = nullptr;
        BOOL (WINAPI *isVisible)(HWND) = nullptr;
        BOOL (WINAPI *showWindow)(HWND, int) = nullptr;
        BOOL (WINAPI *setWindowPos)(HWND, HWND, int, int, int, int, UINT) = nullptr;
        BOOL (WINAPI *clientRect)(HWND, LPRECT) = nullptr;
        BOOL (WINAPI *invalidate)(HWND, const RECT*, BOOL) = nullptr;
        BOOL (WINAPI *update)(HWND) = nullptr;
        HDC (WINAPI *beginPaint)(HWND, Abi::PaintStruct*) = nullptr;
        BOOL (WINAPI *endPaint)(HWND, const Abi::PaintStruct*) = nullptr;
        int (WINAPI *fillRect)(HDC, const RECT*, HBRUSH) = nullptr;
        BOOL (WINAPI *post)(HWND, UINT, WPARAM, LPARAM) = nullptr;
        void (WINAPI *quit)(int) = nullptr;
        BOOL (WINAPI *peek)(Abi::Message*, HWND, UINT, UINT, UINT) = nullptr;
        BOOL (WINAPI *translate)(const Abi::Message*) = nullptr;
        LRESULT (WINAPI *dispatch)(const Abi::Message*) = nullptr;
        HBRUSH (WINAPI *brush)(COLORREF) = nullptr;
        BOOL (WINAPI *deleteObject)(HGDIOBJ) = nullptr;
        BOOL (WINAPI *textOut)(HDC, int, int, LPCWSTR, int) = nullptr;
        COLORREF (WINAPI *getPixel)(HDC, int, int) = nullptr;
        BOOL (WINAPI *flush)() = nullptr;
        bool drawingAvailable = false;

        ~Api()
        {
            if (gdi) ::FreeLibrary(gdi);
            if (user) ::FreeLibrary(user);
        }

        static HMODULE SystemModule(Report& report, LPCWSTR name)
        {
            report.Log(L"BEGIN host module %ls", name);
            HMODULE module = nullptr;
            if (!::GetModuleHandleExW(0, name, &module))
                module = ::LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!module)
            {
                report.Fail(name, ::GetLastError());
                return nullptr;
            }
            wchar_t path[MAX_PATH]{};
            const DWORD count = ::GetModuleFileNameW(module, path, _countof(path));
            report.Log(L"PASS %ls module=%ls", name, count && count < _countof(path) ? path : L"unknown");
            return module;
        }

        bool Load(Report& report)
        {
            user = SystemModule(report, L"user32.dll");
            gdi = SystemModule(report, L"gdi32.dll");
            if (!user) return false;

            bool complete = true;
            auto bind = [&](HMODULE module, auto& slot, const char* name)
            {
                using Function = std::remove_reference_t<decltype(slot)>;
                slot = reinterpret_cast<Function>(::GetProcAddress(module, name));
                if (slot) return;
                const DWORD error = ::GetLastError();
                wchar_t missing[96]{};
                swprintf_s(missing, L"%ls!%hs", module == user ? L"user32" : L"gdi32", name);
                report.Fail(missing, error);
                complete = false;
            };
            bind(user, registerClass, "RegisterClassExW");
            bind(user, unregisterClass, "UnregisterClassW");
            bind(user, createWindow, "CreateWindowExW");
            bind(user, defaultProc, "DefWindowProcW");
            bind(user, destroyWindow, "DestroyWindow");
            bind(user, isWindow, "IsWindow");
            bind(user, isVisible, "IsWindowVisible");
            bind(user, showWindow, "ShowWindow");
            bind(user, setWindowPos, "SetWindowPos");
            bind(user, clientRect, "GetClientRect");
            bind(user, invalidate, "InvalidateRect");
            bind(user, update, "UpdateWindow");
            bind(user, beginPaint, "BeginPaint");
            bind(user, endPaint, "EndPaint");
            bind(user, post, "PostMessageW");
            bind(user, quit, "PostQuitMessage");
            bind(user, peek, "PeekMessageW");
            bind(user, translate, "TranslateMessage");
            bind(user, dispatch, "DispatchMessageW");
            const bool windowAvailable = complete;
            if (!gdi) return windowAvailable;
            complete = true;
            bind(user, fillRect, "FillRect");
            bind(gdi, brush, "CreateSolidBrush");
            bind(gdi, deleteObject, "DeleteObject");
            bind(gdi, textOut, "TextOutW");
            bind(gdi, getPixel, "GetPixel");
            bind(gdi, flush, "GdiFlush");
            drawingAvailable = complete;
            if (windowAvailable && drawingAvailable) report.Log(L"PASS USER32 and GDI32 exports");
            return windowAvailable;
        }
    };

    class WindowProbe;
    thread_local WindowProbe* currentProbe = nullptr;

    class WindowProbe final
    {
        Report& report;
        Win32Bridge::Bridge::HostWindowFrame& frame;
        HDC printDc = nullptr;
        bool printedClient = false;
        Api api;
        HINSTANCE instance = nullptr;
        wchar_t className[80]{};
        HWND window = nullptr;
        HWND child = nullptr;
        bool ncCreated = false;
        bool created = false;
        bool closeReceived = false;
        bool destroyed = false;
        bool ncDestroyed = false;
        bool quitReceived = false;
        bool dispatchingClick = false;
        bool clickReceived = false;
        bool userClick = false;
        bool keyReceived = false;
        unsigned sizes = 0;
        unsigned paints = 0;
        unsigned samples = 0;
        bool sampledAfterClick = false;

        static LRESULT CALLBACK Procedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
        {
            WindowProbe* self = currentProbe;
            if (!self) return 0;
            return self->OnMessage(hwnd, message, wParam, lParam);
        }

        LRESULT OnMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) noexcept
        {
            switch (message)
            {
            case Abi::WmNcCreate:
                ncCreated = true;
                report.Log(L"WM_NCCREATE");
                break;
            case Abi::WmCreate:
                created = true;
                report.Log(L"WM_CREATE");
                return 0;
            case Abi::WmSize:
                ++sizes;
                if (sizes <= 4) report.Log(L"WM_SIZE %u x %u", LOWORD(lParam), HIWORD(lParam));
                break;
            case Abi::WmPaint:
                Paint(hwnd);
                return 0;
            case PrintClientMessage:
                if (printDc && reinterpret_cast<HDC>(wParam) == printDc)
                {
                    RECT area{};
                    if (api.clientRect(hwnd, &area))
                    {
                        printedClient = DrawClient(printDc, area);
                    }
                    return 0;
                }
                break;
            case Abi::WmCommand:
                if (child && reinterpret_cast<HWND>(lParam) == child &&
                    LOWORD(wParam) == ButtonId && HIWORD(wParam) == 0)
                {
                    if (dispatchingClick) clickReceived = true;
                    else userClick = true;
                    report.Log(L"WM_COMMAND BN_CLICKED source=%ls",
                        dispatchingClick ? L"BM_CLICK" : L"interactive");
                    api.invalidate(hwnd, nullptr, FALSE);
                    return 0;
                }
                break;
            case Abi::WmKeyDown:
                if (!keyReceived) report.Log(L"WM_KEYDOWN received");
                keyReceived = true;
                break;
            case Abi::WmClose:
                closeReceived = true;
                report.Begin(L"WM_CLOSE -> DestroyWindow");
                if (!api.destroyWindow(hwnd)) report.Fail(L"DestroyWindow", ::GetLastError());
                return 0;
            case Abi::WmDestroy:
                destroyed = true;
                report.Log(L"WM_DESTROY");
                api.quit(0);
                return 0;
            case Abi::WmNcDestroy:
                ncDestroyed = true;
                report.Log(L"WM_NCDESTROY");
                break;
            }
            return api.defaultProc(hwnd, message, wParam, lParam);
        }

        COLORREF Background() const
        {
            return userClick ? RGB(32, 160, 88) :
                clickReceived ? RGB(30, 112, 181) : RGB(46, 62, 100);
        }

        bool DrawClient(HDC dc, const RECT& area) noexcept
        {
            bool success = true;
            auto failed = [&](const wchar_t* operation)
            {
                success = false;
                if (dc == printDc) report.Log(L"PREVIEW failed: %ls", operation);
                else report.Fail(operation);
            };
            HBRUSH brush = api.brush(Background());
            if (!brush) failed(L"CreateSolidBrush");
            else
            {
                if (!api.fillRect(dc, &area, brush)) failed(L"FillRect");
                if (!api.deleteObject(brush)) failed(L"DeleteObject");
            }
            const wchar_t* label = userClick ? L"Button received" : L"Win32Bridge - USER32 + GDI32";
            if (!api.textOut(dc, 16, 16, label, static_cast<int>(wcslen(label))))
                failed(L"TextOutW");
            return success;
        }

        // Ask the root and its children to render a separate client image.
        // This never reads the desktop or substitutes for the WM_PAINT checks.
        void CaptureClient()
        {
            if (!api.drawingAvailable || destroyed) return;
            report.Begin(L"WM_PRINT client and children");
            using Send = LRESULT (WINAPI*)(HWND, UINT, WPARAM, LPARAM);
            auto send = reinterpret_cast<Send>(::GetProcAddress(api.user, "SendMessageW"));
            HostControls::Api memory(false);
            if (!send || !memory.CanCreateCanvas())
            {
                report.Log(L"PREVIEW unavailable: SendMessageW or memory DC exports");
                return;
            }
            RECT rect{};
            if (!api.clientRect(window, &rect) || rect.right < 16 || rect.bottom < 16 ||
                rect.right > 2048 || rect.bottom > 2048)
            {
                report.Log(L"PREVIEW unavailable: invalid client size");
                return;
            }
            const int width = rect.right, height = rect.bottom;
            HostControls::Canvas canvas(memory, width, height);
            if (!canvas.pixels)
            {
                report.Log(L"PREVIEW unavailable: memory DC or DIB creation failed");
                return;
            }
            const size_t count = static_cast<size_t>(width) * height;
            std::fill_n(canvas.pixels, count, 0u);
            printDc = canvas.dc;
            send(window, PrintWindowMessage, reinterpret_cast<WPARAM>(printDc), PrintClientAndChildren);
            printDc = nullptr;
            const COLORREF color = Background();
            const DWORD expected = RGB(GetBValue(color), GetGValue(color), GetRValue(color));
            if (!memory.flush() || !printedClient || (canvas.pixels[8 * width + 8] & 0xffffff) != expected)
            {
                report.Log(L"PREVIEW failed: WM_PRINTCLIENT=%d, checking background", printedClient);
                return;
            }
            bool buttonPixels = false;
            for (int y = 56; y < 92 && y < height; ++y)
                for (int x = 16; x < 156 && x < width; ++x)
                    if ((canvas.pixels[y * width + x] & 0xffffff) != expected) buttonPixels = true;
            for (size_t i = 0; i < count; ++i) canvas.pixels[i] |= 0xff000000u;
            const auto bytes = reinterpret_cast<const unsigned char*>(canvas.pixels);
            try { frame.bgra.assign(bytes, bytes + count * sizeof(DWORD)); }
            catch (const std::bad_alloc&)
            {
                report.Log(L"PREVIEW unavailable: pixel buffer allocation failed");
                return;
            }
            frame.width = width;
            frame.height = height;
            report.Log(L"PREVIEW WM_PRINTCLIENT %dx%d buttonPixels=%d", width, height, buttonPixels);
        }

        void Paint(HWND hwnd) noexcept
        {
            Abi::PaintStruct paint{};
            if (!paints) report.Begin(L"WM_PAINT -> BeginPaint");
            HDC dc = api.beginPaint(hwnd, &paint);
            if (!dc)
            {
                report.Fail(L"BeginPaint", ::GetLastError());
                return;
            }
            const RECT area = paint.rcPaint;
            const bool nonempty = area.right > area.left && area.bottom > area.top;
            if (nonempty && api.drawingAvailable)
            {
                if (!paints) report.Begin(L"GDI brush, FillRect, TextOutW and pixel readback");
                const COLORREF color = Background();
                DrawClient(dc, area);
                if (!api.flush()) report.Fail(L"GdiFlush");
                if (area.left <= 8 && area.top <= 8 && area.right > 8 && area.bottom > 8)
                {
                    const COLORREF pixel = api.getPixel(dc, 8, 8);
                    if (samples < 3) report.Log(L"GetPixel expected=%08lX actual=%08lX", color, pixel);
                    if (pixel == color)
                    {
                        ++samples;
                        if (clickReceived) sampledAfterClick = true;
                    }
                }
            }
            if (nonempty) ++paints;
            if (!api.endPaint(hwnd, &paint)) report.Fail(L"EndPaint");
            if (paints == 1) report.Log(L"WM_PAINT -> EndPaint");
        }

        void Repaint()
        {
            const auto previous = paints;
            report.Begin(L"InvalidateRect + UpdateWindow");
            if (!api.invalidate(window, nullptr, FALSE)) report.Fail(L"InvalidateRect", ::GetLastError());
            if (!api.update(window)) report.Fail(L"UpdateWindow", ::GetLastError());
            if (paints == previous) report.Fail(L"WM_PAINT missing or empty");
        }

        void Exercise()
        {
            if (!ncCreated || !created || !api.isWindow(window)) report.Fail(L"Window creation callbacks");
            report.Begin(L"CreateWindowExW BUTTON");
            child = api.createWindow(0, L"BUTTON", L"Test input", Abi::WsChild | Visible | Abi::BsPushButton,
                16, 56, 140, 36, window, reinterpret_cast<HMENU>(ButtonId), instance, nullptr);
            if (!child) report.Fail(L"CreateWindowExW BUTTON", ::GetLastError());

            report.Begin(L"ShowWindow");
            api.showWindow(window, ShowWithoutActivation);
            if (!api.isVisible(window)) report.Fail(L"IsWindowVisible");
            Repaint();

            RECT before{}, after{};
            if (!api.clientRect(window, &before)) report.Fail(L"GetClientRect before resize", ::GetLastError());
            const auto previous = sizes;
            report.Begin(L"SetWindowPos");
            if (!api.setWindowPos(window, nullptr, 0, 0, 500, 260, ResizeOnly))
                report.Fail(L"SetWindowPos", ::GetLastError());
            if (!api.clientRect(window, &after)) report.Fail(L"GetClientRect after resize", ::GetLastError());
            report.Log(L"client %ld x %ld -> %ld x %ld", before.right, before.bottom, after.right, after.bottom);
            if (sizes == previous || before.right == after.right || before.bottom == after.bottom)
                report.Fail(L"Resize or WM_SIZE");
            Repaint();
            if (child && !api.post(child, ButtonClick, 0, 0)) report.Fail(L"PostMessageW BM_CLICK", ::GetLastError());
            Pump();
        }

        void Pump()
        {
            report.Begin(L"Message pump");
            const auto closeAt = ::GetTickCount64() + InteractionMs;
            bool postedClose = false;
            while (!quitReceived)
            {
                const auto now = ::GetTickCount64();
                if (now >= closeAt + CloseTimeoutMs)
                {
                    report.Fail(L"Message loop deadline", ERROR_TIMEOUT);
                    break;
                }
                if (now >= closeAt && !postedClose && !destroyed)
                {
                    CaptureClient();
                    report.Begin(L"PostMessageW WM_CLOSE");
                    if (!api.post(window, Abi::WmClose, 0, 0))
                    {
                        report.Fail(L"PostMessageW WM_CLOSE", ::GetLastError());
                        break;
                    }
                    postedClose = true;
                }
                Abi::Message msg{};
                if (!api.peek(&msg, nullptr, 0, 0, Abi::PeekRemove))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                    continue;
                }
                if (msg.message == Abi::WmQuit)
                {
                    report.Log(L"WM_QUIT");
                    quitReceived = true;
                    break;
                }
                dispatchingClick = child && msg.hwnd == child && msg.message == ButtonClick;
                api.translate(&msg);
                api.dispatch(&msg);
                dispatchingClick = false;
            }
            if (!clickReceived) report.Fail(L"BM_CLICK -> BN_CLICKED");
            if (api.drawingAvailable && !samples) report.Fail(L"GDI pixel readback");
            if (api.drawingAvailable && clickReceived && !sampledAfterClick)
                report.Fail(L"GDI pixel readback after BN_CLICKED");
            if (!closeReceived || !destroyed || !ncDestroyed || !quitReceived)
                report.Fail(L"Incomplete window teardown");
            report.Log(L"paints=%u pixelMatches=%u afterClick=%d sizes=%u autoClick=%d interactiveClick=%d key=%d",
                paints, samples, sampledAfterClick, sizes, clickReceived, userClick, keyReceived);
        }

    public:
        WindowProbe(Report& output, Win32Bridge::Bridge::HostWindowFrame& image)
            : report(output), frame(image) {}

        void Run()
        {
            if (!api.Load(report)) return;
            if (!api.drawingAvailable) report.Log(L"PARTIAL testing USER32 window lifecycle without GDI drawing");
            instance = ::GetModuleHandleW(nullptr);
            if (!instance)
            {
                report.Fail(L"GetModuleHandleW", ::GetLastError());
                return;
            }
            swprintf_s(className, L"DesktopMode.HostWindowProbe.%lu.%llu",
                ::GetCurrentThreadId(), ::GetTickCount64());
            Abi::WndClassExW descriptor{};
            descriptor.cbSize = sizeof(descriptor);
            descriptor.hInstance = instance;
            descriptor.lpfnWndProc = Procedure;
            descriptor.lpszClassName = className;

            report.Begin(L"RegisterClassExW");
            if (!api.registerClass(&descriptor))
            {
                report.Fail(L"RegisterClassExW", ::GetLastError());
                return;
            }
            currentProbe = this;
            report.Begin(L"CreateWindowExW root");
            window = api.createWindow(0, className, L"Win32Bridge x64", OverlappedWindow | ClipChildren,
                80, 80, 400, 200, nullptr, nullptr, instance, nullptr);
            if (!window) report.Fail(L"CreateWindowExW root", ::GetLastError());
            else
            {
                Exercise();
                if (api.isWindow(window))
                {
                    report.Fail(L"Window still alive after pump");
                    if (!api.destroyWindow(window)) report.Fail(L"Cleanup DestroyWindow", ::GetLastError());
                }
                if (child && api.isWindow(child)) report.Fail(L"Child still alive");
            }
            report.Begin(L"UnregisterClassW");
            if (!api.unregisterClass(className, instance)) report.Fail(L"UnregisterClassW", ::GetLastError());
            else report.Log(L"PASS UnregisterClassW");
            currentProbe = nullptr;
        }
    };
}
#endif

std::wstring Win32Bridge::Bridge::RunHostWindowProbe(const std::wstring& logPath, const std::wstring& platform,
    HostWindowFrame& frame)
{
#if defined(_M_X64)
    static std::atomic_flag running = ATOMIC_FLAG_INIT;
    if (running.test_and_set()) return L"BUSY - host window test already running";
    struct Reset
    {
        ~Reset() { running.clear(); }
    } reset;

    Report report(logPath);
    report.Log(L"Win32Bridge x64 - %ls - thread=%lu", platform.c_str(), ::GetCurrentThreadId());
    {
        WindowProbe probe(report, frame);
        probe.Run();
    }
    return report.Finish();
#else
    return L"SKIP - host window test requires x64";
#endif
}
