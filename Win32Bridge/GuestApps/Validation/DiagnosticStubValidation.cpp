#include "Panel.h"
#include <cwchar>

namespace
{
    constexpr wchar_t ChildArgument[] = L"--invoke-stub";
    constexpr DWORD StatusNotImplemented = 0xc0000002u;

    int InvokeInChild(HWND)
    {
        wchar_t executable[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
        if (!length) return GetLastError();
        if (length >= ARRAYSIZE(executable)) return ERROR_INSUFFICIENT_BUFFER;

        wchar_t command[MAX_PATH + 32]{};
        if (swprintf_s(command, L"\"%ls\" %ls", executable, ChildArgument) < 0)
            return ERROR_INSUFFICIENT_BUFFER;

        const auto kernel = GetModuleHandleW(L"kernel32.dll");
        if (!kernel) return GetLastError();
        const auto dynamicAddress = GetProcAddress(kernel, "GetActiveProcessorGroupCount");
        const DWORD expectedExit = dynamicAddress ? ERROR_SUCCESS : StatusNotImplemented;

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(executable, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                &startup, &process))
            return GetLastError();
        CloseHandle(process.hThread);

        const DWORD wait = WaitForSingleObject(process.hProcess, 10000);
        DWORD exitCode = 0;
        DWORD result = wait == WAIT_FAILED ? GetLastError() : wait;
        if (wait == WAIT_OBJECT_0)
        {
            if (!GetExitCodeProcess(process.hProcess, &exitCode))
                result = GetLastError();
            else if (exitCode != expectedExit)
                result = ERROR_INVALID_DATA;
        }
        CloseHandle(process.hProcess);
        return static_cast<int>(result);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int)
{
    if (std::wcscmp(arguments, ChildArgument) == 0)
        return GetActiveProcessorGroupCount() ? 0 : ERROR_INVALID_DATA;

    Validation::Log log(L"DiagnosticStubValidation");
    const Validation::Button choices[] = {{L"Call static import in child", InvokeInChild}};
    Validation::Panel(instance, log, choices, ARRAYSIZE(choices)).Show(L"Diagnostic stub validation");
    return 0;
}
