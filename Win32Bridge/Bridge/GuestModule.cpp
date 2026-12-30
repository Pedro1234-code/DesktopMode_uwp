#include "pch.h"
#include "Bridge/CRT/CrtExceptions.h"
#include "Bridge/GuestModule.h"
#include "Bridge/DirectX/AudioShims.h"

#include "Bridge/ApiSet.h"
#include "Bridge/LibraryPolicy.h"
#include "Bridge/LiberNTProviders.h"
#include "Bridge/ActivationContext.h"
#include "Bridge/Advapi32Shims.h"
#include "Bridge/OleShims.h"
#include "Bridge/PeImage.h"
#include "Bridge/PeMapper.h"
#include "Bridge/GuestResources.h"
#include "Bridge/GuestRuntime.h"
#include "Bridge/GuestWindow.h"
#include "Bridge/RuntimeDiagnostics.h"
#include "Bridge/Win32Shims.h"

#include <algorithm>
#include <bcrypt.h>
#include <locale.h>
#include <cwctype>
#include <cwchar>
#include <initializer_list>
#include <limits>
#include <unordered_map>

using namespace Win32Bridge::Bridge;

namespace
{
    constexpr DWORD LoadWithAlteredSearchPath = 0x00000008u;
    constexpr DWORD LoadLibrarySearchDllLoadDir = 0x00000100u;
    constexpr DWORD LoadLibrarySearchApplicationDir = 0x00000200u;
    constexpr DWORD LoadLibrarySearchUserDirs = 0x00000400u;
    constexpr DWORD LoadLibrarySearchSystem32 = 0x00000800u;
    constexpr DWORD LoadLibrarySearchDefaultDirs = 0x00001000u;
    constexpr DWORD SupportedSearchFlags = LoadWithAlteredSearchPath | LoadLibrarySearchDllLoadDir |
        LoadLibrarySearchApplicationDir | LoadLibrarySearchUserDirs |
        LoadLibrarySearchSystem32 | LoadLibrarySearchDefaultDirs;
    constexpr DWORD ActCtxResourceNameValid = 0x00000008u;
    constexpr DWORD ActCtxModuleValid = 0x00000080u;

    thread_local GuestModuleLoader* g_currentModuleLoader = nullptr;
    thread_local unsigned g_forwarderDepth = 0;

    void SetWin32Error(DWORD* target, DWORD value)
    {
        if (target)
        {
            *target = value;
        }
    }

    bool IsMissingFile(DWORD error)
    {
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_DIRECTORY;
    }

    std::wstring Lowercase(std::wstring value)
    {
        for (auto& character : value)
        {
            character = static_cast<wchar_t>(towlower(character));
        }
        return value;
    }

    std::wstring FileNameOf(const std::wstring& path)
    {
        const size_t separator = path.find_last_of(L'\\');
        return Lowercase(separator == std::wstring::npos ? path : path.substr(separator + 1));
    }

    std::wstring DirectoryOf(const std::wstring& path)
    {
        const size_t separator = path.find_last_of(L'\\');
        if (separator == std::wstring::npos) return {};
        return path.substr(0, separator == 2 && path[1] == L':' ? separator + 1 : separator);
    }

    std::wstring JoinPath(const std::wstring& directory, const std::wstring& leaf)
    {
        return directory.empty() || directory.back() == L'\\'
            ? directory + leaf
            : directory + L'\\' + leaf;
    }

