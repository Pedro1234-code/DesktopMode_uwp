#include "GuestX86.h"
#include "GuestX86Tls.h"
#include "GuestX86Files.h"
#include "GuestX86Gui.h"
#include "GuestX86Resources.h"
#include "GuestX86Messages.h"
#include "GuestX86Imports.h"
#include "GuestX86Startup.h"
#include "GuestX86Text.h"
#include "GuestX86Float.h"
#include "GuestX86Streams.h"
#include <string_view>
#include "Tiramisu/x86_cpu.h"
#include "Bridge/Kernel32Shims.h"
#include "Bridge/RuntimeDiagnostics.h"
#include <memory>
#include <cwchar>

using namespace Win32Bridge::Bridge;

namespace
{
    using namespace Win32Bridge::Bridge::I386;
    constexpr DWORD ReturnAddress = 0x7ffd0000u;
    constexpr DWORD Teb = 0x7ffde000u;
    constexpr DWORD Peb = 0x7ffdf000u;
    constexpr DWORD Stack = 0x70000000u;
    constexpr DWORD StackTop = Stack + 0x200000u;
    constexpr DWORD Command = 0x71000000u;
    constexpr DWORD CommandA = Command + 0x10000u;
    constexpr DWORD TlsVector = 0x71030000u;
    constexpr DWORD TlsExpansion = TlsVector + 4096;
    constexpr DWORD CrtErrors = TlsExpansion + 4096;
    // Four independent onexit tables in the committed CRT page (normal
    // and quick termination for each of MSVCRT and UCRT).
    constexpr DWORD ExitTables = CrtErrors + 16;
    static_assert(CrtDataBase >= ExitTables + 64 && CrtDataBase + 128 <= CrtErrors + 4096, "CRT page layout");
    constexpr DWORD ProcessHeapToken = 0x7f040000u;
    constexpr DWORD LocalHeapToken = 0x7f080000u;
    constexpr DWORD TlsBlock = 0x71040000u;
    static_assert(StreamBase == CrtErrors + 4096 && StreamBase + StreamSize * StreamCount <= TlsBlock,
        "Invalid PE32 stream table range");
    constexpr DWORD TlsCapacity = ReturnAddress - TlsBlock;
    bool ReadName(x86_context* cpu, DWORD address, bool wide, std::wstring& name)
    {
        const DWORD width = wide ? 2 : 1;
        for (unsigned i = 0; i < 32768; ++i)
        {
            if (!x86_span_mapped(cpu, address, width)) return false;
            const auto ch = wide ? x86_mem_read16(cpu, address) : x86_mem_read8(cpu, address);
            if (!ch) return true;
            name.push_back(static_cast<wchar_t>(ch));
            address += width;
        }
        return false;
    }

    bool Fail(std::wstring* error, const std::wstring& reason)
    {
        if (error) *error = reason;
        RuntimeDiagnostics::Record(L"PE32: " + reason);
        return false;
    }

    struct Session
    {
        const PeImageInfo& info;
        I386::Modules& modules;
        std::function<DWORD(const std::wstring&, DWORD, DWORD, bool)> resolve;
        const std::atomic<bool>& cancelled;
        I386::Files files;
        I386::Streams streams;
        I386::Resources resources;
        I386::DynamicTls slots;
        I386::Heap heap;
        I386::Startup startup;
        unsigned crtDepth = 0;
        std::unique_ptr<x86_context> cpu;
        Session(const PeImageInfo& metadata, I386::Modules& dlls, const std::atomic<bool>& stop)
            : info(metadata), modules(dlls), cancelled(stop), cpu(std::make_unique<x86_context>()) {}
        ~Session()
        {
            x86_jit_free(cpu.get());
            if (cpu->mem.base) VirtualFree(cpu->mem.base, 0, MEM_RELEASE);
        }
        bool Commit(DWORD address, DWORD size)
        {
            if (!size || (address & 4095) || size > TrapBase - address || address >= TrapBase) return false;
            if (!VirtualAllocFromApp(cpu->mem.base + address, size, MEM_COMMIT, PAGE_READWRITE)) return false;
            for (DWORD p = address >> 12; p <= (address + size - 1) >> 12; ++p)
                cpu->mem.map[p / 64] |= 1ull << (p % 64);
            return true;
        }
        void Decommit(DWORD address, DWORD size)
        {
            NoteWrite(cpu.get(), address, size);
            for (DWORD page = address >> 12; page <= (address + size - 1) >> 12; ++page)
                cpu->mem.map[page / 64] &= ~(1ull << (page % 64));
            VirtualFree(cpu->mem.base + address, size, MEM_DECOMMIT);
        }

        // Cooperative i386 workers share the interpreter and guest address
        // space. No host thread can outlive the session or race a JIT write.
        struct Worker
        {
            x86_regs regs{};
            DWORD memory=0, top=0, result=STILL_ACTIVE;
            ULONGLONG wake=0;
            bool suspended=false, active=false, finished=false, closed=false, started=false;
        };
        static constexpr DWORD WorkerOwner=0x7f110000;
        std::map<DWORD,Worker> workers;
        DWORD nextWorker=0x72000000;
        Worker* current=nullptr;
        bool yield=false;
        std::function<bool(Worker&,bool)> notifyWorker;
        std::vector<StaticTls> threadTemplates;

