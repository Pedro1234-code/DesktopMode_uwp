// Standalone metadata test for clang-repl --Xcc=-I. from Win32Bridge.
// Both fixtures are synthetic data. No code from either image is invoked.
#include "../Bridge/PeImage.cpp"
#include "../Bridge/PeMapper.cpp"
#include "../Bridge/X86/GuestX86Modules.h"

static bool CheckX86Imports()
{
    using namespace Win32Bridge::Bridge::I386;
    const auto kernel = SystemModule(L"KERNEL32");
    const auto api = SystemModule(L"api-ms-win-core-synch-l1-2-0.dll");
    auto cpu = std::make_unique<x86_context>();
    BYTE memory[8192]{};
    cpu->mem.base = memory;
    cpu->mem.map[0] = 3;
    constexpr DWORD stack = 4092;
    const DWORD words[] = {0x12345678, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    memcpy(memory + stack, words, sizeof(words));
    if (!kernel || api != kernel || SystemModule(L"user32.dll") != UserToken || SystemModule(L"gdi32") != GdiToken ||
        SystemModule(L"C:\\other\\kernel32.dll") || Gate(kernel, L"sleep") ||
        Gate(kernel, L"NotAnExport") || Gate(0, L"Sleep")) return false;
    for (size_t i = 0; i < ARRAYSIZE(entries); ++i)
    {
        const auto& item = entries[i];
        const bool callerPops=item.crt || !wcscmp(item.name,L"wsprintfA") || !wcscmp(item.name,L"wsprintfW");
        if (item.words >= ARRAYSIZE(words) || item.PopBytes() != (callerPops ? 4 : 4 * (1 + item.words))) return false;
        cpu->regs.eip = Gate(item.crt ? UcrtToken : item.module, item.name);
        cpu->regs.esp = stack;
        CallFrame frame;
        if (frame.Decode(cpu.get()) != &item || frame.ucrt != item.crt ||
            cpu->regs.esp != stack + item.PopBytes() || cpu->regs.eip != words[0] ||
            memcmp(words, frame.args, sizeof(DWORD) * (item.words + 1))) return false;
        if (item.crt)
        {
            if (Gate(kernel, item.name) || Gate(MsvcrtToken, item.name) != TrapBase + i * 4 ||
                Gate(UcrtToken, item.name) != TrapBase + UcrtOffset + i * 4) return false;
        }
        else if (item.module != kernel)
        {
            if (Gate(kernel, item.name) || Gate(item.module == UserToken ? GdiToken : UserToken, item.name)) return false;
        }
        else if (Gate(api, item.name) != TrapBase + i * 4 || Gate(UcrtToken, item.name) ||
            Gate(KernelBaseToken, item.name) != Gate(kernel, item.name)) return false;
    }
    cpu->regs.esp = stack;
    cpu->mem.map[0] = 1;
    cpu->regs.eip = Gate(kernel, L"HeapAlloc");
    if (CallFrame{}.Decode(cpu.get()) || cpu->regs.esp != stack) return false;
    cpu->regs.eip = Gate(kernel, L"GetProcessHeap") + UcrtOffset;
    if (CallFrame{}.Decode(cpu.get())) return false;
    return SystemModule(L"api-ms-win-crt-heap-l1-1-0.dll") == UcrtToken &&
        SystemModule(L"msvcrt") == MsvcrtToken;
}

template<class Nt, class Word>
static bool CheckPeWidth()
{
    using namespace Win32Bridge::Bridge;
    constexpr bool narrow = sizeof(Word) == 4;
    constexpr Word flag = Word(1) << (sizeof(Word) * 8 - 1);
    constexpr Word base = narrow ? Word(0x400000) : Word(0x140000000ull);
    BYTE file[0x600]{};
    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = 0x80;
    memcpy(file, &dos, sizeof(dos));
    Nt nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = narrow ? IMAGE_FILE_MACHINE_I386 : IMAGE_FILE_MACHINE_AMD64;
    nt.FileHeader.NumberOfSections = 1;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(nt.OptionalHeader);
    auto& header = nt.OptionalHeader;
    header.Magic = narrow ? IMAGE_NT_OPTIONAL_HDR32_MAGIC : IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    header.SizeOfImage = 0x2000;
    header.SizeOfHeaders = 0x200;
    header.ImageBase = base;
    header.SectionAlignment = 0x1000;
    header.FileAlignment = 0x200;
    header.AddressOfEntryPoint = 0x1000;
    header.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    header.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT] = {0x1040, 40};
    header.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC] = {0x1100, 12};
    header.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS] = {0x1140, narrow ? 24u : 40u};
    memcpy(file + 0x80, &nt, sizeof(nt));
    IMAGE_SECTION_HEADER section{};
    section.VirtualAddress = 0x1000;
    section.PointerToRawData = 0x200;
    section.SizeOfRawData = section.Misc.VirtualSize = 0x400;
    memcpy(file + 0x80 + sizeof(nt), &section, sizeof(section));
    IMAGE_IMPORT_DESCRIPTOR imports{};
    imports.OriginalFirstThunk = 0x1080;
    imports.FirstThunk = 0x10a0;
    imports.Name = 0x10c0;
    memcpy(file + 0x240, &imports, sizeof(imports));
    Word lookups[] = {0x10e0, flag | 77, 0};
    memcpy(file + 0x280, lookups, sizeof(lookups));
    memcpy(file + 0x2c0, "kernel32.dll", 13);
    memcpy(file + 0x2e2, "GetTickCount", 13);
    IMAGE_BASE_RELOCATION block{0x1000, 12};
    const WORD fix = ((narrow ? IMAGE_REL_BASED_HIGHLOW : IMAGE_REL_BASED_DIR64) << 12) | 0x140;
    memcpy(file + 0x300, &block, sizeof(block));
    memcpy(file + 0x308, &fix, sizeof(fix));
    const Word address = base + 0x1180;
    memcpy(file + 0x340, &address, sizeof(address));
    file[0x340 + sizeof(address)] = 0x5a;
    PeImageInfo info;
    MappedPeImage mapped;
    std::wstring error;
    if (!PeImage::Inspect(file, sizeof(file), &info) || info.machine != nt.FileHeader.Machine ||
        info.imports.size() != 2 || info.imports[0].name != L"GetTickCount" ||
        !info.imports[1].importedByOrdinal || info.imports[1].ordinal != 77 ||
        info.imports[1].iatRva != 0x10a0 + sizeof(Word) || info.tlsDirectory.VirtualAddress != 0x1140 ||
        !PeMapper::Materialize(file, sizeof(file), &mapped, &error) ||
        !PeMapper::ApplyBaseRelocations(&mapped, base - 0x10000, &error)) return false;
    Word relocated = 0;
    memcpy(&relocated, mapped.bytes.data() + 0x1140, sizeof(relocated));
    if (relocated != address - 0x10000 || mapped.bytes[0x1140 + sizeof(address)] != 0x5a) return false;
    if (narrow && PeMapper::ApplyBaseRelocations(&mapped, 0xfffff000, &error)) return false;
    if constexpr (narrow)
    {
        using namespace Win32Bridge::Bridge::I386;
        // Two DLLs prefer the EXE base. The first imports the second, which
        // imports kernel32. Both expose the same function by name and ordinal.
        auto dll = nt;
        dll.FileHeader.Characteristics = IMAGE_FILE_DLL | IMAGE_FILE_EXECUTABLE_IMAGE;
        dll.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS] = {};
        dll.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT] = {0x1200, 0x80};
        IMAGE_EXPORT_DIRECTORY exports{};
        exports.Base = 77;
        exports.NumberOfFunctions = exports.NumberOfNames = 1;
        exports.AddressOfFunctions = 0x1240;
        exports.AddressOfNames = 0x1244;
        exports.AddressOfNameOrdinals = 0x1248;
        const DWORD tables[] = {0x1000, 0x1250, 0};
        unsigned reads = 0;
        Modules::Reader read = [&](const std::wstring& leaf, std::vector<BYTE>& data) {
            ++reads;
            if (leaf != L"a.dll" && leaf != L"b.dll") return false;
            data.assign(file, file + sizeof(file));
            memcpy(data.data() + 0x80, &dll, sizeof(dll));
            memcpy(data.data() + 0x400, &exports, sizeof(exports));
            memcpy(data.data() + 0x440, tables, sizeof(tables));
            memcpy(data.data() + 0x450, "Value", 6);
            memset(data.data() + 0x284, 0, 4);
            if (leaf == L"a.dll")
            {
                memcpy(data.data() + 0x2c0, "b.dll", 6);
                memcpy(data.data() + 0x2e2, "Value", 6);
            }
            return true;
        };
        Modules graph;
        graph.Start(base, 0x2000);
        ImportedSymbol request{L"a.dll", L"Value"};
        const DWORD target = graph.Resolve(request, read);
        const auto& order = graph.InitializationOrder();
        if (!target || reads != 2 || order.size() != 2 || order[0]->name != L"b.dll" ||
            order[1]->name != L"a.dll" || target != graph.Handle(L"A") + 0x1000) return false;
        request.importedByOrdinal = true;
        request.ordinal = 77;
        if (graph.Resolve(request, read) != target || reads != 2 ||
            graph.Lookup(graph.Handle(L"A.dll"), L"", 77) != target) return false;
        DWORD start, limit;
        graph.HeapRange(start, limit);
        for (auto m : order)
        {
            DWORD bound = 0;
            memcpy(&bound, m->image.bytes.data() + 0x10a0, 4);
            if (m->Base() == base || (m->Base() < limit && m->Base() + 0x2000 > start) ||
                bound != (m == order[0] ? Gate(Kernel32Token, L"GetTickCount") : order[0]->Base() + 0x1000)) return false;
        }
        request.library = L"..\\a.dll";
        if (graph.Resolve(request, read) || reads != 2) return false;
        ImportedSymbol forwarded;
        for (auto invalid : {L"bad", L"a.", L".Value", L"a.#", L"a.#-1", L"a.#65536", L"a.#2a"})
            if (Modules::Forward(invalid, forwarded)) return false;
        graph.reader = [&](const std::wstring& leaf, std::vector<BYTE>& data) {
            if (leaf == L"missing.dll" || !read(L"b.dll", data)) return false;
            const DWORD forwardRva = 0x1260;
            memcpy(data.data() + 0x440, &forwardRva, 4);
            const char* targetName = leaf == L"loop.dll" ? "loop.Value" :
                leaf == L"alias.dll" ? "a.dll.#77" : "kernel32.GetTickCount";
            memcpy(data.data() + 0x460, targetName, strlen(targetName) + 1);
            if (leaf == L"broken.dll") memcpy(data.data() + 0x2c0, "missing.dll", 12);
            return true;
        };
        const DWORD heapEnd = start + 0x10000;
        Modules runtime(graph, start, heapEnd);
        if (runtime.Load(L"missing") || runtime.Load(L"broken")) return false;
        runtime.Rollback(0);
        if (runtime.Handle(L"broken") || runtime.Handle(L"alias") ||
            runtime.Handle(L"a") != graph.Handle(L"a")) return false;
        const DWORD alias = runtime.Load(L"alias");
        if (!alias || (alias >= start && alias < heapEnd) || runtime.Load(L"ALIAS.DLL") != alias ||
            runtime.Lookup(alias, L"Value", 0) != target || graph.Handle(L"alias")) return false;
        request.library = L"clock.dll";
        if (runtime.Resolve(request, runtime.reader) != Gate(Kernel32Token, L"GetTickCount")) return false;
        const size_t checkpoint = runtime.InitializationOrder().size();
        request.library = L"loop.dll";
        if (runtime.Resolve(request, runtime.reader) || runtime.Error().empty()) return false;
        runtime.Rollback(checkpoint);
        if (runtime.Handle(L"loop") || runtime.Handle(L"alias") != alias || !runtime.Handle(L"clock")) return false;
    }
    lookups[1] |= 0x10000;
    memcpy(file + 0x280, lookups, sizeof(lookups));
    if (PeImage::Inspect(file, sizeof(file), &info)) return false;
    nt.FileHeader.Machine = narrow ? IMAGE_FILE_MACHINE_AMD64 : IMAGE_FILE_MACHINE_I386;
    memcpy(file + 0x80, &nt, sizeof(nt));
    return !PeMapper::Materialize(file, sizeof(file), &mapped, &error);
}

static bool CheckPe32() { return CheckPeWidth<IMAGE_NT_HEADERS32, DWORD>(); }
static bool CheckPe64() { return CheckPeWidth<IMAGE_NT_HEADERS64, ULONGLONG>(); }