    bool InvokeDllEntry(
        BYTE* base,
        DWORD entryPointRva,
        DWORD reason,
        LPVOID reserved,
        BOOL* result)
    {
        if (result) *result = TRUE;
        if (!base || entryPointRva == 0) return true;
        using DllEntry = BOOL(WINAPI*)(HINSTANCE, DWORD, LPVOID);
        const auto entry = reinterpret_cast<DllEntry>(base + entryPointRva);
        __try
        {
            return InvokeCrtFunction(result, entry, reinterpret_cast<HINSTANCE>(base), reason, reserved);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    class ScopedActivationContext final
    {
    public:
        explicit ScopedActivationContext(HANDLE context)
        {
            if (context && context != INVALID_HANDLE_VALUE)
                m_active = BridgeActivateActCtx(context, &m_cookie) != FALSE;
        }

        ~ScopedActivationContext()
        {
            if (m_active) BridgeDeactivateActCtx(0, m_cookie);
        }

        ScopedActivationContext(const ScopedActivationContext&) = delete;
        ScopedActivationContext& operator=(const ScopedActivationContext&) = delete;

    private:
        ULONG_PTR m_cookie = 0;
        bool m_active = false;
    };

    bool IsAbsoluteGuestPath(LPCWSTR path)
    {
        if (!path || !*path) return false;
        if (path[0] == L'\\' || path[0] == L'/') return true;
        return path[0] != L'\0' && path[1] == L':' &&
            (path[2] == L'\\' || path[2] == L'/');
    }

    const GuestResourceIdentifier* PreferredManifest(
        const std::vector<GuestResourceIdentifier>& names,
        std::initializer_list<WORD> preferredIds)
    {
        for (const WORD preferred : preferredIds)
            for (const auto& name : names)
                if (name.ordinal && name.id == preferred) return &name;
        return names.empty() ? nullptr : &names.front();
    }

    bool NormalizeRequestedName(LPCWSTR requestedName, std::wstring* normalized)
    {
        if (!requestedName || !normalized) return false;
        const size_t length = wcsnlen_s(requestedName, 32768);
        if (length == 0 || length >= 32768) return false;

        normalized->assign(requestedName, length);
        for (auto& character : *normalized)
        {
            if (character == L'/') character = L'\\';
        }
        const size_t separator = normalized->find_last_of(L'\\');
        const size_t leafStart = separator == std::wstring::npos ? 0 : separator + 1;
        if (leafStart == normalized->size()) return false;
        const size_t dot = normalized->find_last_of(L'.');
        if (dot == std::wstring::npos || dot < leafStart) *normalized += L".dll";
        return true;
    }

    constexpr wchar_t GuestSystem32[] = L"C:\\Windows\\System32";
    struct SystemImage
    {
        const wchar_t* name;
        size_t size;
        const char* digest;

        bool Matches(const std::vector<BYTE>& bytes) const
        {
            if (bytes.size() != size) return false;
            BYTE hash[32]{};
            BCRYPT_ALG_HANDLE algorithm = nullptr;
            BCRYPT_HASH_HANDLE state = nullptr;
            if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
                return false;
            const bool ok = BCRYPT_SUCCESS(::BCryptCreateHash(algorithm, &state, nullptr, 0, nullptr, 0, 0)) &&
                BCRYPT_SUCCESS(::BCryptHashData(state, const_cast<BYTE*>(bytes.data()), static_cast<ULONG>(size), 0)) &&
                BCRYPT_SUCCESS(::BCryptFinishHash(state, hash, sizeof(hash), 0));
            if (state) ::BCryptDestroyHash(state);
            ::BCryptCloseAlgorithmProvider(algorithm, 0);
            if (!ok) return false;
            constexpr char hex[] = "0123456789abcdef";
            for (size_t i = 0; i < sizeof(hash); ++i)
                if (digest[i * 2] != hex[hash[i] >> 4] || digest[i * 2 + 1] != hex[hash[i] & 15])
                    return false;
            return true;
        }
    };

    bool IsApplicationDllOverrideAllowed(const std::wstring& name)
    {
#if defined(_M_X64)
        // A private CRT owns the entire family, including FILE and locale state.
        if (name == L"ucrtbase.dll" || name == L"msvcrt.dll") return true;
        if (LiberNTProviders::IsProvider(name)) return true;
#endif
        constexpr const wchar_t* allowed[] = {
            L"xmllite.dll", L"msimg32.dll", L"shlwapi.dll", L"version.dll",
            L"comctl32.dll", L"comdlg32.dll", L"gdiplus.dll", L"riched20.dll",
            L"d3d8.dll", L"d3d9.dll", L"ddraw.dll",
            L"d3dcompiler_43.dll", L"d3dcompiler_46.dll", L"d3dcompiler_47.dll",
            L"dinput.dll", L"dinput8.dll", L"dsound.dll",
            L"opengl32.dll", L"vulkan-1.dll", L"winmm.dll",
            L"xaudio2_7.dll", L"xaudio2_8.dll", L"xaudio2_9.dll",
            L"xinput1_1.dll", L"xinput1_2.dll", L"xinput1_3.dll",
            L"xinput1_4.dll", L"xinput9_1_0.dll"
        };
        for (const auto* module : allowed)
            if (name == module) return true;
        return false;
    }
}

struct GuestModuleLoader::Module final
{
    std::wstring identity;
    std::wstring canonicalName;
    PeImageInfo metadata;
    MappedPeImage mapped;
    RuntimeImage runtime;
    BindingReport bindings;
    unsigned diagnosticImports = 0;
    ULONG references = 1;
    std::uint64_t attachSequence = 0;
    bool loading = true;
    bool unloading = false;
    bool pinned = false;
    bool overrideImage = false;
    bool publishedProcedure = false;
    bool resourceOnly = false;
    bool processAttached = false;
    bool threadNotifications = true;
    HANDLE activationContext = nullptr;
    std::unordered_map<std::wstring, HMODULE> dependencyModules;
    std::vector<HMODULE> dependencyReferences;
};

struct GuestModuleLoader::ModuleCandidate final
{
    std::wstring identity;
    std::wstring displayName;
};

struct GuestModuleLoader::DllProvider final
{
    std::wstring path;
    const SystemImage* system = nullptr;
    std::vector<ImportedSymbol> required;
    std::once_flag checked;
    bool selected = false;
    std::vector<BYTE> firstImage;

    // Decide once per guest process, before publishing any address from this
    // family. Never fall back per export after the image has been selected.
    bool Select(GuestStorageContext& storage)
    {
        if (!system) return true;
        std::call_once(checked, [&] {
            DWORD error = ERROR_SUCCESS;
            std::vector<BYTE> bytes;
            if (!storage.ReadAllBytes(path.c_str(), &bytes, &error) || !system->Matches(bytes))
            {
                RuntimeDiagnostics::Record(L"DLL SYSTEM FALLBACK: " + path +
                    (error ? L" unavailable, error " + std::to_wstring(error) : L" unrecognized image") + L".");
                return;
            }
            if (!required.empty())
            {
                PeImageInfo image;
                if (!PeImage::Inspect(bytes.data(), bytes.size(), &image)) return;
                for (const auto& symbol : required)
                {
                    if (std::none_of(image.exports.begin(), image.exports.end(), [&](const ExportedSymbol& entry) {
                        return entry.rva && (symbol.importedByOrdinal
                            ? entry.ordinal == symbol.ordinal : entry.name == symbol.name);
                    }))
                    {
                        RuntimeDiagnostics::Record(L"DLL SYSTEM FALLBACK: " + path + L" lacks " +
                            (symbol.importedByOrdinal ? L"#" + std::to_wstring(symbol.ordinal) : symbol.name) + L".");
                        return;
                    }
                }
            }
            firstImage.swap(bytes);
            selected = true;
            RuntimeDiagnostics::Record(L"DLL SYSTEM SELECTED: " + path + L".");
        });
        return selected;
    }
};

GuestModuleLoader::GuestModuleLoader(
    std::shared_ptr<GuestStorageContext> storage,
    ImportResolver resolver,
    std::shared_ptr<GuestKernelContext> kernel,
    const std::vector<CrtStartupFile>& inherited,
    const PeImageInfo* mainImage)
    : m_storage(std::move(storage)),
      m_crtFiles(CreateGuestCrtFileBackend(m_storage, std::move(kernel))),
      m_stdio(m_crtFiles),
      m_resolver(std::move(resolver))
{
    if (!m_crtFiles.InitializeStandards(inherited)) throw std::bad_alloc();
    if (!mainImage || mainImage->machine == IMAGE_FILE_MACHINE_AMD64)
    {
        ReadApplicationDllOverrides();
        if (m_storage && mainImage) ConfigureSystemDlls(*mainImage);
    }
}

GuestModuleLoader::~GuestModuleLoader()
{
    ReleaseAll();
    m_stdio.CloseAll(true, !m_crtState.suppressStdioFlush.load());
}

void GuestModuleLoader::ReadApplicationDllOverrides()
{
    if (!m_storage) return;
    const std::wstring& executable = m_storage->ModulePath();
    const std::wstring sidecarName = FileNameOf(executable) + L".dll-overrides";
    std::vector<BYTE> bytes;
    if (!m_storage->ReadAllBytes(JoinPath(DirectoryOf(executable), sidecarName).c_str(), &bytes, nullptr))
        return;

    constexpr size_t maximumProfileSize = 4096;
    if (bytes.size() > maximumProfileSize ||
        std::find(bytes.begin(), bytes.end(), BYTE{0}) != bytes.end())
    {
        RuntimeDiagnostics::Record(L"DLL OVERRIDE: ignored invalid profile for " + executable + L".");
        return;
    }

    // Eligible DLL names are ASCII. Accept a UTF-8 BOM for text editors.
    std::wstring profile(bytes.begin(), bytes.end());
    size_t start = profile.compare(0, 3, L"\xEF\xBB\xBF") == 0 ? 3 : 0;
    for (size_t line = 1; start < profile.size(); ++line)
    {
        const size_t newline = profile.find(L'\n', start);
        std::wstring name = profile.substr(start, newline - start);
        start = newline == std::wstring::npos ? profile.size() : newline + 1;
        const auto first = name.find_first_not_of(L" \t\r");
        if (first == std::wstring::npos || name[first] == L'#') continue;
        name = Lowercase(name.substr(first, name.find_last_not_of(L" \t\r") - first + 1));
        const bool disabled = name.front() == L'-';
        if (disabled) name.erase(0, 1);
        if (!IsApplicationDllOverrideAllowed(name))
        {
            RuntimeDiagnostics::Record(L"DLL OVERRIDE: ignored ineligible entry at line " +
                std::to_wstring(line) + L" for " + executable + L".");
            continue;
        }
        if (m_dllProviders.count(name)) continue;
        auto& entry = m_dllProviders[name];
        if (!disabled)
        {
            entry = std::make_shared<DllProvider>();
            entry->path = JoinPath(DirectoryOf(executable), name);
        }
        RuntimeDiagnostics::Record(L"DLL OVERRIDE: " + name +
            (disabled ? L" disabled for " : L" selected for ") + executable + L".");
    }
}

void GuestModuleLoader::ConfigureSystemDlls(const PeImageInfo& mainImage)
{
#if defined(_M_X64)
    static constexpr SystemImage catalog[] = {
#include "Bridge/LiberNTSystem.inc"
    };
    for (const auto& image : catalog)
    {
        if (m_dllProviders.count(image.name)) continue;
        auto entry = std::make_shared<DllProvider>();
        entry->path = JoinPath(GuestSystem32, image.name);
        entry->system = &image;
        m_dllProviders.emplace(image.name, std::move(entry));
    }
    for (const auto& symbol : mainImage.imports)
    {
        if (symbol.delayLoaded) continue;
        const auto name = Lowercase(ApiSetHostLibrary(symbol.library));
        const auto it = m_dllProviders.find(name);
        if (it != m_dllProviders.end() && it->second && it->second->system)
            it->second->required.push_back(symbol);
    }
#endif
}

bool GuestModuleLoader::HasDllProvider(LPCWSTR requestedName) const
{
    return !DllProviderPath(requestedName).empty();
}

std::wstring GuestModuleLoader::DllProviderPath(LPCWSTR requestedName) const
{
    if (m_dllProviders.empty() || !requestedName) return {};
    std::wstring name;
    if (!NormalizeRequestedName(requestedName, &name)) return {};
    if (name.find_first_of(L"\\/:") != std::wstring::npos)
    {
        // Treat the guest system directory as another spelling of the same
        // logical module. Do not redirect unrelated absolute or relative paths.
        std::wstring canonical;
        if (!m_storage->CanonicalPath(name.c_str(), &canonical, nullptr) ||
            _wcsicmp(DirectoryOf(canonical).c_str(), GuestSystem32)) return {};
        name = FileNameOf(canonical);
    }
    name = Lowercase(ApiSetHostLibrary(name));
    const auto it = m_dllProviders.find(name);
    if (it == m_dllProviders.end() || !it->second) return {};
    const auto& entry = *it->second;
    if (entry.system && (name == LiberNTGraphics::User || name == LiberNTGraphics::Gdi) &&
        !HasDllProvider(LiberNTGraphics::Services)) return {};
    return it->second->Select(*m_storage) ? entry.path : std::wstring();
}

bool GuestModuleLoader::BuildCandidates(
    LPCWSTR requestedName,
    DWORD searchFlags,
    std::vector<ModuleCandidate>* candidates,
    std::wstring* requestedBaseName,
    bool* searchByBaseName,
    DWORD* win32Error,
    LPCWSTR searchPath,
    LPCWSTR dependencyDirectory) const
{
    if (!candidates || !requestedBaseName || !searchByBaseName || !m_storage ||
        (searchFlags & ~SupportedSearchFlags) != 0)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    candidates->clear();
    requestedBaseName->clear();
    *searchByBaseName = false;

    std::wstring normalized;
    if (!NormalizeRequestedName(requestedName, &normalized))
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        return false;
    }
    const bool containsPath = normalized.find(L'\\') != std::wstring::npos ||
        (normalized.size() >= 2 && normalized[1] == L':');
    if (!containsPath && IsApiSetLibrary(normalized))
    {
        const std::wstring apiSetHost = ApiSetHostLibrary(normalized);
        RuntimeDiagnostics::Record(
            L"APISET: " + normalized + L" -> " + apiSetHost + L".");
        normalized = apiSetHost;
    }
    *requestedBaseName = FileNameOf(normalized);

    const std::wstring applicationDirectory = DirectoryOf(m_storage->ModulePath());
    if (applicationDirectory.empty())
    {
        SetWin32Error(win32Error, ERROR_BAD_PATHNAME);
        return false;
    }

    auto addVirtual = [&](const std::wstring& path) -> bool
    {
        std::wstring canonical;
        DWORD error = ERROR_SUCCESS;
        if (!m_storage->CanonicalPath(path.c_str(), &canonical, &error))
        {
            SetWin32Error(win32Error, error);
            return false;
        }
        const std::wstring identity = L"guest:" + Lowercase(canonical);
        for (const auto& existing : *candidates)
        {
            if (existing.identity == identity)
            {
                return true;
            }
        }
        candidates->push_back({ identity, std::move(canonical) });
        return true;
    };

    *searchByBaseName = !containsPath;
    if (IsAbsoluteGuestPath(normalized.c_str()) || (normalized.size() >= 2 && normalized[1] == L':'))
    {
        if (!addVirtual(normalized)) return false;
    }
    else
    {
        const DWORD directoryFlags = searchFlags &
            (LoadLibrarySearchApplicationDir | LoadLibrarySearchUserDirs |
             LoadLibrarySearchSystem32 | LoadLibrarySearchDefaultDirs);
        const bool classicSearch = directoryFlags == 0 && (searchFlags & LoadLibrarySearchDllLoadDir) == 0;
        const bool searchApplication = (classicSearch && !(searchFlags & LoadWithAlteredSearchPath)) ||
            (searchFlags & (LoadLibrarySearchApplicationDir | LoadLibrarySearchDefaultDirs)) != 0;
        const bool searchSystem32 = classicSearch ||
            (searchFlags & (LoadLibrarySearchSystem32 | LoadLibrarySearchDefaultDirs)) != 0;

        if ((searchFlags & LoadLibrarySearchDllLoadDir) != 0 && !dependencyDirectory)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return false;
        }
        std::wstring activationPath;
        if (!containsPath && ResolveGuestActivationContextModule(normalized.c_str(), &activationPath) &&
            !addVirtual(activationPath))
        {
            return false;
        }
        if (searchPath)
        {
            const std::wstring directories = searchPath;
            for (size_t start = 0; start < directories.size();)
            {
                const size_t end = directories.find(L';', start);
                const auto directory = directories.substr(start, end - start);
                std::wstring canonical;
                DWORD ignored = ERROR_SUCCESS;
                if (!directory.empty() && m_storage->CanonicalPath(
                    JoinPath(directory, normalized).c_str(), &canonical, &ignored))
                {
                    if (!addVirtual(canonical)) return false;
                }
                if (end == std::wstring::npos) break;
                start = end + 1;
            }
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        if (dependencyDirectory && !addVirtual(JoinPath(dependencyDirectory, normalized))) return false;
        if (searchApplication)
        {
            const std::wstring logicalPath = JoinPath(applicationDirectory, normalized);
            if (!addVirtual(logicalPath)) return false;
        }
        const bool searchUserDirectories =
            (searchFlags & (LoadLibrarySearchUserDirs | LoadLibrarySearchDefaultDirs)) != 0;
        if ((classicSearch || searchUserDirectories) &&
            m_legacyDllDirectorySpecified && !m_legacyDllDirectory.empty() &&
            !addVirtual(JoinPath(m_legacyDllDirectory, normalized)))
        {
            return false;
        }
        if (searchUserDirectories)
        {
            for (const auto& directory : m_userDllDirectories)
            {
                if (!addVirtual(JoinPath(directory.second, normalized))) return false;
            }
        }
        if (searchSystem32 && !addVirtual(JoinPath(L"C:\\Windows\\System32", normalized)))
        {
            return false;
        }
        if (classicSearch && !addVirtual(JoinPath(L"C:\\Windows", normalized)))
        {
            return false;
        }
        if (classicSearch && !m_legacyDllDirectorySpecified &&
            !addVirtual(JoinPath(m_storage->CurrentDirectory(), normalized)))
        {
            return false;
        }
        if (classicSearch)
        {
            for (const auto& directory : m_environment.SearchDirectories())
            {
                std::wstring canonical;
                DWORD ignored = ERROR_SUCCESS;
                // An invalid PATH segment does not abort the whole search.
                // Canonicalization confines every candidate to guest storage.
                if (m_storage->CanonicalPath(JoinPath(directory, normalized).c_str(), &canonical, &ignored) &&
                    !addVirtual(canonical)) return false;
            }
        }
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

std::shared_ptr<GuestModuleLoader::Module> GuestModuleLoader::FindModuleLocked(HMODULE module) const
{
    for (const auto& candidate : m_modules)
    {
        if (candidate && reinterpret_cast<HMODULE>(candidate->runtime.Base()) == module)
        {
            return candidate;
        }
    }
    return nullptr;
}

bool GuestModuleLoader::ReadModuleBytes(
    const ModuleCandidate& candidate, std::vector<BYTE>* bytes, DWORD* win32Error) const
{
    const auto it = m_dllProviders.find(FileNameOf(candidate.displayName));
    const auto provider = it == m_dllProviders.end() ? nullptr : it->second.get();
    // The loader lock serializes consumption. Use exactly the verified bytes
    // on first load, and recheck a subsequent reload after FreeLibrary.
    if (provider && provider->system && _wcsicmp(provider->path.c_str(), candidate.displayName.c_str()) == 0)
    {
        if (!provider->Select(*m_storage))
        {
            SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
            return false;
        }
        if (!provider->firstImage.empty()) bytes->swap(provider->firstImage);
        else if (!m_storage->ReadAllBytes(candidate.displayName.c_str(), bytes, win32Error)) return false;
        else if (!provider->system->Matches(*bytes))
        {
            SetWin32Error(win32Error, ERROR_BAD_EXE_FORMAT);
            return false;
        }
    }
    else if (!m_storage->ReadAllBytes(candidate.displayName.c_str(), bytes, win32Error)) return false;
    RuntimeDiagnostics::Record(L"PE SOURCE: opened guest path " + candidate.displayName + L".");
    return true;
}

bool GuestModuleLoader::ReadExecutableBytes(
    LPCWSTR requestedName,
    ExecutableLookup lookup,
    std::vector<BYTE>* bytes,
    std::wstring* logicalPath,
    DWORD* win32Error) const
{
    if (!requestedName || !m_storage || !bytes || !logicalPath)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    bytes->clear();
    logicalPath->clear();
    const size_t length = wcsnlen_s(requestedName, 32768);
    if (!length || length >= 32768)
    {
        SetWin32Error(win32Error, length ? ERROR_FILENAME_EXCED_RANGE : ERROR_PATH_NOT_FOUND);
        return false;
    }
    std::wstring name(requestedName, length);
    std::replace(name.begin(), name.end(), L'/', L'\\');
    const bool commandSearch = lookup == ExecutableLookup::CommandLine;
    const size_t separator = name.find_last_of(L"\\:");
    const size_t leaf = separator == std::wstring::npos ? 0 : separator + 1;
    if (leaf >= name.size())
    {
        SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
        return false;
    }
    if (commandSearch && name.find(L'.', leaf) == std::wstring::npos)
        name += L".exe";
    else if (name.compare(0, 4, L"\\\\?\\") != 0)
    {
        const size_t last = name.find_last_not_of(L". ");
        if (last == std::wstring::npos || last < leaf)
        {
            SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
            return false;
        }
        name.resize(last + 1);
    }

    const bool searchDirectories = commandSearch && !IsAbsoluteGuestPath(name.c_str()) &&
        !(name.size() >= 2 && name[1] == L':') &&
        name.compare(0, 2, L".\\") != 0 && name.compare(0, 3, L"..\\") != 0;
    std::vector<std::wstring> directories;
    if (searchDirectories)
    {
        directories.push_back(DirectoryOf(m_storage->ModulePath()));
        if (NeedsCurrentDirectoryForExecutable(name.c_str())) directories.push_back(m_storage->CurrentDirectory());
        directories.insert(directories.end(), { L"C:\\Windows\\System32", L"C:\\Windows\\System", L"C:\\Windows" });
        const auto path = m_environment.SearchDirectories();
        directories.insert(directories.end(), path.begin(), path.end());
    }
    else
        directories.emplace_back();

    for (const auto& directory : directories)
    {
        const std::wstring candidate = JoinPath(directory, name);
        std::wstring canonical;
        DWORD error = ERROR_SUCCESS;
        if (!m_storage->CanonicalPath(candidate.c_str(), &canonical, &error))
        {
            if (searchDirectories) continue;
            SetWin32Error(win32Error, error);
            return false;
        }
        if (m_storage->ReadAllBytes(canonical.c_str(), bytes, &error))
        {
            *logicalPath = std::move(canonical);
            SetWin32Error(win32Error, ERROR_SUCCESS);
            RuntimeDiagnostics::Record(L"PROCESS SOURCE: loaded " + *logicalPath + L".");
            return true;
        }
        if (!searchDirectories || !IsMissingFile(error))
        {
            SetWin32Error(win32Error, error);
            return false;
        }
    }
    SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
    return false;
}

bool GuestModuleLoader::NeedsCurrentDirectoryForExecutable(LPCWSTR name) const
{
    std::wstring value;
    return name && (std::wcspbrk(name, L"\\/") ||
        !m_environment.Get(L"NoDefaultCurrentDirectoryInExePath", &value));
}

bool GuestModuleLoader::SetSearchPathMode(DWORD flags, DWORD* win32Error)
{
    SearchPathMode requested{};
    switch (flags)
    {
    case 0x00000001: requested = SearchPathMode::Safe; break;
    case 0x00010000: requested = SearchPathMode::Unsafe; break;
    case 0x00008001: requested = SearchPathMode::PermanentlySafe; break;
    default: SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return false;
    }
    auto current = m_searchPathMode.load();
    do
    {
        if (current == SearchPathMode::PermanentlySafe && current != requested)
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
    } while (!m_searchPathMode.compare_exchange_weak(current, requested));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestModuleLoader::UsesSafeSearchPath() const
{
    const auto mode = m_searchPathMode.load();
    if (mode != SearchPathMode::SystemDefault) return mode != SearchPathMode::Unsafe;
    constexpr DWORD readDword = 0x10; // RRF_RT_REG_DWORD
    DWORD configured = 0;
    DWORD size = sizeof(configured);
    return BridgeRegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager",
        L"SafeProcessSearchMode", readDword, nullptr, &configured, &size) == ERROR_SUCCESS && configured != 0;
}

bool GuestModuleLoader::AddDllDirectory(
    LPCWSTR path, PVOID* cookie, DWORD* win32Error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!path || !*path || !cookie || !m_storage || !IsAbsoluteGuestPath(path))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    *cookie = nullptr;
    std::wstring canonical;
    DWORD error = ERROR_SUCCESS;
    if (!m_storage->CanonicalPath(path, &canonical, &error) ||
        canonical.size() < 3 || canonical[1] != L':')
    {
        SetWin32Error(win32Error, error == ERROR_SUCCESS ? ERROR_INVALID_PARAMETER : error);
        return false;
    }
    const DWORD attributes = m_storage->GetGuestFileAttributes(canonical.c_str(), &error);
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        SetWin32Error(win32Error, error == ERROR_SUCCESS ? ERROR_PATH_NOT_FOUND : error);
        return false;
    }
    ULONG_PTR token = m_nextDllDirectoryCookie++;
    while (token == 0 || token == reinterpret_cast<ULONG_PTR>(INVALID_HANDLE_VALUE) ||
        std::find_if(m_userDllDirectories.begin(), m_userDllDirectories.end(),
            [token](const std::pair<ULONG_PTR, std::wstring>& item)
            { return item.first == token; }) != m_userDllDirectories.end())
    {
        token = m_nextDllDirectoryCookie++;
    }
    m_userDllDirectories.emplace_back(token, std::move(canonical));
    *cookie = reinterpret_cast<PVOID>(token);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestModuleLoader::RemoveDllDirectory(PVOID cookie, DWORD* win32Error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(cookie);
    const auto found = std::find_if(m_userDllDirectories.begin(), m_userDllDirectories.end(),
        [token](const std::pair<ULONG_PTR, std::wstring>& item)
        { return token != 0 && item.first == token; });
    if (found == m_userDllDirectories.end())
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    m_userDllDirectories.erase(found);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestModuleLoader::SetDllDirectory(LPCWSTR path, DWORD* win32Error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!path)
    {
        m_legacyDllDirectory.clear();
        m_legacyDllDirectorySpecified = false;
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    if (!*path)
    {
        m_legacyDllDirectory.clear();
        m_legacyDllDirectorySpecified = true;
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    if (wcschr(path, L';'))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    std::wstring canonical;
    DWORD error = ERROR_SUCCESS;
    if (!m_storage || !m_storage->CanonicalPath(path, &canonical, &error))
    {
        SetWin32Error(win32Error, error == ERROR_SUCCESS ? ERROR_INVALID_PARAMETER : error);
        return false;
    }
    m_legacyDllDirectory = std::move(canonical);
    m_legacyDllDirectorySpecified = true;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

DWORD GuestModuleLoader::GetDllDirectory(
    DWORD bufferLength, LPWSTR buffer, DWORD* win32Error) const
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    const std::wstring value = m_legacyDllDirectorySpecified
        ? m_legacyDllDirectory : std::wstring{};
    const size_t required = value.size() + 1;
    if (!buffer || bufferLength < required)
    {
        SetWin32Error(win32Error, buffer || bufferLength ? ERROR_INSUFFICIENT_BUFFER : ERROR_SUCCESS);
        return static_cast<DWORD>((std::min)(required, static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
    }
    memcpy(buffer, value.c_str(), required * sizeof(wchar_t));
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return static_cast<DWORD>(value.size());
}

bool GuestModuleLoader::LoadLibrary(
    LPCWSTR requestedName,
    HMODULE* module,
    DWORD* win32Error,
    DWORD searchFlags,
    DWORD loadBehaviorFlags,
    LPCWSTR searchPath,
    LPCWSTR dependencyDirectory)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!searchPath)
    {
        if (!searchFlags) searchFlags = m_defaultDllDirectoryFlags;
        else if (searchFlags == LoadWithAlteredSearchPath && m_defaultDllDirectoryFlags)
            searchFlags = m_defaultDllDirectoryFlags | LoadLibrarySearchDllLoadDir;
    }
    constexpr DWORD DontResolveDllReferences = 0x00000001u;
    constexpr DWORD LoadAsDataFile = 0x00000002u;
    constexpr DWORD LoadAsImageResource = 0x00000020u;
    constexpr DWORD LoadAsDataFileExclusive = 0x00000040u;
    constexpr DWORD ResourceOnlyFlags =
        LoadAsDataFile | LoadAsImageResource | LoadAsDataFileExclusive;
    constexpr DWORD SupportedBehaviorFlags = ResourceOnlyFlags | DontResolveDllReferences;
    if ((loadBehaviorFlags & ~SupportedBehaviorFlags) != 0)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    const bool resourceOnly = (loadBehaviorFlags & ResourceOnlyFlags) != 0;
    RuntimeDiagnostics::Record(L"DLL: LoadLibrary request for " + (requestedName ? std::wstring(requestedName) : L"<null>") + L".");
    if (!module || !m_resolver)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        RuntimeDiagnostics::Record(L"DLL FAILED: invalid LoadLibrary context.");
        return false;
    }
    *module = nullptr;
    std::vector<ModuleCandidate> candidates;
    std::wstring requestedBaseName;
    bool searchByBaseName = false;
    const std::wstring overridePath = resourceOnly ? std::wstring() :
        DllProviderPath(requestedName);
    if (!BuildCandidates(
        overridePath.empty() ? requestedName : overridePath.c_str(),
        searchFlags, &candidates, &requestedBaseName,
        &searchByBaseName, win32Error, searchPath, dependencyDirectory))
    {
        RuntimeDiagnostics::Record(L"DLL FAILED: invalid module name or search policy.");
        return false;
    }

    // A rejected system image must not re-enter via the ordinary DLL search
    // when a Bridge adapter is missing. Resource mappings never execute code.
    if (!resourceOnly && overridePath.empty() && m_dllProviders.count(requestedBaseName) &&
        (searchByBaseName || (!candidates.empty() &&
            !_wcsicmp(DirectoryOf(candidates.front().displayName).c_str(), GuestSystem32))))
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        return false;
    }
    if (resourceOnly)
    {
        // Data-file mappings are not members of the executable loader list on
        // Windows. Keep a separate identity so a later normal LoadLibrary can
        // still map, bind and initialize the same physical image.
        for (auto& candidate : candidates) candidate.identity += L"|resource";
    }

    if (searchByBaseName && !resourceOnly)
    {
        std::lock_guard<std::mutex> guard(m_lock);
        const auto loaded = FindModuleByBaseNameLocked(requestedBaseName);
        if (loaded)
        {
            ++loaded->references;
            *module = reinterpret_cast<HMODULE>(loaded->runtime.Base());
            SetWin32Error(win32Error, ERROR_SUCCESS);
            RuntimeDiagnostics::Record(
                L"DLL: reused loaded module " + loaded->canonicalName + L" by base name.");
            return true;
        }
    }

    std::vector<BYTE> fileBytes;
    const ModuleCandidate* resolved = nullptr;
    for (const auto& current : candidates)
    {
        {
            std::lock_guard<std::mutex> guard(m_lock);
            const auto loaded = FindModuleByIdentityLocked(current.identity);
            if (loaded)
            {
                ++loaded->references;
                *module = reinterpret_cast<HMODULE>(loaded->runtime.Base());
                SetWin32Error(win32Error, ERROR_SUCCESS);
                RuntimeDiagnostics::Record(L"DLL: reused loaded module " + loaded->canonicalName + L".");
                return true;
            }
        }
        DWORD error = ERROR_SUCCESS;
        if (resourceOnly ? m_storage->ReadAllBytes(current.displayName.c_str(), &fileBytes, &error)
                         : ReadModuleBytes(current, &fileBytes, &error))
        {
            resolved = &current;
            break;
        }
        if (!IsMissingFile(error))
        {
            SetWin32Error(win32Error, error);
            RuntimeDiagnostics::Record(L"DLL FAILED: could not read " + current.displayName +
                L"; Win32 error " + std::to_wstring(error) + L".");
            return false;
        }
    }
    if (!resolved)
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        std::wstring searched;
        for (const auto& current : candidates)
        {
            if (!searched.empty()) searched += L"; ";
            searched += current.displayName;
        }
        RuntimeDiagnostics::Record(
            L"DLL FAILED: no candidate matched " +
            (requestedName ? std::wstring(requestedName) : L"<null>") +
            L"; Win32 error " + std::to_wstring(static_cast<unsigned long>(ERROR_MOD_NOT_FOUND)) +
            L". Searched: " + searched + L".");
        return false;
    }

    const std::wstring configuredPath = resourceOnly ? std::wstring() :
        DllProviderPath(requestedBaseName.c_str());
    const bool isOverrideImage = !configuredPath.empty() &&
        _wcsicmp(configuredPath.c_str(), resolved->displayName.c_str()) == 0;
    auto candidate = std::make_shared<Module>();
    candidate->identity = resolved->identity;
    candidate->canonicalName = resolved->displayName;
    candidate->overrideImage = isOverrideImage;
    candidate->resourceOnly = resourceOnly;
    const std::wstring& canonicalName = candidate->canonicalName;
    std::wstring preparationError;
    if (!PeImage::Inspect(fileBytes.data(), fileBytes.size(), &candidate->metadata))
    {
        preparationError = candidate->metadata.error;
        SetWin32Error(win32Error, ERROR_BAD_EXE_FORMAT);
        RuntimeDiagnostics::Record(
            L"DLL FAILED: invalid PE image for " + canonicalName + L" (" +
            preparationError + L"; machine " +
            std::to_wstring(static_cast<unsigned int>(candidate->metadata.machine)) +
            L"; Win32 error " +
            std::to_wstring(static_cast<unsigned long>(ERROR_BAD_EXE_FORMAT)) + L").");
        return false;
    }
    if (!resourceOnly && candidate->metadata.machine != IMAGE_FILE_MACHINE_AMD64)
    {
        SetWin32Error(win32Error, ERROR_BAD_EXE_FORMAT);
        RuntimeDiagnostics::Record(L"DLL FAILED: cannot load x86 code into an x64 guest: " + canonicalName);
        return false;
    }
    if (isOverrideImage && !(candidate->metadata.characteristics & IMAGE_FILE_DLL))
    {
        SetWin32Error(win32Error, ERROR_BAD_EXE_FORMAT);
        RuntimeDiagnostics::Record(L"DLL OVERRIDE FAILED: " + canonicalName + L" is not a PE DLL.");
        return false;
    }
    if (!PeMapper::Materialize(fileBytes.data(), fileBytes.size(), &candidate->mapped, &preparationError) ||
        !RuntimeImage::Reserve(candidate->mapped.bytes.size(), candidate->mapped.preferredImageBase,
            &candidate->runtime, &preparationError) ||
        (!resourceOnly && !PeMapper::ApplyBaseRelocations(
            &candidate->mapped,
            reinterpret_cast<ULONGLONG>(candidate->runtime.Base()),
            &preparationError)))
    {
        candidate->runtime.Release();
        SetWin32Error(win32Error, ERROR_BAD_EXE_FORMAT);
        RuntimeDiagnostics::Record(
            L"DLL FAILED: image preparation for " + canonicalName + L" (" + preparationError + L").");
        return false;
    }

    // Publish the reserved image before binding imports. Dependency graphs can
    // contain cycles; an import back to this module must resolve to this same
    // image rather than recursively mapping a duplicate.
    {
        std::lock_guard<std::mutex> guard(m_lock);
        const auto raced = FindModuleByIdentityLocked(candidate->identity);
        if (raced)
        {
            ++raced->references;
            *module = reinterpret_cast<HMODULE>(raced->runtime.Base());
            candidate->runtime.Release();
            SetWin32Error(win32Error, ERROR_SUCCESS);
            RuntimeDiagnostics::Record(
                L"DLL: concurrent load reused " + raced->canonicalName + L".");
            return true;
        }
        m_modules.push_back(candidate);
    }

    const bool skipInitialization = resourceOnly || (loadBehaviorFlags & DontResolveDllReferences) != 0 ||
        (candidate->metadata.characteristics & IMAGE_FILE_DLL) == 0;
    if (skipInitialization)
    {
        const bool copied = candidate->runtime.CopyFrom(candidate->mapped, &preparationError);
        const bool protectedImage = copied && (resourceOnly ||
            candidate->runtime.FinalizeProtections(candidate->mapped, &preparationError));
        if (!copied || !protectedImage)
        {
            {
                std::lock_guard<std::mutex> guard(m_lock);
                m_modules.erase(std::remove(
                    m_modules.begin(), m_modules.end(), candidate), m_modules.end());
            }
            candidate->runtime.Release();
            SetWin32Error(win32Error, ERROR_BAD_EXE_FORMAT);
            RuntimeDiagnostics::Record(
                L"DLL FAILED: non-initializing mapping failed for " + canonicalName +
                L" (" + preparationError + L").");
            return false;
        }
        {
            std::lock_guard<std::mutex> guard(m_lock);
            candidate->loading = false;
        }
        *module = reinterpret_cast<HMODULE>(candidate->runtime.Base());
        SetWin32Error(win32Error, ERROR_SUCCESS);
        RuntimeDiagnostics::Record(resourceOnly
            ? L"DLL RESOURCE: mapped without IAT/TLS/DllMain: " + canonicalName + L"."
            : L"DLL NORESOLVE: mapped without IAT/TLS/DllMain: " + canonicalName + L".");
        return true;
    }

    const DWORD directoryFlags = LoadLibrarySearchDllLoadDir | LoadWithAlteredSearchPath;
    const std::wstring dependencyRoot = dependencyDirectory ? dependencyDirectory :
        ((searchFlags & directoryFlags) ? DirectoryOf(canonicalName) : std::wstring());
    const ImportResolver dependencyResolver = [this, candidate, searchFlags, searchPath, dependencyRoot](const ImportedSymbol& symbol)
    {
        return ResolveModuleImport(symbol, candidate, searchFlags, nullptr, searchPath,
            dependencyRoot.empty() ? nullptr : dependencyRoot.c_str(), true);
    };

    if (!ImportBinder::Bind(
            &candidate->mapped,
            candidate->metadata,
            dependencyResolver,
            &candidate->bindings,
            &preparationError) ||
        candidate->bindings.unresolved != 0 ||
        !candidate->runtime.CopyFrom(candidate->mapped, &preparationError) ||
        !candidate->runtime.FinalizeProtections(candidate->mapped, &preparationError))
    {
        {
            std::lock_guard<std::mutex> guard(m_lock);
            m_modules.erase(std::remove(m_modules.begin(), m_modules.end(), candidate), m_modules.end());
        }
        candidate->runtime.Release();
        ReleaseModuleDependencies(candidate);
        SetWin32Error(win32Error, ERROR_PROC_NOT_FOUND);
        RuntimeDiagnostics::Record(
            L"DLL FAILED: import binding for " + canonicalName + L" (" + preparationError +
            L"; " + std::to_wstring(candidate->bindings.unresolved) +
            L" unresolved imports; Win32 error " +
            std::to_wstring(static_cast<unsigned long>(ERROR_PROC_NOT_FOUND)) + L").");
        return false;
    }

    if (isOverrideImage)
    {
        // Count final target addresses rather than matches in the profile.
        // Forwarders and dependencies can change the owning image. Log before
        // DllMain so a failure during attachment still leaves useful evidence.
        std::wstring routes;
        {
            std::lock_guard<std::mutex> guard(m_lock);
            for (const auto& image : m_modules)
            {
                if (!image || image == candidate || image->resourceOnly || !image->runtime.Base()) continue;
                const auto base = reinterpret_cast<ULONG_PTR>(image->runtime.Base());
                const auto size = image->runtime.Size();
                const auto& entries = candidate->bindings.resolutions;
                const auto hits = std::count_if(entries.begin(), entries.end(),
                    [base, size](const ImportResolution& entry) {
                        return entry.targetAddress >= base && entry.targetAddress - base < size;
                    });
                if (hits) routes += L" " + FileNameOf(image->canonicalName) + L"=" + std::to_wstring(hits);
            }
        }
        RuntimeDiagnostics::Record(L"DLL OVERRIDE IAT: " + canonicalName +
            L" bound=" + std::to_wstring(candidate->bindings.bound) +
            L" deferred=" + std::to_wstring(candidate->bindings.deferred) +
            L" diagnostics=" + std::to_wstring(candidate->diagnosticImports) +
            L" guest targets:" + (routes.empty() ? L" none" : routes));
    }

    // ReactOS/NT associates an entry-point activation context with each
    // loader entry and activates it while TLS callbacks and DllMain run.  The
    // process-default context remains the fallback for DLLs without a
    // manifest; an embedded RT_MANIFEST gets its own independently ref-counted
    // context.
    std::vector<GuestResourceIdentifier> manifestNames;
    const HMODULE candidateHandle = reinterpret_cast<HMODULE>(candidate->runtime.Base());
    const GuestResourceStatus manifestStatus = EnumerateGuestResourceNames(
        candidateHandle, MAKEINTRESOURCEW(24), &manifestNames);
    if (manifestStatus == GuestResourceStatus::Success && !manifestNames.empty())
    {
        // ID 2 is the standard DLL manifest, ID 3 is its no-static-import
        // variant. ID 1 remains a fallback for nonconforming images.
        const GuestResourceIdentifier* manifestName =
            PreferredManifest(manifestNames, { 2, 3, 1 });
        const LPCWSTR resourceName = manifestName->ordinal
            ? MAKEINTRESOURCEW(manifestName->id) : manifestName->text.c_str();
        GuestActCtxW actctx{};
        actctx.cbSize = sizeof(actctx);
        actctx.dwFlags = ActCtxResourceNameValid | ActCtxModuleValid;
        actctx.lpSource = candidate->canonicalName.c_str();
        actctx.lpResourceName = resourceName;
        actctx.hModule = candidateHandle;
        candidate->activationContext = BridgeCreateActCtxW(&actctx);
        if (candidate->activationContext == INVALID_HANDLE_VALUE)
        {
            candidate->activationContext = nullptr;
            {
                std::lock_guard<std::mutex> guard(m_lock);
                m_modules.erase(std::remove(m_modules.begin(), m_modules.end(), candidate), m_modules.end());
            }
            candidate->runtime.Release();
            ReleaseModuleDependencies(candidate);
            SetWin32Error(win32Error, ERROR_SXS_CANT_GEN_ACTCTX);
            RuntimeDiagnostics::Record(
                L"DLL FAILED: activation context creation failed for " + canonicalName + L".");
            return false;
        }
        RuntimeDiagnostics::Record(
            L"DLL ACTCTX: associated embedded manifest with " + canonicalName + L".");
    }

    ScopedActivationContext activation(candidate->activationContext);
    const auto discardFailedProcedures = [&]()
    {
        // Classes can be published from either TLS or DllMain. Drop these
        // before returning the address range to the loader on failed attach.
        if (candidate->overrideImage)
            if (auto* windows = CurrentGuestWindowManager())
                windows->DiscardFailedProviderProcedures(
                    reinterpret_cast<ULONG_PTR>(candidate->runtime.Base()), candidate->runtime.Size());
    };
    if (!candidate->runtime.NotifyTls(DLL_PROCESS_ATTACH, &preparationError))
    {
        discardFailedProcedures();
        {
            std::lock_guard<std::mutex> guard(m_lock);
            m_modules.erase(std::remove(m_modules.begin(), m_modules.end(), candidate), m_modules.end());
        }
        candidate->runtime.Release();
        if (candidate->activationContext)
        {
            BridgeReleaseActCtx(candidate->activationContext);
            candidate->activationContext = nullptr;
        }
        ReleaseModuleDependencies(candidate);
        SetWin32Error(win32Error, ERROR_DLL_INIT_FAILED);
        RuntimeDiagnostics::Record(
            L"DLL FAILED: TLS process attach failed for " + canonicalName + L" (" +
            preparationError + L").");
        return false;
    }

    BOOL attachResult = TRUE;
    if (!InvokeDllEntry(candidate->runtime.Base(), candidate->mapped.entryPointRva,
            DLL_PROCESS_ATTACH, nullptr, &attachResult) || !attachResult)
    {
        std::wstring ignored;
        candidate->runtime.NotifyTls(DLL_PROCESS_DETACH, &ignored);
        discardFailedProcedures();
        {
            std::lock_guard<std::mutex> guard(m_lock);
            m_modules.erase(std::remove(m_modules.begin(), m_modules.end(), candidate), m_modules.end());
        }
        candidate->runtime.Release();
        if (candidate->activationContext)
        {
            BridgeReleaseActCtx(candidate->activationContext);
            candidate->activationContext = nullptr;
        }
        ReleaseModuleDependencies(candidate);
        SetWin32Error(win32Error, ERROR_DLL_INIT_FAILED);
        RuntimeDiagnostics::Record(L"DLL FAILED: " + canonicalName + L" rejected DLL_PROCESS_ATTACH.");
        return false;
    }
    {
        std::lock_guard<std::mutex> guard(m_lock);
        candidate->processAttached = true;
        candidate->loading = false;
        candidate->attachSequence = m_nextAttachSequence++;
    }

    *module = reinterpret_cast<HMODULE>(candidate->runtime.Base());
    SetWin32Error(win32Error, ERROR_SUCCESS);
    if (isOverrideImage) RuntimeDiagnostics::Record(L"DLL OVERRIDE ACTIVE: " + canonicalName + L".");
    RuntimeDiagnostics::Record(
        L"DLL OK: " + canonicalName + L" loaded; " +
        std::to_wstring(candidate->bindings.bound) + L" imports bound, " +
        std::to_wstring(candidate->bindings.deferred) + L" delay imports deferred.");
    return true;
}

ImportResolution GuestModuleLoader::ResolveImport(
    const ImportedSymbol& symbol, DWORD searchFlags, DWORD* win32Error)
{
    return ResolveModuleImport(symbol, nullptr, searchFlags, win32Error);
}

ImportResolution GuestModuleLoader::ResolveStaticImport(const ImportedSymbol& symbol)
{
    return ResolveModuleImport(symbol, nullptr, 0, nullptr, nullptr, nullptr, true);
}

ImportResolution GuestModuleLoader::ResolveModuleImport(
    const ImportedSymbol& symbol, const std::shared_ptr<Module>& importer,
    DWORD searchFlags, DWORD* win32Error, LPCWSTR searchPath, LPCWSTR dependencyDirectory,
    bool staticImport)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!searchFlags && !searchPath) searchFlags = m_defaultDllDirectoryFlags;
    ImportedSymbol canonical = symbol;
    canonical.library = ApiSetHostLibrary(symbol.library);