        DWORD Spawn(const DWORD* a)
        {
            auto c=cpu.get();
            auto fail=[&](DWORD e){ x86_mem_write32(c,c->regs.fs_base+0x34,e);return 0u; };
            if(a[1] || a[5]&~0x10004u) return fail(ERROR_NOT_SUPPORTED);
            if(!a[3] || !x86_span_mapped(c,a[3],1) || (a[6]&&!x86_span_mapped(c,a[6],4)))
                return fail(ERROR_NOACCESS);
            if(a[2]>0x4000000 || workers.size()>=1024) return fail(ERROR_NOT_ENOUGH_MEMORY);
            const DWORD stack=((std::max<DWORD>)(65536,a[2]?a[2]:0x100000)+4095)&~4095u;
            size_t total=stack+12288;
            for(auto& t:threadTemplates) total+=(size_t(t.size)+16)&~size_t(15);
            if(total>MAXDWORD) return fail(ERROR_NOT_ENOUGH_MEMORY);
            auto commit=[&](DWORD p,DWORD length){return Commit(p,length);};
            DWORD p=heap.Allocate(c,WorkerOwner,DWORD(total),true,commit);
            if(!p) return fail(ERROR_NOT_ENOUGH_MEMORY);
            const DWORD token=nextWorker++;
            Worker& worker=workers[token];
            worker.memory=p;
            worker.top=p+stack;
            worker.suspended=(a[5]&4)!=0;
            auto& r=worker.regs;
            r.esp=worker.top-8;r.eip=a[3];r.fs_base=worker.top;
            r.eflags=0x202;r.fpu_cw=0x37f;r.mxcsr=0x1f80;
            memset(r.fpu_tags,3,sizeof(r.fpu_tags));
            x86_mem_write32(c,r.esp,c->seh_sentinel);
            x86_mem_write32(c,r.esp+4,a[4]);
            auto set=[&](DWORD offset,DWORD value){x86_mem_write32(c,r.fs_base+offset,value);};
            set(0,MAXDWORD);set(4,worker.top);set(8,p);set(0x18,r.fs_base);
            set(0x20,BridgeGetCurrentProcessId());set(0x24,token);set(0x30,Peb);
            set(0xf94,r.fs_base+4096);set(0x2c,r.fs_base+8192);
            DWORD block=r.fs_base+12288;
            for(const auto& t:threadTemplates)
            {
                DWORD slot=x86_mem_read32(c,t.index);
                if(slot>=1024){workers.erase(token);heap.Free(WorkerOwner,p);return fail(ERROR_INVALID_DATA);}
                x86_mem_write32(c,r.fs_base+8192+slot*4,block);
                if(t.initialized) memcpy(c->mem.base+block,c->mem.base+t.initial,t.initialized);
                block+=(t.size+16)&~15u;
            }
            if(a[6]) x86_mem_write32(c,a[6],token);
            return token;
        }

        void PumpWorkers()
        {
            auto c=cpu.get();
            const DWORD end=nextWorker;
            for(auto it=workers.begin();it!=workers.end() && it->first<end;)
            {
                auto& w=it->second;
                if(!c->running || cancelled.load() || c->execution!=X86_EXEC_OK) return;
                if(w.active || w.suspended || w.finished || w.wake>BridgeGetTickCount64()){++it;continue;}
                const auto saved=c->regs;
                auto old=current;
                const auto previousTls=c->tls_array;
                const auto oldYield=yield;
                w.active=true;current=&w;c->regs=w.regs;c->tls_array=w.top+8192;
                if(auto gui=CurrentGui()) gui->SwitchError(w.top+0x34);
                yield=false;
                if(!w.started)
                {
                    w.started=true;
                    if(notifyWorker && !notifyWorker(w,true)) c->execution=X86_EXEC_GUEST_ERROR;
                }
                for(unsigned i=0;i<256 && !yield && c->running && c->execution==X86_EXEC_OK &&
                    c->regs.eip!=c->seh_sentinel && !cancelled.load();++i)
                {
                    int step=x86_jit_step(c);
                    if(step<0 || (!step && x86_step(c)<0))
                    {if(c->execution==X86_EXEC_OK)c->execution=X86_EXEC_BAD_INSTRUCTION;break;}
                }
                if(c->regs.eip==c->seh_sentinel && c->execution==X86_EXEC_OK && c->running)
                {
                    w.result=c->regs.eax;
                    w.finished=true;
                    c->regs.esp=w.top-16;
                    if(notifyWorker && !notifyWorker(w,false)) c->execution=X86_EXEC_GUEST_ERROR;
                    heap.Free(WorkerOwner,w.memory);
                }
                w.regs=c->regs;w.active=false;current=old;yield=oldYield;
                c->tls_array=previousTls;
                if(auto gui=CurrentGui()) gui->SwitchError(saved.fs_base+0x34);
                if(!c->running || c->execution!=X86_EXEC_OK) return;
                c->regs=saved;
                if(w.finished && w.closed) it=workers.erase(it); else ++it;
            }
        }
        DWORD WorkerCall(std::wstring_view name,const DWORD* a)
        {
            auto c=cpu.get();
            auto fail=[&](DWORD e,DWORD result){x86_mem_write32(c,c->regs.fs_base+0x34,e);return result;};
            if(name==L"CreateThread") return Spawn(a);
            if(name==L"ExitThread"){c->regs.eip=c->seh_sentinel;return a[1];}
            auto it=workers.find(a[1]);
            if(it==workers.end() || it->second.closed)
                return fail(ERROR_INVALID_HANDLE,name==L"WaitForSingleObject"||name==L"ResumeThread"?MAXDWORD:0);
            auto& worker=it->second;
            if(name==L"CloseHandle")
            {
                worker.closed=true;
                if(worker.finished && !worker.active) workers.erase(it);
                return TRUE;
            }
            if(name==L"ResumeThread"){bool old=worker.suspended;worker.suspended=false;return old;}
            if(name==L"GetExitCodeThread")
            {
                if(!a[2]||!x86_span_mapped(c,a[2],4))return fail(ERROR_NOACCESS,0);
                x86_mem_write32(c,a[2],worker.result);return TRUE;
            }
            const auto start=BridgeGetTickCount64();
            while(!worker.finished)
            {
                if(cancelled.load() || !c->running || c->execution!=X86_EXEC_OK) return WAIT_FAILED;
                if(a[2]!=INFINITE && BridgeGetTickCount64()-start>=a[2]) return WAIT_TIMEOUT;
                if(worker.active) return fail(ERROR_POSSIBLE_DEADLOCK,WAIT_FAILED);
                PumpWorkers();
                if(!workers.count(a[1]))return fail(ERROR_INVALID_HANDLE,WAIT_FAILED);
                if(worker.suspended || worker.wake>BridgeGetTickCount64()) BridgeSleep(1);
            }
            return WAIT_OBJECT_0;
        }

        bool CallCrtCallback(DWORD target, DWORD& result)
        {
            auto c = cpu.get();
            const auto saved = c->regs;
            if (crtDepth >= 64 || saved.esp < 4 || !x86_span_mapped(c, saved.esp - 4, 4))
            {
                c->execution = X86_EXEC_GUEST_ERROR;
                return false;
            }
            // The trap already consumed the caller's return address. A
            // zero-argument cdecl callback can reuse that slot.
            c->regs.esp -= 4;
            x86_mem_write32(c, c->regs.esp, c->seh_sentinel);
            c->regs.eip = target;
            ++crtDepth;
            const bool ok = Execute(c, cancelled);
            --crtDepth;
            if (!ok || !c->running) return false;
            if (c->regs.esp != saved.esp) { c->execution = X86_EXEC_GUEST_ERROR; return false; }
            result = c->regs.eax;
            c->regs = saved;
            return true;
        }

