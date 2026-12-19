#pragma once
#include <windows.h>
#include <string_view>

namespace Win32Bridge { namespace Bridge { namespace I386 {
    // Host-only request. The stream is a validated bridge CRT object, never
    // a pointer obtained by casting a guest FILE address.
    struct IoRequest
    {
        void* stream = nullptr;
        void* buffer = nullptr;
        const wchar_t* path = nullptr;
        const wchar_t* mode = nullptr;
        int defaultMode = 0x4000;
        bool commit = false;
        int descriptor = -1;
        unsigned flags = 0;
        int error = 0;
    };
    LONGLONG InvokeIo(std::wstring_view name, const DWORD* a, IoRequest& request);
    HANDLE DescriptorHandle(int fd);
}}}