#if defined(_M_X64)
    // Only the selected symbols use guest DLLs behind the virtual facades.
    // The normal loader below owns the dependency, its IAT and its lifetime.
    if (!m_dllProviders.empty() && !canonical.importedByOrdinal)
    {
        const auto provider = LiberNTProviders::Provider(canonical.library, canonical.name,
            importer ? FileNameOf(importer->canonicalName) : std::wstring());
        if (provider && !HasDllProvider(canonical.library.c_str()) &&
            HasDllProvider(provider))
        {
            if (LiberNTGraphics::IsProvider(provider) &&
                !HasDllProvider(LiberNTGraphics::Services))
            {
                SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
                return {ImportDisposition::Unsupported, L"Missing bridgewin32u.dll service provider.", 0};
            }
            canonical.library = provider;
        }
    }
#endif
    const auto overridePath = DllProviderPath(canonical.library.c_str());
    const bool useOverride = !overridePath.empty();
    ImportResolution resolution = useOverride
        ? ImportResolution{ ImportDisposition::Unsupported, L"", 0 }
        : m_resolver(canonical);
    const bool preferImage = PreferredLibraryProvider(canonical.library.c_str()) ==
        LibraryPreference::GuestForAllImports;
    if (resolution.targetAddress != 0 && !preferImage && !resolution.preferGuestExport)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return resolution;
    }

    const std::wstring importName = canonical.importedByOrdinal
        ? L"#" + std::to_wstring(canonical.ordinal) : canonical.name;
    const auto fail = [&](DWORD error, const wchar_t* reason, bool allowDiagnosticStub = false)
    {
        if (allowDiagnosticStub && staticImport && !useOverride)
        {
            const auto stub = ResolveDiagnosticApiStub(canonical);
            if (stub.targetAddress)
            {
                if (importer) ++importer->diagnosticImports;
                SetWin32Error(win32Error, ERROR_SUCCESS);
                return stub;
            }
        }
        SetWin32Error(win32Error, error);
        resolution.targetAddress = 0;
        resolution.disposition = ImportDisposition::Unsupported;
        resolution.note = reason;
        RuntimeDiagnostics::Record(std::wstring(importer ? L"DLL IMPORT MISSING: importer='" : L"IMPORT MISSING: importer='") +
            (importer ? importer->canonicalName : L"<process>") + L"' symbol=" +
            canonical.library + L"!" + importName + L" error=" + std::to_wstring(error) +
            L" reason='" + reason + L"'.");
        return resolution;
    };

    std::string asciiName;
    LPCSTR requested = nullptr;
    if (canonical.importedByOrdinal)
    {
        if (!canonical.ordinal) return fail(ERROR_PROC_NOT_FOUND, L"Invalid export ordinal.");
        requested = reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(canonical.ordinal));
    }
    else
    {
        if (canonical.name.empty()) return fail(ERROR_INVALID_PARAMETER, L"Empty export name.");
        for (const wchar_t character : canonical.name)
        {
            if (character == 0 || character > 0x7f)
                return fail(ERROR_NO_UNICODE_TRANSLATION, L"Export name is not ASCII.");
            asciiName.push_back(static_cast<char>(character));
        }
        requested = asciiName.c_str();
    }

    const std::wstring key = Lowercase(canonical.library);
    HMODULE dependency = nullptr;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        auto& cache = importer ? importer->dependencyModules : m_importModules;
        const auto cached = cache.find(key);
        if (cached != cache.end()) dependency = cached->second;
        if (!dependency)
        {
            const auto existing = useOverride
                ? FindModuleByIdentityLocked(L"guest:" + Lowercase(overridePath))
                : FindModuleByBaseNameLocked(FileNameOf(canonical.library));
            if (existing && canonical.library.find_first_of(L"\\/") == std::wstring::npos)
            {
                dependency = reinterpret_cast<HMODULE>(existing->runtime.Base());
                cache.emplace(key, dependency);
                // A loading module forms a non-owning dependency cycle edge.
                // Process-level imports still retain their own reference.
                if (!importer || (!existing->loading && existing != importer))
                {
                    ++existing->references;
                    if (importer) importer->dependencyReferences.push_back(dependency);
                }
            }
        }
    }
    DWORD error = ERROR_SUCCESS;
    if (!dependency)
    {
        LoadLibrary(canonical.library.c_str(), &dependency, &error, searchFlags, 0, searchPath, dependencyDirectory);
        if (!dependency)
        {
            if ((preferImage || resolution.preferGuestExport) && resolution.targetAddress && error == ERROR_MOD_NOT_FOUND)
            {
                SetWin32Error(win32Error, ERROR_SUCCESS);
                return resolution;
            }
            return fail(error, useOverride ? L"Selected guest DLL could not be loaded."
                : L"Guest dependency could not be loaded.", error == ERROR_MOD_NOT_FOUND);
        }
        // DllMain may have re-entered resolution and populated the cache.
        // Transfer our load reference if that entry was only a cycle edge;
        // otherwise release the duplicate reference outside m_lock.
        bool releaseDuplicate = false;
        const HMODULE loaded = dependency;
        {
            std::lock_guard<std::mutex> guard(m_lock);
            auto& cache = importer ? importer->dependencyModules : m_importModules;
            const auto inserted = cache.emplace(key, loaded);
            dependency = inserted.first->second;
            if (importer && dependency == loaded &&
                std::find(importer->dependencyReferences.begin(), importer->dependencyReferences.end(), loaded) ==
                    importer->dependencyReferences.end())
                importer->dependencyReferences.push_back(loaded);
            else
                releaseDuplicate = !inserted.second;
        }
        if (releaseDuplicate)
        {
            DWORD ignored = ERROR_SUCCESS;
            FreeLibrary(loaded, &ignored);
        }
    }
    // Track export traversal after loading. DllMain may legitimately query
    // this same symbol while its module is being initialized.
    for (const auto& pending : m_resolvingImports)
    {
        if (_wcsicmp(pending.library.c_str(), canonical.library.c_str()) == 0 &&
            pending.importedByOrdinal == canonical.importedByOrdinal &&
            (canonical.importedByOrdinal ? pending.ordinal == canonical.ordinal
                                        : pending.name == canonical.name))
            return fail(ERROR_PROC_NOT_FOUND, L"Recursive import resolution.");
    }
    if (m_resolvingImports.size() >= 64)
        return fail(ERROR_PROC_NOT_FOUND, L"Import resolution depth exceeded.");
    m_resolvingImports.push_back(canonical);
    struct ResolutionScope
    {
        std::vector<ImportedSymbol>& pending;
        ~ResolutionScope() { pending.pop_back(); }
    } scope{ m_resolvingImports };

    const FARPROC procedure = ResolveProcedure(dependency, requested, &error,
        searchFlags, searchPath, dependencyDirectory);
    if (!procedure && resolution.preferGuestExport && error == ERROR_PROC_NOT_FOUND)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return resolution;
    }
    if (!procedure) return fail(error, useOverride ? L"Selected guest DLL lacks this export."
        : L"Guest dependency does not provide the requested export.", error == ERROR_PROC_NOT_FOUND);
    resolution.targetAddress = reinterpret_cast<ULONGLONG>(procedure);
    resolution.preferGuestExport = false;
    resolution.disposition = ImportDisposition::NeedsBridge;
    resolution.note = useOverride ? L"Resolved from guest DLL provider " + overridePath + L"."
        : L"Resolved from guest dependency " + canonical.library + L".";
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return resolution;
}