        DWORD InitializeCrt(DWORD start, DWORD end, bool checked)
        {
            auto c = cpu.get();
            if (end < start || ((end - start) & 3) ||
                (end != start && !x86_span_mapped(c, start, end - start)))
            {
                c->execution = X86_EXEC_MEMORY;
                return MAXDWORD;
            }
            for (DWORD p = start; p < end; p += 4)
            {
                if (cancelled.load()) return 0;
                const DWORD target = x86_mem_read32(c, p);
                if (!target) continue;
                DWORD status = 0;
                if (!CallCrtCallback(target, status)) return c->regs.eax;
                if (checked && status) return status;
            }
            return 0;
        }

        // The guest sees three 32-bit pointers, never native function pointers.
        // Associate backing storage with its table so a corrupted descriptor
        // cannot free or resize an unrelated CRT allocation.
        DWORD OnExit(DWORD table, DWORD callback, bool initialize, bool execute)
        {
            auto c = cpu.get();
            const DWORD owner = table | 0x80000000u;
            auto commit = [&](DWORD address, DWORD bytes) { return Commit(address, bytes); };
            for (;;)
            {
                if (cancelled.load() || !table || !x86_span_mapped(c, table, 12)) return MAXDWORD;
                DWORD first = x86_mem_read32(c, table);
                DWORD last = x86_mem_read32(c, table + 4);
                DWORD end = x86_mem_read32(c, table + 8);
                if (initialize && first == end) first = last = end = 0;
                if (execute && first == MAXDWORD) return 0;
                if ((!first && (last || end)) || last < first || end < last || ((last - first) & 3) ||
                    (first && (heap.Size(owner, first) != end - first || first == end ||
                        !x86_span_mapped(c, first, end - first)))) return MAXDWORD;
                if (execute && first != last)
                {
                    last -= 4;
                    const DWORD fn = x86_mem_read32(c, last);
                    x86_mem_write32(c, last, 0);
                    x86_mem_write32(c, table + 4, last);
                    DWORD ignored = 0;
                    if (fn && !CallCrtCallback(fn, ignored)) return c->regs.eax;
                    // A callback can register another handler or drain the table.
                    continue;
                }
                if (execute)
                {
                    heap.Free(owner, first);
                    first = last = end = 0;
                }
                else if (!initialize)
                {
                    if (!callback) return MAXDWORD;
                    if (last == end)
                    {
                        const DWORD used = last - first;
                        if (used > MAXDWORD / 2) return MAXDWORD;
                        const DWORD size = used ? used * 2 : 32;
                        first = first ? heap.Resize(c, owner, first, size, true, false, commit) :
                            heap.Allocate(c, owner, size, true, commit);
                        if (!first) return MAXDWORD;
                        last = first + used;
                        end = first + size;
                    }
                    x86_mem_write32(c, last, callback);
                    last += 4;
                }
                x86_mem_write32(c, table, first);
                x86_mem_write32(c, table + 4, last);
                x86_mem_write32(c, table + 8, end);
                return 0;
            }
        }
    };
}

bool Win32Bridge::Bridge::PrepareX86(MappedPeImage& image, const PeImageInfo& info,
    I386::Modules& modules, const I386::Modules::Reader& read,
    BindingReport& bindings, std::wstring* error)
{
    bindings = {};
    if (info.machine != IMAGE_FILE_MACHINE_I386 || !image.entryPointRva ||
        image.bytes.empty() || image.bytes.size() > Stack - 0x400000u)
        return Fail(error, L"Invalid x86 image or entry point.");
    const auto preferred = image.preferredImageBase;
    const DWORD base = preferred >= 0x10000 && !(preferred & 4095) &&
        preferred + image.bytes.size() <= Stack ? static_cast<DWORD>(preferred) : 0x400000u;
    if (!PeMapper::ApplyBaseRelocations(&image, base, error)) return false;
    image.preferredImageBase = base;
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.bytes.data());
    if (dos->e_lfanew < 0 || static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) > image.bytes.size())
        return Fail(error, L"Truncated x86 NT headers.");
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(image.bytes.data() + dos->e_lfanew);
    if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR &&
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress)
        return Fail(error, L"PE32 CLR startup is not supported yet.");
    modules.Start(base, static_cast<DWORD>(image.bytes.size()));
    modules.reader = read;
    for (size_t i = 0; i < info.imports.size(); ++i)
    {
        const auto& symbol = info.imports[i];
        if (symbol.delayLoaded) { ++bindings.deferred; continue; }
        if (symbol.iatRva > image.bytes.size() - sizeof(DWORD)) return Fail(error, L"Invalid x86 IAT offset.");
        const DWORD gate = modules.Resolve(symbol, read);
        if (!gate)
        {
            ++bindings.unresolved;
            bindings.resolutions.push_back({ImportDisposition::Unsupported, modules.Error()});
            RuntimeDiagnostics::Record(L"PE32: " + modules.Error());
            continue;
        }
        memcpy(image.bytes.data() + symbol.iatRva, &gate, sizeof(gate));
        ++bindings.bound;
        bindings.resolutions.push_back({ImportDisposition::NeedsBridge,
            (gate == StreamBase || (gate >= CrtDataBase && gate < CrtDataBase + 128)) ? L"x86 guest CRT data." :
            gate < TrapBase ? L"x86 guest DLL export." :
            entries[((gate - TrapBase) % UcrtOffset) / 4].CallerPops() ? L"x86 cdecl adapter." : L"x86 stdcall adapter.", gate});
    }
    return !bindings.unresolved || Fail(error, std::to_wstring(bindings.unresolved) + L" unsupported x86 imports. See import log.");
}

