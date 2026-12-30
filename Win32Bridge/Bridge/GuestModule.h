#pragma once

#include "Bridge/GuestStorage.h"
#include "Bridge/ImportBinder.h"
#include "Bridge/CRT/CrtProcessState.h"
#include "Bridge/CRT/CrtFileIo.h"
#include "Bridge/CRT/CrtStdio.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge/ProcessEnvironment.h"
#include "Bridge/RuntimeImage.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <agile.h>
#include <windows.storage.h>

struct IErrorInfo;

namespace Win32Bridge
{
namespace Bridge
{
    enum class ExecutableLookup;
    struct GuestModuleSnapshotEntry
    {
        HMODULE module;
        DWORD imageSize;
        std::wstring path;
        DWORD entryPointRva;
    };

    struct GuestToolhelpSnapshot
    {
        struct Process
        {
            DWORD id;
            DWORD parentId;
            DWORD threadCount;
            std::wstring path;
        };
        struct Thread
        {
            DWORD id;
            DWORD processId;
        };
        DWORD processId = 0;
        std::vector<GuestModuleSnapshotEntry> modules;
        std::vector<Process> processes;
        std::vector<Thread> threads;
        std::mutex lock;
        size_t nextModule = 0;
        size_t nextProcess = 0;
        size_t nextThread = 0;
    };

    // Maps PE DLLs from the executable's authorized source folder, falling
    // back to the guest C: drive for modules intentionally placed there.
    // Module handles are guest image bases, never host HMODULEs.
    class GuestModuleLoader final
    {
    public:
        GuestModuleLoader(
            std::shared_ptr<GuestStorageContext> storage,
            ImportResolver resolver,
            std::shared_ptr<GuestKernelContext> kernel = {},
            const std::vector<CrtStartupFile>& inherited = {},
            const PeImageInfo* mainImage = nullptr);
        ~GuestModuleLoader();

        bool LoadLibrary(
            LPCWSTR requestedName,
            HMODULE* module,
            DWORD* win32Error,
            DWORD searchFlags = 0,
            DWORD loadBehaviorFlags = 0,
            LPCWSTR searchPath = nullptr,
            LPCWSTR dependencyDirectory = nullptr);
        ImportResolution ResolveImport(const ImportedSymbol& symbol, DWORD searchFlags = 0,
            DWORD* win32Error = nullptr);
        ImportResolution ResolveStaticImport(const ImportedSymbol& symbol);
        bool HasDllProvider(LPCWSTR requestedName) const;
        // Retain only selected DLLs that actually published USER callbacks.
        void RetainProcedureProvider(ULONG_PTR address, LPCWSTR role);
        bool GetModuleHandle(LPCWSTR requestedName, HMODULE* module, DWORD* win32Error,
            bool addReference = false, bool pin = false) const;
        bool GetModuleHandleFromAddress(
            ULONG_PTR address, HMODULE* module, DWORD* win32Error,
            bool addReference = false, bool pin = false) const;
        bool AddReference(HMODULE module, bool pin, DWORD* win32Error);
        void SetDefaultDllDirectories(DWORD flags);
        bool AddDllDirectory(LPCWSTR path, PVOID* cookie, DWORD* win32Error);
        bool RemoveDllDirectory(PVOID cookie, DWORD* win32Error);
        bool SetDllDirectory(LPCWSTR path, DWORD* win32Error);
        DWORD GetDllDirectory(DWORD bufferLength, LPWSTR buffer, DWORD* win32Error) const;
        bool GetModulePath(HMODULE module, std::wstring* path, DWORD* win32Error,
            bool executableOnly = false) const;
        FARPROC GetProcAddress(HMODULE module, LPCSTR nameOrOrdinal, DWORD* win32Error);
        bool GetMappedImage(HMODULE module, const BYTE** imageBase, size_t* imageSize) const;
        void AppendModuleSnapshot(std::vector<GuestModuleSnapshotEntry>& entries) const;
        bool DescribeAddress(ULONG_PTR address, std::wstring* description) const;
        bool FreeLibrary(HMODULE module, DWORD* win32Error);
        bool DisableThreadNotifications(HMODULE module, DWORD* win32Error);
        bool NotifyThread(DWORD reason, std::wstring* error);
        void ReleaseThreadTls();
        void ReleaseAll();
        void BeginAudioShutdown() { m_audioClosing.store(true); }
        bool AudioClosing() const { return m_audioClosing.load(); }
        bool ReadExecutableBytes(
            LPCWSTR requestedName,
            ExecutableLookup lookup,
            std::vector<BYTE>* bytes,
            std::wstring* logicalPath,
            DWORD* win32Error) const;
        bool NeedsCurrentDirectoryForExecutable(LPCWSTR name) const;
        bool SetSearchPathMode(DWORD flags, DWORD* win32Error);
        bool UsesSafeSearchPath() const;
        ProcessEnvironment& Environment() { return m_environment; }
        CrtStdio& Stdio() { return m_stdio; }
        CrtFileDescriptors& CrtFiles() { return m_crtFiles; }
        CrtProcessState& CrtState() { return m_crtState; }
        CrtThreadExceptionState* ExceptionThreadState(bool freshThread);
        std::shared_ptr<GuestStorageContext> StorageContext() const { return m_storage; }

