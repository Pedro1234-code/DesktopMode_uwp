#pragma once
#include "GuestX86.h"
#include <memory>
#include "GuestX86Imports.h"
#include "GuestX86Tls.h"
#include "GuestX86Heap.h"
#include "Bridge/User32Shims.h"
#include "Bridge/GDI/Gdi32Shims.h"
#include "Bridge/Kernel32Shims.h"

namespace Win32Bridge { namespace Bridge {
    int WINAPI BridgeMessageBoxW(HWND, LPCWSTR, LPCWSTR, UINT);
namespace I386 {
    class Files;
    struct Desktop;
    // Wire layouts use i386 widths even though the compositor runs on x64.
    struct Message32 { DWORD hwnd, message, wparam, lparam, time; POINT pt; };
    struct Paint32 { DWORD dc; BOOL erase; RECT rect; BOOL restore, update; BYTE reserved[32]; };
    static_assert(sizeof(Message32) == 28 && sizeof(Paint32) == 64, "i386 USER32 ABI");

    class Gui
    {
        friend struct Desktop;
        x86_context* cpu;
        const std::atomic<bool>& cancelled;
        DWORD error;
        Gui* previous;
        enum Kind { Window, Dc, Object, Cursor, Icon, Menu, Images, Key, Search, Pidl, NativeProc };
        std::map<HWND, DWORD> dialogs;
        std::map<std::pair<HWND, UINT_PTR>, DWORD> timers;
        void (CALLBACK *dispatchTimer)(HWND, UINT, UINT_PTR, DWORD) = nullptr;
        void ForgetTimers(HWND hwnd)
        {
            for (auto it = timers.begin(); it != timers.end(); )
                if (it->first.first == hwnd) it = timers.erase(it);
                else ++it;
        }
        std::map<DWORD, DWORD> locks;
        DWORD pendingDialog = 0;
        std::map<DWORD, std::shared_ptr<void>> owned;
        struct Proxy { DWORD iid, refs; std::shared_ptr<void> object; };
        std::map<DWORD, Proxy> proxies;
        struct Handle { Kind kind; void* value; };
        std::map<DWORD, Handle> handles;
        DWORD next = 0x7100'0000;
        struct Class { std::wstring name; DWORD instance, procedure; ATOM atom; bool ansi; };
        std::vector<Class> classes;
        std::map<HWND, DWORD> procedures;
        struct Creation { DWORD procedure; const DWORD* args; HWND window; };
        Creation* creating = nullptr;
        unsigned depth = 0;

