// End-to-end interpreter test. The only images used are synthetic PE32 data
// below. The file and console shims are isolated from the real guest session.
#include "Test-X86Files.cpp"
#include "../Bridge/PeImage.cpp"
#include "../Bridge/PeMapper.cpp"
#include "../Bridge/X86/Tiramisu/x86_exec.cpp"
#include "../Bridge/X86/Tiramisu/x86_jit.cpp"
#include "../Bridge/X86/GuestX86.cpp"
#include "Test-X86Gui.h"

namespace Win32Bridge { namespace Bridge {
    DWORD I386::Gui::DesktopCall(const I386::Entry&,const DWORD*,I386::Files&,I386::Heap&,
        std::function<bool(DWORD,DWORD)>) { cpu->execution=X86_EXEC_UNHANDLED_TRAP; return 0; }
    HANDLE I386::DescriptorHandle(int fd) { return fd == 7 ? largeHandle : INVALID_HANDLE_VALUE; }
    LONGLONG I386::InvokeIo(std::wstring_view name, const DWORD* a, IoRequest& q)
    {
        if (name == L"__acrt_iob_func")
        {
            q.stream = reinterpret_cast<void*>(0x1234567800001000ull + a[1]);
            q.descriptor = int(a[1]);
            q.flags = a[1] ? 6 : 5;
            return 0;
        }
        if (name == L"fopen_s" && q.path && !wcscmp(q.path, L"test") && !wcscmp(q.mode, L"rb"))
        {
            q.stream = largeHandle;
            q.descriptor = 7;
            q.flags = 5;
            return 0;
        }
        if (name == L"_fileno" && q.stream == reinterpret_cast<void*>(0x1234567800001001ull))
        { q.descriptor = 1; q.flags = 6; return 1; }
        if (q.stream != largeHandle) { q.error = EBADF; return -1; }
        if (name == L"fclose") { q.stream = nullptr; return 0; }
        q.descriptor = 7;
        q.flags = 5;
        if (name == L"fread" && a[2] == 2 && a[3] == 2) { memcpy(q.buffer, "data", 4); return 2; }
        if (name == L"_ftelli64") return 0x123456789ll;
        if (name == L"fgetpos") { *static_cast<LONGLONG*>(q.buffer) = 0x123456789ll; return 0; }
        q.error = EINVAL;
        return -1;
    }
    void WINAPI BridgeSetLastError(DWORD) {}
    bool InvokeX86KernelAdapter(LPCWSTR, const DWORD*, void* const*, ULONG_PTR&) { return false; }
    bool InvokeX86GdiAdapter(LPCWSTR name, const DWORD* args, void* const* buffers, ULONG_PTR& result)
    {
        if (!wcscmp(name, L"CreateCompatibleDC") && !buffers[0])
            result = reinterpret_cast<ULONG_PTR>(probeDc);
        else if (!wcscmp(name, L"GetDeviceCaps") && buffers[0] == probeDc && args[2] == 88)
            result = 96;
        else if (!wcscmp(name, L"MoveToEx") && buffers[0] == probeDc)
        {
            if (buffers[3]) *static_cast<POINT*>(buffers[3]) = POINT{17, 21};
            result = (buffers[3] != nullptr) == (args[4] != 0);
        }
        else if (!wcscmp(name, L"CreateCompatibleBitmap") && buffers[0] == probeDc)
            result = reinterpret_cast<ULONG_PTR>(probeBitmap);
        else if (!wcscmp(name, L"StretchBlt") && buffers[0] == probeDc && buffers[5] == probeDc)
            result = args[11] == 0xcc0020 && args[10] == 32;
        else return false;
        return true;
    }
    bool InvokeX86UserAdapter(LPCWSTR name, const DWORD*, void* const* buffers, ULONG_PTR& result)
    {
        if (!wcscmp(name, L"GetFocus")) { result = reinterpret_cast<ULONG_PTR>(probeWindow); return true; }
        if (!wcscmp(name, L"IsWindowVisible")) { result = buffers[0] == probeWindow; return true; }
        if (wcscmp(name, L"CopyRect")) return false;
        *static_cast<RECT*>(buffers[0]) = *static_cast<const RECT*>(buffers[1]);
        result = TRUE;
        return true;
    }
    inline const BYTE* probeResources = nullptr;
    GuestResourceScope::GuestResourceScope(const BYTE* base, size_t, const BYTE*, size_t)
        : m_previousBase(probeResources), m_previousSize(0), m_previousSatelliteBase(nullptr), m_previousSatelliteSize(0)
    { probeResources = base; }
    GuestResourceScope::~GuestResourceScope() { probeResources = m_previousBase; }
    GuestResourceStatus FindGuestResource(HMODULE, LPCWSTR type, LPCWSTR name, LANGID, bool, GuestResourceData* out)
    {
        if (probeResources && ULONG_PTR(type) == 11 && ULONG_PTR(name) == 1)
        {
            out->data = probeResources + 0x300;
            out->size = 36;
            return GuestResourceStatus::Success;
        }
        if (!probeResources || ULONG_PTR(type) != 6 || ULONG_PTR(name) != 2) return GuestResourceStatus::NameNotFound;
        out->data = probeResources + 0x200;
        out->size = 10;
        return GuestResourceStatus::Success;
    }
    DWORD WINAPI BridgeGetCurrentProcessId() { return 123; }
    DWORD WINAPI BridgeGetCurrentThreadId() { return 456; }
    DWORD WINAPI BridgeGetTickCount() { return 1; }
    ULONGLONG WINAPI BridgeGetTickCount64() { return 1; }
    void WINAPI BridgeSleep(DWORD) {}
    UINT WINAPI BridgeGetACP() { return CP_UTF8; }
    int WINAPI BridgeMultiByteToWideChar(UINT cp, DWORD flags, LPCCH src, int n, LPWSTR dst, int size)
    { return ::MultiByteToWideChar(cp, flags, src, n, dst, size); }
    int WINAPI BridgeWideCharToMultiByte(UINT cp, DWORD flags, LPCWCH src, int n, LPSTR dst, int size, LPCCH def, LPBOOL used)
    { return ::WideCharToMultiByte(cp, flags, src, n, dst, size, def, used); }
    UINT WINAPI BridgeGetOEMCP() { return CP_UTF8; }
    UINT WINAPI BridgeGetConsoleCP() { return CP_UTF8; }
    UINT WINAPI BridgeGetConsoleOutputCP() { return CP_UTF8; }
    LPWSTR WINAPI BridgeGetCommandLineW() { static wchar_t text[] = L"\"probe app\"  \"two words\""; return text; }
    int GetCrtStartupView(int mode, wchar_t**& argv, wchar_t**& env, const wchar_t*& program)
    {
        static wchar_t exe[] = L"probe app", arg[] = L"two words", var[] = L"NAME=\u00e9";
        static wchar_t* args[] = {exe, arg, nullptr};
        static wchar_t* vars[] = {var, nullptr};
        argv = args;
        env = vars;
        program = L"C:\\probe app.exe";
        return mode == 1 || mode == 2 ? 0 : EINVAL;
    }
}}