bool GuestModuleLoader::GetModuleHandle(
    LPCWSTR requestedName,
    HMODULE* module,
    DWORD* win32Error, bool addReference, bool pin) const
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!module)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    *module = nullptr;

    std::vector<ModuleCandidate> candidates;
    std::wstring requestedBaseName;
    bool searchByBaseName = false;
    const auto overridePath = DllProviderPath(requestedName);
    if (!BuildCandidates(
        overridePath.empty() ? requestedName : overridePath.c_str(), 0, &candidates, &requestedBaseName,
        &searchByBaseName, win32Error))
    {
        return false;
    }

    std::lock_guard<std::mutex> guard(m_lock);
    std::shared_ptr<Module> found;
    if (searchByBaseName)
    {
        found = FindModuleByBaseNameLocked(requestedBaseName);
    }
    else
    {
        for (const auto& candidate : candidates)
        {
            found = FindModuleByIdentityLocked(candidate.identity);
            if (found) break;
        }
    }
    if (!found || found->unloading)
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        return false;
    }

    if (addReference) ReferenceModuleLocked(*found, pin);
    *module = reinterpret_cast<HMODULE>(found->runtime.Base());
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

void GuestModuleLoader::RetainProcedureProvider(ULONG_PTR address, LPCWSTR role)
{
    if (!address || m_dllProviders.empty()) return;
    std::shared_ptr<Module> owner;
    {
        // DllMain may be running on the calling thread. Only inspect the
        // published image table, never wait on the recursive loader lock here.
        std::lock_guard<std::mutex> guard(m_lock);
        for (const auto& candidate : m_modules)
        {
            if (!candidate || !candidate->overrideImage || candidate->resourceOnly ||
                candidate->unloading || !candidate->runtime.Base()) continue;
            const auto base = reinterpret_cast<ULONG_PTR>(candidate->runtime.Base());
            if (address < base || address - base >= candidate->runtime.Size()) continue;
            if (candidate->publishedProcedure) return;
            candidate->publishedProcedure = true;
            candidate->pinned = true;
            owner = candidate;
            break;
        }
    }
    if (owner) RuntimeDiagnostics::Record(L"DLL OVERRIDE CALLBACK: " + owner->canonicalName +
        L" retained until process detach for " + role + L".");
}