int x86_trap_dispatch(x86_context* cpu)
{
    auto& r = cpu->regs;
    if (!x86_is_import(r.eip)) return 0;
    auto& session = *static_cast<Session*>(cpu->bridge);
    CallFrame frame;
    const auto entry = frame.Decode(cpu);
    if (!entry) { cpu->execution = X86_EXEC_UNHANDLED_TRAP; return -1; }
    ++cpu->insn_count;
    const auto& args = frame.args;
    const std::wstring_view name(entry->name);
    auto commit = [&](uint32_t address, uint32_t size) { return session.Commit(address, size); };
    if (name==L"CreateThread" || name==L"ExitThread" || name==L"ResumeThread" || name==L"GetExitCodeThread" ||
        ((name==L"CloseHandle" || name==L"WaitForSingleObject") && session.workers.count(args[1])))
        r.eax=session.WorkerCall(name,args);
    else if (entry->desktop)
    {
        auto gui = CurrentGui();
        if (!gui) { cpu->execution = X86_EXEC_UNHANDLED_TRAP; return -1; }
        const DWORD result = gui->DesktopCall(*entry, args, session.files, session.heap, commit);
        if (cpu->running && cpu->execution == X86_EXEC_OK) r.eax = result;
    }
    else if (entry->generated)
    {
        static_assert(sizeof(RECT) == 16 && sizeof(POINT) == 8 && sizeof(SYSTEMTIME) == 16 &&
            sizeof(FILETIME) == 8 && sizeof(LARGE_INTEGER) == 8 && sizeof(MEMORYSTATUSEX) == 64 &&
            sizeof(TIME_ZONE_INFORMATION) == 172 && sizeof(CPINFO) == 20, "Unexpected Win32 wire layout");
        struct alignas(8) Storage { BYTE data[sizeof(TIME_ZONE_INFORMATION)]; };
        Storage values[MaxArguments];
        void* buffers[MaxArguments]{};
        auto gui = CurrentGui();
        if (entry->returnKind && !gui) { cpu->execution = X86_EXEC_UNHANDLED_TRAP; return -1; }
        // Snapshot inputs before any writes, including aliased RECT arguments.
        // In/out values retain their original bytes if the shim leaves them alone.
        for (unsigned i = 0; i < entry->words; ++i)
        {
            const short field = entry->layout[i];
            if (!field || (!args[i+1] && (entry->optionalOutputs & (1u << i)))) continue;
            if (field <= WindowHandle)
            {
                if (!args[i+1] && (field == OptionalWindowHandle || field == OptionalDcHandle)) continue;
                if (!gui || !(buffers[i] = gui->DecodeHandle(field, args[i+1])))
                {
                    const bool window = field == WindowHandle || field == OptionalWindowHandle;
                    x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, window ? ERROR_INVALID_WINDOW_HANDLE : ERROR_INVALID_HANDLE);
                    r.eax = name == L"GetPixel" || name == L"GetBkColor" || name == L"GetTextColor" ||
                        name == L"GetNearestColor" || name == L"GetTextAlign" || name == L"SetTextAlign" ||
                        name == L"GetDlgCtrlID" ? MAXDWORD : 0;
                    return 1;
                }
                continue;
            }
            const DWORD size = DWORD(field < 0 ? -field : field);
            if (!args[i+1] || size > sizeof(values[i].data) || !x86_span_mapped(cpu, args[i+1], size))
            {
                r.eax = name == L"GetTimeZoneInformation" ? MAXDWORD : 0;
                x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_NOACCESS);
                return 1;
            }
            buffers[i] = values[i].data;
            memcpy(buffers[i], cpu->mem.base + args[i+1], size);
        }
        const auto invoke = entry->module == GdiToken ? InvokeX86GdiAdapter :
            entry->module == UserToken ? InvokeX86UserAdapter : InvokeX86KernelAdapter;
        const DWORD previous = BridgeGetLastError();
        BridgeSetLastError(x86_mem_read32(cpu, cpu->regs.fs_base + 0x34));
        ULONG_PTR result = 0;
        const bool handled = invoke(entry->name, args, buffers, result);
        const DWORD status = BridgeGetLastError();
        BridgeSetLastError(previous);
        if (!handled) { cpu->execution = X86_EXEC_UNHANDLED_TRAP; return -1; }
        if (cpu->running && cpu->execution == X86_EXEC_OK)
        {
            for (unsigned i = 0; i < entry->words; ++i)
            {
                if (!buffers[i] || entry->layout[i] <= 0) continue;
                const DWORD size = DWORD(entry->layout[i]);
                memcpy(cpu->mem.base + args[i+1], buffers[i], size);
                NoteWrite(cpu, args[i+1], size);
            }
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, status);
            r.eax = entry->returnKind ? gui->EncodeHandle(entry->returnKind, result) : static_cast<DWORD>(result);
        }
    }
    else if (name == L"LoadStringW" || name == L"LoadStringA" || name.find(L"Resource") != std::wstring_view::npos)
        r.eax = session.resources.Call(cpu, session.modules, name, args, cpu->regs.fs_base + 0x34);
    else if (entry->module == UserToken || entry->module == GdiToken)
    {
        auto gui = CurrentGui();
        if (!gui) { cpu->execution = X86_EXEC_UNHANDLED_TRAP; return -1; }
        const DWORD result = gui->Call(name, args);
        if (cpu->running && cpu->execution == X86_EXEC_OK) r.eax = result;
    }
    else if (entry->io)
        r.eax = session.streams.Call(cpu, session.files, frame.ucrt, CrtErrors + (frame.ucrt ? 4 : 0), name, args);
    else if (entry->text != TextOp::Other)
        r.eax = CallCrtText(cpu, *entry, args, CrtErrors + (frame.ucrt ? 4 : 0));
    else if (entry->crt)
    {
        const DWORD table = ExitTables + (frame.ucrt ? 32 : 0);
        if (name == L"_controlfp" || name == L"_controlfp_s" || name == L"_control87" ||
            name == L"__control87_2" || name == L"_set_controlfp" || name == L"_statusfp" ||
            name == L"_statusfp2" || name == L"_clearfp" || name == L"_fpreset" || name == L"fpreset")
            r.eax = FloatControl::Call(cpu, name, args, CrtErrors + (frame.ucrt ? 4 : 0));
        else if (name == L"_amsg_exit" || name == L"?terminate@@YAXXZ" || name == L"abort")
        {
            RuntimeDiagnostics::Record(L"PE32: fatal CRT termination via " + std::wstring(name) +
                (name == L"_amsg_exit" ? L" message " + std::to_wstring(args[1]) : L""));
            r.eax = name == L"_amsg_exit" ? 255 : 3;
            cpu->running = 0;
        }
        else if (name == L"_initterm" || name == L"_initterm_e")
            r.eax = session.InitializeCrt(args[1], args[2], name == L"_initterm_e");
        else if (name == L"_initialize_onexit_table" || name == L"_register_onexit_function" ||
                 name == L"_execute_onexit_table")
            r.eax = session.OnExit(args[1], args[2], name == L"_initialize_onexit_table", name == L"_execute_onexit_table");
        else if (name == L"atexit" || name == L"_onexit" || name == L"_crt_atexit" ||
                 name == L"at_quick_exit" || name == L"_crt_at_quick_exit")
        {
            const bool quick = name == L"at_quick_exit" || name == L"_crt_at_quick_exit";
            const DWORD status = session.OnExit(table + (quick ? 16 : 0), args[1], false, false);
            r.eax = name == L"_onexit" ? (status ? 0 : args[1]) : status;
        }
        else if (name == L"exit" || name == L"_cexit" || name == L"quick_exit" ||
                 name == L"_exit" || name == L"_Exit" || name == L"_c_exit")
        {
            if (name == L"exit" || name == L"_cexit" || name == L"quick_exit")
                session.OnExit(table + (name == L"quick_exit" ? 16 : 0), 0, false, true);
            if (cpu->running && cpu->execution == X86_EXEC_OK && name != L"_cexit" && name != L"_c_exit")
            {
                r.eax = args[1];
                cpu->running = 0;
            }
        }
        else
        {
            DWORD result = 0;
            if (!session.startup.Call(cpu, session.heap, commit, frame.ucrt, name, args, result))
                result = CrtCall(cpu, session.heap, frame.ucrt ? UcrtToken : MsvcrtToken,
                    CrtErrors + (frame.ucrt ? 4 : 0), name, args[1], args[2], args[3], commit);
            r.eax = result;
        }
    }
    else if (name == L"TerminateProcess")
    {
        if (args[1] == MAXDWORD) { r.eax = args[2]; cpu->running = 0; }
        else { r.eax = FALSE; x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_INVALID_HANDLE); }
    }
    else if (name == L"SetUnhandledExceptionFilter")
    {
        r.eax = cpu->unhandled_filter;
        cpu->unhandled_filter = args[1];
    }
    else if (name == L"UnhandledExceptionFilter")
    {
        if (!cpu->unhandled_filter || !args[1] || !x86_span_mapped(cpu, args[1], 8)) r.eax = 0;
        else
        {
            const uint32_t pointers = args[1];
            r.eax = x86_call_guest(cpu, cpu->unhandled_filter, &pointers, 1);
        }
    }
    else if (name == L"RaiseException")
    {
        uint32_t data[15]{};
        const DWORD count = args[4] ? (std::min<DWORD>)(args[3], 15) : 0;
        if (count && !x86_span_mapped(cpu, args[4], count * 4))
        { cpu->execution = X86_EXEC_MEMORY; return -1; }
        if (count) memcpy(data, cpu->mem.base + args[4], count * 4);
        if (x86_raise_seh(cpu, args[1], args[2] & 1, r.eip, count, data) != 0)
        {
            RuntimeDiagnostics::Record(L"PE32: unhandled RaiseException code " + std::to_wstring(args[1]));
            cpu->execution = X86_EXEC_GUEST_ERROR;
            return -1;
        }
    }
    else if (name == L"HeapSetInformation")
    {
        // HeapEnableTerminationOnCorruption is a process policy. Leave host policy unchanged.
        r.eax = args[2] == 1 && !args[3] && !args[4] && (!args[1] || args[1] == ProcessHeapToken);
        if (!r.eax) x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, args[2] == 1 ? ERROR_INVALID_PARAMETER : ERROR_NOT_SUPPORTED);
    }
    else if (name == L"FormatMessageW" || name == L"FormatMessageA")
        r.eax = I386::Messages::Format(cpu, session.modules, session.resources, session.heap, commit,
            LocalHeapToken, cpu->regs.fs_base + 0x34, args, name.back() == L'A');
    else if (name == L"LocalAlloc")
    {
        if (args[1] & ~0x40u)
        { r.eax = 0; x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_NOT_SUPPORTED); }
        else
        {
            r.eax = session.heap.Allocate(cpu, LocalHeapToken, args[2], (args[1] & 0x40) != 0, commit);
            if (!r.eax) x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_NOT_ENOUGH_MEMORY);
        }
    }
    else if (name == L"LocalFree" || name == L"LocalSize")
    {
        const DWORD bytes = session.heap.Size(LocalHeapToken, args[1]);
        const bool release = name == L"LocalFree";
        if (bytes == MAXDWORD && !(release && !args[1]))
        {
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_INVALID_HANDLE);
            r.eax = release ? args[1] : 0;
        }
        else if (release) { session.heap.Free(LocalHeapToken, args[1]); r.eax = 0; }
        else r.eax = bytes;
    }
    else if (name == L"GetProcessHeap") r.eax = ProcessHeapToken;
    else if (name == L"HeapAlloc" || name == L"HeapReAlloc" || name == L"HeapFree" ||
             name == L"HeapSize" || name == L"HeapValidate")
    {
        const DWORD flags = args[2];
        const DWORD allowed = HEAP_NO_SERIALIZE | (name == L"HeapAlloc" || name == L"HeapReAlloc" ? HEAP_ZERO_MEMORY : 0)
            | (name == L"HeapReAlloc" ? HEAP_REALLOC_IN_PLACE_ONLY : 0);
        if (args[1] != ProcessHeapToken || (flags & ~allowed))
        {
            r.eax = name == L"HeapSize" ? MAXDWORD : 0;
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, args[1] != ProcessHeapToken ? ERROR_INVALID_HANDLE : ERROR_NOT_SUPPORTED);
        }
        else if (name == L"HeapAlloc")
            r.eax = session.heap.Allocate(cpu, args[1], args[3], !!(flags & HEAP_ZERO_MEMORY), commit);
        else if (name == L"HeapReAlloc")
            r.eax = session.heap.Resize(cpu, args[1], args[3], args[4], !!(flags & HEAP_ZERO_MEMORY),
                !!(flags & HEAP_REALLOC_IN_PLACE_ONLY), commit);
        else if (name == L"HeapFree") r.eax = session.heap.Free(args[1], args[3]);
        else if (name == L"HeapValidate") r.eax = !args[3] || session.heap.Size(args[1], args[3]) != MAXDWORD;
        else r.eax = session.heap.Size(args[1], args[3]);
    }
    else if (name == L"ExitProcess") { r.eax = args[1]; cpu->running = 0; }
    else if (name == L"GetCurrentProcessId") r.eax = BridgeGetCurrentProcessId();
    else if (name == L"GetCurrentThreadId") r.eax = session.current?x86_mem_read32(cpu,r.fs_base+0x24):BridgeGetCurrentThreadId();
    else if (name == L"GetCurrentProcess") r.eax = 0xffffffffu;
    else if (name == L"GetCurrentThread") r.eax = 0xfffffffeu;
    else if (name == L"GetTickCount") r.eax = BridgeGetTickCount();
    else if (name == L"GetTickCount64")
    {
        const auto ticks = BridgeGetTickCount64();
        r.eax = static_cast<DWORD>(ticks);
        r.edx = static_cast<DWORD>(ticks >> 32);
    }
    else if (name == L"GetLastError") r.eax = x86_mem_read32(cpu, cpu->regs.fs_base + 0x34);
    else if (name == L"SetLastError") x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, args[1]);
    else if (name == L"GetModuleHandleA" || name == L"GetModuleHandleW" ||
             name == L"LoadLibraryA" || name == L"LoadLibraryW" ||
             name == L"LoadLibraryExA" || name == L"LoadLibraryExW")
    {
        std::wstring library;
        r.eax = 0;
        if (args[2] || args[3]) x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_NOT_SUPPORTED);
        else if (!args[1] && name.front() == L'G') r.eax = cpu->image_va;
        else if (!args[1] || !ReadName(cpu, args[1], name.back() == L'W', library))
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_INVALID_PARAMETER);
        else if (!(r.eax = SystemModule(library)) && !(r.eax = session.modules.Handle(library)))
        {
            if (name.front() == L'L') r.eax = session.resolve(library, 0, 0, true);
            else x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_MOD_NOT_FOUND);
        }
    }
    else if (name == L"FreeLibrary")
    {
        // Built-in modules stay resident for the entire process.
        r.eax = args[1] == Kernel32Token || args[1] == KernelBaseToken ||
            args[1] == UserToken || args[1] == GdiToken ||
            args[1] == AdvapiToken || args[1] == OleToken ||
            args[1] == ShellToken || args[1] == ControlsToken ||
            args[1] == MsvcrtToken || args[1] == UcrtToken || session.modules.Contains(args[1]);
        if (!r.eax) x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_INVALID_HANDLE);
    }
    else if (name == L"GetProcAddress")
    {
        std::wstring proc;
        const bool ordinal = args[2] <= 0xffff;
        r.eax = 0;
        if (!ordinal && !ReadName(cpu, args[2], false, proc))
        {
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_NOACCESS);
            return 1;
        }
        if (args[1] == cpu->image_va)
        {
            for (const auto& item : session.info.exports)
                if ((ordinal ? item.ordinal == args[2] : !proc.empty() && item.name == proc) &&
                    item.rva && item.rva < cpu->image_size)
                {
                    r.eax = item.forwarder.empty() ? cpu->image_va + item.rva :
                        session.resolve(item.forwarder, 0, 0, false);
                    break;
                }
        }
        else if (session.modules.Contains(args[1]))
            r.eax = session.resolve(proc, args[1], ordinal ? args[2] : MAXDWORD, false);
        else if (!ordinal) r.eax = Gate(args[1], proc);
        if (!r.eax) x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_PROC_NOT_FOUND);
    }
    else if (name == L"TlsAlloc")
    {
        r.eax = session.slots.Allocate(cpu);
        if (r.eax == TLS_OUT_OF_INDEXES) x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_NO_MORE_ITEMS);
    }
    else if (name == L"TlsGetValue" || name == L"TlsSetValue" || name == L"TlsFree")
    {
        const DWORD slot = args[1];
        if (!session.slots.Valid(slot))
        {
            r.eax = 0;
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_INVALID_PARAMETER);
        }
        else if (name == L"TlsGetValue")
        {
            r.eax = x86_mem_read32(cpu, session.slots.Address(cpu, slot));
            x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, ERROR_SUCCESS);
        }
        else
        {
            const bool release = name == L"TlsFree";
            x86_mem_write32(cpu, session.slots.Address(cpu, slot), release ? 0 : args[2]);
            if (release) session.slots.allocated[slot] = false;
            r.eax = TRUE;
        }
    }
    else if (name == L"GetCommandLineW") r.eax = Command;
    else if (name == L"GetCommandLineA") r.eax = CommandA;
    else if (name == L"GetACP") r.eax = BridgeGetACP();
    else if (name == L"MultiByteToWideChar" || name == L"WideCharToMultiByte")
    {
        const bool wideInput = name == L"WideCharToMultiByte";
        const DWORD sourceWidth = wideInput ? 2 : 1, destWidth = wideInput ? 1 : 2;
        auto fail = [&](DWORD code) { r.eax = 0; x86_mem_write32(cpu, cpu->regs.fs_base + 0x34, code); return 1; };
        if (!args[4] || (args[4] > INT_MAX && args[4] != MAXDWORD) || args[6] > INT_MAX)
            return fail(ERROR_INVALID_PARAMETER);
        DWORD count = args[4];
        if (count == MAXDWORD)
        {
            count = 0;
            for (;;)
            {
                if (count == INT_MAX || count > (MAXDWORD - args[3]) / sourceWidth) return fail(ERROR_NOACCESS);
                const DWORD p = args[3] + count++ * sourceWidth;
                if (!x86_span_mapped(cpu, p, sourceWidth)) return fail(ERROR_NOACCESS);
                if (!(wideInput ? x86_mem_read16(cpu, p) : x86_mem_read8(cpu, p))) break;
            }
        }
        if (!x86_span_mapped(cpu, args[3], count * sourceWidth) ||
            (args[6] && !x86_span_mapped(cpu, args[5], args[6] * destWidth)) ||
            (args[7] && !x86_span_mapped(cpu, args[7], 2)) ||
            (args[8] && !x86_span_mapped(cpu, args[8], 4))) return fail(ERROR_NOACCESS);
        auto src = cpu->mem.base + args[3];
        auto dst = args[6] ? cpu->mem.base + args[5] : nullptr;
        BOOL substituted = FALSE;
        const int result = wideInput ?
            BridgeWideCharToMultiByte(args[1], args[2], reinterpret_cast<LPCWCH>(src), count,
                reinterpret_cast<LPSTR>(dst), args[6], args[7] ? reinterpret_cast<LPCCH>(cpu->mem.base + args[7]) : nullptr,
                args[8] ? &substituted : nullptr) :
            BridgeMultiByteToWideChar(args[1], args[2], reinterpret_cast<LPCCH>(src), count,
                reinterpret_cast<LPWSTR>(dst), args[6]);
        if (dst) NoteWrite(cpu, args[5], args[6] * destWidth);
        if (!result) return fail(BridgeGetLastError());
        if (args[8]) x86_mem_write32(cpu, args[8], substituted);
        r.eax = result;
    }
    else if (name == L"GetOEMCP") r.eax = BridgeGetOEMCP();
    else if (name == L"GetConsoleCP") r.eax = BridgeGetConsoleCP();
    else if (name == L"GetConsoleOutputCP") r.eax = BridgeGetConsoleOutputCP();
    else if (name == L"Sleep" && session.current)
    {
        session.current->wake=args[1]==INFINITE?UINT64_MAX:BridgeGetTickCount64()+args[1];
        session.yield=true;
    }
    else if (name == L"Sleep")
    {
        DWORD left = args[1];
        do {
            const DWORD slice = (std::min<DWORD>)(left, 25);
            if(!session.workers.empty()) session.PumpWorkers();
            BridgeSleep(slice);
            if (args[1] != INFINITE) left -= slice;
        } while (left && !session.cancelled.load());
    }
    else
    {
        const DWORD errorCell = cpu->regs.fs_base + 0x34;
        r.eax = FileCall(cpu, session.files, name, args, errorCell);
        const bool failed = ((name == L"CreateFileW" || name == L"CreateFileA") && r.eax == MAXDWORD) ||
            ((name == L"GetTempPathW" || name == L"WriteFile") && r.eax == 0);
        if (failed)
            RuntimeDiagnostics::Record(L"PE32: " + std::wstring(name) +
                L" failed, Win32 error " + std::to_wstring(x86_mem_read32(cpu, errorCell)));
    }
    return 1;
}