static std::vector<BYTE> TestImage(bool dll)
{
    std::vector<BYTE> bytes(0x600);
    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = 0x80;
    memcpy(bytes.data(), &dos, sizeof(dos));
    IMAGE_NT_HEADERS32 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
    nt.FileHeader.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | (dll ? IMAGE_FILE_DLL : 0);
    nt.FileHeader.NumberOfSections = 1;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(nt.OptionalHeader);
    auto& h = nt.OptionalHeader;
    h.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    h.ImageBase = dll ? 0x60000000 : 0x400000;
    h.SizeOfImage = 0x2000;
    h.SizeOfHeaders = h.FileAlignment = 0x200;
    h.AddressOfEntryPoint = h.SectionAlignment = 0x1000;
    h.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    IMAGE_SECTION_HEADER section{};
    section.VirtualAddress = 0x1000;
    section.PointerToRawData = 0x200;
    section.SizeOfRawData = section.Misc.VirtualSize = 0x400;
    if (dll)
    {
        h.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT] = {0x1100,0x80};
        IMAGE_EXPORT_DIRECTORY exports{};
        exports.Base = 77;
        exports.NumberOfFunctions = 1;
        exports.AddressOfFunctions = 0x1140;
        memcpy(bytes.data() + 0x300, &exports, sizeof(exports));
        DWORD function = 0x1040;
        memcpy(bytes.data() + 0x340, &function, 4);
        // DllMain stores the reason. The ordinal returns this value plus 41.
        const BYTE init[] = {0x8b,0x44,0x24,8,0xa3,0x80,0x10,0,0x60,0xc2,12,0};
        const BYTE query[] = {0xa1,0x80,0x10,0,0x60,0x83,0xc0,41,0xc3};
        memcpy(bytes.data() + 0x200, init, sizeof(init));
        memcpy(bytes.data() + 0x240, query, sizeof(query));
    }
    else
    {
        h.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT] = {0x1100,60};
        IMAGE_IMPORT_DESCRIPTOR imports{};
        imports.Name = 0x1180;
        imports.FirstThunk = 0x1140;
        imports.OriginalFirstThunk = 0x1160;
        memcpy(bytes.data() + 0x300, &imports, sizeof(imports));
        imports.Name = 0x1300;
        imports.FirstThunk = 0x1320;
        imports.OriginalFirstThunk = 0x1330;
        memcpy(bytes.data() + 0x300 + sizeof(imports), &imports, sizeof(imports));
        memcpy(bytes.data() + 0x500, "msvcrt.dll", 11);
        const DWORD argcName = 0x1340;
        memcpy(bytes.data() + 0x530, &argcName, 4);
        memcpy(bytes.data() + 0x542, "__argc", 7);
        DWORD names[] = {0x11a0,0x11c0,0};
        memcpy(bytes.data() + 0x360, names, sizeof(names));
        memcpy(bytes.data() + 0x380, "kernel32.dll", 13);
        memcpy(bytes.data() + 0x3a2, "LoadLibraryA", 13);
        memcpy(bytes.data() + 0x3c2, "GetProcAddress", 15);
        memcpy(bytes.data() + 0x280, "late.dll", 9);
        memcpy(bytes.data() + 0x290, "reject.dll", 11);
        h.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT] = {0x1200,64};
        const DWORD descriptor[] = {1,0x1080,0x1260,0x1240,0x1250,0,0,0};
        const DWORD delayed = 0x401040, ordinal = IMAGE_ORDINAL_FLAG32 | 77;
        memcpy(bytes.data() + 0x400, descriptor, sizeof(descriptor));
        memcpy(bytes.data() + 0x440, &delayed, 4);
        memcpy(bytes.data() + 0x450, &ordinal, 4);
        // The rejected DLL and the real DLL require the same fixed base.
        // Call twice through the delay IAT, before and after the thunk patches it.
        const BYTE code[] = {0x68,0x90,0x10,0x40,0,0xff,0x15,0x40,0x11,0x40,0,
            0x85,0xc0,0x74,1,0xc3,0xff,0x15,0x40,0x12,0x40,0,
            0x50,0xff,0x15,0x40,0x12,0x40,0,0x59,0x01,0xc8,
            // Add *__imp___argc via the data IAT slot, without calling it.
            0x8b,0x0d,0x20,0x13,0x40,0,0x03,0x01,0xc3};
        const BYTE thunk[] = {0x68,0x80,0x10,0x40,0,0xff,0x15,0x40,0x11,0x40,0,
            0xa3,0x60,0x12,0x40,0,0x6a,77,0x50,0xff,0x15,0x44,0x11,0x40,0,
            0xa3,0x40,0x12,0x40,0,0xff,0xe0};
        memcpy(bytes.data() + 0x200, code, sizeof(code));
        memcpy(bytes.data() + 0x240, thunk, sizeof(thunk));
    }
    memcpy(bytes.data() + 0x80, &nt, sizeof(nt));
    memcpy(bytes.data() + 0x80 + sizeof(nt), &section, sizeof(section));
    return bytes;
}

