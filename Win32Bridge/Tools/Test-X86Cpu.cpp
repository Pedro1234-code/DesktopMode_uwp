// Run in a VS developer shell from Win32Bridge with clang-repl. This test
// exercises the CPU independently of PE loading, Windows imports and UWP.
#include "../Bridge/X86/Tiramisu/x86_exec.cpp"
#include "../Bridge/X86/Tiramisu/x86_jit.cpp"
#include "../Bridge/X86/GuestX86Tls.h"
#include "../Bridge/X86/GuestX86Heap.h"

int x86_trap_dispatch(x86_context*) { return 0; }

static bool CheckHeap()
{
    using namespace Win32Bridge::Bridge::I386;
    auto cpu = std::make_unique<x86_context>();
    auto memory = std::make_unique<uint8_t[]>(0x40000);
    auto c = cpu.get();
    c->mem.base = memory.get();
    c->mem.map[0] = 2;
    Heap heap;
    heap.Initialize(0x10000, 0x10000, 0x40000);
    uint32_t top = 0x20000;
    auto commit = [&](uint32_t address, uint32_t size)
    {
        if (address != top || !size || (size & 4095) || size > 0x40000 - address) return false;
        top += size;
        for (auto i = address >> 12; i < top >> 12; ++i) c->mem.map[0] |= 1ull << i;
        return true;
    };
    auto call = [&](const wchar_t* name, uint32_t a, uint32_t b = 0, uint32_t n = 0)
    { return CrtCall(c, heap, 1, 0x1000, name, a, b, n, commit); };
    const auto a = call(L"malloc", 17);
    const auto b = call(L"calloc", 32, 2);
    if (!a || !b || a == b || (a & 15) || call(L"_msize", a) != 17 || heap.Free(2, a)) return false;
    if (c->code_epoch != 0) return false;
    c->code_pages[0] = 1ull << (a >> 12);
    if (call(L"memset", a, 'x', 16) != a || call(L"memcpy", b, a, 16) != b ||
        call(L"memcmp", a, b, 16) || call(L"strlen", b) != 16 || call(L"memchr", b, 0, 17) != b + 16) return false;
    if (c->code_epoch != 1 || call(L"memmove", b + 1, b, 16) != b + 1 || call(L"strlen", b) != 17 ||
        call(L"strncmp", a, b, 16)) return false;
    if (heap.Resize(c, 1, a, 64, true, true, commit)) return false;
    const auto moved = heap.Resize(c, 1, a, 6000, true, false, commit);
    if (!moved || moved == a || heap.Size(1, a) != UINT32_MAX || call(L"memcmp", moved, b, 16) ||
        memory[moved + 17] || memory[moved + 5999]) return false;
    if (call(L"realloc", moved, UINT32_MAX) || call(L"_msize", moved) != 6000 ||
        call(L"calloc", UINT32_MAX, 2) || x86_mem_read32(c, 0x1000) != 12) return false;
    if (!heap.Free(1, b) || heap.Free(1, b) || call(L"realloc", moved, 0) || heap.Free(1, moved)) return false;
    if (call(L"calloc", 1, 64) != a || memory[a] || c->execution != X86_EXEC_OK) return false;
    call(L"memcpy", a, 0xfffffff0u, 32);
    return c->execution == X86_EXEC_MEMORY;
}