bool GuestModuleLoader::GetModuleHandleFromAddress(
    ULONG_PTR address, HMODULE* module, DWORD* win32Error, bool addReference, bool pin) const
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!address || !module)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    *module = nullptr;
    std::lock_guard<std::mutex> guard(m_lock);
    for (const auto& candidate : m_modules)
    {
        if (!candidate || candidate->unloading || candidate->resourceOnly || !candidate->runtime.Base() ||
            candidate->runtime.Size() == 0)
            continue;
        const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(candidate->runtime.Base());
        if (address >= base && address - base < candidate->runtime.Size())
        {
            if (addReference) ReferenceModuleLocked(*candidate, pin);
            *module = reinterpret_cast<HMODULE>(candidate->runtime.Base());
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
    }
    SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
    return false;
}

bool GuestModuleLoader::AddReference(HMODULE module, bool pin, DWORD* win32Error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    std::lock_guard<std::mutex> guard(m_lock);
    const auto candidate = FindModuleLocked(module);
    if (!candidate || candidate->unloading)
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        return false;
    }
    ReferenceModuleLocked(*candidate, pin);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

void GuestModuleLoader::ReferenceModuleLocked(Module& module, bool pin)
{
    if (pin) module.pinned = true;
    else if (!module.pinned && module.references != (std::numeric_limits<ULONG>::max)())
        ++module.references;
}