static bool CheckCrtStartup()
{
    using namespace Win32Bridge::Bridge::I386;
    PeImageInfo info;
    Modules modules;
    std::atomic<bool> stop{false};
    Session session(info, modules, stop);
    auto c = session.cpu.get();
    c->mem.base = static_cast<BYTE*>(VirtualAllocFromApp(nullptr, size_t(StreamBase) + StreamSize * StreamCount, MEM_RESERVE, PAGE_NOACCESS));
    if (!c->mem.base || !session.Commit(0x1000, 0x4000) || !session.Commit(CrtErrors, 4096)) return false;
    if (!session.Commit(StreamBase, StreamSize * StreamCount)) return false;
    session.streams.Initialize(c);
    session.heap.InitializeRange(0x10000, 0x20000);
    c->bridge = &session;
    c->running = c->jit_enabled = 1;
    c->seh_sentinel = ReturnAddress;
    c->insn_limit = 10000;
    // Append one digit to the trace, then return a status in EAX.
    for (BYTE digit = 1; digit <= 3; ++digit)
    {
        const BYTE code[] = {0xa1,0,0x20,0,0,0x6b,0xc0,10,0x83,0xc0,digit,
            0xa3,0,0x20,0,0,0xb8,BYTE(digit == 2 ? 7 : 0),0,0,0,0xc3};
        memcpy(c->mem.base + 0x1000 + digit * 32, code, sizeof(code));
    }
    auto call = [&](DWORD module, LPCWSTR name, DWORD a = 0, DWORD b = 0, DWORD third = 0, DWORD flags = 0, DWORD fifth = 0) -> DWORD {
        const DWORD args[] = {0x3333, a, b, third, flags, fifth};
        c->regs.esp = 0x4800;
        c->regs.eip = Gate(module, name);
        memcpy(c->mem.base + 0x4800, args, sizeof(args));
        if (x86_trap_dispatch(c) != 1 || c->execution != X86_EXEC_OK ||
            c->regs.esp != 0x4804 || c->regs.eip != 0x3333) return 0xdeadbeef;
        return c->regs.eax;
    };
    auto commit = [&](DWORD va, DWORD bytes) { return session.Commit(va, bytes); };
    if (!session.Commit(Command, 0x30000)) return false;
    const auto command = BridgeGetCommandLineW();
    memcpy(c->mem.base + Command, command, 2 * (wcslen(command) + 1));
    if (!BridgeWideCharToMultiByte(CP_UTF8, 0, command, -1, reinterpret_cast<char*>(c->mem.base + CommandA),
        0x20000, nullptr, nullptr) || !session.startup.Initialize(c, session.heap, commit, Command, CommandA)) return false;
    auto read = [&](DWORD address) { return x86_mem_read32(c, address); };
    const auto memory = c->mem.base;
    const DWORD iob = call(MsvcrtToken, L"__iob_func");
    if (iob != Gate(MsvcrtToken, L"_iob") || call(UcrtToken, L"__acrt_iob_func", 1) != iob + 32 ||
        call(MsvcrtToken, L"_fileno", iob + 32) != 1 || read(iob + 48) != 1 ||
        call(UcrtToken, L"_fileno", iob + 31) != MAXDWORD || read(CrtErrors + 4) != EBADF) return false;
    memcpy(memory + 0x2700, "test", 5);
    memcpy(memory + 0x2710, "rb", 3);
    if (call(UcrtToken, L"fopen_s", 0x2720, 0x2700, 0x2710)) return false;
    const DWORD stream = read(0x2720), token = call(UcrtToken, L"_get_osfhandle", 7);
    if (stream != iob + 96 || read(stream + 16) != 7 || session.files.Lookup(token) != largeHandle ||
        call(UcrtToken, L"fread", 0x4ffe, 2, 2, stream) || read(CrtErrors + 4) != EINVAL ||
        call(UcrtToken, L"fread", 0x4ffc, 2, 2, stream) != 2 || memcmp(memory + 0x4ffc, "data", 4) ||
        call(UcrtToken, L"_ftelli64", stream) != 0x23456789 || c->regs.edx != 1 ||
        call(UcrtToken, L"fgetpos", stream, 0x2731) || read(0x2731) != 0x23456789 || read(0x2735) != 1 ||
        call(UcrtToken, L"fclose", stream) || session.files.Lookup(token) ||
        call(UcrtToken, L"fclose", stream) != MAXDWORD) return false;
    call(UcrtToken, L"_fpreset");
    if (call(UcrtToken, L"_controlfp") != 0x9001f ||
        call(UcrtToken, L"_controlfp_s", 0x2600, 0x200, 0x300) || read(0x2600) != 0x9021f ||
        c->regs.mxcsr != 0x5f80 || c->regs.fpu_cw != 0xa7f) return false;
    // CVTSS2SI must read only four bytes at the end of the committed page.
    // CVTTSS2SI ignores MXCSR rounding. FRNDINT uses the x87 control word.
    const BYTE fp[] = {
        0xf3,0x0f,0x2d,0x05,0xfc,0x4f,0,0, 0xf3,0x0f,0x2c,0x0d,0xfc,0x4f,0,0,
        0xd9,0x05,0xfc,0x4f,0,0, 0xd9,0xfc, 0xd9,0xee, 0xd9,0xeb,
        0x0f,0xae,0x1d,0x04,0x26,0,0, 0x0f,0xae,0x15,0x08,0x26,0,0};
    memcpy(memory + 0x1800, fp, sizeof(fp));
    x86_mem_write32(c, 0x4ffc, 0x40200000); // 2.5
    x86_mem_write32(c, 0x2608, 0x1f80);
    c->regs.eip = 0x1800;
    for (int i = 0; i < 8; ++i) if (x86_step(c) || c->execution != X86_EXEC_OK) return false;
    if (c->regs.eax != 3 || c->regs.ecx != 2 || fpu_st(c, 2) != 3 || fpu_st(c, 1) != 0 ||
        fpu_st(c, 0) < 3.14 || fpu_st(c, 0) > 3.15 || read(0x2604) != 0x5fa0 ||
        c->regs.mxcsr != 0x1f80 || !(call(UcrtToken, L"_control87") & 0x80000000u) ||
        call(UcrtToken, L"_clearfp") != 1 || call(UcrtToken, L"_statusfp") ||
        call(UcrtToken, L"__control87_2", 0, 0x300, 0x2610, 0) != 1 || read(0x2610) != 0x9001f ||
        call(UcrtToken, L"_controlfp_s", 0x2610, MAXDWORD, MAXDWORD) != EINVAL) return false;
    c->regs.eip = 0x1800;
    if (x86_step(c) || c->regs.eax != 2) return false;
    x86_mem_write32(c, 0x4ffc, 0x7fc00000); // NaN
    c->regs.eip = 0x1800;
    if (x86_step(c) || c->regs.eax != 0x80000000 || !(c->regs.mxcsr & 1)) return false;
    memcpy(memory + 0x2801, L"Abca", 10);
    memcpy(memory + 0x2900, L"ABC", 8);
    memcpy(memory + 0x4ffd, "XYZ", 3);
    if (call(MsvcrtToken, L"_wcsnicmp", 0x2801, 0x2900, 3) ||
        call(UcrtToken, L"wcsrchr", 0x2801, 'a') != 0x2807 ||
        call(UcrtToken, L"wcschr", 0x2801, 0) != 0x2809 ||
        call(UcrtToken, L"wcscpy_s", 0x2a00, 8, 0x2801) ||
        call(UcrtToken, L"wcscat_s", 0x2a00, 8, 0x2900) ||
        memcmp(memory + 0x2a00, L"AbcaABC", 16) ||
        call(UcrtToken, L"wcsstr", 0x2a00, 0x2900) != 0x2a08 ||
        call(UcrtToken, L"wcscpy_s", 0x2a00, 4, 0x2801) != ERANGE ||
        x86_mem_read16(c, 0x2a00) || read(CrtErrors + 4) != ERANGE ||
        call(MsvcrtToken, L"strncpy", 0x2b00, 0x4ffd, 3) != 0x2b00 ||
        memcmp(memory + 0x2b00, "XYZ", 3) ||
        call(UcrtToken, L"strncpy_s", 0x2b00, 3, 0x4ffd, MAXDWORD) != 80 ||
        memcmp(memory + 0x2b00, "XY", 3)) return false;
    memcpy(memory + 0x2c00, " -0x8000000000000000!", 22);
    memcpy(memory + 0x2d00, L"4294967296!", 24);
    if (call(UcrtToken, L"_strtoi64", 0x2c00, 0x2e00, 0) != 0 ||
        c->regs.edx != 0x80000000 || read(0x2e00) != 0x2c14 ||
        call(MsvcrtToken, L"wcstoul", 0x2d00, 0x2e00, 10) != MAXDWORD ||
        read(CrtErrors) != ERANGE || read(0x2e00) != 0x2d14 ||
        call(UcrtToken, L"_i64tow_s", 0, 0x80000000, 0x2f00, 21, 10) ||
        memcmp(memory + 0x2f00, L"-9223372036854775808", 42) ||
        call(MsvcrtToken, L"_ultow", MAXDWORD, 0x2f00, 16) != 0x2f00 ||
        memcmp(memory + 0x2f00, L"ffffffff", 18)) return false;
    const DWORD slot = Gate(UcrtToken, L"__argv");
    if (!slot || slot >= TrapBase || Gate(Kernel32Token, L"__argv") ||
        call(UcrtToken, L"__p___argv") != slot || call(UcrtToken, L"__getmainargs", 0x2500, 0x2504, 0x2508) ||
        read(0x2500) != 2 || read(0x2504) != read(slot) || read(read(slot) + 8) ||
        memcmp(c->mem.base + read(read(slot) + 4), "two words", 10) ||
        memcmp(c->mem.base + read(read(0x2508)), "NAME=\xc3\xa9", 8) ||
        call(UcrtToken, L"__getmainargs", 0x2500, 0x2504, 0x4ffe) != EINVAL ||
        call(MsvcrtToken, L"__wgetmainargs", 0x2500, 0x2504, 0x2508, 1) ||
        memcmp(c->mem.base + read(read(0x2504)), L"probe app", 20) ||
        memcmp(c->mem.base + call(MsvcrtToken, L"_get_wide_winmain_command_line"), L"\"two words\"", 24) ||
        memcmp(c->mem.base + call(UcrtToken, L"_get_narrow_winmain_command_line"), "\"two words\"", 12) ||
        call(UcrtToken, L"_set_fmode", 0x8000) || read(Gate(UcrtToken, L"_fmode")) != 0x8000 ||
        read(Gate(MsvcrtToken, L"_fmode")) != 0x4000) return false;
    auto trace = [&] { return x86_mem_read32(c, 0x2000); };
    const DWORD initializers[] = {0x1020, 0, 0x1040, 0x1060};
    memcpy(c->mem.base + 0x2100, initializers, sizeof(initializers));
    if (call(UcrtToken, L"_initterm_e", 0x2100, 0x2110) != 7 || trace() != 12 ||
        call(MsvcrtToken, L"_initterm", 0x2100, 0x2110) || trace() != 12123) return false;
    x86_mem_write32(c, 0x2000, 0);
    // A copied descriptor must not authorize freeing another table's buffer.
    for (unsigned i = 0; i < 10; ++i)
        if (call(UcrtToken, L"_register_onexit_function", 0x2200, 0x1020)) return false;
    memcpy(c->mem.base + 0x2300, c->mem.base + 0x2200, 12);
    if (call(UcrtToken, L"_execute_onexit_table", 0x2300) != MAXDWORD || trace() ||
        call(UcrtToken, L"_execute_onexit_table", 0x2200) || trace() != 1111111111) return false;
    x86_mem_write32(c, 0x2000, 0);
    if (call(UcrtToken, L"_initialize_onexit_table", 0x2200) ||
        call(UcrtToken, L"_register_onexit_function", 0x2200, 0x1020) ||
        call(UcrtToken, L"_register_onexit_function", 0x2200, 0x1040) ||
        call(UcrtToken, L"_execute_onexit_table", 0x2200) || trace() != 21 ||
        x86_mem_read32(c, 0x2200) || call(UcrtToken, L"_execute_onexit_table", 0x2200) ||
        call(MsvcrtToken, L"_onexit", 0x1020) != 0x1020 ||
        call(UcrtToken, L"atexit", 0x1040) || call(UcrtToken, L"at_quick_exit", 0x1060)) return false;
    call(UcrtToken, L"_cexit");
    if (!c->running || trace() != 212) return false;
    call(MsvcrtToken, L"_cexit");
    return trace() == 2121 && call(UcrtToken, L"quick_exit", 42) == 42 && !c->running && trace() == 21213;
}