        DWORD Token(Kind kind, void* value)
        {
            if (!value) return 0;
            for (const auto& p : handles)
                if (p.second.kind == kind && p.second.value == value) return p.first;
            const DWORD id = next++;
            handles.emplace(id, Handle{kind, value});
            return id;
        }
        template<class T> T Get(Kind kind, DWORD id) const
        {
            auto p = handles.find(id);
            return p == handles.end() || p->second.kind != kind ? nullptr : static_cast<T>(p->second.value);
        }
        HBRUSH Brush(DWORD id) const
        {
            return id <= 32 ? reinterpret_cast<HBRUSH>(static_cast<ULONG_PTR>(id)) : Get<HBRUSH>(Object, id);
        }
        DWORD Fail(DWORD status = ERROR_NOACCESS, DWORD result = 0)
        {
            x86_mem_write32(cpu, error, status);
            return result;
        }
        template<class T> bool Read(DWORD address, T& value) const
        {
            if (!address || !x86_span_mapped(cpu, address, sizeof(T))) return false;
            memcpy(&value, cpu->mem.base + address, sizeof(T));
            return true;
        }
        template<class T> bool Write(DWORD address, const T& value)
        {
            if (!address || !x86_span_mapped(cpu, address, sizeof(T))) return false;
            memcpy(cpu->mem.base + address, &value, sizeof(T));
            NoteWrite(cpu, address, sizeof(T));
            return true;
        }
        LPCWSTR Text(DWORD address, bool ansi, std::wstring& converted) const
        {
            if (!address) return nullptr;
            const DWORD stride = ansi ? 1 : 2;
            for (DWORD i = 0; i < 32768; ++i)
            {
                if (address > MAXDWORD - i * stride || !x86_span_mapped(cpu, address + i * stride, stride)) break;
                if (ansi ? x86_mem_read8(cpu, address + i) : x86_mem_read16(cpu, address + i * 2)) continue;
                if (!ansi) return reinterpret_cast<LPCWSTR>(cpu->mem.base + address);
                if (!i) return L"";
                const auto src = reinterpret_cast<LPCCH>(cpu->mem.base + address);
                converted.resize(i);
                const int count = BridgeMultiByteToWideChar(BridgeGetACP(), 0, src, i, converted.data(), i);
                if (!count) return nullptr;
                converted.resize(count);
                return converted.c_str();
            }
            return nullptr;
        }
        static bool Scalar(UINT msg)
        {
            using namespace GuestAbi;
            return msg == 0x113 || msg == WmDestroy || msg == WmNcDestroy || msg == WmSize || msg == WmMove ||
                msg == WmPaint || msg == WmClose || msg == WmQuit || msg == WmShowWindow ||
                msg == WmEnable || msg == WmActivateApp || msg == WmGetTextLength ||
                msg == WmSysCommand || msg == WmNcHitTest || (msg >= WmKeyDown && msg <= 0x109) ||
                (msg >= WmMouseMove && msg <= 0x20e) || (msg >= WmNcMouseMove && msg <= 0xad);
        }
        static LRESULT WINAPI Procedure(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            auto self = CurrentGui();
            if (!self || !self->cpu->running || self->cancelled.load() || self->cpu->execution != X86_EXEC_OK)
                return 0;
            return self->Callback(hwnd, msg, wp, lp);
        }
        LRESULT Callback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, bool guestPrivate = false)
        {
            using namespace GuestAbi;
            auto it = procedures.find(hwnd);
            if (it == procedures.end() && creating && !creating->window)
            {
                creating->window = hwnd;
                it = procedures.emplace(hwnd, creating->procedure).first;
            }
            if (it == procedures.end()) return BridgeDefWindowProcW(hwnd, msg, wp, lp);
            const DWORD proc = it->second;
            DWORD w = static_cast<DWORD>(wp), l = static_cast<DWORD>(lp);
            const auto saved = cpu->regs;
            DWORD top = saved.esp;
            if (msg == WmCreate || msg == WmNcCreate)
            {
                if (!creating || creating->window != hwnd || !lp || top < 48) return 0;
                const auto& cs = *reinterpret_cast<const CreateStructW*>(lp);
                const auto a = creating->args;
                const DWORD data[] = {a[12], a[11], a[10], a[9], DWORD(cs.cy), DWORD(cs.cx),
                    DWORD(cs.y), DWORD(cs.x), DWORD(cs.style), a[3], a[2], cs.dwExStyle};
                top -= sizeof(data);
                if (!Write(top, data)) return 0;
                l = top;
            }
            else if (msg == WmEraseBkgnd) w = Token(Dc, reinterpret_cast<HDC>(wp));
            else if (msg == WmSetFocus || msg == WmKillFocus || msg == WmContextMenu)
                w = Token(Window, reinterpret_cast<HWND>(wp));
            else if (msg == WmActivate || msg == WmCommand || msg == WmCaptureChanged)
                l = Token(Window, reinterpret_cast<HWND>(lp));
            else if (!guestPrivate && !Scalar(msg)) return BridgeDefWindowProcW(hwnd, msg, wp, lp);

            const DWORD handle = Token(Window, hwnd);
            const DWORD args[] = {cpu->seh_sentinel, handle, msg, w, l};
            if (depth >= 64 || top < sizeof(args) || !Write(top - DWORD(sizeof(args)), args))
            { cpu->execution = X86_EXEC_GUEST_ERROR; return 0; }
            cpu->regs.esp = top - DWORD(sizeof(args));
            cpu->regs.eip = proc;
            ++depth;
            const bool ok = Execute(cpu, cancelled);
            --depth;
            if (!ok || !cpu->running) return 0;
            if (cpu->regs.esp != top) { cpu->execution = X86_EXEC_GUEST_ERROR; return 0; }
            const LONG result = static_cast<LONG>(cpu->regs.eax);
            cpu->regs = saved;
            if (msg == WmNcDestroy) { ForgetTimers(hwnd); procedures.erase(hwnd); handles.erase(handle); }
            return result;
        }
        DWORD Register(DWORD address, bool extended, bool ansi)
        {
            DWORD words[12]{};
            const DWORD size = extended ? 48 : 40;
            if (!x86_span_mapped(cpu, address, size)) return Fail();
            memcpy(words + (extended ? 0 : 1), cpu->mem.base + address, size);
            std::wstring converted;
            const auto name = Text(words[10], ansi, converted);
            if ((extended && words[0] != size) || !name || !*name || !x86_span_mapped(cpu, words[2], 1))
                return Fail(ERROR_INVALID_PARAMETER);
            if (words[9]) return Fail(ERROR_NOT_SUPPORTED);
            GuestAbi::WndClassExW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = words[1];
            wc.lpfnWndProc = Procedure;
            wc.cbClsExtra = words[3];
            wc.cbWndExtra = words[4];
            wc.hInstance = reinterpret_cast<HINSTANCE>(ULONG_PTR(words[5]));
            wc.hIcon = Get<HICON>(Icon, words[6]);
            wc.hCursor = Get<HCURSOR>(Cursor, words[7]);
            wc.hbrBackground = Brush(words[8]);
            wc.lpszClassName = name;
            wc.hIconSm = Get<HICON>(Icon, words[11]);
            const ATOM atom = BridgeRegisterClassExW(&wc);
            if (!atom) return Fail(BridgeGetLastError());
            classes.push_back({name, words[5], words[2], atom, ansi});
            return atom;
        }
        DWORD Create(const DWORD* a, bool ansi)
        {
            const bool atom = a[2] <= 0xffff;
            std::wstring classText, titleText;
            auto name = atom ? reinterpret_cast<LPCWSTR>(ULONG_PTR(a[2])) : Text(a[2], ansi, classText);
            auto title = Text(a[3], ansi, titleText);
            auto parent = Get<HWND>(Window, a[9]);
            if (!name || (a[3] && !title) || (a[9] && !parent)) return Fail(ERROR_INVALID_PARAMETER);
            if (a[10] && !(a[4] & 0x40000000)) return Fail(ERROR_NOT_SUPPORTED);
            Creation pending{0, a, nullptr};
            for (const auto& item : classes)
                if (item.instance == a[11] && (atom ? item.atom == a[2] : !_wcsicmp(item.name.c_str(), name)))
                {
                    // CREATESTRUCT points at the caller's original strings.
                    if (item.ansi != ansi) return Fail(ERROR_NOT_SUPPORTED);
                    pending.procedure = item.procedure;
                    break;
                }
            const auto saved = creating;
            creating = pending.procedure ? &pending : nullptr;
            auto hwnd = BridgeCreateWindowExW(a[1], name, title, a[4], a[5], a[6], a[7], a[8], parent,
                reinterpret_cast<HMENU>(ULONG_PTR(a[10])), reinterpret_cast<HINSTANCE>(ULONG_PTR(a[11])), nullptr);
            creating = saved;
            if (!hwnd) return Fail(BridgeGetLastError());
            return Token(Window, hwnd);
        }
    public:
        void SwitchError(DWORD cell) { error=cell; }
        void* DecodeHandle(short field, DWORD id) const
        {
            return Get<void*>(field == WindowHandle || field == OptionalWindowHandle ? Window : Dc, id);
        }
        DWORD EncodeHandle(short kind, ULONG_PTR value)
        {
            return Token(kind == WindowHandle ? Window : kind == ObjectHandle ? Object : Dc, reinterpret_cast<void*>(value));
        }
        Gui(x86_context* context, const std::atomic<bool>& stop, DWORD lastError)
            : cpu(context), cancelled(stop), error(lastError), previous(CurrentGui()) { CurrentGui() = this; }
        ~Gui() { CurrentGui() = previous; }
        DWORD Call(std::wstring_view name, const DWORD* a);
        DWORD DesktopCall(const Entry&, const DWORD*, Files&, Heap&, std::function<bool(DWORD,DWORD)>);
    };