void GuestModuleLoader::SetDefaultDllDirectories(DWORD flags)
{
    std::lock_guard<std::recursive_mutex> guard(m_loaderLock);
    m_defaultDllDirectoryFlags = flags;
}

bool GuestModuleLoader::GetModulePath(
    HMODULE module,
    std::wstring* path,
    DWORD* win32Error,
    bool executableOnly) const
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!path)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    path->clear();
    std::lock_guard<std::mutex> guard(m_lock);
    const auto found = FindModuleLocked(module);
    if (!found || (executableOnly && (found->resourceOnly || found->unloading)))
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        return false;
    }
    *path = found->canonicalName;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

FARPROC GuestModuleLoader::GetProcAddress(HMODULE module, LPCSTR nameOrOrdinal, DWORD* win32Error)
{
    return ResolveProcedure(module, nameOrOrdinal, win32Error, 0, nullptr, nullptr);
}

FARPROC GuestModuleLoader::ResolveProcedure(HMODULE module, LPCSTR nameOrOrdinal, DWORD* win32Error,
    DWORD searchFlags, LPCWSTR searchPath, LPCWSTR dependencyDirectory)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!module || !nameOrOrdinal)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        RuntimeDiagnostics::Record(
            L"GetProcAddress FAILED: invalid module or symbol (module=" +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(module)) + L", symbol=" +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(nameOrOrdinal)) + L").");
        return nullptr;
    }

    std::shared_ptr<Module> candidate;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        candidate = FindModuleLocked(module);
    }
    const auto runtime = CurrentGuestRuntime();
    const bool mainImage = runtime && runtime->ImageBase() == reinterpret_cast<const BYTE*>(module);
    if ((!candidate || candidate->resourceOnly) && !mainImage)
    {
        SetWin32Error(win32Error,
            candidate ? ERROR_PROC_NOT_FOUND : ERROR_MOD_NOT_FOUND);
        RuntimeDiagnostics::Record(
            L"GetProcAddress FAILED: module handle " +
            std::to_wstring(reinterpret_cast<ULONG_PTR>(module)) + L" is not a loaded guest image.");
        return nullptr;
    }

    const auto& exports = mainImage ? runtime->Metadata().exports : candidate->metadata.exports;
    const auto imageBase = mainImage ? runtime->ImageBase() : candidate->runtime.Base();
    const auto imageSize = mainImage ? runtime->ImageSize() : candidate->runtime.Size();
    const auto& imageName = mainImage ? m_storage->ModulePath() : candidate->canonicalName;
    const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(nameOrOrdinal);
    const bool byOrdinal = raw <= 0xffff;
    std::wstring requested;
    if (byOrdinal)
    {
        requested = L"#" + std::to_wstring(raw);
    }
    else
    {
        for (const unsigned char* current = reinterpret_cast<const unsigned char*>(nameOrOrdinal); *current; ++current)
        {
            requested.push_back(static_cast<wchar_t>(*current));
        }
    }
    const ExportedSymbol* found = nullptr;
    for (const auto& symbol : exports)
    {
        const bool matches = byOrdinal
            ? symbol.ordinal == raw
            : !symbol.name.empty() && symbol.name == requested;
        if (matches)
        {
            found = &symbol;
            break;
        }
    }
    if (found && found->rva != 0 && found->forwarder.empty() &&
        found->rva < imageSize)
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        RuntimeDiagnostics::Record(L"GetProcAddress OK: " + imageName + L"!" + requested + L".");
        return reinterpret_cast<FARPROC>(imageBase + found->rva);
    }

    if (found && !found->forwarder.empty() && g_forwarderDepth < 32)
    {
        const size_t separator = found->forwarder.find_last_of(L'.');
        if (separator != std::wstring::npos && separator != 0 &&
            separator + 1 < found->forwarder.size())
        {
            const std::wstring library = found->forwarder.substr(0, separator) + L".dll";
            const std::wstring forwardedName = found->forwarder.substr(separator + 1);
            ImportedSymbol forwarded;
            forwarded.library = library;
            if (forwardedName.front() == L'#')
            {
                wchar_t* end = nullptr;
                const unsigned long ordinal = wcstoul(forwardedName.c_str() + 1, &end, 10);
                if (end && *end == L'\0' && ordinal <= 0xffff)
                {
                    forwarded.importedByOrdinal = true;
                    forwarded.ordinal = static_cast<WORD>(ordinal);
                }
                else
                {
                    SetWin32Error(win32Error, ERROR_PROC_NOT_FOUND);
                    return nullptr;
                }
            }
            else
            {
                forwarded.name = forwardedName;
            }

            ++g_forwarderDepth;
            struct ForwarderScope
            {
                ~ForwarderScope() { --g_forwarderDepth; }
            } scope;
            DWORD error = ERROR_SUCCESS;
            const auto resolution = ResolveModuleImport(forwarded, candidate, searchFlags, &error,
                searchPath, dependencyDirectory);
            if (resolution.targetAddress != 0)
            {
                SetWin32Error(win32Error, ERROR_SUCCESS);
                RuntimeDiagnostics::Record(
                    L"GetProcAddress FORWARDED: " + imageName + L"!" +
                    requested + L" -> " + found->forwarder + L".");
                return reinterpret_cast<FARPROC>(resolution.targetAddress);
            }
        }
    }

    SetWin32Error(win32Error, ERROR_PROC_NOT_FOUND);
    RuntimeDiagnostics::Record(L"GetProcAddress FAILED: " + imageName + L"!" + requested + L" was not found.");
    return nullptr;
}