static bool CheckWorker()
{
    using namespace Win32Bridge::Bridge::I386;
    PeImageInfo info;
    Modules modules;
    std::atomic<bool> stop{false};
    Session session(info,modules,stop);
    auto c=session.cpu.get();
    c->mem.base=static_cast<BYTE*>(VirtualAllocFromApp(nullptr,0x40000,MEM_RESERVE,PAGE_NOACCESS));
    if(!c->mem.base || !session.Commit(0x1000,0x5000)) return false;
    session.heap.InitializeRange(0x10000,0x40000);
    c->bridge=&session;
    c->regs.fs_base=0x2000;
    c->regs.esp=0x5000;
    c->running=c->jit_enabled=1;
    c->insn_limit=10000;
    c->seh_sentinel=0x3000;
    // A stdcall worker returns its argument + 1 and writes its own LastError.
    const BYTE body[]={0x64,0xc7,0x05,0x34,0,0,0,9,0,0,0,0x8b,0x44,0x24,4,0x40,0xc2,4,0};
    memcpy(c->mem.base+0x1000,body,sizeof(body));
    auto call=[&](LPCWSTR name,std::initializer_list<DWORD> values){
        c->regs.eip=Gate(Kernel32Token,name);
        c->regs.esp=0x5000-DWORD(values.size()+1)*4;
        DWORD p=c->regs.esp;
        x86_mem_write32(c,p,0x4000);
        for(DWORD word:values)x86_mem_write32(c,p+=4,word);
        if(x86_trap_dispatch(c)!=1 || c->regs.esp!=0x5000 || c->regs.eip!=0x4000) return DWORD(-1);
        return DWORD(c->regs.eax);
    };
    DWORD h=call(L"CreateThread",{0,65536,0x1000,41,4,0x4010});
    return h && h!=MAXDWORD && x86_mem_read32(c,0x4010) &&
        call(L"WaitForSingleObject",{h,0})==WAIT_TIMEOUT &&
        call(L"ResumeThread",{h})==1 && call(L"WaitForSingleObject",{h,INFINITE})==WAIT_OBJECT_0 &&
        call(L"GetExitCodeThread",{h,0x4014})==TRUE && x86_mem_read32(c,0x4014)==42 &&
        x86_mem_read32(c,0x2034)==0 && call(L"CloseHandle",{h})==TRUE && session.workers.empty();
}

