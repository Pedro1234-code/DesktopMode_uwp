#pragma once
#include "GuestX86Imports.h"
#include "Bridge/ImportBinder.h"
#include <list>
#include <map>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    struct Module
    {
        std::wstring name;
        PeImageInfo info;
        MappedPeImage image;
        DWORD Base() const { return static_cast<DWORD>(image.preferredImageBase); }
    };

    // The table owns data buffers only. All exported addresses are i386 VAs.
    class Modules
    {
        static constexpr DWORD Limit = 0x70000000;
        std::list<Module> loaded;
        std::map<DWORD, DWORD> ranges;
        std::vector<const Module*> order;
        const Modules* prepared = nullptr;
        std::wstring reason;
        size_t remaining = 512u * 1024 * 1024;

        DWORD Place(DWORD preferred, DWORD size)
        {
            auto fits = [&](DWORD at) {
                if (at < 0x10000 || (at & 65535) || at >= Limit || size > Limit - at) return false;
                auto next = ranges.lower_bound(at);
                return (next == ranges.end() || at + size <= next->first) &&
                    (next == ranges.begin() || std::prev(next)->second <= at);
            };
            if (fits(preferred)) return preferred;
            DWORD top = Limit;
            for (auto it = ranges.rbegin(); ; ++it)
            {
                if (size <= top && fits((top - size) & ~65535u)) return (top - size) & ~65535u;
                if (it == ranges.rend()) return 0;
                top = it->first;
            }
        }
        static std::wstring Leaf(std::wstring name)
        {
            if (name.empty() || name.size() > 255 || name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos ||
                name.back() == L'.' || name.back() == L' ') return {};
            if (name.find(L'.') == std::wstring::npos) name += L".dll";
            return name;
        }
        const Module* Find(const std::wstring& leaf) const
        {
            for (const auto& m : loaded)
                if (!_wcsicmp(m.name.c_str(), leaf.c_str())) return &m;
            return prepared ? prepared->Find(leaf) : nullptr;
        }
        static const ExportedSymbol* Export(const Module& m, const std::wstring& name, DWORD ordinal)
        {
            for (const auto& item : m.info.exports)
                if ((name.empty() ? item.ordinal == ordinal : item.name == name) &&
                    item.rva && item.rva < m.image.bytes.size()) return &item;
            return nullptr;
        }
    public:
        using Reader = std::function<bool(const std::wstring&, std::vector<BYTE>&)>;
        Reader reader;
        Modules() = default;
        // Overlay for one run. Prepared images are borrowed and remain immutable.
        Modules(const Modules& initial, DWORD heapStart, DWORD heapEnd)
            : ranges(initial.ranges), prepared(&initial), remaining(initial.remaining), reader(initial.reader)
        {
            if (heapStart < heapEnd) ranges.emplace(heapStart, heapEnd);
        }
        Modules(const Modules&) = delete;
        Modules& operator=(const Modules&) = delete;
        const auto& InitializationOrder() const { return order; }
        void Rollback(size_t checkpoint)
        {
            if (checkpoint > order.size()) return;
            order.resize(checkpoint);
            while (loaded.size() > checkpoint)
            {
                auto& last = loaded.back();
                remaining += last.image.bytes.size();
                ranges.erase(last.Base());
                loaded.pop_back();
            }
        }
        const std::wstring& Error() const { return reason; }
        void Start(DWORD base, DWORD size) { ranges.emplace(base, base + size); }
        void HeapRange(DWORD& first, DWORD& limit) const
        {
            DWORD cursor = 0x10000;
            first = limit = cursor;
            for (auto& range : ranges)
            {
                if (range.first - cursor > limit - first) { first = cursor; limit = range.first; }
                cursor = range.second;
            }
            if (Limit - cursor > limit - first) { first = cursor; limit = Limit; }
        }
        DWORD Handle(const std::wstring& name) const
        {
            const auto m = Find(Leaf(name));
            return m ? m->Base() : 0;
        }
        const Module* ByBase(DWORD base) const
        {
            for (const auto& m : loaded) if (m.Base() == base) return &m;
            return prepared ? prepared->ByBase(base) : nullptr;
        }
        bool Contains(DWORD base) const { return ByBase(base) != nullptr; }
        static bool Forward(const std::wstring& text, ImportedSymbol& result)
        {
            const auto dot = text.find_last_of(L'.');
            if (!dot || dot == std::wstring::npos || dot + 1 >= text.size()) return false;
            result = {};
            result.library = Leaf(text.substr(0, dot));
            if (result.library.empty()) return false;
            if (text[dot + 1] != L'#')
            {
                result.name = text.substr(dot + 1);
                return true;
            }
            if (dot + 2 == text.size()) return false;
            DWORD value = 0;
            for (auto i = dot + 2; i < text.size(); ++i)
            {
                if (text[i] < L'0' || text[i] > L'9') return false;
                value = value * 10 + (text[i] - L'0');
                if (value > 65535) return false;
            }
            result.importedByOrdinal = true;
            result.ordinal = static_cast<WORD>(value);
            return true;
        }
        DWORD Lookup(DWORD base, const std::wstring& name, DWORD ordinal)
        {
            const auto m = ByBase(base);
            if (!m) return 0;
            const auto item = Export(*m, name, ordinal);
            if (!item) return 0;
            if (item->forwarder.empty()) return base + item->rva;
            ImportedSymbol target;
            return Forward(item->forwarder, target) ? Resolve(target, reader) : 0;
        }
        DWORD Load(const std::wstring& library)
        {
            ImportedSymbol request;
            request.library = library;
            return Resolve(request, reader, 0, true);
        }
        DWORD Resolve(const ImportedSymbol& symbol, const Reader& read, unsigned depth = 0, bool moduleOnly = false)
        {
            if (depth == 0) reason.clear();
            if (depth >= 64) { reason = L"x86 dependency depth exceeded."; return 0; }
            if (const DWORD system = SystemModule(symbol.library))
            {
                if (moduleOnly) return system;
                const auto gate = symbol.importedByOrdinal ? 0 : Gate(system, symbol.name);
                if (!gate) reason = L"Missing x86 adapter in " + symbol.library + L": " + symbol.name;
                return gate;
            }
            const auto leaf = Leaf(symbol.library);
            if (leaf.empty()) { reason = L"Invalid x86 DLL name."; return 0; }
            const Module* m = Find(leaf);
            if (!m)
            {
                std::vector<BYTE> bytes;
                if (loaded.size() >= 256 || !read || !read(leaf, bytes))
                { reason = L"Cannot read x86 DLL " + leaf; return 0; }
                Module candidate;
                candidate.name = leaf;
                auto& image = candidate.image;
                auto& info = candidate.info;
                if (!PeImage::Inspect(bytes.data(), bytes.size(), &info) || info.machine != IMAGE_FILE_MACHINE_I386 ||
                    !(info.characteristics & IMAGE_FILE_DLL) ||
                    !PeMapper::Materialize(bytes.data(), bytes.size(), &image, &reason, remaining) ||
                    image.bytes.size() < sizeof(IMAGE_DOS_HEADER) || (image.bytes.size() & 4095) ||
                    image.entryPointRva >= image.bytes.size())
                { reason = L"Invalid PE32 DLL " + leaf + L". " + reason; return 0; }
                const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.bytes.data());
                if (dos->e_lfanew < 0 || size_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) > image.bytes.size())
                { reason = L"Truncated PE32 DLL " + leaf; return 0; }
                const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(image.bytes.data() + dos->e_lfanew);
                if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR &&
                    nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress)
                { reason = L"Managed DLL unsupported: " + leaf; return 0; }
                const DWORD size = static_cast<DWORD>(image.bytes.size());
                const DWORD base = Place(candidate.Base(), size);
                if (!base || !PeMapper::ApplyBaseRelocations(&image, base, &reason))
                { reason = L"Cannot relocate " + leaf + L". " + reason; return 0; }
                image.preferredImageBase = base;
                remaining -= size;
                ranges.emplace(base, base + size);
                std::vector<BYTE>().swap(bytes);
                // Publish before binding so A -> B -> A uses one copy of A.
                loaded.push_back(std::move(candidate));
                auto& current = loaded.back();
                m = &current;
                for (const auto& dependency : current.info.imports)
                {
                    if (dependency.delayLoaded) continue;
                    if (dependency.iatRva > size - 4) { reason = L"Invalid IAT in " + leaf; return 0; }
                    const DWORD target = Resolve(dependency, read, depth + 1);
                    if (!target) { reason = leaf + L" -> " + reason; return 0; }
                    memcpy(current.image.bytes.data() + dependency.iatRva, &target, 4);
                }
                order.push_back(m);
            }
            if (moduleOnly) return m->Base();
            const auto item = Export(*m, symbol.importedByOrdinal ? L"" : symbol.name, symbol.ordinal);
            if (!item)
            { reason = L"Missing x86 export in " + leaf + L": " + symbol.name; return 0; }
            if (!item->forwarder.empty())
            {
                ImportedSymbol target;
                if (!Forward(item->forwarder, target))
                { reason = L"Malformed x86 forwarder in " + leaf; return 0; }
                return Resolve(target, read, depth + 1);
            }
            return m->Base() + item->rva;
        }
    };
}}}