bool Win32Bridge::Bridge::RunX86(const MappedPeImage& image, const PeImageInfo& info,
    const I386::Modules& modules,
    const std::atomic<bool>& cancelled, int* exitCode, std::wstring* error)
{
    DWORD heapStart, heapEnd;
    modules.HeapRange(heapStart, heapEnd);
    // Keep part of the free address space available for LoadLibrary after startup.
    heapEnd -= ((heapEnd - heapStart) / 3) & ~65535u;
    I386::Modules runtime(modules, heapStart, heapEnd);
    Session session(info, runtime, cancelled);
    auto c = session.cpu.get();
    I386::Gui gui(c, cancelled, Teb + 0x34);
    c->bridge = &session;
    c->image_va = static_cast<DWORD>(image.preferredImageBase);
    c->image_size = static_cast<DWORD>(image.bytes.size());
    c->mem.base = static_cast<BYTE*>(VirtualAllocFromApp(nullptr, size_t(1) << 32, MEM_RESERVE, PAGE_NOACCESS));
    if (!c->mem.base || !session.Commit(c->image_va, c->image_size) ||
        !session.Commit(Stack, StackTop - Stack) || !session.Commit(Teb, 8192) ||
        !session.Commit(Command, 0x30000) || !session.Commit(ReturnAddress, 4096) ||
        !session.Commit(TlsVector, 12288) || !session.Commit(StreamBase, StreamSize * StreamCount))
        return Fail(error, L"Cannot reserve PE32 address space or commit initial guest pages.");
    memcpy(c->mem.base + c->image_va, image.bytes.data(), c->image_size);
    session.heap.InitializeRange(heapStart, heapEnd);
    session.streams.Initialize(c);
    for (auto dll : modules.InitializationOrder())
    {
        const DWORD size = static_cast<DWORD>(dll->image.bytes.size());
        if (!session.Commit(dll->Base(), size)) return Fail(error, L"Cannot commit " + dll->name);
        memcpy(c->mem.base + dll->Base(), dll->image.bytes.data(), size);
    }
    const auto command = BridgeGetCommandLineW();
    if (!command || wcslen(command) >= 32768 ||
        !WideCharToMultiByte(BridgeGetACP(), 0, command, -1, reinterpret_cast<char*>(c->mem.base + CommandA),
            0x20000, nullptr, nullptr)) return Fail(error, L"Invalid x86 command line.");
    memcpy(c->mem.base + Command, command, (wcslen(command) + 1) * sizeof(wchar_t));
    auto commitStartup = [&](DWORD address, DWORD length) { return session.Commit(address, length); };
    if (!session.startup.Initialize(c, session.heap, commitStartup, Command, CommandA))
        return Fail(error, L"Cannot initialize PE32 CRT arguments and environment.");
    c->regs.fs_base = Teb;
    c->regs.eflags = 0x202;
    c->regs.fpu_cw = 0x37f;
    c->regs.mxcsr = 0x1f80;
    memset(c->regs.fpu_tags, 3, sizeof(c->regs.fpu_tags));
    c->regs.esp = StackTop - 4;
    c->regs.eip = c->image_va + image.entryPointRva;
    c->seh_sentinel = ReturnAddress;
    x86_mem_write32(c, c->regs.esp, ReturnAddress);
    x86_mem_write8(c, ReturnAddress, 0xf4);
    x86_mem_write32(c, Teb, MAXDWORD);
    x86_mem_write32(c, Teb + 4, StackTop);
    x86_mem_write32(c, Teb + 8, Stack);
    x86_mem_write32(c, Teb + 0x18, Teb);
    x86_mem_write32(c, Teb + 0x20, BridgeGetCurrentProcessId());
    x86_mem_write32(c, Teb + 0x24, BridgeGetCurrentThreadId());
    x86_mem_write32(c, Teb + 0x30, Peb);
    x86_mem_write32(c, Peb + 8, c->image_va);
    x86_mem_write32(c, Peb + 0x18, ProcessHeapToken);
    x86_mem_write32(c, Teb + 0xf94, TlsExpansion);
    I386::StaticTls tls;
    DWORD tlsCursor = TlsBlock, slot = 0;
    auto install = [&](I386::StaticTls& data, const MappedPeImage& mapped, const PeImageInfo& metadata) {
        if (!data.Parse(mapped.bytes.data(), static_cast<DWORD>(mapped.preferredImageBase),
            static_cast<DWORD>(mapped.bytes.size()), metadata.tlsDirectory.VirtualAddress,
            metadata.tlsDirectory.Size, TlsCapacity - (tlsCursor - TlsBlock))) return false;
        if (!data.index) return true;
        const DWORD bytes = data.size ? data.size : 1;
        if (tlsCursor == ReturnAddress || !session.Commit(tlsCursor, bytes) ||
            !data.Install(c, TlsVector, tlsCursor, slot++)) return false;
        tlsCursor += (bytes + 4095) & ~4095u;
        return true;
    };
    if (!install(tls, image, info))
        return Fail(error, L"Invalid x86 TLS directory or unavailable TLS memory.");
    const auto& order = modules.InitializationOrder();
    std::vector<I386::StaticTls> dllTls(order.size());
    for (size_t i = 0; i < order.size(); ++i)
        if (!install(dllTls[i], order[i]->image, order[i]->info))
            return Fail(error, L"Invalid x86 TLS or unavailable memory for " + order[i]->name);
    c->running = c->jit_enabled = 1;
    c->insn_limit = UINT64_MAX;
    RuntimeDiagnostics::Record(L"PE32: entering i386 guest using cached decoded blocks.");
    auto notifyDll = [&](const I386::Module& dll, const I386::StaticTls& data, DWORD reason, DWORD reserved) {
        if (!I386::Notify(c, data, reason, cancelled, dll.Base())) return false;
        if (!c->running || !dll.image.entryPointRva) return true;
        return I386::CallModule(c, dll.Base() + dll.image.entryPointRva, dll.Base(),
            reason, cancelled, reason == DLL_PROCESS_ATTACH, reserved);
    };
    struct Attached { const I386::Module* dll; const I386::StaticTls* data; };
    std::vector<Attached> active;
    active.reserve(order.size() + 256);
    std::vector<I386::StaticTls> extraTls;
    extraTls.reserve(256);
    const auto& extra = runtime.InitializationOrder();
    bool loading = false;
    if(tls.index) session.threadTemplates.push_back(tls);
    for(auto& t:dllTls) if(t.index) session.threadTemplates.push_back(t);
    session.notifyWorker=[&](Session::Worker&,bool attach){
        const DWORD reason=attach?DLL_THREAD_ATTACH:DLL_THREAD_DETACH;
        const size_t count=active.size();
        if(!attach && !I386::Notify(c,tls,reason,cancelled)) return false;
        for(size_t i=0;i<count;++i)
        {
            const auto dll=active[attach?i:count-1-i];
            if(!notifyDll(*dll.dll,*dll.data,reason,0)) return false;
        }
        return !attach || I386::Notify(c,tls,reason,cancelled);
    };
    session.resolve = [&](const std::wstring& text, DWORD base, DWORD ordinal, bool load) -> DWORD {
        // The linker's delay helper calls LoadLibrary and GetProcAddress here.
        // Do not recursively map another graph during an in-flight attach.
        if (loading)
        {
            if (base)
            {
                auto dll = runtime.ByBase(base);
                if (dll) for (const auto& item : dll->info.exports)
                    if ((text.empty() ? item.ordinal == ordinal : item.name == text) &&
                        item.forwarder.empty() && item.rva && item.rva < dll->image.bytes.size())
                        return base + item.rva;
            }
            x86_mem_write32(c, c->regs.fs_base + 0x34, ERROR_BUSY);
            return 0;
        }
        loading = true;
        const auto checkpoint = extra.size(), previous = active.size();
        const DWORD firstBlock = tlsCursor, firstSlot = slot;
        DWORD target = 0, status = load ? ERROR_MOD_NOT_FOUND : ERROR_PROC_NOT_FOUND;
        if (load) target = runtime.Load(text);
        else if (base) target = runtime.Lookup(base, text, ordinal);
        else
        {
            ImportedSymbol forwarded;
            if (I386::Modules::Forward(text, forwarded)) target = runtime.Resolve(forwarded, runtime.reader);
        }
        size_t committed = checkpoint;
        if (target)
        {
            for (size_t i = checkpoint; i < extra.size(); ++i)
            {
                const auto dll = extra[i];
                const DWORD size = static_cast<DWORD>(dll->image.bytes.size());
                if (!session.Commit(dll->Base(), size)) { status = ERROR_NOT_ENOUGH_MEMORY; target = 0; break; }
                ++committed;
                memcpy(c->mem.base + dll->Base(), dll->image.bytes.data(), size);
                extraTls.emplace_back();
                if (!install(extraTls.back(), dll->image, dll->info))
                { status = ERROR_BAD_EXE_FORMAT; target = 0; break; }
            }
        }
        for (size_t i = checkpoint; target && i < extra.size(); ++i)
        {
            if (!notifyDll(*extra[i], extraTls[i], DLL_PROCESS_ATTACH, 0) || !c->running)
            { status = ERROR_DLL_INIT_FAILED; target = 0; break; }
            active.push_back({extra[i], &extraTls[i]});
        }
        if (!target)
        {
            while (active.size() > previous)
            {
                const auto last = active.back();
                active.pop_back();
                if (c->running && c->execution == X86_EXEC_OK && !cancelled.load())
                    notifyDll(*last.dll, *last.data, DLL_PROCESS_DETACH, 0);
            }
            for (size_t i = checkpoint; i < committed; ++i)
            {
                session.resources.Forget(extra[i]->Base());
                session.Decommit(extra[i]->Base(), static_cast<DWORD>(extra[i]->image.bytes.size()));
            }
            if (tlsCursor > firstBlock) session.Decommit(firstBlock, tlsCursor - firstBlock);
            tlsCursor = firstBlock;
            while (slot > firstSlot) x86_mem_write32(c, TlsVector + 4 * --slot, 0);
            extraTls.resize(checkpoint);
            runtime.Rollback(checkpoint);
            x86_mem_write32(c, c->regs.fs_base + 0x34, status);
            if (load) RuntimeDiagnostics::Record(L"PE32: LoadLibrary failed for " + text + L". " + runtime.Error());
        }
        else if (extra.size() > checkpoint)
            RuntimeDiagnostics::Record(L"PE32: dynamically initialized " + std::to_wstring(extra.size() - checkpoint) + L" DLL(s).");
        loading = false;
        return c->running ? target : c->regs.eax;
    };
    size_t initialized = 0;
    std::wstring rejected;
    while (initialized < order.size() && c->running)
    {
        if (!notifyDll(*order[initialized], dllTls[initialized], DLL_PROCESS_ATTACH, Peb))
        {
            rejected = order[initialized]->name;
            break;
        }
        if (c->running)
        {
            active.push_back({order[initialized], &dllTls[initialized]});
            ++initialized;
        }
    }
    const bool attached = rejected.empty() && c->running && I386::Notify(c, tls, DLL_PROCESS_ATTACH, cancelled) && c->running;
    if (attached)
    {
        unsigned quantum=0;
        while(c->running && c->execution==X86_EXEC_OK && c->regs.eip!=c->seh_sentinel && !cancelled.load())
        {
            const int step=x86_jit_step(c);
            if(step<0 || (!step && x86_step(c)<0))
            { if(c->execution==X86_EXEC_OK)c->execution=X86_EXEC_BAD_INSTRUCTION;break; }
            if(++quantum==256){quantum=0;if(!session.workers.empty())session.PumpWorkers();}
        }
    }
    const DWORD result = c->regs.eax;
    if (!cancelled.load() && c->execution == X86_EXEC_OK)
    {
        c->running = 1;
        c->regs.esp = StackTop - 4;
        loading = true;
        if (attached) I386::Notify(c, tls, DLL_PROCESS_DETACH, cancelled);
        while (!active.empty() && c->running && !cancelled.load() && c->execution == X86_EXEC_OK)
        {
            const auto last = active.back();
            active.pop_back();
            if (!notifyDll(*last.dll, *last.data, DLL_PROCESS_DETACH, Peb)) break;
        }
    }
    if (cancelled.load()) return Fail(error, L"x86 execution cancelled.");
    if (c->execution != X86_EXEC_OK)
        return Fail(error, L"x86 CPU error " + std::to_wstring(c->execution) +
            L" at EIP " + std::to_wstring(c->regs.eip) + L" after " + std::to_wstring(c->insn_count) + L" instructions.");
    if (!rejected.empty()) return Fail(error, L"x86 DLL initialization failed: " + rejected);
    *exitCode = static_cast<int>(result);
    RuntimeDiagnostics::Record(L"PE32: exit code " + std::to_wstring(*exitCode) +
        L", instructions " + std::to_wstring(c->insn_count));
    return true;
}