static bool CheckRuntime()
{
    if (!CheckWorker()) return false;
    if (!CheckCrtStartup()) return false;
    auto file = TestImage(false);
    PeImageInfo info;
    MappedPeImage image;
    BindingReport report;
    I386::Modules modules;
    std::wstring error;
    unsigned reads = 0;
    auto read = [&](const std::wstring& leaf, std::vector<BYTE>& bytes) {
        if (leaf != L"late.dll" && leaf != L"reject.dll") return false;
        ++reads;
        bytes = TestImage(true);
        if (leaf == L"reject.dll")
        {
            const BYTE reject[] = {0x31,0xc0,0xc2,12,0};
            memcpy(bytes.data() + 0x200, reject, sizeof(reject));
        }
        return true;
    };
    if (!PeImage::Inspect(file.data(), file.size(), &info) ||
        !PeMapper::Materialize(file.data(), file.size(), &image, &error) ||
        !PrepareX86(image, info, modules, read, report, &error) || report.bound != 3 ||
        report.deferred != 1 || reads) return false;
    std::atomic<bool> stop{false};
    for (unsigned run = 1; run <= 2; ++run)
    {
        int code = -1;
        if (!RunX86(image, info, modules, stop, &code, &error) || code != 86 ||
            reads != 2 * run || modules.Handle(L"late"))
        { printf("run=%u code=%d reads=%u %ls\n", run, code, reads, error.c_str()); return false; }
    }
    return true;
}