    inline DWORD Gui::Call(std::wstring_view name, const DWORD* a)
    {
        using namespace GuestAbi;
        const auto hwnd = Get<HWND>(Window, a[1]);
        const auto dc = Get<HDC>(Dc, a[1]);
        const bool ansi = !name.empty() && name.back() == L'A';
        std::wstring canonical;
        if (ansi)
        {
            canonical.assign(name.data(), name.size());
            canonical.back() = L'W';
            name = canonical;
        }
        if (name == L"RegisterClassW" || name == L"RegisterClassExW") return Register(a[1], name == L"RegisterClassExW", ansi);
        if (name == L"CreateWindowExW") return Create(a, ansi);
        if (name == L"LoadCursorW" || name == L"LoadIconW")
        {
            if (a[1] || !a[2] || a[2] > 65535) return Fail(ERROR_NOT_SUPPORTED);
            auto id = reinterpret_cast<LPCWSTR>(ULONG_PTR(a[2]));
            return name == L"LoadCursorW" ? Token(Cursor, BridgeLoadCursorW(nullptr, id)) :
                Token(Icon, BridgeLoadIconW(nullptr, id));
        }
        if (name == L"MessageBoxW")
        {
            std::wstring body, caption;
            auto text = Text(a[2], ansi, body), title = Text(a[3], ansi, caption);
            if ((a[2] && !text) || (a[3] && !title)) return Fail();
            return BridgeMessageBoxW(hwnd, text, title, a[4]);
        }
        if (name == L"PostQuitMessage") { BridgePostQuitMessage(a[1]); return 0; }
        if (name == L"GetMessageW" || name == L"PeekMessageW")
        {
            const bool peek = name == L"PeekMessageW";
            if (!x86_span_mapped(cpu, a[1], sizeof(Message32))) return Fail(ERROR_NOACCESS, peek ? 0 : MAXDWORD);
            HWND filter = a[2] == MAXDWORD ? reinterpret_cast<HWND>(INT_PTR(-1)) : Get<HWND>(Window, a[2]);
            if (a[2] && !filter) return Fail(ERROR_INVALID_WINDOW_HANDLE, peek ? 0 : MAXDWORD);
            Message m{};
            const auto result = peek ? BridgePeekMessageW(&m, filter, a[3], a[4], a[5]) :
                BridgeGetMessageW(&m, filter, a[3], a[4]);
            if (result < 0) return Fail(BridgeGetLastError(), MAXDWORD);
            if (!peek || result)
            {
                Message32 data{Token(Window, m.hwnd), m.message, DWORD(m.wParam), DWORD(m.lParam), m.time, m.pt};
                if (m.message == WmCommand) data.lparam = Token(Window, reinterpret_cast<HWND>(m.lParam));
                Write(a[1], data);
            }
            return result;
        }
        if (name == L"TranslateMessage" || name == L"DispatchMessageW")
        {
            Message32 data{};
            if (!Read(a[1], data)) return Fail();
            Message m{Get<HWND>(Window, data.hwnd), data.message, data.wparam, LONG(data.lparam), data.time, data.pt};
            if (data.hwnd && !m.hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            if (m.message == WmCommand) m.lParam = reinterpret_cast<LPARAM>(Get<HWND>(Window, data.lparam));
            else if (!Scalar(m.message)) return Fail(ERROR_NOT_SUPPORTED);
            if (name == L"TranslateMessage") return BridgeTranslateMessage(&m);
            if (m.message == 0x113 && dispatchTimer && timers.count({m.hwnd, m.wParam}))
            {
                dispatchTimer(m.hwnd, m.message, m.wParam, data.time);
                return 0;
            }
            return DWORD(BridgeDispatchMessageW(&m));
        }
        if (name == L"SendDlgItemMessageW" || name == L"GetDlgItemTextW" || name == L"SetDlgItemTextW")
        {
            if (!hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            const auto child = BridgeGetDlgItem(hwnd, int(a[2]));
            if (!child) return Fail(ERROR_CONTROL_ID_NOT_FOUND);
            const DWORD target = Token(Window, child);
            if (name == L"SendDlgItemMessageW")
            {
                const DWORD args[] = {0, target, a[3], a[4], a[5]};
                return Call(ansi ? L"SendMessageA" : L"SendMessageW", args);
            }
            const bool read = name == L"GetDlgItemTextW";
            const DWORD args[] = {0, target, a[3], read ? a[4] : 0};
            if (read) return Call(ansi ? L"GetWindowTextA" : L"GetWindowTextW", args);
            return Call(ansi ? L"SetWindowTextA" : L"SetWindowTextW", args);
        }
        const bool send = name == L"SendMessageW";
        if (send)
        {
            if (!hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            const UINT msg = a[2];
            const DWORD w = a[3], l = a[4];
            // A private synchronous message between two windows on this guest
            // thread can carry arbitrary x86 addresses. Keep both words in i386.
            if (msg >= 0x400 && msg <= 0xffff && procedures.count(hwnd))
                return DWORD(Callback(hwnd, msg, w, LONG(l), true));
            switch (msg)
            {
            case WmGetText:
            case WmGetTextLength:
            {
                // The existing text gates dispatch these messages in-process and
                // handle guest code-page conversion and byte capacities.
                const DWORD args[] = {0, a[1], l, w};
                if (msg == WmGetTextLength)
                    return Call(ansi ? L"GetWindowTextLengthA" : L"GetWindowTextLengthW", args);
                return w ? Call(ansi ? L"GetWindowTextA" : L"GetWindowTextW", args) : 0;
            }
            case WmSetText:
            case 0x00c2: // EM_REPLACESEL
            case 0x0143: // CB_ADDSTRING
            case 0x0180: // LB_ADDSTRING
            case 0x0181: // LB_INSERTSTRING
            {
                std::wstring converted;
                auto text = Text(l, ansi, converted);
                if (!text && (l || msg != WmSetText)) return Fail(ERROR_NOACCESS, msg >= 0x0143 ? MAXDWORD : 0);
                return DWORD(BridgeSendMessageW(hwnd, msg, WPARAM(INT_PTR(LONG(w))), reinterpret_cast<LPARAM>(text)));
            }
            case 0x00b0: // EM_GETSEL
            {
                DWORD first = 0, last = 0;
                if ((w && !Read(w, first)) || (l && !Read(l, last))) return Fail();
                const auto result = BridgeSendMessageW(hwnd, msg, w ? reinterpret_cast<WPARAM>(&first) : 0,
                    l ? reinterpret_cast<LPARAM>(&last) : 0);
                if ((w && !Write(w, first)) || (l && !Write(l, last))) return Fail();
                return DWORD(result);
            }
            case WmGetFont:
                return Token(Object, reinterpret_cast<void*>(BridgeSendMessageW(hwnd, msg, 0, 0)));
            case WmSetFont:
            {
                auto font = Get<HGDIOBJ>(Object, w);
                if (w && !font) return Fail(ERROR_INVALID_HANDLE);
                return DWORD(BridgeSendMessageW(hwnd, msg, reinterpret_cast<WPARAM>(font), LONG(l)));
            }
            // Only scalar control messages. In particular, never pass a guest
            // buffer directly for LB_GETTEXT, CB_GETLBTEXT or EM_GETLINE.
            case 0x0000: case 0x000b: // WM_NULL, WM_SETREDRAW
            case 0x00b1: case 0x00ba: case 0x00bb: case 0x00c1: case 0x00c5:
            case 0x00c9: case 0x00cc: case 0x00ce: case 0x00cf: case 0x00d2: case 0x00d5: // Edit
            case 0x00f0: case 0x00f1: case 0x00f2: case 0x00f3: case 0x00f4: case 0x00f5: // Button
            case 0x0146: case 0x0147: case 0x014b: case 0x014e: case 0x014f: case 0x0157: case 0x0160: // ComboBox
            case 0x0182: case 0x0184: case 0x0186: case 0x0188: case 0x018b: // ListBox
                return DWORD(BridgeSendMessageW(hwnd, msg, WPARAM(INT_PTR(LONG(w))), LONG(l)));
            }
        }
        if (send || name == L"DefWindowProcW" || name == L"PostMessageW")
        {
            WPARAM w = a[3];
            LPARAM l = LONG(a[4]);
            const bool post = name == L"PostMessageW";
            if (a[1] && !hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            if (a[2] == WmCommand || a[2] == WmActivate || a[2] == WmCaptureChanged)
                l = reinterpret_cast<LPARAM>(Get<HWND>(Window, a[4]));
            else if (a[2] == WmSetFocus || a[2] == WmKillFocus || a[2] == WmContextMenu)
                w = reinterpret_cast<WPARAM>(Get<HWND>(Window, a[3]));
            else if (!post && a[2] == WmEraseBkgnd) w = reinterpret_cast<WPARAM>(Get<HDC>(Dc, a[3]));
            else if (!send && !post && (a[2] == WmNcCreate || a[2] == WmCreate)) l = 0;
            else if (!Scalar(a[2])) return Fail(ERROR_NOT_SUPPORTED);
            if (post) return BridgePostMessageW(hwnd, a[2], w, l);
            if (send) return DWORD(BridgeSendMessageW(hwnd, a[2], w, l));
            return DWORD(BridgeDefWindowProcW(hwnd, a[2], w, l));
        }
        if (name == L"ShowWindow") return BridgeShowWindow(hwnd, a[2]);
        if (name == L"UpdateWindow") return BridgeUpdateWindow(hwnd);
        if (name == L"DestroyWindow") return BridgeDestroyWindow(hwnd);
        if (name == L"IsWindow") return BridgeIsWindow(hwnd);
        if (name == L"MoveWindow") return BridgeMoveWindow(hwnd, a[2], a[3], a[4], a[5], a[6]);
        if (ansi && (name == L"GetWindowTextW" || name == L"GetWindowTextLengthW"))
        {
            if (!hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            const bool query = name == L"GetWindowTextLengthW";
            if (!query && (!a[3] || a[3] > INT_MAX || !x86_span_mapped(cpu, a[2], a[3]))) return Fail();
            const int length = BridgeGetWindowTextLengthW(hwnd);
            if (length < 0 || length == INT_MAX) return Fail(ERROR_INVALID_PARAMETER);
            std::wstring wide(size_t(length) + 1, 0);
            const int count = BridgeGetWindowTextW(hwnd, wide.data(), length + 1);
            if (count < 0 || count > length) return Fail(ERROR_INVALID_DATA);
            const UINT cp = BridgeGetACP();
            const int bytes = count ? BridgeWideCharToMultiByte(cp, 0, wide.data(), count, nullptr, 0, nullptr, nullptr) : 0;
            if (query) return bytes;
            // Find a prefix that fits without cutting through a multibyte character.
            int prefix = count;
            if (DWORD(bytes) >= a[3])
            {
                int lo = 0, hi = count;
                while (lo < hi)
                {
                    const int mid = lo + (hi - lo + 1) / 2;
                    const int n = BridgeWideCharToMultiByte(cp, 0, wide.data(), mid, nullptr, 0, nullptr, nullptr);
                    if (n > 0 && DWORD(n) < a[3]) lo = mid;
                    else hi = mid - 1;
                }
                prefix = lo;
                if (prefix && IS_HIGH_SURROGATE(wide[prefix-1]) && IS_LOW_SURROGATE(wide[prefix])) --prefix;
            }
            auto out = reinterpret_cast<LPSTR>(cpu->mem.base + a[2]);
            const int n = prefix ? BridgeWideCharToMultiByte(cp, 0, wide.data(), prefix, out, a[3]-1, nullptr, nullptr) : 0;
            out[n] = 0;
            NoteWrite(cpu, a[2], n + 1);
            return n;
        }
        if (name == L"GetWindowTextLengthW") return BridgeGetWindowTextLengthW(hwnd);
        if (name == L"GetWindowTextW")
        {
            if (!hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            if (!a[3] || a[3] > INT_MAX) return Fail(ERROR_INVALID_PARAMETER);
            if (!x86_span_mapped(cpu, a[2], a[3] * 2)) return Fail();
            const int count = BridgeGetWindowTextW(hwnd, reinterpret_cast<LPWSTR>(cpu->mem.base + a[2]), a[3]);
            NoteWrite(cpu, a[2], 2 * (DWORD(count) + 1));
            return count;
        }
        if (name == L"SetWindowTextW")
        {
            std::wstring converted;
            const auto text = Text(a[2], ansi, converted);
            if (a[2] && !text) return Fail();
            return BridgeSetWindowTextW(hwnd, text);
        }
        if (name == L"GetClientRect" || name == L"GetWindowRect")
        {
            RECT rect{};
            if (!(name == L"GetClientRect" ? BridgeGetClientRect(hwnd, &rect) : BridgeGetWindowRect(hwnd, &rect)))
                return Fail(BridgeGetLastError());
            return Write(a[2], rect) ? TRUE : Fail();
        }
        if (name == L"InvalidateRect" || name == L"FillRect")
        {
            RECT rect{};
            if (a[2] && !Read(a[2], rect)) return Fail();
            if (name == L"FillRect") return a[2] && BridgeFillRect(dc, &rect, Brush(a[3]));
            if (a[1] && !hwnd) return Fail(ERROR_INVALID_WINDOW_HANDLE);
            return BridgeInvalidateRect(hwnd, a[2] ? &rect : nullptr, a[3]);
        }
        if (name == L"BeginPaint" || name == L"EndPaint")
        {
            Paint32 data{};
            PaintStruct ps{};
            if (!x86_span_mapped(cpu, a[2], sizeof(data))) return Fail();
            if (name == L"BeginPaint")
            {
                const auto result = BridgeBeginPaint(hwnd, &ps);
                if (!result) return Fail(BridgeGetLastError());
                data = {Token(Dc, result), ps.fErase, ps.rcPaint, ps.fRestore, ps.fIncUpdate, {}};
                memcpy(data.reserved, ps.rgbReserved, sizeof(data.reserved));
                Write(a[2], data);
                return data.dc;
            }
            if (!Read(a[2], data)) return Fail();
            ps = {Get<HDC>(Dc, data.dc), data.erase, data.rect, data.restore, data.update, {}};
            memcpy(ps.rgbReserved, data.reserved, sizeof(data.reserved));
            return ps.hdc && BridgeEndPaint(hwnd, &ps);
        }
        if (name == L"GetDC") return Token(Dc, BridgeGetDC(hwnd));
        if (name == L"ReleaseDC") return BridgeReleaseDC(hwnd, Get<HDC>(Dc, a[2]));
        if (name == L"GetSysColor") return BridgeGetSysColor(a[1]);
        if (name == L"GetSysColorBrush") return Token(Object, BridgeGetSysColorBrush(a[1]));
        if (name == L"GetStockObject") return Token(Object, BridgeGetStockObject(a[1]));
        if (name == L"CreateSolidBrush") return Token(Object, BridgeCreateSolidBrush(a[1]));
        if (name == L"DeleteObject")
        {
            if (!BridgeDeleteObject(Get<HGDIOBJ>(Object, a[1]))) return Fail(BridgeGetLastError());
            handles.erase(a[1]);
            return TRUE;
        }
        if (name == L"DeleteDC")
        {
            if (!dc) return Fail(ERROR_INVALID_HANDLE);
            if (!BridgeDeleteDC(dc)) return Fail(BridgeGetLastError());
            handles.erase(a[1]);
            return TRUE;
        }
        if (name == L"SelectObject") return Token(Object, BridgeSelectObject(dc, Get<HGDIOBJ>(Object, a[2])));
        if (name == L"SetBkMode") return BridgeSetBkMode(dc, a[2]);
        if (name == L"SetTextColor") return BridgeSetTextColor(dc, a[2]);
        if (name == L"SetBkColor") return BridgeSetBkColor(dc, a[2]);
        if (name == L"Rectangle") return BridgeRectangle(dc, a[2], a[3], a[4], a[5]);
        if (name == L"Ellipse") return BridgeEllipse(dc, a[2], a[3], a[4], a[5]);
        if (name == L"TextOutW")
        {
            if (ansi && a[5])
            {
                if (a[5] > INT_MAX || !x86_span_mapped(cpu, a[4], a[5])) return Fail();
                const auto src = reinterpret_cast<LPCCH>(cpu->mem.base + a[4]);
                const UINT cp = BridgeGetACP();
                const int n = BridgeMultiByteToWideChar(cp, 0, src, a[5], nullptr, 0);
                if (!n) return Fail(BridgeGetLastError());
                std::wstring text(n, 0);
                if (!BridgeMultiByteToWideChar(cp, 0, src, a[5], text.data(), n)) return Fail(BridgeGetLastError());
                return BridgeTextOutW(dc, a[2], a[3], text.data(), n);
            }
            if (a[5] > INT_MAX || (a[5] && !x86_span_mapped(cpu, a[4], a[5] * 2))) return Fail();
            return BridgeTextOutW(dc, a[2], a[3], reinterpret_cast<LPCWSTR>(cpu->mem.base + a[4]), a[5]);
        }
        return Fail(ERROR_CALL_NOT_IMPLEMENTED);
    }
}}}
