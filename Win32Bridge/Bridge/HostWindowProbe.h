#pragma once

#include <string>
#include <vector>

namespace Win32Bridge { namespace Bridge {
    struct HostWindowFrame
    {
        int width = 0;
        int height = 0;
        std::vector<unsigned char> bgra;
    };

    // Run on a fresh thread. The probe owns the thread's USER queue until teardown.
    std::wstring RunHostWindowProbe(const std::wstring& logPath, const std::wstring& platform,
        HostWindowFrame& frame);
}}
