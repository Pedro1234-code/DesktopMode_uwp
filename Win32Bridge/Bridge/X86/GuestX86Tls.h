#pragma once
#include "Tiramisu/x86_cpu.h"
#include <vector>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    // All addresses below are guest VAs. Static TLS and TlsAlloc have
    // distinct namespaces even when both happen to use index zero.
    struct StaticTls
    {
        uint32_t initial = 0, initialized = 0, size = 0, index = 0;
        std::vector<uint32_t> callbacks;

        bool Parse(const uint8_t* image, uint32_t base, uint32_t length,
            uint32_t directory, uint32_t directorySize, uint32_t capacity)
        {
            *this = {};
            if (!directory && !directorySize) return true;
            if (!image || !directory || directorySize < 24 || directory > length ||
                directorySize > length - directory || length > UINT32_MAX - base) return false;
            const auto contains = [=](uint32_t va, uint32_t bytes)
            {
                return va >= base && va - base <= length && bytes <= length - (va - base);
            };
            // IMAGE_TLS_DIRECTORY32 uses absolute addresses after relocation.
            uint32_t fields[6];
            memcpy(fields, image + directory, sizeof(fields));
            initial = fields[0];
            if (fields[1] < initial) return false;
            initialized = fields[1] - initial;
            if ((initial && !contains(initial, initialized)) || (!initial && initialized) ||
                initialized > capacity || fields[4] > capacity - initialized) return false;
            size = initialized + fields[4];
            index = fields[2];
            if (!contains(index, 4)) return false;
            if (!fields[3]) return true;
            uint32_t cursor = fields[3];
            for (unsigned i = 0; i < 4096; ++i)
            {
                if (!contains(cursor, 4)) return false;
                uint32_t target = 0;
                memcpy(&target, image + (cursor - base), sizeof(target));
                if (!target) return true;
                if (!contains(target, 1)) return false;
                callbacks.push_back(target);
                cursor += 4;
            }
            return false;
        }

        bool Install(x86_context* cpu, uint32_t vector, uint32_t block, uint32_t slot = 0) const
        {
            if (!index) return true;
            if (slot >= 1024 || vector > UINT32_MAX - slot * 4 ||
                !x86_span_mapped(cpu, index, 4) || !x86_span_mapped(cpu, vector + slot * 4, 4) ||
                !x86_span_mapped(cpu, block, size ? size : 1) ||
                (initialized && !x86_span_mapped(cpu, initial, initialized))) return false;
            if (initialized) memcpy(cpu->mem.base + block, cpu->mem.base + initial, initialized);
            if (size > initialized) memset(cpu->mem.base + block + initialized, 0, size - initialized);
            cpu->tls_array = vector;
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x2c, vector);
            x86_mem_write32(cpu, vector + slot * 4, block);
            x86_mem_write32(cpu, index, slot);
            return cpu->execution == X86_EXEC_OK;
        }
    };

    struct DynamicTls
    {
        bool allocated[1088]{};
        static uint32_t Address(x86_context* cpu, uint32_t slot)
        {
            const uint32_t teb = cpu->regs.fs_base;
            return slot < 64 ? teb + 0xe10 + 4 * slot :
                x86_mem_read32(cpu, teb + 0xf94) + 4 * (slot - 64);
        }
        uint32_t Allocate(x86_context* cpu)
        {
            for (uint32_t i = 0; i < 1088; ++i)
                if (!allocated[i])
                {
                    allocated[i] = true;
                    x86_mem_write32(cpu, Address(cpu, i), 0);
                    return i;
                }
            return UINT32_MAX;
        }
        bool Valid(uint32_t i) const { return i < 1088 && allocated[i]; }
    };

    // Run until the guest returns to the sentinel or terminates the process.
    inline bool Execute(x86_context* cpu, const std::atomic<bool>& cancelled)
    {
        while (cpu->running && cpu->execution == X86_EXEC_OK &&
            cpu->regs.eip != cpu->seh_sentinel && !cancelled.load())
        {
            const int block = x86_jit_step(cpu);
            if (block < 0 || (!block && x86_step(cpu) < 0))
            {
                if (cpu->execution == X86_EXEC_OK) cpu->execution = X86_EXEC_BAD_INSTRUCTION;
                break;
            }
        }
        return !cancelled.load() && cpu->execution == X86_EXEC_OK;
    }

    inline bool CallModule(x86_context* cpu, uint32_t target, uint32_t base, uint32_t reason,
        const std::atomic<bool>& cancelled, bool checkResult, uint32_t reserved)
    {
        const auto saved = cpu->regs;
        if (saved.esp < 16 || !x86_span_mapped(cpu, saved.esp - 16, 16))
        {
            cpu->execution = X86_EXEC_MEMORY;
            return false;
        }
        cpu->regs.esp -= 16;
        const auto sp = cpu->regs.esp;
        x86_mem_write32(cpu, sp, cpu->seh_sentinel);
        x86_mem_write32(cpu, sp + 4, base);
        x86_mem_write32(cpu, sp + 8, reason);
        x86_mem_write32(cpu, sp + 12, reserved);
        cpu->regs.eip = target;
        if (!Execute(cpu, cancelled)) return false;
        if (!cpu->running) return true;
        if (cpu->regs.esp != saved.esp) { cpu->execution = X86_EXEC_GUEST_ERROR; return false; }
        const bool accepted = !checkResult || cpu->regs.eax != 0;
        cpu->regs = saved;
        return accepted;
    }

    inline bool Notify(x86_context* cpu, const StaticTls& tls, uint32_t reason,
        const std::atomic<bool>& cancelled, uint32_t module = 0)
    {
        for (uint32_t target : tls.callbacks)
        {
            if (!CallModule(cpu, target, module ? module : cpu->image_va, reason, cancelled, false, 0)) return false;
            if (!cpu->running) return true;
        }
        return true;
    }
} } }
