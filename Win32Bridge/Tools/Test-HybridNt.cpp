// Standalone x64 test. See Hybrid-NT-x64.md for the developer shell command.
#include "Bridge/HostReadSection.h"
#include "Bridge/HostWaitSignal.h"
#include "Bridge/HostGeometry.h"
#include "Bridge/HostControls.h"
#include "Bridge/LiberNTProviders.h"
#include "Bridge/GDI/IndexedDib.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>
#include <cstdio>
#include <thread>

using namespace Win32Bridge::Bridge;
using Clock = std::chrono::steady_clock;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s (Win32 %lu)\n", __LINE__, #x, GetLastError()); return false; } } while (0)

static bool Waits()
{
    CHECK(HostWaitSet::Eligible(2, false, false));
    CHECK(!HostWaitSet::Eligible(MAXIMUM_WAIT_OBJECTS, false, false));
    CHECK(!HostWaitSet::Eligible(1, true, false));
    CHECK(!HostWaitSet::Eligible(1, false, true));
    HostWaitSignal stop, first, second;
    HostWaitSet set;
    CHECK(!set.Add(first, 0));
    CHECK(set.Begin(stop) && !set.Add(stop, 0));
    CHECK(set.Wait(Clock::now()) == WAIT_FAILED);
    CHECK(set.Begin(stop) && set.Add(first, 0) && set.Add(first, 1) && set.Add(second, 2));
    CHECK(set.Wait(Clock::now() + std::chrono::milliseconds(5)) == WAIT_TIMEOUT);
    DWORD other = WAIT_FAILED;
    auto deadline = Clock::now() + std::chrono::seconds(2);
    std::thread waiter([&] { other = set.Wait(deadline); });
    std::thread setter([&] { Sleep(5); second.Notify(); });
    const DWORD result = set.Wait(deadline);
    setter.join();
    waiter.join();
    CHECK(result == WAIT_OBJECT_0 + 3 && result == other);
    first.Notify();
    CHECK(set.Wait(deadline) == WAIT_OBJECT_0 + 1);
    first.Clear();
    CHECK(set.Wait(deadline) == WAIT_OBJECT_0 + 3);
    // WAIT_ALL snapshot: second is already signaled. No busy loop, and a
    // close of that member must still wake the waiter on the missing first.
    CHECK(set.Begin(stop) && set.Add(first, 0) && set.Add(second, 1, true));
    CHECK(set.Wait(Clock::now() + std::chrono::milliseconds(5)) == WAIT_TIMEOUT);
    second.Clear();
    first.Notify();
    CHECK(set.Wait(deadline) == WAIT_OBJECT_0 + 1);
    CHECK(set.Begin(stop) && set.Add(first, 0, true) && set.Add(second, 1));
    CHECK(set.Wait(Clock::now() + std::chrono::milliseconds(5)) == WAIT_TIMEOUT);
    first.Retire();
    CHECK(set.Wait(deadline) == WAIT_OBJECT_0 + 1);
    stop.Notify();
    CHECK(set.Wait(deadline) == WAIT_OBJECT_0);
    return true;
}

struct File
{
    wchar_t path[MAX_PATH]{};
    HANDLE file = INVALID_HANDLE_VALUE;
    ~File()
    {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (*path) DeleteFileW(path);
    }
};

static bool StorageReader(const wchar_t* path, const wchar_t* otherPath, DWORD expected)
{
    using namespace winrt::Windows::Storage;
    auto file = StorageFile::GetFileFromPathAsync(path).get();
    auto stream = file.OpenAsync(FileAccessMode::Read).get();
    stream.Seek(1);
    auto* item = reinterpret_cast<IUnknown*>(winrt::get_abi(file));
    File reader, metadata, reopened;
    reader.file = OpenHostReadHandle(item);
    CHECK(reader.file != INVALID_HANDLE_VALUE);
    metadata.file = OpenHostReadHandle(item, true);
    CHECK(metadata.file != INVALID_HANDLE_VALUE);
    CHECK(OpenVerifiedHostReader(metadata.file, otherPath) == INVALID_HANDLE_VALUE);
    reopened.file = OpenVerifiedHostReader(metadata.file, path);
    CHECK(reopened.file != INVALID_HANDLE_VALUE);
    LARGE_INTEGER start{};
    DWORD received = 0, value = 0;
    CHECK(SetFilePointerEx(reader.file, start, nullptr, FILE_BEGIN));
    CHECK(ReadFile(reader.file, &value, sizeof(value), &received, nullptr));
    CHECK(value == expected && received == sizeof(value) && stream.Position() == 1);
    CHECK(ReadFile(reader.file, &value, sizeof(value), &received, nullptr) && !received);
    auto section = MapHostReadHandle(reader.file, stream.Size(), PAGE_READONLY);
    CHECK(section && CloseHandle(section));
    stream.Close();
    return true;
}