static bool CheckTls(bool cached)
{
    using namespace Win32Bridge::Bridge::I386;
    auto cpu = std::make_unique<x86_context>();
    auto c = cpu.get();
    struct Cleanup { x86_context* c; ~Cleanup() { x86_jit_free(c); } } cleanup{c};
    uint8_t bytes[0x8000]{};
    c->mem.base = bytes;
    c->mem.map[0] = 0xff;
    c->image_va = 0x1000;
    c->regs.fs_base = 0x3000;
    c->regs.esp = 0x7ff0;
    c->regs.eip = 0x1300;
    c->seh_sentinel = 0x2000;
    c->insn_limit = 10000;
    c->running = 1;
    c->jit_enabled = cached;
    const uint32_t directory[] = {0x1180,0x1184,0x1190,0x11a0,8,0};
    memcpy(bytes + 0x1100, directory, sizeof(directory));
    x86_mem_write32(c, 0x1180, 1234);
    x86_mem_write32(c, 0x1190, 0xffffffff);
    x86_mem_write32(c, 0x11a0, 0x1200);
    memset(bytes + 0x5000, 0xff, 12);
    // Load the TLS vector via FS, read slot zero and store the callback
    // reason in the second DWORD of the static block. Return with ret 12.
    const uint8_t callback[] = {0x64,0xa1,0x2c,0,0,0,0x8b,0x00,0x8b,0x4c,0x24,8,0x89,0x48,4,0xc2,12,0};
    memcpy(bytes + 0x1200, callback, sizeof(callback));
    StaticTls tls;
    const auto parse = [&]() { return tls.Parse(bytes + 0x1000, 0x1000, 4096, 0x100, 24, 4096); };
    if (!parse() || !tls.Install(c, 0x4000, 0x5000) || x86_mem_read32(c, 0x1190) ||
        x86_mem_read32(c, 0x5000) != 1234 || x86_mem_read32(c, 0x5004) || x86_mem_read32(c, 0x5008)) return false;
    std::atomic<bool> stop{false};
    if (!Notify(c, tls, 1, stop) || x86_mem_read32(c, 0x5004) != 1 ||
        !Notify(c, tls, 0, stop) || x86_mem_read32(c, 0x5004) != 0 ||
        c->regs.esp != 0x7ff0 || c->regs.eip != 0x1300) return false;
    StaticTls dll = tls;
    dll.index = 0x1194;
    if (!dll.Install(c, 0x4000, 0x5100, 1) || x86_mem_read32(c, dll.index) != 1 ||
        x86_mem_read32(c, 0x4004) != 0x5100 || x86_mem_read32(c, 0x4000) != 0x5000) return false;
    // DllMain returns the reason and stores the module VA, then pops all three arguments.
    const uint8_t mainCode[] = {0x8b,0x44,0x24,4,0xa3,0x04,0x51,0,0,0x8b,0x44,0x24,8,0xc2,12,0};
    memcpy(bytes + 0x2200, mainCode, sizeof(mainCode));
    if (!CallModule(c, 0x2200, 0x2000, 1, stop, true, 0) || x86_mem_read32(c, 0x5104) != 0x2000 ||
        CallModule(c, 0x2200, 0x2000, 0, stop, true, 0) ||
        !CallModule(c, 0x2200, 0x2000, 0, stop, false, 0) ||
        c->regs.esp != 0x7ff0 || c->regs.eip != 0x1300) return false;
    DynamicTls dynamic;
    x86_mem_write32(c, 0x3f94, 0x6000);
    for (uint32_t i = 0; i < 1088; ++i) if (dynamic.Allocate(c) != i) return false;
    if (dynamic.Allocate(c) != UINT32_MAX || dynamic.Address(c, 64) != 0x6000 ||
        dynamic.Address(c, 63) != 0x3f0c || x86_mem_read32(c, 0x5000) != 1234) return false;
    x86_mem_write32(c, 0x11a0, 0x2000);
    if (parse()) return false;
    x86_mem_write32(c, 0x11a0, 0x1200);
    x86_mem_write32(c, 0x1110, 0xffffffff);
    return !parse();
}

static bool CheckCpu(bool cached)
{
    auto cpu = std::make_unique<x86_context>();
    // xor eax,eax; mov ecx,1000; add eax,ecx; dec ecx; jnz add; hlt
    uint8_t bytes[4096] = {0x31,0xc0,0xb9,0xe8,3,0,0,0x01,0xc8,0x49,0x75,0xfb,0xf4};
    cpu->mem.base = bytes;
    cpu->mem.map[0] = 1;
    cpu->insn_limit = 10000;
    cpu->jit_enabled = cached;
    const auto run = [&](uint32_t expected)
    {
        cpu->running = 1;
        cpu->regs.eip = 0;
        for (int i = 0; i < 10000 && cpu->running; ++i)
        {
            const int step = x86_jit_step(cpu.get());
            if (step < 0 || (!step && x86_step(cpu.get()) < 0)) return false;
        }
        return cpu->execution == X86_EXEC_OK && !cpu->running && cpu->regs.eax == expected;
    };
    const bool first = run(500500);
    x86_mem_write8(cpu.get(), 3, 5);
    x86_mem_write8(cpu.get(), 4, 0);
    const bool second = run(15);
    x86_jit_stats stats{};
    x86_jit_get_stats(cpu.get(), &stats);
    x86_jit_free(cpu.get());
    return first && second && ((stats.blocks > 0) == cached);
}