    private:
        struct Module;
        struct ModuleCandidate;

        struct DllProvider;
        void ReadApplicationDllOverrides();
        void ConfigureSystemDlls(const PeImageInfo& mainImage);
        std::wstring DllProviderPath(LPCWSTR requestedName) const;
        ImportResolution ResolveModuleImport(const ImportedSymbol& symbol,
            const std::shared_ptr<Module>& importer, DWORD searchFlags, DWORD* win32Error,
            LPCWSTR searchPath = nullptr, LPCWSTR dependencyDirectory = nullptr,
            bool staticImport = false);
        FARPROC ResolveProcedure(HMODULE module, LPCSTR nameOrOrdinal, DWORD* win32Error,
            DWORD searchFlags, LPCWSTR searchPath, LPCWSTR dependencyDirectory);

        bool BuildCandidates(
            LPCWSTR requestedName,
            DWORD searchFlags,
            std::vector<ModuleCandidate>* candidates,
            std::wstring* requestedBaseName,
            bool* searchByBaseName,
            DWORD* win32Error,
            LPCWSTR searchPath = nullptr, LPCWSTR dependencyDirectory = nullptr) const;
        static void ReferenceModuleLocked(Module& module, bool pin);
        std::shared_ptr<Module> FindModuleLocked(HMODULE module) const;
        std::shared_ptr<Module> FindModuleByIdentityLocked(const std::wstring& identity) const;
        std::shared_ptr<Module> FindModuleByBaseNameLocked(const std::wstring& baseName) const;
        bool ReadModuleBytes(const ModuleCandidate& candidate, std::vector<BYTE>* bytes, DWORD* win32Error) const;
        bool NotifyModule(const std::shared_ptr<Module>& module, DWORD reason,
            std::wstring* error) const;
        void ReleaseModuleDependencies(const std::shared_ptr<Module>& module);

        ProcessEnvironment m_environment;
        CrtProcessState m_crtState;
        std::shared_ptr<GuestStorageContext> m_storage;
        CrtFileDescriptors m_crtFiles;
        CrtStdio m_stdio;
        std::mutex m_exceptionThreadLock;
        std::unordered_map<DWORD, std::unique_ptr<CrtThreadExceptionState>> m_exceptionThreads;
        ImportResolver m_resolver;
        // Keys are frozen before the loader is published. A null entry opts out.
        std::unordered_map<std::wstring, std::shared_ptr<DllProvider>> m_dllProviders;
        // The native loader serializes mapping, import snapping and entry-point
        // notification under a re-entrant loader lock.  Dependency loading is
        // recursive on the owning thread, hence std::recursive_mutex rather
        // than exposing half-initialized modules to a competing guest thread.
        mutable std::recursive_mutex m_loaderLock;
        mutable std::mutex m_lock;
        std::vector<std::shared_ptr<Module>> m_modules;
        std::unordered_map<std::wstring, HMODULE> m_importModules;
        std::vector<ImportedSymbol> m_resolvingImports;
        std::vector<std::pair<ULONG_PTR, std::wstring>> m_userDllDirectories;
        std::wstring m_legacyDllDirectory;
        bool m_legacyDllDirectorySpecified = false;
        DWORD m_defaultDllDirectoryFlags = 0;
        enum class SearchPathMode { SystemDefault, Unsafe, Safe, PermanentlySafe };
        std::atomic<SearchPathMode> m_searchPathMode{SearchPathMode::SystemDefault};
        std::atomic<bool> m_audioClosing{false};
        ULONG_PTR m_nextDllDirectoryCookie = 1;
        std::uint64_t m_nextAttachSequence = 1;
    };

    GuestModuleLoader* CurrentGuestModuleLoader();

    class GuestModuleScope final
    {
    public:
        explicit GuestModuleScope(GuestModuleLoader* loader, bool freshThread = false);
        ~GuestModuleScope();
        GuestModuleScope(const GuestModuleScope&) = delete;
        GuestModuleScope& operator=(const GuestModuleScope&) = delete;

    private:
        GuestModuleLoader* m_previous;
        CrtThreadExceptionState* m_previousExceptions = nullptr;
        IErrorInfo* m_previousErrorInfo = nullptr;
        bool m_ownsErrorScope = false;
    };
}
}
