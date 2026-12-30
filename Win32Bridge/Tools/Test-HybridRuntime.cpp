// Console entry point for Test-HybridRuntime.py. No XAML or shell activation.
#include "pch.h"
#include "Bridge/GuestRuntime.h"
#include "Bridge/GuestWindow.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge/Win32Shims.h"
#include <cstdio>
#include <fstream>
#include <roapi.h>
#include <thread>

using namespace Win32Bridge::Bridge;
using namespace Windows::Storage;

namespace
{
    int RunProbe(const wchar_t* root, const wchar_t* probe)
    {
        const std::wstring name(probe);
        if (name != L"LiberNTGraphics" && name != L"LiberNTControls" && name != L"HybridSystem" &&
            name != L"LiberNTUcrt" && name != L"LiberNTMsvcrt" && name != L"CrtValidation")
            return 2;
        const auto relative = L"\\Windows\\test_apps\\" + name + L"\\" + name + L".exe";
        const auto path = std::wstring(root) + L"\\drive_c" + relative;
        std::ifstream file(path.c_str(), std::ios::binary | std::ios::ate);
        if (!file || file.tellg() <= 0 || file.tellg() > 8 * 1024 * 1024) return 3;
        std::vector<BYTE> bytes(static_cast<size_t>(file.tellg()));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return 4;
        file.close();

        RuntimeDiagnostics::Reset(name);
        auto folder = concurrency::create_task(StorageFolder::GetFolderFromPathAsync(
            ref new Platform::String(root))).get();
        auto windows = std::make_shared<GuestWindowManager>(nullptr, nullptr);
        auto runtime = std::make_shared<GuestRuntime>();
        runtime->SetStorageContext(std::make_shared<GuestStorageContext>(folder, L"C:" + relative));
        runtime->SetWindowManager(windows);
        windows->Activate();
        std::wstring error;
        int result = -1;
        const bool ran = runtime->Prepare(bytes.data(), bytes.size(), ResolveRuntimeImport, &error) &&
            runtime->Run(&result, &error);
        windows->Deactivate();
        if (!ran) std::fwprintf(stderr, L"Runtime failure: %ls\n", error.c_str());
        return ran ? result : 5;
    }
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 3 || FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return 1;
    int status = 6;
    // Preserve a flight recorder snapshot if the guest times out during a
    // callback or worker teardown and the parent must end the test host.
    std::mutex lock;
    std::condition_variable changed;
    bool done = false;
    std::thread monitor([&] {
        std::unique_lock<std::mutex> guard(lock);
        while (!changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }))
        {
            const auto path = std::wstring(argv[1]) + L"\\pending.log";
            std::wofstream pending(path.c_str());
            pending << RuntimeDiagnostics::Snapshot();
        }
    });
    try { status = RunProbe(argv[1], argv[2]); }
    catch (Platform::Exception^ ex)
    {
        std::fwprintf(stderr, L"WinRT failure 0x%08X\n", static_cast<unsigned>(ex->HResult));
    }
    catch (...) { std::fwprintf(stderr, L"Native test host exception\n"); }
    { std::lock_guard<std::mutex> guard(lock); done = true; }
    changed.notify_all();
    monitor.join();
    std::wprintf(L"%ls\n", RuntimeDiagnostics::Snapshot().c_str());
    RoUninitialize();
    return status;
}
