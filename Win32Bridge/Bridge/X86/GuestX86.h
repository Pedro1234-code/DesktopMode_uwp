#pragma once
#include "GuestX86Modules.h"
#include <atomic>

namespace Win32Bridge { namespace Bridge {
    namespace I386 { class Gui; Gui*& CurrentGui(); }
    bool PrepareX86(MappedPeImage& image, const PeImageInfo& info, I386::Modules& modules,
        const I386::Modules::Reader& read, BindingReport& bindings, std::wstring* error);
    bool RunX86(const MappedPeImage& image, const PeImageInfo& info, const I386::Modules& modules, const std::atomic<bool>& cancelled,
        int* exitCode, std::wstring* error);
} }