std::shared_ptr<GuestModuleLoader::Module> GuestModuleLoader::FindModuleByIdentityLocked(
    const std::wstring& identity) const
{
    for (const auto& candidate : m_modules)
    {
        if (candidate && candidate->identity == identity) return candidate;
    }
    return nullptr;
}

std::shared_ptr<GuestModuleLoader::Module> GuestModuleLoader::FindModuleByBaseNameLocked(
    const std::wstring& baseName) const
{
    for (const auto& candidate : m_modules)
    {
        if (candidate && !candidate->resourceOnly &&
            FileNameOf(candidate->canonicalName) == baseName) return candidate;
    }
    return nullptr;
}

bool GuestModuleLoader::GetMappedImage(HMODULE module, const BYTE** imageBase, size_t* imageSize) const
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    if (!imageBase || !imageSize)
    {
        return false;
    }
    *imageBase = nullptr;
    *imageSize = 0;

    std::lock_guard<std::mutex> guard(m_lock);
    const auto candidate = FindModuleLocked(module);
    if (!candidate || !candidate->runtime.Base() || candidate->runtime.Size() == 0)
    {
        return false;
    }
    *imageBase = candidate->runtime.Base();
    *imageSize = candidate->runtime.Size();
    return true;
}

void GuestModuleLoader::AppendModuleSnapshot(std::vector<GuestModuleSnapshotEntry>& entries) const
{
    // Capture committed metadata without waiting for a guest DLL callback on
    // another runtime thread, which may itself be waiting on the caller.
    std::lock_guard<std::mutex> guard(m_lock);
    for (const auto& module : m_modules)
        if (!module->resourceOnly && !module->loading && !module->unloading)
            entries.push_back({ reinterpret_cast<HMODULE>(module->runtime.Base()),
                static_cast<DWORD>(module->runtime.Size()), module->canonicalName, module->mapped.entryPointRva });
}