static bool StorageWriter()
{
    using namespace winrt::Windows::Storage;
    CHECK(EligibleHostWriter(true, false, GENERIC_WRITE, 0));
    CHECK(!EligibleHostWriter(false, false, GENERIC_WRITE, 0));
    CHECK(!EligibleHostWriter(true, true, GENERIC_WRITE, 0));
    CHECK(!EligibleHostWriter(true, false, FILE_APPEND_DATA, 0));
    CHECK(!EligibleHostWriter(true, false, GENERIC_WRITE, FILE_FLAG_OVERLAPPED));
    CHECK(!EligibleHostWriter(true, false, GENERIC_WRITE, FILE_FLAG_DELETE_ON_CLOSE));
    CHECK(CanRetryHostTransfer(ERROR_NOT_SUPPORTED, 0));
    CHECK(!CanRetryHostTransfer(ERROR_NOT_SUPPORTED, 1));
    CHECK(!CanRetryHostTransfer(ERROR_ACCESS_DENIED, 0));
    File data;
    wchar_t temp[MAX_PATH]{};
    const auto n = GetTempPathW(MAX_PATH, temp);
    CHECK(n && n < MAX_PATH && GetTempFileNameW(temp, L"ntw", 0, data.path));
    auto file = StorageFile::GetFileFromPathAsync(data.path).get();
    auto stream = file.OpenAsync(FileAccessMode::ReadWrite, StorageOpenOptions::AllowReadersAndWriters).get();
    auto* item = reinterpret_cast<IUnknown*>(winrt::get_abi(file));
    data.file = OpenHostWriter(item, true);
    CHECK(data.file != INVALID_HANDLE_VALUE);
    DWORD value = 0x12345678, written = 0;
    CHECK(WriteHostAt(data.file, 0, &value, sizeof(value), written) == ERROR_SUCCESS);
    CHECK(stream.Size() == sizeof(value) && stream.Position() == 0 && written == sizeof(value));
    CHECK(WriteHostAt(data.file, ~0ull, &value, sizeof(value), written) == ERROR_INVALID_PARAMETER && !written);
    CHECK(!MapHostFileHandle(data.file, 8, PAGE_READWRITE, true));
    CHECK(!MapHostFileHandle(data.file, 4, PAGE_READWRITE, false));
    CHECK(!MapHostFileHandle(data.file, 4, PAGE_EXECUTE_READWRITE, true));
    const auto rw = MapHostFileHandle(data.file, 4, PAGE_READWRITE, true);
    const auto ro = MapHostReadHandle(data.file, 4, PAGE_READONLY);
    CHECK(rw && ro);
    auto a = static_cast<DWORD*>(MapViewOfFileFromApp(rw, FILE_MAP_WRITE, 0, 4));
    auto b = static_cast<const DWORD*>(MapViewOfFileFromApp(ro, FILE_MAP_READ, 0, 4));
    CHECK(a && b && *b == value);
    stream.Close();
    CHECK(CloseHandle(rw) && CloseHandle(ro) && CloseHandle(data.file));
    data.file = INVALID_HANDLE_VALUE;
    *a = 0xabcdef01;
    CHECK(*a == *b && FlushViewOfFile(a, sizeof(*a)));
    CHECK(UnmapViewOfFile(a) && UnmapViewOfFile(b));
    data.file = CreateFileW(data.path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(data.file != INVALID_HANDLE_VALUE);
    CHECK(ReadFile(data.file, &value, sizeof(value), &written, nullptr) && written == sizeof(value));
    CHECK(value == 0xabcdef01);
    return true;
}

static bool Sections()
{
    File data, other, reader;
    wchar_t temp[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, temp);
    CHECK(n && n < MAX_PATH && GetTempFileNameW(temp, L"nt1", 0, data.path));
    CHECK(GetTempFileNameW(temp, L"nt2", 0, other.path));
    data.file = CreateFileW(data.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CHECK(data.file != INVALID_HANDLE_VALUE);
    DWORD value = 0x12345678, bytes = 0;
    CHECK(WriteFile(data.file, &value, sizeof(value), &bytes, nullptr) && bytes == sizeof(value));
    CloseHandle(data.file);
    data.file = INVALID_HANDLE_VALUE;
    CHECK(StorageReader(data.path, other.path, value));
    data.file = CreateFileW(data.path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(data.file != INVALID_HANDLE_VALUE);
    CHECK(OpenVerifiedHostReader(data.file, other.path) == INVALID_HANDLE_VALUE);
    reader.file = OpenVerifiedHostReader(data.file, data.path);
    CHECK(reader.file != INVALID_HANDLE_VALUE);
    CHECK(!MapHostReadHandle(reader.file, sizeof(value)+1, PAGE_READONLY));
    CHECK(!MapHostReadHandle(reader.file, sizeof(value), PAGE_READWRITE));
    CHECK(!MapHostReadHandle(reader.file, sizeof(value), PAGE_EXECUTE_READ));
    auto ro = MapHostReadHandle(reader.file, sizeof(value), PAGE_READONLY);
    auto cow = MapHostReadHandle(reader.file, sizeof(value), PAGE_WRITECOPY);
    CHECK(ro && cow);
    CloseHandle(reader.file);
    reader.file = INVALID_HANDLE_VALUE;
    auto original = static_cast<const DWORD*>(MapViewOfFileFromApp(ro, FILE_MAP_READ, 0, 0));
    auto a = static_cast<DWORD*>(MapViewOfFileFromApp(cow, FILE_MAP_COPY, 0, 0));
    auto b = static_cast<DWORD*>(MapViewOfFileFromApp(cow, FILE_MAP_COPY, 0, 0));
    CloseHandle(ro);
    CloseHandle(cow);
    CHECK(original && a && b && *original == value && *a == value && *b == value);
    *a = 0;
    CHECK(*b == value && *original == value);
    CHECK(UnmapViewOfFile(original) && UnmapViewOfFile(a) && UnmapViewOfFile(b));
    // The host requires the same offset granularity as a Win32 guest view.
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    CloseHandle(data.file);
    data.file = CreateFileW(data.path, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(data.file != INVALID_HANDLE_VALUE);
    LARGE_INTEGER offset{};
    offset.QuadPart = info.dwAllocationGranularity;
    CHECK(SetFilePointerEx(data.file, offset, nullptr, FILE_BEGIN));
    CHECK(WriteFile(data.file, &value, sizeof(value), &bytes, nullptr) && bytes == sizeof(value));
    CloseHandle(data.file);
    data.file = CreateFileW(data.path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(data.file != INVALID_HANDLE_VALUE);
    ro = MapHostReadHandle(data.file, info.dwAllocationGranularity + sizeof(value), PAGE_READONLY);
    CHECK(ro);
    CHECK(!MapViewOfFileFromApp(ro, FILE_MAP_READ, 1, sizeof(value)));
    original = static_cast<const DWORD*>(MapViewOfFileFromApp(ro, FILE_MAP_READ,
        info.dwAllocationGranularity, sizeof(value)));
    CloseHandle(ro);
    CHECK(original && *original == value && UnmapViewOfFile(original));
    return true;
}

static bool Providers()
{
    using namespace LiberNTProviders;
    using LiberNTGraphics::User;
    using LiberNTGraphics::Gdi;
    using LiberNTGraphics::Services;
    CHECK(Provider(L"WINMM.dll", L"mmioOpenW", L"comctl32.dll") == Mmio);
    CHECK(Provider(L"winmm.dll", L"mmioRead", L"") == Mmio);
    CHECK(!Provider(L"winmm.dll", L"timeGetTime", L"comctl32.dll"));
    CHECK(!Provider(L"winmm.dll", L"mmioRead", Mmio));
    CHECK(!Provider(L"winmm.dll", L"mmioNotAnExport", L""));
    CHECK(Provider(L"USER32.dll", L"DrawTextW", L"comctl32.dll") == User);
    CHECK(Provider(L"gdi32.dll", L"BeginPath", L"comctl32.dll") == Gdi);
    CHECK(!Provider(L"user32.dll", L"DrawTextW", Services));
    CHECK(!Provider(L"user32.dll", L"DrawTextW", User));
    CHECK(!Provider(L"gdi32.dll", L"BeginPath", Gdi));
    CHECK(!Provider(L"user32.dll", L"RegisterClassExW", L"other.dll"));
    CHECK(!Provider(L"other.dll", L"DrawTextW", L"comctl32.dll"));
    CHECK(!HostGeometry::Observe(L"no-such-hybrid-module.dll", HostGeometry::CheckRectangles));
    // Load only for the native reference. The runtime probes existing modules.
    auto user = LoadLibraryW(L"user32.dll");
    auto gdi = LoadLibraryW(L"gdi32.dll");
    CHECK(user && gdi);
    CHECK(!HostGeometry::Observe(L"gdi32.dll", HostGeometry::CheckRectangles));
    ImportedSymbol symbol{L"user32.dll", L"IntersectRect"};
    const auto intersect = GetProcAddress(user, "IntersectRect");
    SetLastError(ERROR_FILE_NOT_FOUND);
    CHECK(ResolveHostGeometry(symbol).targetAddress == reinterpret_cast<ULONG_PTR>(intersect));
    CHECK(GetLastError() == ERROR_FILE_NOT_FOUND);
    symbol.importedByOrdinal = true;
    CHECK(!ResolveHostGeometry(symbol).targetAddress);
    symbol.importedByOrdinal = false;
    symbol.name = L"GetDC";
    CHECK(!ResolveHostGeometry(symbol).targetAddress);
    symbol = ImportedSymbol{L"gdi32.dll", L"CombineTransform"};
    CHECK(ResolveHostGeometry(symbol).targetAddress ==
        reinterpret_cast<ULONG_PTR>(GetProcAddress(gdi, "CombineTransform")));
    HostControls::Api api;
    CHECK(api.ready);
    HostControls::Api disabled(false);
    CHECK(!disabled.ready);
    FreeLibrary(gdi);
    FreeLibrary(user);
    return true;
}

static bool IndexedSections()
{
    for (unsigned depth : {1u, 4u, 8u})
    {
        MiniGdi::IndexedDib dib;
        std::uint32_t pixels[10]{}, table[256]{};
        table[1] = 0x00ff0000;
        CHECK(dib.Create(5, 2, depth, table, 1u << depth, pixels));
        CHECK(dib.Pitch() == (depth == 8 ? 8u : 4u));
        auto* bits = dib.Bits();
        bits[0] = static_cast<unsigned char>(1u << (8 - depth));
        bits[dib.Pitch() - 1] = 0xa5;
        pixels[5] = 0xfff80000;
        dib.Synchronize(pixels);
        CHECK(pixels[0] == 0xffff0000 && pixels[5] == pixels[0]);
        CHECK(bits[0] == bits[dib.Pitch()] && bits[dib.Pitch() - 1] == 0xa5);
        const std::uint32_t replacement = 0x000000ff;
        CHECK(dib.SetColors(1, &replacement, 1, pixels) == 1);
        CHECK(pixels[0] == 0xff0000ff && pixels[5] == pixels[0] && dib.Bits() == bits);
        CHECK(dib.GetColors(1, table, 0xffffffffu) == (1u << depth) - 1 && table[0] == replacement);
        CHECK(dib.GetColors(0xffffffffu, table, 3) == 0);
        if (depth == 4)
        {
            bits[0] = 0x12; // index 2 and 0 are both black
            dib.Synchronize(pixels);
            pixels[0] = 0xff000000;
            dib.Synchronize(pixels);
            CHECK(bits[0] == 0x02);
        }
    }
    return true;
}

int main()
{
    winrt::init_apartment();
    if (!Waits() || !Sections() || !StorageWriter() || !Providers() || !IndexedSections()) return 1;
    std::puts("PASS manual waits, aliases, shutdown, StorageFile, cursor, file identity, private and shared writable views, offsets, provider routing, indexed DIBs");
}