bool GuestModuleLoader::DescribeAddress(ULONG_PTR address, std::wstring* description) const
{
    if (!description) return false;
    description->clear();

    // Diagnostics may run while unwinding an exception raised inside loader
    // code. Never block forever trying to describe that same failure.
    std::unique_lock<std::mutex> guard(m_lock, std::try_to_lock);
    if (!guard.owns_lock()) return false;
    for (const auto& candidate : m_modules)
    {
        if (!candidate || !candidate->runtime.Base() || candidate->runtime.Size() == 0)
            continue;

        const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(candidate->runtime.Base());
        if (address < base || address - base >= candidate->runtime.Size())
            continue;

        wchar_t offset[32]{};
        swprintf_s(offset, L"0x%llX", static_cast<unsigned long long>(address - base));
        *description = candidate->canonicalName + L"+" + offset;
        return true;
    }
    return false;
}

bool GuestModuleLoader::FreeLibrary(HMODULE module, DWORD* win32Error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    std::shared_ptr<Module> candidate;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        candidate = FindModuleLocked(module);
        if (!candidate)
        {
            SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
            return false;
        }
        if (candidate->unloading)
        {
            // A recursive FreeLibrary from this DLL's detach path must not
            // execute callbacks twice.  The outer unload owns the transition.
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        if (candidate->pinned)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        if (candidate->references > 1)
        {
            --candidate->references;
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        candidate->unloading = true;
    }

    // Keep the loader entry discoverable until all detach notifications have
    // returned, matching LdrUnloadDll/ReactOS.  DllMain is allowed to query its
    // own HMODULE and exported addresses during teardown.
    std::wstring ignored;
    if (candidate->processAttached)
    {
        ScopedActivationContext activation(candidate->activationContext);
        candidate->runtime.NotifyTls(DLL_PROCESS_DETACH, &ignored);
        BOOL unused = TRUE;
        InvokeDllEntry(candidate->runtime.Base(), candidate->mapped.entryPointRva,
            DLL_PROCESS_DETACH, nullptr, &unused);
        candidate->processAttached = false;
    }
    {
        std::lock_guard<std::mutex> guard(m_lock);
        m_modules.erase(std::remove(m_modules.begin(), m_modules.end(), candidate), m_modules.end());
        for (auto iterator = m_importModules.begin(); iterator != m_importModules.end();)
        {
            if (iterator->second == module) iterator = m_importModules.erase(iterator);
            else ++iterator;
        }
    }
    RuntimeDiagnostics::Record(L"DLL: unloaded " + candidate->canonicalName + L".");
    candidate->runtime.Release();
    if (candidate->activationContext)
    {
        BridgeReleaseActCtx(candidate->activationContext);
        candidate->activationContext = nullptr;
    }
    ReleaseModuleDependencies(candidate);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

void GuestModuleLoader::ReleaseModuleDependencies(
    const std::shared_ptr<Module>& module)
{
    if (!module) return;
    std::vector<HMODULE> dependencies;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        dependencies.swap(module->dependencyReferences);
        module->dependencyModules.clear();
    }
    for (auto iterator = dependencies.rbegin(); iterator != dependencies.rend(); ++iterator)
    {
        DWORD ignored = ERROR_SUCCESS;
        FreeLibrary(*iterator, &ignored);
    }
}

bool GuestModuleLoader::NotifyModule(
    const std::shared_ptr<Module>& module,
    DWORD reason,
    std::wstring* error) const
{
    if (!module || !module->processAttached) return true;
    if ((reason == DLL_THREAD_ATTACH || reason == DLL_THREAD_DETACH) &&
        !module->threadNotifications) return true;
    ScopedActivationContext activation(module->activationContext);
    if (!module->runtime.NotifyTls(reason, error)) return false;
    BOOL entryResult = TRUE;
    if (!InvokeDllEntry(module->runtime.Base(), module->mapped.entryPointRva,
            reason, nullptr, &entryResult))
    {
        if (error) *error = L"A DLL entry point raised a structured exception.";
        return false;
    }
    // DllMain's return value is meaningful only for DLL_PROCESS_ATTACH.
    return reason != DLL_PROCESS_ATTACH || entryResult != FALSE;
}

bool GuestModuleLoader::DisableThreadNotifications(HMODULE module, DWORD* win32Error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    std::lock_guard<std::mutex> guard(m_lock);
    const auto candidate = FindModuleLocked(module);
    if (!candidate || candidate->resourceOnly)
    {
        SetWin32Error(win32Error, ERROR_MOD_NOT_FOUND);
        return false;
    }
    if (candidate->runtime.HasStaticTls())
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    candidate->threadNotifications = false;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestModuleLoader::NotifyThread(DWORD reason, std::wstring* error)
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    std::vector<std::shared_ptr<Module>> modules;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        for (const auto& module : m_modules)
        {
            if (module && module->processAttached && module->threadNotifications)
                modules.push_back(module);
        }
    }
    std::sort(modules.begin(), modules.end(),
        [](const std::shared_ptr<Module>& left,
            const std::shared_ptr<Module>& right)
        { return left->attachSequence < right->attachSequence; });
    if (reason == DLL_THREAD_DETACH)
        std::reverse(modules.begin(), modules.end());
    size_t notified = 0;
    for (const auto& module : modules)
    {
        if (!NotifyModule(module, reason, error))
        {
            if (reason == DLL_THREAD_ATTACH)
            {
                while (notified != 0)
                {
                    --notified;
                    std::wstring ignored;
                    NotifyModule(modules[notified], DLL_THREAD_DETACH, &ignored);
                }
            }
            return false;
        }
        ++notified;
    }
    return true;
}

void GuestModuleLoader::ReleaseThreadTls()
{
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    std::lock_guard<std::mutex> guard(m_lock);
    for (const auto& module : m_modules)
        if (module) module->runtime.ReleaseThreadTls();
}

void GuestModuleLoader::ReleaseAll()
{
    StopGuestAudio(this);
    const bool currentProcess = CurrentGuestModuleLoader() == this;
    if (currentProcess) EndGuestComApartment();
    if (currentProcess) ReleaseGuestComInitializeSpies();
    ReleaseGuestComClassObjects(this);
    if (currentProcess) RestoreGuestComErrorInfo();
    std::lock_guard<std::recursive_mutex> loaderGuard(m_loaderLock);
    std::vector<std::shared_ptr<Module>> modules;
    {
        std::lock_guard<std::mutex> guard(m_lock);
        modules.swap(m_modules);
        m_importModules.clear();
        m_nextAttachSequence = 1;
    }
    std::sort(modules.begin(), modules.end(),
        [](const std::shared_ptr<Module>& left,
            const std::shared_ptr<Module>& right)
        {
            const std::uint64_t leftSequence = left ? left->attachSequence : 0;
            const std::uint64_t rightSequence = right ? right->attachSequence : 0;
            return leftSequence > rightSequence;
        });
    for (const auto& module : modules)
    {
        if (module)
        {
            if (module->processAttached)
            {
                ScopedActivationContext activation(module->activationContext);
                std::wstring ignored;
                module->runtime.NotifyTls(DLL_PROCESS_DETACH, &ignored);
                BOOL unused = TRUE;
                InvokeDllEntry(module->runtime.Base(), module->mapped.entryPointRva,
                    DLL_PROCESS_DETACH, reinterpret_cast<LPVOID>(1), &unused);
                module->processAttached = false;
            }
            if (currentProcess) RestoreGuestComErrorInfo();
            if (currentProcess) ReleaseGuestComInitializeSpies();
        }
    }
    // Native effect destruction can still call into guest code. Keep all
    // images mapped until the last engine has been released.
    ReleaseGuestAudio(this);
    for (const auto& module : modules)
    {
        if (module)
        {
            module->runtime.Release();
            if (module->activationContext)
            {
                BridgeReleaseActCtx(module->activationContext);
                module->activationContext = nullptr;
            }
        }
    }
}

GuestModuleLoader* Win32Bridge::Bridge::CurrentGuestModuleLoader()
{
    return g_currentModuleLoader;
}

CrtThreadExceptionState* GuestModuleLoader::ExceptionThreadState(bool freshThread)
{
    std::lock_guard<std::mutex> guard(m_exceptionThreadLock);
    const bool initialThread=m_exceptionThreads.empty()&&!freshThread;
    auto& state = m_exceptionThreads[::GetCurrentThreadId()];
    if (!state) state = std::make_unique<CrtThreadExceptionState>();
    else if (freshThread) *state = CrtThreadExceptionState{};
    state->process = &m_crtState.exceptions;
    state->process->locales.InitializeThread(state->locale,initialThread);
    return state.get();
}
GuestModuleScope::GuestModuleScope(GuestModuleLoader* loader, bool freshThread)
    : m_previous(g_currentModuleLoader), m_ownsErrorScope(freshThread || loader != m_previous)
{
    // Allocate before modifying either TLS scope, so a failed allocation
    // leaves the host's previous process/thread context intact.
    auto exceptions = loader ? loader->ExceptionThreadState(freshThread) : nullptr;
    m_previousExceptions = SetCrtThreadExceptionState(exceptions);
    if (m_ownsErrorScope)
    {
        m_previousErrorInfo = TakeGuestComErrorInfo();
        ResetGuestComLogicalThread();
    }
    g_currentModuleLoader = loader;
}

GuestModuleScope::~GuestModuleScope()
{
    if (m_ownsErrorScope)
    {
        EndGuestComApartment();
        ReleaseGuestComInitializeSpies();
        RestoreGuestComErrorInfo(m_previousErrorInfo);
        ResetGuestComLogicalThread();
    }
    SetCrtThreadExceptionState(m_previousExceptions);
    g_currentModuleLoader = m_previous;
}
