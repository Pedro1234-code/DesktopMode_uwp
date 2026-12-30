#include "pch.h"
#include "Bridge\\GuestStorage.h"
#include "Bridge/GuestIoCompletionPort.h"
#include "Bridge/HostReadSection.h"
#include "Bridge\\Kernel32Shims.h"
#include "Bridge/RuntimeDiagnostics.h"

#include <windows.storage.fileproperties.h>
#include <fileapifromapp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <new>
#include <cwctype>
#include <vector>

using namespace Win32Bridge::Bridge;

using namespace Platform;
using namespace Windows::Storage;
using namespace Windows::Storage::FileProperties;
using namespace Windows::Storage::Streams;
using namespace concurrency;

namespace
{
    constexpr DWORD MaxSynchronousIo = GuestStorageContext::MaximumTransferSize();
    constexpr size_t MaxGuestPathCharacters = 32767;
    constexpr DWORD VirtualMutableFileAttributes =
        FILE_ATTRIBUTE_READONLY |
        FILE_ATTRIBUTE_HIDDEN |
        FILE_ATTRIBUTE_SYSTEM |
        FILE_ATTRIBUTE_DIRECTORY |
        FILE_ATTRIBUTE_ARCHIVE |
        FILE_ATTRIBUTE_NORMAL |
        FILE_ATTRIBUTE_TEMPORARY |
        FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
    thread_local GuestStorageContext* g_currentGuestStorage = nullptr;
    thread_local unsigned g_storageEnumerationDiagnostics = 0;

    void SetError(std::wstring* error, const std::wstring& message)
    {
        if (error)
        {
            *error = message;
        }
    }

    void SetWin32Error(DWORD* output, DWORD value)
    {
        if (output)
        {
            *output = value;
        }
    }

    DWORD ErrorFromException(Exception^ exception)
    {
        if (!exception)
        {
            return ERROR_GEN_FAILURE;
        }

        const HRESULT code = exception->HResult;
        if (HRESULT_FACILITY(code) == FACILITY_WIN32)
        {
            return HRESULT_CODE(code);
        }
        if (code == E_ACCESSDENIED)
        {
            return ERROR_ACCESS_DENIED;
        }
        if (code == E_INVALIDARG)
        {
            return ERROR_INVALID_PARAMETER;
        }
        return ERROR_GEN_FAILURE;
    }

    void RecordStorageException(const wchar_t* operation, Exception^ exception)
    {
        RuntimeDiagnostics::Record(
            std::wstring(L"STORAGE EXCEPTION: ") + (operation ? operation : L"unknown") +
            L"; HRESULT " + std::to_wstring(static_cast<unsigned long>(
                exception ? exception->HResult : E_FAIL)) + L".");
    }

    void MoveStorageFolderTree(StorageFolder^ source, StorageFolder^ destinationParent,
        const std::wstring& destinationName, unsigned depth)
    {
        if (!source || !destinationParent || destinationName.empty() || depth > 64)
            throw ref new InvalidArgumentException();
        StorageFolder^ destination = create_task(destinationParent->CreateFolderAsync(
            ref new String(destinationName.c_str()), CreationCollisionOption::FailIfExists)).get();
        auto children = create_task(source->GetItemsAsync()).get();
        for (unsigned index = 0; index < children->Size; ++index)
        {
            IStorageItem^ child = children->GetAt(index);
            const std::wstring childName(child->Name->Data());
            if (child->IsOfType(StorageItemTypes::File))
            {
                StorageFile^ file = safe_cast<StorageFile^>(child);
                create_task(file->MoveAsync(destination, child->Name,
                    NameCollisionOption::FailIfExists)).get();
            }
            else if (child->IsOfType(StorageItemTypes::Folder))
            {
                MoveStorageFolderTree(safe_cast<StorageFolder^>(child), destination,
                    childName, depth + 1);
            }
        }
        create_task(source->DeleteAsync()).get();
    }

    std::vector<std::wstring> PhysicalComponents(const GuestPath& path)
    {
        std::vector<std::wstring> result;
        result.reserve(path.components.size() + 1);
        result.push_back(L"drive_c");
        result.insert(result.end(), path.components.begin(), path.components.end());
        return result;
    }

    bool IsExternalMountPath(const std::vector<std::wstring>& components)
    {
        static const wchar_t* const prefix[] =
        {
            L"drive_c", L"Users", L"Default", L"Documents", L"external"
        };
        if (components.size() < _countof(prefix)) return false;
        for (size_t index = 0; index < _countof(prefix); ++index)
        {
            if (_wcsicmp(components[index].c_str(), prefix[index]) != 0)
                return false;
        }
        return true;
    }

    bool IsExternalMountRoot(const GuestPath& path)
    {
        const auto components = PhysicalComponents(path);
        return components.size() == 5 && IsExternalMountPath(components);
    }

    std::wstring MetadataKey(const std::wstring& canonicalPath)
    {
        std::wstring key = canonicalPath;
        std::transform(key.begin(), key.end(), key.begin(), [](wchar_t value)
        {
            return static_cast<wchar_t>(std::towlower(value));
        });
        while (key.size() > 3 && key.back() == L'\\') key.pop_back();
        return key;
    }

    std::wstring ChildCanonicalPath(
        const std::wstring& parent,
        const std::wstring& child)
    {
        if (parent.empty()) return child;
        return parent.back() == L'\\' ? parent + child : parent + L"\\" + child;
    }

    bool HasReadAccess(DWORD access)
    {
        return (access & (GENERIC_ALL | GENERIC_READ | FILE_READ_DATA)) != 0;
    }

    bool HasWriteAccess(DWORD access)
    {
        return (access & (GENERIC_ALL | GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    }

    bool HasWriteAttributes(DWORD access)
    {
        return (access & (GENERIC_ALL | GENERIC_WRITE | FILE_WRITE_ATTRIBUTES)) != 0;
    }

    bool HasAppendOnlyAccess(DWORD access)
    {
        return (access & FILE_APPEND_DATA) && !(access & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL));
    }

    struct FileShareAccess
    {
        bool read;
        bool write;
        bool remove;

        bool Participates() const { return read || write || remove; }
    };

    FileShareAccess ShareAccessFor(DWORD access, bool deleteOnClose)
    {
        return {HasReadAccess(access) || (access & (FILE_EXECUTE | GENERIC_EXECUTE)) != 0,
            HasWriteAccess(access), deleteOnClose || (access & (DELETE | GENERIC_ALL)) != 0};
    }

    bool IsDescendantPath(const std::wstring& candidate, const std::wstring& ancestor)
    {
        return candidate.size() > ancestor.size() && candidate[ancestor.size()] == L'\\' &&
            _wcsnicmp(candidate.c_str(), ancestor.c_str(), ancestor.size()) == 0;
    }

    bool IsValidSearchPattern(const std::wstring& pattern)
    {
        if (pattern.empty() || pattern == L"." || pattern == L"..")
        {
            return false;
        }

        for (const wchar_t character : pattern)
        {
            if (character < 0x20 || character == L'<' || character == L'>' ||
                character == L'"' || character == L'|' || character == L':' ||
                character == L'\\' || character == L'/')
            {
                return false;
            }
        }
        return true;
    }

    bool SplitSearchPattern(
        LPCWSTR searchPattern,
        std::wstring* directory,
        std::wstring* pattern,
        DWORD* win32Error)
    {
        if (!searchPattern || !directory || !pattern)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return false;
        }

        const size_t length = wcsnlen_s(searchPattern, MaxGuestPathCharacters + 1);
        if (length == 0 || length > MaxGuestPathCharacters)
        {
            SetWin32Error(win32Error, ERROR_INVALID_NAME);
            return false;
        }

        std::wstring value(searchPattern, length);
        for (wchar_t& character : value)
        {
            if (character == L'/')
            {
                character = L'\\';
            }
        }

        // Some desktop file managers probe the Win32 device-root spelling
        // (\\.\\) while constructing their drive view. The bridge has no
        // device namespace to expose; its only valid root is the guest C:
        // drive. Treat this probe as an enumeration of that root instead of
        // leaking ERROR_INVALID_NAME into normal shell navigation.
        if (value == L"\\\\.\\" || value == L"\\\\?\\")
        {
            *directory = L"C:\\";
            *pattern = L"*";
            return true;
        }

        const size_t separator = value.find_last_of(L'\\');
        if (separator == std::wstring::npos)
        {
            if (value.size() >= 2 && std::iswalpha(value[0]) && value[1] == L':')
            {
                *directory = value.substr(0, 2);
                *pattern = value.substr(2);
            }
            else
            {
                *directory = L".";
                *pattern = value;
            }
        }
        else
        {
            *directory = value.substr(0, separator + 1);
            *pattern = value.substr(separator + 1);
        }

        if (!IsValidSearchPattern(*pattern))
        {
            SetWin32Error(win32Error, ERROR_INVALID_NAME);
            return false;
        }
        return true;
    }

    std::wstring CompileSearchPattern(std::wstring pattern)
    {
        const size_t end = pattern.find_last_not_of(L' ');
        pattern.resize(end == std::wstring::npos ? 0 : end + 1);
        if (pattern == L"*.*") return L"*";
        const bool trailingDot = !pattern.empty() && pattern.back() == L'.';
        while (!pattern.empty() && pattern.back() == L'.') pattern.pop_back();
        if (trailingDot && !pattern.empty() && pattern.back() == L'*') pattern.back() = L'<';
        for (size_t index = 0; index < pattern.size(); ++index)
        {
            if (index && pattern[index] == L'.' && pattern[index - 1] == L'*')
                pattern[index - 1] = L'<'; // DOS_STAR
            if (index && (pattern[index] == L'?' || pattern[index] == L'*') && pattern[index - 1] == L'.')
                pattern[index - 1] = L'"'; // DOS_DOT
            if (pattern[index] == L'?') pattern[index] = L'>'; // DOS_QM
        }
        return pattern;
    }

    bool WildcardMatch(const std::wstring& pattern, const std::wstring& name)
    {
        if (pattern == L"*") return true;
        if (pattern.find_first_of(L"*?<>\"") == std::wstring::npos)
            return _wcsicmp(pattern.c_str(), name.c_str()) == 0;

        // Each row answers whether the remaining pattern matches at a name
        // offset. Work backwards so a star can consume another character
        // without backtracking or recursion.
        std::vector<BYTE> next(name.size() + 1), current(name.size() + 1);
        const size_t finalDot = name.find_last_of(L'.');
        next.back() = true;
        for (auto character = pattern.rbegin(); character != pattern.rend(); ++character)
        {
            const wchar_t token = *character;
            current.back() = (token == L'*' || token == L'<' || token == L'>' || token == L'"') && next.back();
            for (size_t end = name.size(); end > 0; --end)
            {
                const size_t index = end - 1;
                const wchar_t value = name[index];
                switch (token)
                {
                case L'*': current[index] = next[index] || current[end]; break;
                case L'?': current[index] = next[end]; break;
                case L'<': current[index] = next[index] || (index != finalDot && current[end]); break;
                case L'>': current[index] = value == L'.' ? next[index] : next[end]; break;
                case L'"': current[index] = value == L'.' && next[end]; break;
                default:
                    current[index] = std::towlower(token) == std::towlower(value) && next[end];
                    break;
                }
            }
            current.swap(next);
        }
        return next.front() != 0;
    }

    FILETIME ToFileTime(Windows::Foundation::DateTime value)
    {
        ULARGE_INTEGER raw = {};
        raw.QuadPart = static_cast<ULONGLONG>(value.UniversalTime);
        FILETIME result = {};
        result.dwLowDateTime = raw.LowPart;
        result.dwHighDateTime = raw.HighPart;
        return result;
    }

    DWORD MapFileAttributes(IStorageItem^ item, bool isDirectory)
    {
        const DWORD source = static_cast<DWORD>(item->Attributes);
        DWORD result = 0;
        if ((source & static_cast<DWORD>(FileAttributes::ReadOnly)) != 0)
        {
            result |= FILE_ATTRIBUTE_READONLY;
        }
        if ((source & static_cast<DWORD>(FileAttributes::Archive)) != 0)
        {
            result |= FILE_ATTRIBUTE_ARCHIVE;
        }
        if ((source & static_cast<DWORD>(FileAttributes::Temporary)) != 0)
        {
            result |= FILE_ATTRIBUTE_TEMPORARY;
        }
        if (isDirectory)
        {
            result |= FILE_ATTRIBUTE_DIRECTORY;
        }
        return result == 0 ? FILE_ATTRIBUTE_NORMAL : result;
    }

    bool FillFindData(IStorageItem^ item, WIN32_FIND_DATAW* findData, DWORD* win32Error)
    {
        if (!item || !findData)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return false;
        }

        const bool isDirectory = item->IsOfType(StorageItemTypes::Folder);
        const std::wstring name(item->Name->Data());
        if (name.empty() || name.size() >= ARRAYSIZE(findData->cFileName))
        {
            SetWin32Error(win32Error, ERROR_FILENAME_EXCED_RANGE);
            return false;
        }

        try
        {
            auto properties = create_task(item->GetBasicPropertiesAsync()).get();
            ZeroMemory(findData, sizeof(*findData));
            findData->dwFileAttributes = MapFileAttributes(item, isDirectory);
            findData->ftCreationTime = ToFileTime(item->DateCreated);
            findData->ftLastWriteTime = ToFileTime(properties->DateModified);
            // UWP exposes no separate access timestamp. Use the modified time,
            // which is the least surprising value for old Win32 callers.
            findData->ftLastAccessTime = findData->ftLastWriteTime;
            if (!isDirectory)
            {
                const ULONGLONG size = properties->Size;
                findData->nFileSizeLow = static_cast<DWORD>(size);
                findData->nFileSizeHigh = static_cast<DWORD>(size >> 32);
            }
            wcsncpy_s(findData->cFileName, name.c_str(), _TRUNCATE);
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        catch (Exception^ exception)
        {
            RecordStorageException(L"GetBasicPropertiesAsync during directory enumeration", exception);
            SetWin32Error(win32Error, ErrorFromException(exception));
            return false;
        }
    }
}

struct GuestStorageContext::FileRangeState final
{
    struct Range
    {
        const GuestStorageContext* process;
        const FileRecord* file;
        ULONGLONG offset;
        ULONGLONG length;
        ULONG key;
        bool exclusive;

        bool OwnedBy(const GuestStorageContext* owner, const FileRecord* description, ULONG lockKey) const
        { return process == owner && file == description && key == lockKey; }

        bool Overlaps(ULONGLONG start, ULONGLONG count) const
        {
            if (offset == start) return length && count;
            return offset < start ? start - offset < length : offset - start < count;
        }
    };

    bool AllowsIo(const GuestStorageContext* owner, const FileRecord* description, ULONG key,
        ULONGLONG start, ULONGLONG length, bool writing) const
    {
        if (!length) return true;
        return std::none_of(granted.begin(), granted.end(), [&](const Range& range)
        {
            if (!range.length || !range.Overlaps(start, length)) return false;
            return range.exclusive ? !range.OwnedBy(owner, description, key) : writing;
        });
    }

    std::mutex lock;
    std::condition_variable changed;
    std::vector<Range> granted;
};

struct ReplacedGuestFile final
{
    ReplacedGuestFile(StorageFile^ item, DWORD originalAttributes)
        : file(item), attributes(originalAttributes) {}
    Platform::Agile<StorageFile^> file;
    DWORD attributes;
};

struct GuestStorageContext::FileRecord final
{
    FileRecord(StorageFile^ item, IRandomAccessStream^ value, bool canRead, bool canWrite, bool allowMetadataWrite,
        std::wstring path, DWORD access, DWORD sharing, DWORD flags)
        : stream(value), file(item), readable(canRead), writable(canWrite), canonicalPath(std::move(path)),
          desiredAccess(access), shareMode(sharing), deleteOnClose((flags & FILE_FLAG_DELETE_ON_CLOSE) != 0),
          overlapped((flags & FILE_FLAG_OVERLAPPED) != 0), authorizedLowerLayer(!allowMetadataWrite)
    {
        OpenMetadataHandle(item, allowMetadataWrite, flags);
    }

    FileRecord(StorageFolder^ value, bool allowMetadataWrite, std::wstring path, DWORD access, DWORD sharing, DWORD flags)
        : folder(value), readable(true), writable(false), canonicalPath(std::move(path)),
          desiredAccess(access), shareMode(sharing), directory(true), overlapped((flags & FILE_FLAG_OVERLAPPED) != 0)
    {
        OpenMetadataHandle(value, allowMetadataWrite);
    }

    ~FileRecord()
    {
        if (metadataHandle != INVALID_HANDLE_VALUE) ::CloseHandle(metadataHandle);
    }

    void OpenMetadataHandle(IStorageItem^ item, bool allowWrite, DWORD flags = 0)
    {
        try
        {
            // Start from a storage item already opened through the guest namespace.
            // Retain the handle so renames cannot retarget metadata operations.
            metadataWritable = allowWrite && HasWriteAttributes(desiredAccess);
            if (writable && EligibleHostWriter(allowWrite, directory, desiredAccess, flags))
            {
                // Borrow no path-based write authority. The StorageFile is the
                // same upper-layer item used for the guest's open stream.
                const bool readWrite = (desiredAccess & (GENERIC_READ | GENERIC_ALL)) != 0;
                metadataHandle = OpenHostWriter(reinterpret_cast<IUnknown*>(item), readWrite);
                if (metadataHandle != INVALID_HANDLE_VALUE)
                {
                    nativeWriter = true;
                    nativeReader = readWrite;
                    itemIdentity = true;
                    allocationError = ERROR_SUCCESS;
                    return;
                }
            }
            const bool tryReader = allowWrite && !directory && !writable && !metadataWritable &&
                !deleteOnClose && HasReadAccess(desiredAccess) && !(shareMode & FILE_SHARE_WRITE);
            if (tryReader)
            {
                metadataHandle = OpenHostReadHandle(reinterpret_cast<IUnknown*>(item));
                if (metadataHandle != INVALID_HANDLE_VALUE)
                {
                    nativeReader = true;
                    return;
                }
                // Compare the path against the StorageFile itself. Checking
                // two fresh opens of a replaced path would validate the wrong file.
                metadataHandle = OpenHostReadHandle(reinterpret_cast<IUnknown*>(item), true);
                if (metadataHandle != INVALID_HANDLE_VALUE)
                {
                    itemIdentity = true;
                    const auto itemPath = item->Path;
                    if (!itemPath || !itemPath->Length()) return;
                    const HANDLE reader = OpenVerifiedHostReader(metadataHandle, itemPath->Data());
                    if (reader != INVALID_HANDLE_VALUE)
                    {
                        ::CloseHandle(metadataHandle);
                        metadataHandle = reader;
                        nativeReader = true;
                    }
                    return;
                }
            }
            const auto path = item->Path;
            if (!path || path->Length() == 0) return;
            const DWORD access = FILE_READ_ATTRIBUTES | (metadataWritable ? FILE_WRITE_ATTRIBUTES : 0);
            CREATEFILE2_EXTENDED_PARAMETERS parameters{};
            parameters.dwSize = sizeof(parameters);
            parameters.dwFileFlags = directory ? FILE_FLAG_BACKUP_SEMANTICS : 0;
            if (allowWrite && !directory && writable &&
                (desiredAccess & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL)))
            {
                metadataHandle = ::CreateFile2FromAppW(path->Data(), access | FILE_WRITE_DATA,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &parameters);
                if (metadataHandle != INVALID_HANDLE_VALUE)
                {
                    allocationError = ERROR_SUCCESS;
                    return;
                }
                // Retain read access for metadata queries if the backend denies preallocation.
                allocationError = ::GetLastError();
            }
            metadataHandle = ::CreateFile2FromAppW(path->Data(), access,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &parameters);
            if (metadataHandle == INVALID_HANDLE_VALUE) metadataError = ::GetLastError();
        }
        catch (Exception^ exception)
        {
            metadataError = ErrorFromException(exception);
        }
    }

    Platform::Agile<IRandomAccessStream^> stream;
    Platform::Agile<StorageFile^> file;
    Platform::Agile<StorageFolder^> folder;
    HANDLE metadataHandle = INVALID_HANDLE_VALUE;
    ULONGLONG guestFileId = 0; // Protected by namespaceOperations.
    DWORD metadataError = ERROR_NOT_SUPPORTED;
    DWORD allocationError = ERROR_NOT_SUPPORTED;
    bool metadataWritable = false;
    bool nativeReader = false;
    bool nativeWriter = false;
    bool hostWritten = false;
    bool itemIdentity = false;
    bool readable;
    bool writable;
    std::wstring canonicalPath; // Protected by the shared handle table lock.
    std::shared_ptr<ReplacedGuestFile> retiredReplacement; // Protected by the same lock.
    DWORD desiredAccess = 0;
    DWORD shareMode = 0;
    bool deleteOnClose = false;
    bool directory = false;
    bool overlapped = false;
    bool authorizedLowerLayer = false;
    // Handle references are protected by the filesystem namespace lock;
    // stream state and position are protected by the description lock.
    size_t handleReferences = 0;
    bool closeScheduled = false;
    // Only the last handle closes the stream. Existing I/O is serialized
    // against that final close by the same description lock.
    std::atomic<bool> closed{false};
    std::mutex completionLock;
    GuestIoCompletionBinding completion;
    const GuestKernelContext::FileSignal waitSignal = GuestKernelContext::CreateFileSignal();
    std::shared_ptr<FileRangeState> ranges;
    std::mutex lock;
    std::mutex directoryScanLock;
    std::wstring directoryExpression;
    std::vector<WIN32_FIND_DATAW> directoryEntries;
    size_t nextDirectoryEntry = 0;
    bool directoryScanInitialized = false;
};

struct GuestStorageContext::SharedFiles final
{
    // Keep the provider operation and guest namespace publication ordered
    // across independent guest processes using the same virtual volume.
    std::mutex namespaceOperations;
    std::mutex lock;
    std::unordered_map<FileRecord*, std::shared_ptr<FileRecord>> descriptions;
    std::unordered_set<std::wstring> deletePending;
    std::unordered_set<std::wstring> dispositions;
    static DWORD AssignFileId(FileRecord& record)
    {
        if (record.guestFileId) return ERROR_SUCCESS;
        if (record.metadataHandle == INVALID_HANDLE_VALUE) return ERROR_NOT_SUPPORTED;
        FILE_ID_INFO host{};
        if (!::GetFileInformationByHandleEx(record.metadataHandle, FileIdInfo, &host, sizeof(host)))
        {
            const DWORD error = ::GetLastError();
            return error ? error : ERROR_NOT_SUPPORTED;
        }
        std::array<ULONGLONG, 3> key{host.VolumeSerialNumber};
        std::memcpy(key.data() + 1, host.FileId.Identifier, sizeof(host.FileId.Identifier));
        if (!key[1] && !key[2]) return ERROR_NOT_SUPPORTED;
        // Keep IDs across guest launches. The physical volume is part of the
        // key because multiple providers can back the virtual C: drive.
        static std::mutex idLock;
        static std::map<std::array<ULONGLONG, 3>, ULONGLONG> fileIds;
        static ULONGLONG nextFileId = 1;
        try
        {
            std::lock_guard<std::mutex> guard(idLock);
            const auto entry = fileIds.try_emplace(key, nextFileId);
            if (entry.second) ++nextFileId;
            record.guestFileId = entry.first->second;
            return ERROR_SUCCESS;
        }
        catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    }
};

struct GuestStorageContext::MappedFileState final
{
    MappedFileState(IRandomAccessStream^ source, const std::shared_ptr<FileRangeState>& ranges, bool writable)
        : stream(source), ranges(ranges), writable(writable) {}

    Platform::Agile<IRandomAccessStream^> stream;
    std::shared_ptr<FileRangeState> ranges;
    std::mutex lock;
    bool writable;
};

std::shared_ptr<GuestStorageContext::SharedFiles> GuestStorageContext::AcquireFileNamespace(StorageFolder^ root)
{
    static std::mutex lock;
    static std::unordered_map<std::wstring, std::weak_ptr<SharedFiles>> namespaces;
    const std::wstring key = root ? MetadataKey(std::wstring(root->Path->Data())) : std::wstring();
    std::lock_guard<std::mutex> guard(lock);
    auto& slot = namespaces[key];
    auto existing = slot.lock();
    if (!existing) { existing = std::make_shared<SharedFiles>(); slot = existing; }
    return existing;
}

struct GuestStorageContext::FindRecord final
{
    explicit FindRecord(std::vector<WIN32_FIND_DATAW> values)
        : entries(std::move(values))
    {
    }

    std::vector<WIN32_FIND_DATAW> entries;
    size_t next = 1;
    std::mutex lock;
};

GuestStorageContext::GuestStorageContext(StorageFolder^ localFolder, const std::wstring& modulePath,
    StorageFolder^ moduleSourceFolder, StorageFolder^ externalFolder)
    : m_sharedFiles(AcquireFileNamespace(localFolder)),
      m_localFolder(localFolder), m_moduleSourceFolder(moduleSourceFolder),
      m_externalFolder(externalFolder), m_handlesLock(m_sharedFiles->lock),
      m_deletePending(m_sharedFiles->deletePending)
{
    if (externalFolder)
    {
        RuntimeDiagnostics::Record(
            L"STORAGE: mounted the authorized removable drive at "
            L"C:\\Users\\Default\\Documents\\external.");
    }

    GuestPath module;
    std::wstring ignored;
    if (m_paths.Resolve(modulePath.c_str(), &module, &ignored))
    {
        m_modulePath = module.canonical;
        const size_t lastSeparator = m_modulePath.find_last_of(L'\\');
        GuestPath current;
        if (lastSeparator != std::wstring::npos &&
            m_paths.Resolve(m_modulePath.substr(0, lastSeparator).c_str(), &current, &ignored))
        {
            m_authorizedDirectory = current.canonical;
            m_authorizedDirectoryComponentCount = current.components.size();
            m_paths.SetCurrentDirectoryPath(current, &ignored);
        }
    }
    else
    {
        m_modulePath = L"C:\\Program Files\\Win32Bridge\\Guest.exe";
    }

    // Preserve the staging-time default.  The resolver itself is reused
    // across runs, so its mutable current directory must not become guest
    // process state that leaks into the next invocation.
    m_initialCurrentDirectory = m_paths.CurrentDirectory();
}

GuestStorageContext::~GuestStorageContext()
{
    try { CloseAll(); } catch (...) { /* Host teardown cannot propagate guest resource failures. */ }
}

bool GuestStorageContext::Resolve(LPCWSTR path, GuestPath* resolved, DWORD* win32Error) const
{
    std::wstring error;
    if (!m_paths.Resolve(path, resolved, &error))
    {
        SetWin32Error(win32Error, ERROR_INVALID_NAME);
        return false;
    }
    return true;
}

bool GuestStorageContext::CanonicalPath(
    LPCWSTR path,
    std::wstring* canonical,
    DWORD* win32Error) const
{
    if (!canonical)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }

    canonical->clear();
    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error))
    {
        return false;
    }
    *canonical = std::move(resolved.canonical);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::GetFolder(
    const std::vector<std::wstring>& physicalComponents,
    bool createMissing,
    StorageFolder^* folder,
    DWORD* win32Error) const
{
    if (!folder)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }

    try
    {
        StorageFolder^ current = m_localFolder.Get();
        size_t firstComponent = 0;
        if (IsExternalMountPath(physicalComponents) && m_externalFolder.Get())
        {
            current = m_externalFolder.Get();
            firstComponent = 5;
        }
        if (!current)
        {
            SetWin32Error(win32Error, ERROR_PATH_NOT_FOUND);
            return false;
        }

        for (size_t index = firstComponent; index < physicalComponents.size(); ++index)
        {
            const auto& component = physicalComponents[index];
            const auto name = ref new String(component.c_str());
            current = createMissing
                ? create_task(current->CreateFolderAsync(name, CreationCollisionOption::OpenIfExists)).get()
                : create_task(current->GetFolderAsync(name)).get();
        }
        *folder = current;
        return true;
    }
    catch (Exception^ exception)
    {
        RecordStorageException(createMissing ? L"CreateFolderAsync" : L"GetFolderAsync", exception);
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::GetParentFolder(
    const GuestPath& path,
    StorageFolder^* parent,
    std::wstring* leafName,
    DWORD* win32Error) const
{
    if (path.components.empty() || !parent || !leafName)
    {
        SetWin32Error(win32Error, ERROR_INVALID_NAME);
        return false;
    }

    std::vector<std::wstring> physical = PhysicalComponents(path);
    *leafName = physical.back();
    physical.pop_back();
    return GetFolder(physical, false, parent, win32Error);
}

bool GuestStorageContext::GetDirectoryFolder(const GuestPath& path, StorageFolder^* folder, DWORD* win32Error) const
{
    return GetFolder(PhysicalComponents(path), false, folder, win32Error);
}

bool GuestStorageContext::GetAuthorizedFolder(const GuestPath& path, StorageFolder^* folder) const
{
    if (!folder) return false;
    *folder = nullptr;
    if (IsLowerLayerTombstoned(path.canonical)) return false;
    StorageFolder^ current = m_moduleSourceFolder.Get();
    const bool sameDirectory = !m_authorizedDirectory.empty() &&
        _wcsicmp(path.canonical.c_str(), m_authorizedDirectory.c_str()) == 0;
    const bool childDirectory = !m_authorizedDirectory.empty() &&
        path.canonical.size() > m_authorizedDirectory.size() &&
        (m_authorizedDirectory.back() == L'\\' || path.canonical[m_authorizedDirectory.size()] == L'\\') &&
        _wcsnicmp(path.canonical.c_str(), m_authorizedDirectory.c_str(), m_authorizedDirectory.size()) == 0;
    if (!current || (!sameDirectory && !childDirectory) ||
        path.components.size() < m_authorizedDirectoryComponentCount)
        return false;
    try
    {
        for (size_t index = m_authorizedDirectoryComponentCount; index < path.components.size(); ++index)
            current = create_task(current->GetFolderAsync(
                ref new String(path.components[index].c_str()))).get();
        *folder = current;
        return true;
    }
    catch (...) { return false; }
}

std::shared_ptr<GuestStorageContext> GuestStorageContext::CreateChildContext(const std::wstring& modulePath) const
{
    auto child = std::make_shared<GuestStorageContext>(LocalFolder(), modulePath,
        m_moduleSourceFolder.Get(), ExternalFolder());
    // The child's image can be in a subdirectory of the same mount. Preserve
    // its original logical root so inherited working directories still resolve.
    child->m_authorizedDirectory = m_authorizedDirectory;
    child->m_authorizedDirectoryComponentCount = m_authorizedDirectoryComponentCount;
    return child;
}

bool GuestStorageContext::OpenAuthorizedFile(const GuestPath& path, StorageFile^ file, DWORD desiredAccess,
    DWORD shareMode, DWORD flags, HANDLE* guestHandle, DWORD* win32Error)
{
    try
    {
        IRandomAccessStream^ stream = create_task(file->OpenAsync(FileAccessMode::Read)).get();
        return AddFile(file, stream, true, false, false, path.canonical, desiredAccess, shareMode,
            flags & ~FILE_FLAG_DELETE_ON_CLOSE, guestHandle, win32Error);
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::EnsureLayout(std::wstring* error)
{
    const std::vector<std::vector<std::wstring>> requiredDirectories =
    {
        { L"drive_c" },
        { L"drive_c", L"Program Files" },
        { L"drive_c", L"Program Files", L"Common Files" },
        { L"drive_c", L"Program Files", L"Win32Bridge" },
        { L"drive_c", L"ProgramData" },
        { L"drive_c", L"ProgramData", L"Microsoft" },
        { L"drive_c", L"ProgramData", L"Microsoft", L"Windows" },
        { L"drive_c", L"ProgramData", L"Microsoft", L"Windows", L"Start Menu" },
        { L"drive_c", L"ProgramData", L"Microsoft", L"Windows", L"Start Menu", L"Programs" },
        { L"drive_c", L"ProgramData", L"Microsoft", L"Windows", L"Start Menu", L"Programs", L"Startup" },
        { L"drive_c", L"Users" },
        { L"drive_c", L"Users", L"Default" },
        { L"drive_c", L"Users", L"Default", L"Desktop" },
        { L"drive_c", L"Users", L"Default", L"Documents" },
        { L"drive_c", L"Users", L"Default", L"Favorites" },
        { L"drive_c", L"Users", L"Default", L"Music" },
        { L"drive_c", L"Users", L"Default", L"Pictures" },
        { L"drive_c", L"Users", L"Default", L"Videos" },
        { L"drive_c", L"Users", L"Default", L"AppData" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Local" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Local", L"Temp" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Local", L"Microsoft" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Local", L"Microsoft", L"Windows" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Local", L"Microsoft", L"Windows", L"History" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Local", L"Microsoft", L"Windows", L"INetCache" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft", L"Windows" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft", L"Windows", L"Recent" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft", L"Windows", L"SendTo" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft", L"Windows", L"Start Menu" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft", L"Windows", L"Start Menu", L"Programs" },
        { L"drive_c", L"Users", L"Default", L"AppData", L"Roaming", L"Microsoft", L"Windows", L"Start Menu", L"Programs", L"Startup" },
        { L"drive_c", L"Users", L"Public" },
        { L"drive_c", L"Users", L"Public", L"Desktop" },
        { L"drive_c", L"Users", L"Public", L"Documents" },
        { L"drive_c", L"Users", L"Public", L"Music" },
        { L"drive_c", L"Users", L"Public", L"Pictures" },
        { L"drive_c", L"Users", L"Public", L"Videos" },
        { L"drive_c", L"Windows" },
        { L"drive_c", L"Windows", L"Fonts" },
        { L"drive_c", L"Windows", L"System32" },
        { L"drive_c", L"Windows", L"System32", L"config" }
    };

    DWORD win32Error = ERROR_SUCCESS;
    for (const auto& directory : requiredDirectories)
    {
        StorageFolder^ ignored = nullptr;
        if (!GetFolder(directory, true, &ignored, &win32Error))
        {
            SetError(error, L"Could not initialize the virtual C: drive (" + std::to_wstring(win32Error) + L").");
            return false;
        }
    }
    return true;
}

bool GuestStorageContext::AddFile(
    StorageFile^ file,
    IRandomAccessStream^ stream,
    bool readable,
    bool writable,
    bool allowMetadataWrite,
    const std::wstring& canonicalPath,
    DWORD desiredAccess,
    DWORD shareMode,
    DWORD flags,
    HANDLE* guestHandle,
    DWORD* win32Error,
    const FileRecord* reopening)
{
    if (!stream || !guestHandle)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }

    auto record = std::make_shared<FileRecord>(file, stream, readable, writable, allowMetadataWrite,
        canonicalPath, desiredAccess, shareMode, flags);
    if (reopening && reopening->metadataHandle != INVALID_HANDLE_VALUE &&
        record->metadataHandle != INVALID_HANDLE_VALUE)
    {
        FILE_ID_INFO original{}, opened{};
        if (::GetFileInformationByHandleEx(reopening->metadataHandle, FileIdInfo, &original, sizeof(original)) &&
            ::GetFileInformationByHandleEx(record->metadataHandle, FileIdInfo, &opened, sizeof(opened)) &&
            (original.VolumeSerialNumber != opened.VolumeSerialNumber ||
                std::memcmp(original.FileId.Identifier, opened.FileId.Identifier, sizeof(original.FileId.Identifier))))
        {
            SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
            return false;
        }
    }
    std::lock_guard<std::mutex> guard(m_handlesLock);
    return RegisterFileLocked(record, 0, guestHandle, win32Error);
}

bool GuestStorageContext::AddDirectory(
    StorageFolder^ folder,
    bool allowMetadataWrite,
    const std::wstring& canonicalPath,
    DWORD desiredAccess,
    DWORD shareMode,
    DWORD flags,
    HANDLE* guestHandle,
    DWORD* win32Error)
{
    if (!folder || !guestHandle)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    auto record = std::make_shared<FileRecord>(
        folder, allowMetadataWrite, canonicalPath, desiredAccess, shareMode, flags);
    std::lock_guard<std::mutex> guard(m_handlesLock);
    return RegisterFileLocked(record, 0, guestHandle, win32Error);
}

bool GuestStorageContext::AddFind(
    const std::shared_ptr<FindRecord>& record,
    HANDLE* guestHandle,
    DWORD* win32Error)
{
    if (!record || !guestHandle)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }

    std::lock_guard<std::mutex> guard(m_handlesLock);
    ULONG_PTR token = 0;
    if (!AllocateHandleLocked(&token))
    {
        SetWin32Error(win32Error, ERROR_TOO_MANY_OPEN_FILES);
        return false;
    }

    m_finds.emplace(token, record);
    *guestHandle = reinterpret_cast<HANDLE>(token);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::AllocateHandleLocked(ULONG_PTR* token)
{
    if (!token || m_files.size() + m_finds.size() + m_volumeSearches.size() >= MaximumHandles) return false;
    // A token uniquely identifies a file handle across guest process tables.
    static std::atomic<ULONG_PTR> next{ FirstHandleToken };
    const ULONG_PTR candidate = next.fetch_add(1);
    if (candidate < FirstHandleToken || candidate >= FirstReservedHandleToken) return false;
    *token = candidate; return true;
}

bool GuestStorageContext::RegisterFileLocked(const std::shared_ptr<FileRecord>& record,
    DWORD flags, HANDLE* value, DWORD* error)
{
    ULONG_PTR token = 0;
    if (!AllocateHandleLocked(&token)) { SetWin32Error(error, ERROR_TOO_MANY_OPEN_FILES); return false; }
    try
    {
        if (!record->ranges)
        {
            for (const auto& entry : m_sharedFiles->descriptions)
            {
                const auto& existing = entry.second;
                if (existing->retiredReplacement ||
                    _wcsicmp(existing->canonicalPath.c_str(), record->canonicalPath.c_str()) != 0) continue;
                record->ranges = existing->ranges;
                break;
            }
            if (!record->ranges) record->ranges = std::make_shared<FileRangeState>();
        }
        m_files.emplace(token, record);
        m_fileFlags.emplace(token, flags);
        m_sharedFiles->descriptions.emplace(record.get(), record);
        ++record->handleReferences;
        *value = reinterpret_cast<HANDLE>(token); SetWin32Error(error, ERROR_SUCCESS); return true;
    }
    catch (const std::bad_alloc&)
    {
        m_files.erase(token); m_fileFlags.erase(token);
        if (!record->handleReferences) m_sharedFiles->descriptions.erase(record.get());
        SetWin32Error(error, ERROR_NOT_ENOUGH_MEMORY); return false;
    }
}

bool GuestStorageContext::OwnsFile(HANDLE value) const { return LookupFile(value) != nullptr; }

DWORD GuestStorageContext::FileDataAccess(HANDLE value) const
{
    const auto record = LookupFile(value);
    return record ? ((record->readable ? GENERIC_READ : 0) | (record->writable ? GENERIC_WRITE : 0)) : 0;
}

bool GuestStorageContext::GetFileGrantedAccess(HANDLE value, DWORD* access, DWORD* error, DWORD* handleCount) const
{
    std::lock_guard<std::mutex> guard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(value);
    if (!record || record->closed)
    { SetWin32Error(error, ERROR_INVALID_HANDLE); return false; }
    const DWORD requested = record->desiredAccess;
    DWORD granted = requested & ~(GENERIC_ALL | GENERIC_EXECUTE | GENERIC_WRITE | GENERIC_READ);
    if (requested & GENERIC_READ) granted |= FILE_GENERIC_READ;
    if (requested & GENERIC_WRITE) granted |= FILE_GENERIC_WRITE;
    if (requested & GENERIC_EXECUTE) granted |= FILE_GENERIC_EXECUTE;
    if (requested & GENERIC_ALL) granted |= FILE_ALL_ACCESS;
    *access = granted;
    if (handleCount) *handleCount = static_cast<DWORD>(record->handleReferences);
    SetWin32Error(error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::FileHandleFlags(HANDLE value, DWORD* flags, DWORD mask, bool set, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_handlesLock);
    const auto found = m_fileFlags.find(reinterpret_cast<ULONG_PTR>(value));
    if (found == m_fileFlags.end()) { SetWin32Error(error, ERROR_INVALID_HANDLE); return false; }
    if (set)
    {
        if (mask & ~3u) { SetWin32Error(error, ERROR_INVALID_PARAMETER); return false; }
        found->second = (found->second & ~mask) | (*flags & mask);
    }
    else *flags = found->second;
    SetWin32Error(error, ERROR_SUCCESS); return true;
}

bool GuestStorageContext::DuplicateFile(HANDLE source, bool inherit, HANDLE* duplicate, DWORD* error)
{
    std::lock_guard<std::mutex> guard(m_handlesLock);
    const auto found = m_files.find(reinterpret_cast<ULONG_PTR>(source));
    if (found == m_files.end()) { SetWin32Error(error, ERROR_INVALID_HANDLE); return false; }
    // Copy before insertion: unordered_map rehash may invalidate the iterator.
    const auto record = found->second;
    return RegisterFileLocked(record, inherit ? 1u : 0u, duplicate, error);
}

bool GuestStorageContext::InheritFiles(const GuestStorageContext& parent, DWORD* error,
    const std::unordered_set<ULONG_PTR>* selected)
{
    if (this == &parent) { SetWin32Error(error, ERROR_SUCCESS); return true; }
    if (m_sharedFiles != parent.m_sharedFiles) { SetWin32Error(error, ERROR_INVALID_PARAMETER); return false; }
    std::lock_guard<std::mutex> guard(m_handlesLock);
    try
    {
        auto files = m_files; auto flags = m_fileFlags;
        for (const auto& entry : parent.m_fileFlags)
            if ((entry.second & 1u) && (!selected || selected->count(entry.first)) && files.find(entry.first) == files.end())
            { files.emplace(entry.first, parent.m_files.at(entry.first)); flags.emplace(entry); }
        if (files.size() + m_finds.size() + m_volumeSearches.size() > MaximumHandles)
        { SetWin32Error(error, ERROR_TOO_MANY_OPEN_FILES); return false; }
        for (const auto& entry : files)
            if (m_files.find(entry.first) == m_files.end()) ++entry.second->handleReferences;
        m_files.swap(files); m_fileFlags.swap(flags);
        SetWin32Error(error, ERROR_SUCCESS); return true;
    }
    catch (const std::bad_alloc&) { SetWin32Error(error, ERROR_NOT_ENOUGH_MEMORY); return false; }
}

std::shared_ptr<GuestStorageContext::FileRecord> GuestStorageContext::LookupFile(HANDLE guestHandle) const
{
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(guestHandle);
    if (token < FirstHandleToken || token >= FirstReservedHandleToken)
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(m_handlesLock);
    const auto found = m_files.find(token);
    return found == m_files.end() ? nullptr : found->second;
}

std::shared_ptr<GuestStorageContext::FindRecord> GuestStorageContext::LookupFind(HANDLE guestHandle) const
{
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(guestHandle);
    if (token < FirstHandleToken || token >= FirstReservedHandleToken)
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> guard(m_handlesLock);
    const auto found = m_finds.find(token);
    return found == m_finds.end() ? nullptr : found->second;
}

std::wstring GuestStorageContext::FilePathSnapshot(SharedFiles& files, const FileRecord& record)
{
    std::lock_guard<std::mutex> guard(files.lock);
    return record.retiredReplacement ? std::wstring{} : record.canonicalPath;
}

bool GuestStorageContext::IsDeletePendingLocked(const std::wstring& path, bool includeParents) const
{
    std::wstring key = MetadataKey(path);
    for (;;)
    {
        if (m_deletePending.count(key) || m_sharedFiles->dispositions.count(key)) return true;
        if (!includeParents) return false;
        const auto separator = key.find_last_of(L'\\');
        if (separator == std::wstring::npos || separator <= 2) return false;
        key.resize(separator);
    }
}

bool GuestStorageContext::GetFilePath(
    HANDLE guestHandle, std::wstring* path, DWORD* win32Error) const
{
    if (!path)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    std::lock_guard<std::mutex> guard(m_handlesLock);
    const auto found = m_files.find(reinterpret_cast<ULONG_PTR>(guestHandle));
    if (found == m_files.end() || found->second->closed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    if (found->second->retiredReplacement)
    {
        SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
        return false;
    }
    *path = found->second->canonicalPath;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::IsDirectoryHandle(
    HANDLE guestHandle, DWORD* win32Error) const
{
    const auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    std::lock_guard<std::mutex> guard(record->lock);
    if (record->closed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    SetWin32Error(win32Error, record->directory ? ERROR_SUCCESS : ERROR_DIRECTORY);
    return record->directory;
}

bool GuestStorageContext::GetFileInformation(
    HANDLE guestHandle, BY_HANDLE_FILE_INFORMATION* information, DWORD* win32Error,
    LARGE_INTEGER* changeTime) const
{
    if (!information)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(guestHandle);
    if (!record || record->closed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IStorageItem^ item;
        if (record->directory)
            item = record->folder.Get();
        else
            item = record->retiredReplacement ? record->retiredReplacement->file.Get() : record->file.Get();
        BY_HANDLE_FILE_INFORMATION result{};
        DWORD attributes;
        FILE_BASIC_INFO basic{};
        if (record->metadataHandle != INVALID_HANDLE_VALUE &&
            ::GetFileInformationByHandleEx(record->metadataHandle, FileBasicInfo, &basic, sizeof(basic)))
        {
            constexpr DWORD ReportedAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE |
                FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_DIRECTORY;
            attributes = basic.FileAttributes & ReportedAttributes;
            if (!attributes) attributes = FILE_ATTRIBUTE_NORMAL;
            result.ftCreationTime = {basic.CreationTime.LowPart, static_cast<DWORD>(basic.CreationTime.HighPart)};
            result.ftLastAccessTime = {basic.LastAccessTime.LowPart, static_cast<DWORD>(basic.LastAccessTime.HighPart)};
            result.ftLastWriteTime = {basic.LastWriteTime.LowPart, static_cast<DWORD>(basic.LastWriteTime.HighPart)};
        }
        else
        {
            attributes = MapFileAttributes(item, record->directory);
            auto properties = create_task(item->GetBasicPropertiesAsync()).get();
            result.ftCreationTime = ToFileTime(item->DateCreated);
            result.ftLastWriteTime = ToFileTime(properties->DateModified);
            result.ftLastAccessTime = result.ftLastWriteTime;
            basic.ChangeTime.LowPart = result.ftLastWriteTime.dwLowDateTime;
            basic.ChangeTime.HighPart = static_cast<LONG>(result.ftLastWriteTime.dwHighDateTime);
        }
        result.dwFileAttributes = record->retiredReplacement
            ? record->retiredReplacement->attributes : ApplyAttributeOverride(record->canonicalPath, attributes);
        if (!record->directory)
        {
            const ULONGLONG size = record->stream.Get()->Size;
            result.nFileSizeLow = static_cast<DWORD>(size);
            result.nFileSizeHigh = static_cast<DWORD>(size >> 32);
        }
        result.dwVolumeSerialNumber = VolumeSerialNumber();
        result.nNumberOfLinks = 1;
        if (SharedFiles::AssignFileId(*record) == ERROR_SUCCESS)
        {
            result.nFileIndexHigh = static_cast<DWORD>(record->guestFileId >> 32);
            result.nFileIndexLow = static_cast<DWORD>(record->guestFileId);
        }
        *information = result;
        if (changeTime) *changeTime = basic.ChangeTime;
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::GetFileId(HANDLE guestHandle, FILE_ID_INFO& information, DWORD* win32Error) const
{
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(guestHandle);
    if (!record || record->closed)
    { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    const DWORD error = SharedFiles::AssignFileId(*record);
    SetWin32Error(win32Error, error);
    if (error) return false;
    information = {};
    information.VolumeSerialNumber = VolumeSerialNumber();
    std::memcpy(information.FileId.Identifier, &record->guestFileId, sizeof(record->guestFileId));
    return true;
}

bool GuestStorageContext::SetFileTimes(HANDLE guestHandle, const FILETIME* creation,
    const FILETIME* access, const FILETIME* write, DWORD* win32Error)
{
    const auto hasTime = [](const FILETIME* time)
    {
        return time && (time->dwLowDateTime || time->dwHighDateTime);
    };
    const auto isControl = [](const FILETIME* time)
    {
        return time && time->dwHighDateTime == MAXDWORD && time->dwLowDateTime >= MAXDWORD - 1;
    };
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(guestHandle);
    if (!record || record->closed)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    if (!HasWriteAttributes(record->desiredAccess))
    {
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }
    if (isControl(access) || isControl(write))
    {
        // The storage stream and the metadata handle are separate descriptions.
        SetWin32Error(win32Error, ERROR_NOT_SUPPORTED);
        return false;
    }
    if (!hasTime(creation) && !hasTime(access) && !hasTime(write))
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    if (!record->metadataWritable || record->metadataHandle == INVALID_HANDLE_VALUE)
    {
        SetWin32Error(win32Error, record->metadataWritable ? record->metadataError : ERROR_ACCESS_DENIED);
        return false;
    }

    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->writable && !create_task(record->stream.Get()->FlushAsync()).get())
        {
            SetWin32Error(win32Error, ERROR_WRITE_FAULT);
            return false;
        }
        if (!::SetFileTime(record->metadataHandle, creation, access, write))
        {
            SetWin32Error(win32Error, ::GetLastError());
            return false;
        }
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
    const DWORD changes = (hasTime(creation) ? FILE_NOTIFY_CHANGE_CREATION : 0) |
        (hasTime(access) ? FILE_NOTIFY_CHANGE_LAST_ACCESS : 0) |
        (hasTime(write) ? FILE_NOTIFY_CHANGE_LAST_WRITE : 0);
    if (!record->retiredReplacement)
        NotifyGuestDirectoryChange(record->canonicalPath, FILE_ACTION_MODIFIED, changes);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::SetFileBasicInfo(HANDLE guestHandle, const FILE_BASIC_INFO& information,
    DWORD* win32Error)
{
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(guestHandle);
    if (!record || record->closed)
    { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    if (!record->metadataWritable)
    { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }

    const DWORD attributes = information.FileAttributes;
    if (!record->directory && (attributes & FILE_ATTRIBUTE_DIRECTORY))
    { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return false; }

    // The stream and metadata handle use separate host file descriptions.
    // Per-handle timestamp suppression on the latter would not affect guest I/O.
    for (const LONGLONG time : {information.CreationTime.QuadPart, information.LastAccessTime.QuadPart,
        information.LastWriteTime.QuadPart, information.ChangeTime.QuadPart})
    {
        if (time < 0)
        {
            SetWin32Error(win32Error, time >= -2 ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
            return false;
        }
    }
    FILE_BASIC_INFO timestamps = information;
    timestamps.FileAttributes = 0;
    const bool updateTimes = timestamps.CreationTime.QuadPart || timestamps.LastAccessTime.QuadPart ||
        timestamps.LastWriteTime.QuadPart || timestamps.ChangeTime.QuadPart;
    if (updateTimes && record->metadataHandle == INVALID_HANDLE_VALUE)
    { SetWin32Error(win32Error, record->metadataError); return false; }

    try
    {
        std::lock_guard<std::mutex> fileGuard(record->lock);
        if (updateTimes && record->writable && !create_task(record->stream.Get()->FlushAsync()).get())
        { SetWin32Error(win32Error, ERROR_WRITE_FAULT); return false; }

        std::unique_lock<std::mutex> metadataGuard(m_metadataLock, std::defer_lock);
        std::wstring key;
        DWORD* storedAttributes = nullptr;
        bool inserted = false;
        if (attributes && record->retiredReplacement)
        {
            storedAttributes = &record->retiredReplacement->attributes;
        }
        else if (attributes)
        {
            key = MetadataKey(record->canonicalPath);
            metadataGuard.lock();
            // Reserve the entry before changing host timestamps so an allocation
            // failure cannot leave the guest with only half of its update.
            const auto slot = m_attributeOverrides.try_emplace(key, FILE_ATTRIBUTE_NORMAL);
            storedAttributes = &slot.first->second;
            inserted = slot.second;
        }
        if (updateTimes && !::SetFileInformationByHandle(record->metadataHandle,
            FileBasicInfo, &timestamps, sizeof(timestamps)))
        {
            const DWORD error = ::GetLastError();
            if (inserted) m_attributeOverrides.erase(key);
            SetWin32Error(win32Error, error);
            return false;
        }
        if (storedAttributes)
        {
            const DWORD normalized = (attributes & VirtualMutableFileAttributes &
                ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_NORMAL)) |
                (record->directory ? FILE_ATTRIBUTE_DIRECTORY : 0);
            *storedAttributes = normalized ? normalized : FILE_ATTRIBUTE_NORMAL;
        }
    }
    catch (Exception^ exception) { SetWin32Error(win32Error, ErrorFromException(exception)); return false; }
    catch (const std::bad_alloc&) { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); return false; }

    const DWORD changes = (attributes ? FILE_NOTIFY_CHANGE_ATTRIBUTES : 0) |
        (timestamps.CreationTime.QuadPart ? FILE_NOTIFY_CHANGE_CREATION : 0) |
        (timestamps.LastAccessTime.QuadPart ? FILE_NOTIFY_CHANGE_LAST_ACCESS : 0) |
        (timestamps.LastWriteTime.QuadPart ? FILE_NOTIFY_CHANGE_LAST_WRITE : 0);
    if (changes && !record->retiredReplacement)
        NotifyGuestDirectoryChange(record->canonicalPath, FILE_ACTION_MODIFIED, changes);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::LockFileRange(HANDLE guestHandle, ULONGLONG offset,
    ULONGLONG length, bool exclusive, bool failImmediately, DWORD* win32Error, ULONG key)
{
    const auto file = CaptureDiskFile(guestHandle);
    const DWORD result = LockDiskRange(file, offset, length, exclusive, failImmediately,
        key, Concurrency::cancellation_token::none(), guestHandle);
    SetWin32Error(win32Error, result);
    return result == ERROR_SUCCESS;
}

DWORD GuestStorageContext::LockDiskRange(const DiskFile& file, ULONGLONG offset, ULONGLONG length,
    bool exclusive, bool failImmediately, ULONG key, const Concurrency::cancellation_token& cancellation,
    HANDLE callerHandle)
{
    const auto& record = file.m_record;
    const DWORD access = file.ValidateLockAccess();
    if (access) return access;
    if (length && length - 1 > (std::numeric_limits<ULONGLONG>::max)() - offset)
        return ERROR_INVALID_PARAMETER;

    auto& ranges = *record->ranges;
    const auto owner = file.m_owner;
    const auto kernel = CurrentGuestKernelContext();
    std::unique_lock<std::mutex> guard(ranges.lock);
    for (;;)
    {
        if (cancellation.is_canceled() || (kernel && kernel->IsStopping())) return ERROR_OPERATION_ABORTED;
        if (record->closed || (callerHandle && owner->LookupFile(callerHandle) != record))
            return ERROR_INVALID_HANDLE;
        const bool conflict = std::any_of(ranges.granted.begin(), ranges.granted.end(),
            [&](const FileRangeState::Range& existing)
            {
                return existing.Overlaps(offset, length) &&
                    (exclusive || (existing.exclusive && !existing.OwnedBy(owner, record.get(), key)));
            });
        if (!conflict) break;
        if (failImmediately) return ERROR_LOCK_VIOLATION;
        ranges.changed.wait_for(guard, std::chrono::milliseconds(32));
    }
    try { ranges.granted.push_back({owner, record.get(), offset, length, key, exclusive}); }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
    return ERROR_SUCCESS;
}

bool GuestStorageContext::UnlockFileRange(HANDLE guestHandle, ULONGLONG offset,
    ULONGLONG length, DWORD* win32Error, ULONG key)
{
    const auto file = LookupFile(guestHandle);
    if (!file || file->closed)
    { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    if (file->directory)
    { SetWin32Error(win32Error, ERROR_INVALID_FUNCTION); return false; }
    auto& ranges = *file->ranges;
    std::lock_guard<std::mutex> guard(ranges.lock);
    const auto matches = [&](const FileRangeState::Range& range)
    { return range.OwnedBy(this, file.get(), key) && range.offset == offset && range.length == length; };
    auto found = std::find_if(ranges.granted.begin(), ranges.granted.end(),
        [&](const FileRangeState::Range& range) { return range.exclusive && matches(range); });
    if (found == ranges.granted.end()) found = std::find_if(ranges.granted.begin(), ranges.granted.end(), matches);
    if (found == ranges.granted.end())
    { SetWin32Error(win32Error, ERROR_NOT_LOCKED); return false; }
    ranges.granted.erase(found);
    ranges.changed.notify_all();
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

void GuestStorageContext::ReleaseFileRanges(const std::shared_ptr<FileRecord>& record)
{
    auto& ranges = *record->ranges;
    std::lock_guard<std::mutex> guard(ranges.lock);
    const auto released = std::remove_if(ranges.granted.begin(), ranges.granted.end(),
        [&](const FileRangeState::Range& range) { return range.file == record.get() && range.process == this; });
    if (released == ranges.granted.end()) return;
    ranges.granted.erase(released, ranges.granted.end());
    ranges.changed.notify_all();
}

DWORD GuestStorageContext::ApplyAttributeOverride(
    const std::wstring& canonicalPath,
    DWORD attributes) const
{
    const std::wstring key = MetadataKey(canonicalPath);
    std::lock_guard<std::mutex> guard(m_metadataLock);
    const auto found = m_attributeOverrides.find(key);
    if (found == m_attributeOverrides.end()) return attributes;

    // DIRECTORY describes the actual storage item and cannot be changed by
    // SetFileAttributes. NORMAL is represented by the absence of all other
    // mutable bits, as on Win32.
    DWORD result = found->second & ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_NORMAL);
    result |= attributes & FILE_ATTRIBUTE_DIRECTORY;
    return result == 0 ? FILE_ATTRIBUTE_NORMAL : result;
}

void GuestStorageContext::StoreAttributeOverride(
    const std::wstring& canonicalPath,
    DWORD attributes)
{
    std::lock_guard<std::mutex> guard(m_metadataLock);
    m_attributeOverrides[MetadataKey(canonicalPath)] = attributes;
}

void GuestStorageContext::RemoveAttributeOverrides(
    const std::wstring& canonicalPath,
    bool includeChildren)
{
    const std::wstring key = MetadataKey(canonicalPath);
    const std::wstring prefix = key.empty() || key.back() == L'\\'
        ? key
        : key + L"\\";
    std::lock_guard<std::mutex> guard(m_metadataLock);
    for (auto iterator = m_attributeOverrides.begin(); iterator != m_attributeOverrides.end();)
    {
        const bool child = includeChildren && iterator->first.size() > prefix.size() &&
            iterator->first.compare(0, prefix.size(), prefix) == 0;
        if (iterator->first == key || child) iterator = m_attributeOverrides.erase(iterator);
        else ++iterator;
    }
}

void GuestStorageContext::MoveAttributeOverrides(
    const std::wstring& sourceCanonicalPath,
    const std::wstring& destinationCanonicalPath)
{
    const std::wstring source = MetadataKey(sourceCanonicalPath);
    const std::wstring destination = MetadataKey(destinationCanonicalPath);
    if (source == destination) return;
    const std::wstring prefix = source.empty() || source.back() == L'\\'
        ? source
        : source + L"\\";
    const std::wstring destinationPrefix = destination.empty() || destination.back() == L'\\'
        ? destination
        : destination + L"\\";
    std::vector<std::pair<std::wstring, DWORD>> moved;
    std::lock_guard<std::mutex> guard(m_metadataLock);
    for (auto iterator = m_attributeOverrides.begin(); iterator != m_attributeOverrides.end();)
    {
        if (iterator->first == destination ||
            (iterator->first.size() > destinationPrefix.size() &&
             iterator->first.compare(0, destinationPrefix.size(), destinationPrefix) == 0))
        {
            iterator = m_attributeOverrides.erase(iterator);
        }
        else
        {
            ++iterator;
        }
    }
    for (auto iterator = m_attributeOverrides.begin(); iterator != m_attributeOverrides.end();)
    {
        if (iterator->first == source)
        {
            moved.emplace_back(destination, iterator->second);
            iterator = m_attributeOverrides.erase(iterator);
        }
        else if (iterator->first.size() > prefix.size() &&
            iterator->first.compare(0, prefix.size(), prefix) == 0)
        {
            moved.emplace_back(destination + L"\\" + iterator->first.substr(prefix.size()),
                iterator->second);
            iterator = m_attributeOverrides.erase(iterator);
        }
        else
        {
            ++iterator;
        }
    }
    for (const auto& entry : moved) m_attributeOverrides[entry.first] = entry.second;
}

bool GuestStorageContext::IsLowerLayerTombstoned(
    const std::wstring& canonicalPath) const
{
    const std::wstring key = MetadataKey(canonicalPath);
    std::lock_guard<std::mutex> guard(m_metadataLock);
    for (const std::wstring& tombstone : m_lowerLayerTombstones)
    {
        if (key == tombstone || (key.size() > tombstone.size() &&
            key[tombstone.size()] == L'\\' &&
            key.compare(0, tombstone.size(), tombstone) == 0))
            return true;
    }
    return false;
}

void GuestStorageContext::SetLowerLayerTombstone(
    const std::wstring& canonicalPath, bool present)
{
    const std::wstring key = MetadataKey(canonicalPath);
    std::lock_guard<std::mutex> guard(m_metadataLock);
    if (present) m_lowerLayerTombstones.insert(key);
    else m_lowerLayerTombstones.erase(key);
}

bool GuestStorageContext::CreateFile(
    LPCWSTR fileName,
    DWORD desiredAccess,
    DWORD shareMode,
    DWORD creationDisposition,
    DWORD flagsAndAttributes,
    HANDLE,
    HANDLE* guestHandle,
    DWORD* win32Error,
    const NativeFileOpen* native)
{
    if (!guestHandle)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    *guestHandle = INVALID_HANDLE_VALUE;

    if (((creationDisposition == CREATE_NEW && !native) || creationDisposition == CREATE_ALWAYS ||
        creationDisposition == TRUNCATE_EXISTING) && !HasWriteAccess(desiredAccess))
    {
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }

    GuestPath path;
    if (!Resolve(fileName, &path, win32Error))
    {
        if (win32Error && *win32Error == ERROR_SUCCESS)
        {
            *win32Error = ERROR_INVALID_NAME;
        }
        return false;
    }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    return OpenResolvedFileLocked(path, desiredAccess, shareMode, creationDisposition,
        flagsAndAttributes, guestHandle, win32Error, native);
}

bool GuestStorageContext::OpenCopyDestination(LPCWSTR fileName, DWORD access, DWORD sourceAttributes,
    bool failIfExists, HANDLE* guestHandle, DWORD* error)
{
    *guestHandle = INVALID_HANDLE_VALUE;
    GuestPath path;
    if (!Resolve(fileName, &path, error)) return false;
    const DWORD attributes = sourceAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    return OpenResolvedFileLocked(path, access, 0, failIfExists ? CREATE_NEW : CREATE_ALWAYS,
        attributes ? attributes : FILE_ATTRIBUTE_NORMAL, guestHandle, error, nullptr, nullptr, true);
}

bool GuestStorageContext::ReopenFile(HANDLE original, DWORD access, DWORD sharing, DWORD flags,
    HANDLE* guestHandle, DWORD* error)
{
    if (!guestHandle) { SetWin32Error(error, ERROR_INVALID_PARAMETER); return false; }
    *guestHandle = INVALID_HANDLE_VALUE;
    if (flags & 0x0007ffffu) { SetWin32Error(error, ERROR_INVALID_PARAMETER); return false; }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(original);
    if (!record || record->closed) { SetWin32Error(error, ERROR_INVALID_HANDLE); return false; }
    if (record->retiredReplacement) { SetWin32Error(error, ERROR_ACCESS_DENIED); return false; }
    if (record->directory) { SetWin32Error(error, ERROR_ACCESS_DENIED); return false; }
    if (flags & FILE_FLAG_DELETE_ON_CLOSE) access |= DELETE;
    access |= SYNCHRONIZE | FILE_READ_ATTRIBUTES;

    GuestPath path;
    if (!Resolve(record->canonicalPath.c_str(), &path, error)) return false;
    const NativeFileOpen native{FileObjectType::RegularFile};
    return OpenResolvedFileLocked(path, access, sharing, OPEN_EXISTING, flags, guestHandle, error,
        &native, record.get());
}

bool GuestStorageContext::QueryDiskSpace(LPCWSTR directory, ULARGE_INTEGER& available,
    ULARGE_INTEGER& total, ULARGE_INTEGER& freeBytes, DWORD* error) const
{
    GuestPath path;
    if (!Resolve(directory, &path, error)) return false;
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    StorageFolder^ folder = nullptr;
    if (!GetDirectoryFolder(path, &folder, error))
    {
        StorageFolder^ lower = nullptr;
        if (!GetAuthorizedFolder(path, &lower)) return false;
        // A directory in the authorised source receives new guest files in
        // LocalStorage. Report space on the volume that will receive them.
        folder = m_localFolder.Get();
    }
    if (!folder) { SetWin32Error(error, ERROR_PATH_NOT_FOUND); return false; }
    try
    {
        const auto physical = folder->Path;
        if (!physical || !physical->Length())
        { SetWin32Error(error, ERROR_NOT_SUPPORTED); return false; }
        if (!::GetDiskFreeSpaceExW(physical->Data(), &available, &total, &freeBytes))
        { SetWin32Error(error, ::GetLastError()); return false; }
        SetWin32Error(error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::OpenResolvedFileLocked(const GuestPath& path, DWORD desiredAccess, DWORD shareMode,
    DWORD creationDisposition, DWORD flagsAndAttributes, HANDLE* guestHandle, DWORD* win32Error,
    const NativeFileOpen* native, const FileRecord* reopening, bool copyDestination)
{
    const bool readable = HasReadAccess(desiredAccess);
    const bool writable = HasWriteAccess(desiredAccess);
    const DWORD supportedSharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    if ((shareMode & ~supportedSharing) != 0)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    const auto requested = ShareAccessFor(desiredAccess, (flagsAndAttributes & FILE_FLAG_DELETE_ON_CLOSE) != 0);
    std::shared_ptr<FileRangeState> existingRanges;
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        if (IsDeletePendingLocked(path.canonical, true))
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
        for (const auto& entry : m_sharedFiles->descriptions)
        {
            const auto& existing = entry.second;
            if (!existing || existing->retiredReplacement ||
                _wcsicmp(existing->canonicalPath.c_str(), path.canonical.c_str()) != 0)
                continue;
            existingRanges = existing->ranges;
            const auto active = ShareAccessFor(existing->desiredAccess, existing->deleteOnClose);
            if (!requested.Participates() || !active.Participates()) continue;
            if ((requested.read && (existing->shareMode & FILE_SHARE_READ) == 0) ||
                (requested.write && (existing->shareMode & FILE_SHARE_WRITE) == 0) ||
                (requested.remove && (existing->shareMode & FILE_SHARE_DELETE) == 0) ||
                (active.read && (shareMode & FILE_SHARE_READ) == 0) ||
                (active.write && (shareMode & FILE_SHARE_WRITE) == 0) ||
                (active.remove && (shareMode & FILE_SHARE_DELETE) == 0))
            {
                SetWin32Error(win32Error, ERROR_SHARING_VIOLATION);
                return false;
            }
        }
    }

    if (reopening && reopening->authorizedLowerLayer)
    {
        // Reopening an existing object must not acquire a different object
        // from the writable overlay or change the authorised source.
        if (requested.write || requested.remove)
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        try
        {
            const auto file = reopening->file.Get();
            auto stream = create_task(file->OpenAsync(FileAccessMode::Read,
                StorageOpenOptions::AllowReadersAndWriters)).get();
            return AddFile(file, stream, readable, false, false, path.canonical, desiredAccess, shareMode,
                flagsAndAttributes, guestHandle, win32Error, reopening);
        }
        catch (Exception^ exception)
        {
            SetWin32Error(win32Error, ErrorFromException(exception));
            return false;
        }
    }

    DWORD attributeError = ERROR_SUCCESS;
    const DWORD existingAttributes = GetGuestFileAttributes(path.canonical.c_str(), &attributeError);
    if (path.components.empty() && (existingAttributes == INVALID_FILE_ATTRIBUTES || (flagsAndAttributes & FILE_FLAG_DELETE_ON_CLOSE)))
    { SetWin32Error(win32Error, existingAttributes == INVALID_FILE_ATTRIBUTES ? attributeError : ERROR_ACCESS_DENIED); return false; }
    const bool pathExisted = existingAttributes != INVALID_FILE_ATTRIBUTES;
    const bool directory = pathExisted && ((existingAttributes & FILE_ATTRIBUTE_DIRECTORY) || path.components.empty());
    const bool directoryOnly = native && native->type == FileObjectType::Directory;
    if (native && ((directory && native->type == FileObjectType::RegularFile) ||
        (directoryOnly && pathExisted && !directory)))
    {
        SetWin32Error(win32Error, directory ? ERROR_DIRECTORY_NOT_SUPPORTED : ERROR_DIRECTORY);
        return false;
    }
    const bool overwriteAttributes = creationDisposition == CREATE_ALWAYS ||
        (native && creationDisposition == TRUNCATE_EXISTING);
    const bool deleteOnClose = (flagsAndAttributes & FILE_FLAG_DELETE_ON_CLOSE) != 0;
    if (pathExisted && !directory)
    {
        if (creationDisposition == CREATE_NEW)
        { SetWin32Error(win32Error, ERROR_FILE_EXISTS); return false; }
        if ((existingAttributes & FILE_ATTRIBUTE_READONLY) &&
            (writable || overwriteAttributes || creationDisposition == TRUNCATE_EXISTING))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        constexpr DWORD ProtectedOnOverwrite = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
        if (overwriteAttributes && (existingAttributes & ProtectedOnOverwrite & ~flagsAndAttributes))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
    }
    const bool creatingFile = !pathExisted && !directoryOnly &&
        (creationDisposition == CREATE_NEW || creationDisposition == CREATE_ALWAYS ||
            creationDisposition == OPEN_ALWAYS);
    if (deleteOnClose &&
        ((pathExisted && !directory && (existingAttributes & FILE_ATTRIBUTE_READONLY)) ||
            (creatingFile && (flagsAndAttributes & FILE_ATTRIBUTE_READONLY))))
    {
        if (native && native->cannotDelete) *native->cannotDelete = true;
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }
    if (directory)
    {
        if (native && creationDisposition == CREATE_NEW)
        { SetWin32Error(win32Error, ERROR_FILE_EXISTS); return false; }
        if ((creationDisposition != OPEN_EXISTING && !(native && creationDisposition == OPEN_ALWAYS)) ||
            (flagsAndAttributes & FILE_FLAG_BACKUP_SEMANTICS) == 0 ||
            (native && (flagsAndAttributes & FILE_FLAG_DELETE_ON_CLOSE)))
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
        StorageFolder^ folder = nullptr;
        const bool local = GetDirectoryFolder(path, &folder, win32Error);
        if (!local && !GetAuthorizedFolder(path, &folder))
            return false;
        if (!AddDirectory(folder, local, path.canonical, desiredAccess, shareMode,
            flagsAndAttributes, guestHandle, win32Error)) return false;
        if (creationDisposition == OPEN_ALWAYS) SetWin32Error(win32Error, ERROR_ALREADY_EXISTS);
        return true;
    }

    GuestPath parentPath = path;
    const std::wstring leaf = parentPath.components.back();
    parentPath.components.pop_back();
    parentPath.canonical = parentPath.canonical.substr(
        0, parentPath.canonical.find_last_of(L'\\'));
    if (native && !pathExisted && creationDisposition != OPEN_EXISTING &&
        creationDisposition != TRUNCATE_EXISTING && !parentPath.components.empty())
    {
        const DWORD parentAttributes = GetGuestFileAttributes(parentPath.canonical.c_str(), win32Error);
        if (parentAttributes == INVALID_FILE_ATTRIBUTES || !(parentAttributes & FILE_ATTRIBUTE_DIRECTORY))
        { SetWin32Error(win32Error, ERROR_PATH_NOT_FOUND); return false; }
    }

    if (directoryOnly)
    {
        if (creationDisposition == OPEN_EXISTING)
        { SetWin32Error(win32Error, attributeError); return false; }
        if ((creationDisposition != CREATE_NEW && creationDisposition != OPEN_ALWAYS) ||
            (flagsAndAttributes & FILE_FLAG_DELETE_ON_CLOSE))
        { SetWin32Error(win32Error, ERROR_NOT_SUPPORTED); return false; }
        std::vector<std::wstring> physical = PhysicalComponents(path);
        physical.pop_back();
        StorageFolder^ parent = nullptr;
        if (!GetFolder(physical, true, &parent, win32Error)) return false;
        try
        {
            const auto folder = create_task(parent->CreateFolderAsync(
                ref new String(leaf.c_str()), CreationCollisionOption::FailIfExists)).get();
            if (!AddDirectory(folder, true, path.canonical, desiredAccess, shareMode,
                flagsAndAttributes, guestHandle, win32Error))
            {
                try { create_task(folder->DeleteAsync(StorageDeleteOption::PermanentDelete)).get(); }
                catch (Exception^) { }
                return false;
            }
            SetLowerLayerTombstone(path.canonical, false);
            StoreAttributeOverride(path.canonical, FILE_ATTRIBUTE_DIRECTORY |
                (flagsAndAttributes & VirtualMutableFileAttributes & ~FILE_ATTRIBUTE_NORMAL));
            NotifyGuestDirectoryChange(path.canonical, FILE_ACTION_ADDED,
                FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_CREATION);
            return true;
        }
        catch (Exception^ exception)
        {
            SetWin32Error(win32Error, ErrorFromException(exception));
            return false;
        }
    }

    // The folder selected by the user is the lower, read-only layer of the
    // guest filesystem.  LocalStorage is its writable upper layer.  Discover
    // the lower item before creating the upper parent so CreateFile can obey
    // Win32 existence rules across the combined namespace.
    StorageFolder^ authorizedParent = nullptr;
    StorageFile^ authorizedFile = nullptr;
    if (!reopening && !IsLowerLayerTombstoned(path.canonical) &&
        GetAuthorizedFolder(parentPath, &authorizedParent) && authorizedParent)
    {
        try
        {
            authorizedFile = create_task(authorizedParent->GetFileAsync(
                ref new String(leaf.c_str()))).get();
        }
        catch (...) { authorizedFile = nullptr; }
    }

    StorageFolder^ parent = nullptr;
    std::wstring ignoredLeaf;
    bool haveLocalParent = GetParentFolder(path, &parent, &ignoredLeaf, win32Error);
    const bool mayCreateUpperLayer = !reopening && (writable ||
        creationDisposition == CREATE_NEW || creationDisposition == CREATE_ALWAYS ||
        creationDisposition == OPEN_ALWAYS || creationDisposition == TRUNCATE_EXISTING);
    if (!haveLocalParent && mayCreateUpperLayer)
    {
        if (copyDestination)
        {
            const DWORD attributes = GetGuestFileAttributes(parentPath.canonical.c_str(), win32Error);
            if (attributes == INVALID_FILE_ATTRIBUTES)
            {
                if (win32Error && *win32Error == ERROR_FILE_NOT_FOUND) *win32Error = ERROR_PATH_NOT_FOUND;
                return false;
            }
            if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
            { SetWin32Error(win32Error, ERROR_PATH_NOT_FOUND); return false; }
        }
        std::vector<std::wstring> physical = PhysicalComponents(path);
        physical.pop_back();
        haveLocalParent = GetFolder(physical, true, &parent, win32Error);
    }

    if (!haveLocalParent)
    {
        if (creationDisposition == OPEN_EXISTING && !writable && authorizedFile)
            return OpenAuthorizedFile(path, authorizedFile, desiredAccess, shareMode, flagsAndAttributes,
                guestHandle, win32Error);
        return false;
    }

    if (creationDisposition == CREATE_NEW && authorizedFile)
    {
        SetWin32Error(win32Error, ERROR_FILE_EXISTS);
        return false;
    }

    if (authorizedFile && !writable && creationDisposition == OPEN_ALWAYS)
    {
        if (!OpenAuthorizedFile(path, authorizedFile, desiredAccess, shareMode, flagsAndAttributes,
            guestHandle, win32Error)) return false;
        SetWin32Error(win32Error, ERROR_ALREADY_EXISTS);
        return true;
    }

    // A writable open of a lower-layer file must not modify the authorised
    // host file.  Materialise it in LocalStorage first and then open that copy.
    // This also makes a later read observe the bytes written by the guest.
    if (authorizedFile && writable &&
        (creationDisposition == OPEN_EXISTING || creationDisposition == OPEN_ALWAYS))
    {
        try
        {
            create_task(authorizedFile->CopyAsync(parent,
                ref new String(leaf.c_str()), NameCollisionOption::FailIfExists)).get();
        }
        catch (Exception^ exception)
        {
            if (ErrorFromException(exception) != ERROR_FILE_EXISTS)
            {
                // The WinRT projection may report E_FAIL rather than
                // ERROR_FILE_EXISTS for a collision.  If the upper file is
                // present, the intended copy-on-write state already exists.
                try
                {
                    create_task(parent->GetFileAsync(ref new String(leaf.c_str()))).get();
                }
                catch (...)
                {
                    SetWin32Error(win32Error, ErrorFromException(exception));
                    return false;
                }
            }
        }
    }
    else if (authorizedFile && creationDisposition == TRUNCATE_EXISTING)
    {
        try
        {
            create_task(parent->CreateFileAsync(ref new String(leaf.c_str()),
                CreationCollisionOption::ReplaceExisting)).get();
        }
        catch (Exception^ exception)
        {
            SetWin32Error(win32Error, ErrorFromException(exception));
            return false;
        }
    }

    StorageFile^ file = nullptr;
    try
    {
        const auto name = ref new String(leaf.c_str());
        switch (creationDisposition)
        {
        case CREATE_NEW:
            file = create_task(parent->CreateFileAsync(name, CreationCollisionOption::FailIfExists)).get();
            break;
        case CREATE_ALWAYS:
        case OPEN_ALWAYS:
            file = create_task(parent->CreateFileAsync(name, CreationCollisionOption::OpenIfExists)).get();
            break;
        case OPEN_EXISTING:
        case TRUNCATE_EXISTING:
            file = create_task(parent->GetFileAsync(name)).get();
            break;
        default:
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return false;
        }

        const FileAccessMode mode = writable ? FileAccessMode::ReadWrite : FileAccessMode::Read;
        IRandomAccessStream^ stream = create_task(file->OpenAsync(mode,
            StorageOpenOptions::AllowReadersAndWriters)).get();
        if (creationDisposition == TRUNCATE_EXISTING || creationDisposition == CREATE_ALWAYS)
        {
            std::unique_lock<std::mutex> rangeGuard;
            if (existingRanges) rangeGuard = std::unique_lock<std::mutex>(existingRanges->lock);
            stream->Size = 0;
            stream->Seek(0);
        }
        if (!AddFile(file, stream, readable || (!reopening && !writable), writable, true, path.canonical,
            desiredAccess, shareMode, flagsAndAttributes,
            guestHandle, win32Error, reopening))
        {
            return false;
        }
        SetLowerLayerTombstone(path.canonical, false);
        if (creatingFile || overwriteAttributes)
        {
            DWORD requestedAttributes = flagsAndAttributes & VirtualMutableFileAttributes;
            requestedAttributes &= ~FILE_ATTRIBUTE_DIRECTORY;
            if ((requestedAttributes & ~FILE_ATTRIBUTE_NORMAL) != 0)
                requestedAttributes &= ~FILE_ATTRIBUTE_NORMAL;
            if (requestedAttributes == 0) requestedAttributes = FILE_ATTRIBUTE_NORMAL;
            StoreAttributeOverride(path.canonical, requestedAttributes);
        }
        if (!pathExisted && (creationDisposition == CREATE_NEW ||
            creationDisposition == CREATE_ALWAYS || creationDisposition == OPEN_ALWAYS))
        {
            NotifyGuestDirectoryChange(path.canonical, FILE_ACTION_ADDED,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_CREATION);
        }
        else if (creationDisposition == CREATE_ALWAYS ||
            creationDisposition == TRUNCATE_EXISTING)
        {
            NotifyGuestDirectoryChange(path.canonical, FILE_ACTION_MODIFIED,
                FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
        }
        if (pathExisted && (creationDisposition == CREATE_ALWAYS || creationDisposition == OPEN_ALWAYS))
            SetWin32Error(win32Error, ERROR_ALREADY_EXISTS);
        return true;
    }
    catch (Exception^ exception)
    {
        const DWORD error = ErrorFromException(exception);
        if (!file && authorizedFile && !writable && creationDisposition == OPEN_EXISTING &&
            (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND))
            return OpenAuthorizedFile(path, authorizedFile, desiredAccess, shareMode, flagsAndAttributes,
                guestHandle, win32Error);
        SetWin32Error(win32Error, error);
        return false;
    }
}

std::shared_ptr<const void> GuestStorageContext::RetainFileDescription(HANDLE file) const
{
    return LookupFile(file);
}

bool GuestStorageContext::DiskFile::IsOverlapped() const
{
    return m_record && m_record->overlapped;
}

bool GuestStorageContext::DiskFile::IsAppendOnly() const
{
    return m_record && HasAppendOnlyAccess(m_record->desiredAccess);
}

DWORD GuestStorageContext::DiskFile::ValidateAccess(bool writing) const
{
    if (!m_record || m_record->closed) return ERROR_INVALID_HANDLE;
    if (m_record->directory) return ERROR_INVALID_FUNCTION;
    return (writing ? m_record->writable : m_record->readable) ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}

DWORD GuestStorageContext::DiskFile::ValidateLockAccess() const
{
    if (!m_record || m_record->closed) return ERROR_INVALID_HANDLE;
    if (m_record->directory) return ERROR_INVALID_FUNCTION;
    return m_record->readable || m_record->writable ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
}

GuestStorageContext::DiskFile GuestStorageContext::CaptureDiskFile(HANDLE file) const
{
    DiskFile captured;
    captured.m_record = LookupFile(file);
    captured.m_namespace = m_sharedFiles;
    captured.m_owner = this;
    return captured;
}

DWORD GuestStorageContext::CaptureMappedFile(HANDLE file, bool writable, bool executable,
    MappedFile& backing, ULONGLONG& size, ULONGLONG requestedSize, DWORD protection,
    HANDLE* nativeSection) const
{
    backing = {};
    if (nativeSection) *nativeSection = nullptr;
    size = 0;
    const auto record = LookupFile(file);
    if (!record) return ERROR_INVALID_HANDLE;
    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        const auto stream = record->stream.Get();
        if (record->closed || !stream) return ERROR_INVALID_HANDLE;
        const DWORD access = record->desiredAccess;
        if (!HasReadAccess(access) || (writable && !(access & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL))) ||
            (executable && !(access & (FILE_EXECUTE | GENERIC_EXECUTE | GENERIC_ALL)))) return ERROR_ACCESS_DENIED;
        size = stream->Size;
        if (nativeSection && !executable && !record->authorizedLowerLayer && !record->deleteOnClose &&
            size && requestedSize <= size)
        {
            const auto extent = requestedSize ? requestedSize : size;
            const bool readOnlyFile = !record->writable && !writable && !(record->shareMode & FILE_SHARE_WRITE);
            if (record->nativeReader && (record->nativeWriter || readOnlyFile))
            {
                *nativeSection = MapHostFileHandle(record->metadataHandle, extent, protection,
                    writable && record->nativeWriter);
                RuntimeDiagnostics::Record(!*nativeSection ?
                    L"FILE MAPPING: retained handle could not map, using stream." : record->nativeWriter ?
                    L"FILE MAPPING: retained read/write handle." : L"FILE MAPPING: retained read handle.");
            }
            else if (readOnlyFile && record->itemIdentity)
            {
                try
                {
                    const auto item = record->file.Get();
                    const auto path = item ? item->Path : nullptr;
                    if (path)
                    {
                        const HANDLE reader = OpenVerifiedHostReader(record->metadataHandle, path->Data());
                        if (reader != INVALID_HANDLE_VALUE)
                        {
                            *nativeSection = MapHostReadHandle(reader, extent, protection);
                            ::CloseHandle(reader);
                        }
                    }
                }
                catch (Exception^) { /* Brokered file: keep using the open stream. */ }
            }
            // A host section references the original file itself. Leave backing
            // empty so FlushViewOfFile never uses the snapshot write-back path.
            if (*nativeSection) return ERROR_SUCCESS;
        }
        // Snapshot fallback retains its own cursor and identity across close/rename.
        backing.m_state = std::make_shared<MappedFileState>(stream->CloneStream(), record->ranges, writable);
        return ERROR_SUCCESS;
    }
    catch (Exception^ exception) { return ErrorFromException(exception); }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

DWORD GuestStorageContext::MappedFile::Populate(BYTE* buffer, SIZE_T size) const
{
    if (!m_state) return ERROR_INVALID_HANDLE;
    try
    {
        std::lock_guard<std::mutex> guard(m_state->lock);
        std::lock_guard<std::mutex> rangeGuard(m_state->ranges->lock);
        const auto stream = m_state->stream.Get();
        const ULONGLONG originalSize = stream->Size;
        if (size > originalSize && !m_state->writable) return ERROR_ACCESS_DENIED;
        stream->Seek(0);
        const ULONGLONG end = (std::min)(static_cast<ULONGLONG>(size), originalSize);
        for (ULONGLONG offset = 0; offset < end;)
        {
            const auto length = static_cast<DWORD>((std::min)(
                end - offset, static_cast<ULONGLONG>(MaximumTransferSize())));
            auto data = create_task(stream->ReadAsync(ref new Buffer(length),
                length, InputStreamOptions::None)).get();
            if (!data->Length) return ERROR_READ_FAULT;
            auto bytes = ref new Array<BYTE>(data->Length);
            DataReader::FromBuffer(data)->ReadBytes(bytes);
            memcpy(buffer + static_cast<SIZE_T>(offset), bytes->Data, bytes->Length);
            offset += bytes->Length;
        }
        if (size > originalSize) stream->Size = size;
        return ERROR_SUCCESS;
    }
    catch (Exception^ exception) { return ErrorFromException(exception); }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

DWORD GuestStorageContext::MappedFile::Flush(ULONGLONG offset, const BYTE* buffer, SIZE_T size) const
{
    if (!m_state) return ERROR_INVALID_HANDLE;
    if (!m_state->writable) return ERROR_ACCESS_DENIED;
    try
    {
        std::lock_guard<std::mutex> guard(m_state->lock);
        std::lock_guard<std::mutex> rangeGuard(m_state->ranges->lock);
        // Give the writer a positional output stream. Closing the writer
        // releases only this output stream, leaving the backing clone usable.
        const auto output = m_state->stream.Get()->GetOutputStreamAt(offset);
        auto writer = ref new DataWriter(output);
        for (SIZE_T total = 0; total < size;)
        {
            const auto length = static_cast<DWORD>((std::min)(
                size - total, static_cast<SIZE_T>(MaximumTransferSize())));
            auto bytes = ref new Array<BYTE>(length);
            memcpy(bytes->Data, buffer + total, length);
            writer->WriteBytes(bytes);
            if (create_task(writer->StoreAsync()).get() != length)
                return ERROR_WRITE_FAULT;
            total += length;
        }
        return create_task(writer->FlushAsync()).get() ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
    }
    catch (Exception^ exception) { return ErrorFromException(exception); }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

GuestKernelContext::FileSignal GuestStorageContext::LookupFileSignal(HANDLE file) const
{
    const auto record = LookupFile(file);
    return record ? record->waitSignal : GuestKernelContext::FileSignal{};
}

DWORD GuestStorageContext::TransferDiskFile(const DiskFile& file, bool writing, ULONGLONG offset, BYTE* buffer,
    DWORD length, DWORD& transferred, const Concurrency::cancellation_token& cancellation,
    bool updateFilePosition, ULONG lockKey)
{
    transferred = 0;
    const auto& record = file.m_record;
    if (!record) return ERROR_INVALID_HANDLE;
    try
    {
        {
            std::lock_guard<std::mutex> lock(record->lock);
            if (cancellation.is_canceled()) return ERROR_OPERATION_ABORTED;
            const DWORD access = file.ValidateAccess(writing);
            if (access) return access;
            if (!length) return ERROR_SUCCESS;

            const auto stream = record->stream.Get();
            if (!stream) return ERROR_INVALID_HANDLE;
            std::lock_guard<std::mutex> rangeGuard(record->ranges->lock);
            if (cancellation.is_canceled()) return ERROR_OPERATION_ABORTED;
            const ULONGLONG position = writing && (offset == ~0ull || file.IsAppendOnly()) ? stream->Size :
                (updateFilePosition && offset == UseCurrentFilePosition ? stream->Position : offset);
            if (!record->ranges->AllowsIo(file.m_owner, record.get(), lockKey, position, length, writing))
                return ERROR_LOCK_VIOLATION;
            if (!writing)
            {
                if (position >= stream->Size) return ERROR_HANDLE_EOF;
                const auto input = stream->GetInputStreamAt(position);
                const auto request = ref new Buffer(length);
                const auto data = create_task(input->ReadAsync(request, length, InputStreamOptions::None), cancellation).get();
                transferred = data->Length;
                if (!transferred) return ERROR_HANDLE_EOF;
                auto bytes = ref new Array<BYTE>(transferred);
                DataReader::FromBuffer(data)->ReadBytes(bytes);
                memcpy(buffer, bytes->Data, transferred);
                delete input;
                if (updateFilePosition) stream->Seek(position + transferred);
                return ERROR_SUCCESS;
            }

            const auto output = stream->GetOutputStreamAt(position);
            auto bytes = ref new Array<BYTE>(length);
            memcpy(bytes->Data, buffer, length);
            auto writer = ref new DataWriter(output);
            writer->WriteBytes(bytes);
            transferred = create_task(writer->StoreAsync(), cancellation).get();
            writer->DetachStream();
            delete writer;
            delete output;
            if (updateFilePosition && transferred) stream->Seek(position + transferred);
        }
        if (transferred)
            NotifyGuestDirectoryChange(FilePathSnapshot(*file.m_namespace, *record), FILE_ACTION_MODIFIED,
                FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
        return transferred == length ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
    }
    catch (const Concurrency::task_canceled&) { return ERROR_OPERATION_ABORTED; }
    catch (Exception^ exception)
    {
        const DWORD error = ErrorFromException(exception);
        return exception->HResult == E_ABORT || error == ERROR_CANCELLED ? ERROR_OPERATION_ABORTED : error;
    }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}

bool GuestStorageContext::BindIoCompletionPort(HANDLE file, const std::shared_ptr<GuestIoCompletionPort>& port,
    ULONG_PTR key, DWORD* win32Error)
{
    const auto record = LookupFile(file);
    if (!record || !port || port->IsClosed())
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    std::lock_guard<std::mutex> guard(record->completionLock);
    if (record->closed || !record->overlapped || record->completion.port)
    {
        SetWin32Error(win32Error, record->closed ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER);
        return false;
    }
    record->completion.port = port;
    record->completion.key = key;
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::SetIoCompletionModes(HANDLE file, UCHAR modes, DWORD* win32Error)
{
    const auto record = LookupFile(file);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    std::lock_guard<std::mutex> guard(record->completionLock);
    if (record->closed || (modes && !record->overlapped))
    {
        SetWin32Error(win32Error, record->closed ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER);
        return false;
    }
    record->completion.modes |= modes;
    if (modes & FILE_SKIP_SET_EVENT_ON_HANDLE) record->waitSignal.SuppressCompletion();
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

GuestIoCompletionBinding GuestStorageContext::IoCompletionBinding(HANDLE file) const
{
    const auto record = LookupFile(file);
    if (!record) return {};
    std::lock_guard<std::mutex> guard(record->completionLock);
    return record->closed ? GuestIoCompletionBinding{} : record->completion;
}

bool GuestStorageContext::ReadFile(HANDLE guestHandle, void* buffer, DWORD bytesToRead, DWORD* bytesRead, DWORD* win32Error)
{
    return ReadFileAt(guestHandle, buffer, bytesToRead, ~0ull, bytesRead, win32Error);
}

bool GuestStorageContext::ReadFileAt(HANDLE guestHandle, void* buffer,
    DWORD bytesToRead, ULONGLONG offset, DWORD* bytesRead, DWORD* win32Error)
{
    if (bytesRead)
    {
        *bytesRead = 0;
    }
    if ((bytesToRead != 0 && !buffer) || bytesToRead > MaxSynchronousIo)
    {
        SetWin32Error(win32Error, bytesToRead > MaxSynchronousIo ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
        return false;
    }

    auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        if (record->closed || !stream)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return false;
        }
        if (!record->readable)
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
        if (bytesToRead == 0)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        const bool positioned = offset != ~0ull;
        const ULONGLONG previousPosition = stream->Position;
        std::lock_guard<std::mutex> rangeGuard(record->ranges->lock);
        if (!record->ranges->AllowsIo(this, record.get(), 0,
            positioned ? offset : previousPosition, bytesToRead, false))
        { SetWin32Error(win32Error, ERROR_LOCK_VIOLATION); return false; }
        if (record->nativeReader)
        {
            // This private synchronous handle is serialized by record->lock.
            // The WinRT cursor remains authoritative for seeks and duplicated guest handles.
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(positioned ? offset : previousPosition);
            DWORD received = 0;
            if (position.QuadPart < 0)
            { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return false; }
            if (::SetFilePointerEx(record->metadataHandle, position, nullptr, FILE_BEGIN) &&
                ::ReadFile(record->metadataHandle, buffer, bytesToRead, &received, nullptr))
            {
                if (!positioned && received) stream->Seek(previousPosition + received);
                if (bytesRead) *bytesRead = received;
                SetWin32Error(win32Error, ERROR_SUCCESS);
                return true;
            }
            const DWORD error = ::GetLastError();
            if (!CanRetryHostTransfer(error, received))
            { SetWin32Error(win32Error, error); return false; }
            // The stream has not advanced. Only retry unsupported operations,
            // never permission failures, partial transfers or real I/O errors.
            record->nativeReader = false;
            RuntimeDiagnostics::Record(L"FILE READ: unsupported synchronous handle, using stream.");
        }
        if (positioned) stream->Seek(offset);
        auto requested = ref new Buffer(bytesToRead);
        IBuffer^ data = create_task(stream->ReadAsync(requested, bytesToRead, InputStreamOptions::None)).get();
        auto copy = ref new Array<byte>(data->Length);
        DataReader::FromBuffer(data)->ReadBytes(copy);
        memcpy(buffer, copy->Data, copy->Length);
        if (bytesRead)
        {
            *bytesRead = copy->Length;
        }
        if (positioned) stream->Seek(previousPosition);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::WriteFile(HANDLE guestHandle, const void* buffer, DWORD bytesToWrite, DWORD* bytesWritten, DWORD* win32Error)
{
    return WriteFileAt(guestHandle, buffer, bytesToWrite, ~0ull, bytesWritten, win32Error);
}

bool GuestStorageContext::WriteFileAt(HANDLE guestHandle, const void* buffer,
    DWORD bytesToWrite, ULONGLONG offset, DWORD* bytesWritten, DWORD* win32Error)
{
    if (bytesWritten)
    {
        *bytesWritten = 0;
    }
    if ((bytesToWrite != 0 && !buffer) || bytesToWrite > MaxSynchronousIo)
    {
        SetWin32Error(win32Error, bytesToWrite > MaxSynchronousIo ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
        return false;
    }

    auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }
    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        if (record->closed || !stream)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return false;
        }
        if (!record->writable)
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
        if (bytesToWrite == 0)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        const bool positioned = offset != ~0ull;
        const bool append = HasAppendOnlyAccess(record->desiredAccess);
        const ULONGLONG previousPosition = stream->Position;
        std::unique_lock<std::mutex> rangeGuard(record->ranges->lock);
        // Choose EOF while holding the file's range lock so other opens cannot
        // append between the range check and this write.
        const ULONGLONG position = append ? stream->Size : (positioned ? offset : previousPosition);
        if (!record->ranges->AllowsIo(this, record.get(), 0, position, bytesToWrite, true))
        { SetWin32Error(win32Error, ERROR_LOCK_VIOLATION); return false; }
        DWORD written = 0;
        DWORD result = ERROR_SUCCESS;
        if (record->nativeWriter)
        {
            result = WriteHostAt(record->metadataHandle, position, buffer, bytesToWrite, written);
            if (CanRetryHostTransfer(result, written))
            {
                record->nativeWriter = false;
                RuntimeDiagnostics::Record(L"FILE WRITE: synchronous handle unsupported, using stream.");
            }
            else if (written)
            {
                record->hostWritten = true;
                if (bytesWritten) *bytesWritten = written;
                if (!positioned) stream->Seek(position + written);
                if (!m_reportedNativeWrite.exchange(true))
                    RuntimeDiagnostics::Record(L"FILE WRITE: retained StorageFile handle.");
            }
        }
        if (!record->nativeWriter)
        {
            // Use an independent output cursor. A failed positioned write
            // must not displace the file pointer shared by duplicate handles.
            auto copy = ref new Array<byte>(bytesToWrite);
            memcpy(copy->Data, buffer, bytesToWrite);
            const auto output = stream->GetOutputStreamAt(position);
            auto writer = ref new DataWriter(output);
            writer->WriteBytes(copy);
            written = create_task(writer->StoreAsync()).get();
            writer->DetachStream();
            delete writer;
            delete output;
            if ((!positioned || append) && written) stream->Seek(position + written);
            result = written == bytesToWrite ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
        }
        if (bytesWritten) *bytesWritten = written;
        SetWin32Error(win32Error, result);
        rangeGuard.unlock();
        if (written) NotifyGuestDirectoryChange(FilePathSnapshot(*m_sharedFiles, *record), FILE_ACTION_MODIFIED,
            FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
        return result == ERROR_SUCCESS;
    }
    catch (Exception^ exception)
    {
        RecordStorageException(L"WriteFile", exception);
        const DWORD error = ErrorFromException(exception);
        SetWin32Error(win32Error,
            error == ERROR_SUCCESS ? ERROR_WRITE_FAULT : error);
        return false;
    }

}

bool GuestStorageContext::CloseFile(HANDLE guestHandle, DWORD* win32Error)
{
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(guestHandle);
    std::shared_ptr<FileRecord> record;
    bool last = false;
    bool lastInProcess = false;
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        const auto found = m_files.find(token);
        if (found == m_files.end()) { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
        const auto flags = m_fileFlags.find(token);
        if (flags != m_fileFlags.end() && (flags->second & 2u))
        { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
        record = found->second;
        m_files.erase(found); m_fileFlags.erase(token);
        last = --record->handleReferences == 0;
        lastInProcess = std::none_of(m_files.begin(), m_files.end(), [&](const auto& entry)
        { return entry.second == record; });
        if (last) record->closeScheduled = true;
    }
    if (lastInProcess)
    {
        const auto owner = CurrentGuestKernelContext();
        if (owner && CurrentGuestStorageContext() == this) CancelGuestFileIo(record.get(), owner);
        ReleaseFileRanges(record);
    }
    if (!last) { SetWin32Error(win32Error, ERROR_SUCCESS); return true; }
    return CloseDescription(record, win32Error);
}

bool GuestStorageContext::CloseDescription(const std::shared_ptr<FileRecord>& record, DWORD* error)
{
    record->waitSignal.Retire();
    CancelGuestFileIo(record.get(), nullptr);
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    DWORD result = ERROR_SUCCESS;
    const auto retired = record->retiredReplacement;
    if (!retired && record->deleteOnClose)
    {
        try { std::lock_guard<std::mutex> guard(m_handlesLock); m_deletePending.insert(MetadataKey(record->canonicalPath)); }
        catch (const std::bad_alloc&) { result = ERROR_NOT_ENOUGH_MEMORY; }
    }
    // A retained I/O reference is serialized against final closure. Never
    // hold the handle table lock while awaiting/disposing the WinRT stream.
    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        record->closed = true; record->stream = nullptr; record->folder = nullptr; record->file = nullptr;
        if (record->metadataHandle != INVALID_HANDLE_VALUE)
        {
            ::CloseHandle(record->metadataHandle);
            record->metadataHandle = INVALID_HANDLE_VALUE;
        }
        if (stream) delete stream;
    }
    catch (Exception^ exception) { result = ErrorFromException(exception); }
    bool removeFile = false, removeRetired = false;
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        m_sharedFiles->descriptions.erase(record.get());
        if (retired)
        {
            removeRetired = std::none_of(m_sharedFiles->descriptions.begin(),
                m_sharedFiles->descriptions.end(), [&](const auto& entry)
                { return entry.second->retiredReplacement == retired; });
        }
        else
        {
            const std::wstring key = MetadataKey(record->canonicalPath);
            bool stillOpen = false;
            for (const auto& entry : m_sharedFiles->descriptions)
                if (!entry.second->retiredReplacement && MetadataKey(entry.second->canonicalPath) == key)
                { stillOpen = true; break; }
            if (!stillOpen)
            {
                const bool marked = m_sharedFiles->dispositions.erase(key) != 0;
                removeFile = record->deleteOnClose || m_deletePending.count(key) || marked;
                if (removeFile && record->directory) m_deletePending.erase(key);
            }
        }
    }
    if (removeFile)
    {
        DWORD deleteError = ERROR_SUCCESS;
        GuestPath path;
        const bool deleted = Resolve(record->canonicalPath.c_str(), &path, &deleteError) &&
            (record->directory ? RemoveGuestDirectoryLocked(path, false, &deleteError)
                               : DeleteGuestFileLocked(path, &deleteError));
        if (!deleted && result == ERROR_SUCCESS) result = deleteError;
    }
    if (removeRetired)
    {
        try
        {
            if (auto item = retired->file.Get())
                create_task(item->DeleteAsync(StorageDeleteOption::PermanentDelete)).get();
        }
        catch (Exception^ exception) { RecordStorageException(L"delete replaced file after last close", exception); }
    }
    SetWin32Error(error, result); return result == ERROR_SUCCESS;
}

bool GuestStorageContext::GetFileSize(HANDLE guestHandle, LARGE_INTEGER* fileSize, DWORD* win32Error)
{
    if (!fileSize)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        if (record->closed || !stream)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return false;
        }
        fileSize->QuadPart = static_cast<LONGLONG>(stream->Size);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::SetFilePointer(
    HANDLE guestHandle,
    LARGE_INTEGER distance,
    LARGE_INTEGER* newPosition,
    DWORD moveMethod,
    DWORD* win32Error)
{
    auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        if (record->closed || !stream)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return false;
        }
        ULONGLONG origin = 0;
        switch (moveMethod)
        {
        case FILE_BEGIN: origin = 0; break;
        case FILE_CURRENT: origin = stream->Position; break;
        case FILE_END: origin = stream->Size; break;
        default:
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return false;
        }

        const LONGLONG offset = distance.QuadPart;
        ULONGLONG position = 0;
        if (offset < 0)
        {
            const ULONGLONG magnitude = static_cast<ULONGLONG>(-(offset + 1)) + 1;
            if (magnitude > origin)
            {
                SetWin32Error(win32Error, ERROR_NEGATIVE_SEEK);
                return false;
            }
            position = origin - magnitude;
        }
        else
        {
            const ULONGLONG magnitude = static_cast<ULONGLONG>(offset);
            if (magnitude > ULLONG_MAX - origin)
            {
                SetWin32Error(win32Error, ERROR_NEGATIVE_SEEK);
                return false;
            }
            position = origin + magnitude;
        }

        stream->Seek(position);
        if (newPosition)
        {
            newPosition->QuadPart = static_cast<LONGLONG>(position);
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::SetEndOfFile(HANDLE guestHandle, DWORD* win32Error)
{
    return SetFileEnd(guestHandle, nullptr, win32Error);
}

bool GuestStorageContext::SetFileSize(HANDLE guestHandle, LARGE_INTEGER size, DWORD* win32Error)
{
    return SetFileEnd(guestHandle, &size, win32Error);
}

bool GuestStorageContext::SetFileAllocationSize(HANDLE guestHandle, LARGE_INTEGER size, DWORD* win32Error)
{
    const auto record = LookupFile(guestHandle);
    if (!record) { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }

    std::wstring changedPath;
    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        if (record->closed) { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
        if (record->directory || !(record->desiredAccess & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL)))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        if (size.QuadPart < 0) { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return false; }
        if (record->allocationError != ERROR_SUCCESS)
        { SetWin32Error(win32Error, record->allocationError); return false; }

        std::lock_guard<std::mutex> rangeGuard(record->ranges->lock);
        FILE_STANDARD_INFO before{};
        if (!::GetFileInformationByHandleEx(record->metadataHandle, FileStandardInfo, &before, sizeof(before)))
        { SetWin32Error(win32Error, ::GetLastError()); return false; }

        if (size.QuadPart < before.EndOfFile.QuadPart)
            changedPath = FilePathSnapshot(*m_sharedFiles, *record);
        FILE_ALLOCATION_INFO allocation{size};
        if (!::SetFileInformationByHandle(record->metadataHandle, FileAllocationInfo, &allocation, sizeof(allocation)))
        { SetWin32Error(win32Error, ::GetLastError()); return false; }
    }
    catch (Exception^ exception) { SetWin32Error(win32Error, ErrorFromException(exception)); return false; }
    catch (const std::bad_alloc&) { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); return false; }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    if (!changedPath.empty())
        NotifyGuestDirectoryChange(changedPath, FILE_ACTION_MODIFIED, FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
    return true;
}

bool GuestStorageContext::SetFileEnd(HANDLE guestHandle, const LARGE_INTEGER* size, DWORD* win32Error)
{
    auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        if (record->closed || !stream)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return false;
        }
        if (!(record->desiredAccess & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL)))
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
        if (size && size->QuadPart < 0)
        {
            SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
            return false;
        }
        {
            std::lock_guard<std::mutex> rangeGuard(record->ranges->lock);
            const ULONGLONG position = stream->Position;
            stream->Size = size ? static_cast<ULONGLONG>(size->QuadPart) : position;
            if (stream->Position != position) stream->Seek(position);
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        NotifyGuestDirectoryChange(FilePathSnapshot(*m_sharedFiles, *record), FILE_ACTION_MODIFIED,
            FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::SetFileDisposition(HANDLE guestHandle, bool remove, DWORD* win32Error)
{
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(guestHandle);
    if (!record || record->closed)
    { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    if (record->retiredReplacement || !(record->desiredAccess & (DELETE | GENERIC_ALL)))
    { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
    try
    {
        const std::wstring key = MetadataKey(record->canonicalPath);
        if (remove && record->directory)
        {
            GuestPath path;
            if (!Resolve(record->canonicalPath.c_str(), &path, win32Error)) return false;
            if (path.components.empty() || (m_externalFolder.Get() && IsExternalMountRoot(path)))
            { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
            if (!RemoveGuestDirectoryLocked(path, true, win32Error)) return false;
        }
        else if (remove)
        {
            const DWORD attributes = GetGuestFileAttributes(record->canonicalPath.c_str(), win32Error);
            if (attributes == INVALID_FILE_ATTRIBUTES) return false;
            if (attributes & FILE_ATTRIBUTE_READONLY)
            { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        }

        std::lock_guard<std::mutex> guard(m_handlesLock);
        if (!remove && m_deletePending.count(key))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        if (remove) m_sharedFiles->dispositions.insert(key);
        else m_sharedFiles->dispositions.erase(key);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (const std::bad_alloc&) { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); return false; }
}

bool GuestStorageContext::GetFileStandardInfo(HANDLE guestHandle, FILE_STANDARD_INFO* info, DWORD* win32Error) const
{
    const auto record = LookupFile(guestHandle);
    if (!record || !info)
    { SetWin32Error(win32Error, info ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER); return false; }
    try
    {
        FILE_STANDARD_INFO result{};
        {
            std::lock_guard<std::mutex> guard(record->lock);
            if (record->closed)
            { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
            result.Directory = record->directory;
            if (!record->directory)
            {
                const auto stream = record->stream.Get();
                if (!stream)
                { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
                FILE_STANDARD_INFO native{};
                if (record->metadataHandle != INVALID_HANDLE_VALUE &&
                    ::GetFileInformationByHandleEx(record->metadataHandle, FileStandardInfo, &native, sizeof(native)))
                {
                    result.EndOfFile = native.EndOfFile;
                    result.AllocationSize = native.AllocationSize;
                }
                else
                {
                    result.EndOfFile.QuadPart = static_cast<LONGLONG>(stream->Size);
                    result.AllocationSize = result.EndOfFile;
                }
            }
        }
        {
            std::lock_guard<std::mutex> guard(m_handlesLock);
            result.DeletePending = record->retiredReplacement || IsDeletePendingLocked(record->canonicalPath);
            result.NumberOfLinks = result.DeletePending ? 0 : 1;
        }
        *info = result;
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception) { SetWin32Error(win32Error, ErrorFromException(exception)); }
    catch (const std::bad_alloc&) { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); }
    return false;
}

bool GuestStorageContext::FlushFile(HANDLE guestHandle, DWORD* win32Error)
{
    auto record = LookupFile(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    try
    {
        std::lock_guard<std::mutex> guard(record->lock);
        IRandomAccessStream^ stream = record->stream.Get();
        if (record->closed || !stream)
        {
            SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
            return false;
        }
        if (record->hostWritten && !::FlushFileBuffers(record->metadataHandle))
        {
            const DWORD failure = ::GetLastError();
            if (!CanRetryHostTransfer(failure, 0))
            { SetWin32Error(win32Error, failure); return false; }
        }
        if (!create_task(stream->FlushAsync()).get())
        {
            SetWin32Error(win32Error, ERROR_WRITE_FAULT);
            return false;
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::ReadAllBytes(LPCWSTR path, std::vector<BYTE>* bytes, DWORD* win32Error)
{
    if (!path || !bytes)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    bytes->clear();

    HANDLE file = INVALID_HANDLE_VALUE;
    if (!CreateFile(path, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr, &file, win32Error))
    {
        return false;
    }

    bool success = false;
    LARGE_INTEGER size{};
    if (GetFileSize(file, &size, win32Error) && size.QuadPart >= 0 &&
        static_cast<ULONGLONG>(size.QuadPart) <= 128ull * 1024ull * 1024ull)
    {
        try
        {
            bytes->resize(static_cast<size_t>(size.QuadPart));
            size_t offset = 0;
            while (offset < bytes->size())
            {
                const DWORD request = static_cast<DWORD>((std::min)(
                    bytes->size() - offset,
                    static_cast<size_t>(MaxSynchronousIo)));
                DWORD received = 0;
                if (!ReadFile(file, bytes->data() + offset, request, &received, win32Error) || received == 0)
                {
                    bytes->clear();
                    break;
                }
                offset += received;
            }
            success = offset == bytes->size();
            if (!success && bytes->empty() && size.QuadPart == 0)
            {
                success = true;
            }
            if (!success && win32Error && *win32Error == ERROR_SUCCESS)
            {
                *win32Error = ERROR_READ_FAULT;
            }
        }
        catch (const std::bad_alloc&)
        {
            SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        }
    }
    else if (win32Error && *win32Error == ERROR_SUCCESS)
    {
        *win32Error = ERROR_FILE_TOO_LARGE;
    }

    DWORD closeError = ERROR_SUCCESS;
    CloseFile(file, &closeError);
    return success;
}

bool GuestStorageContext::CreateDirectory(LPCWSTR path, DWORD* win32Error)
{
    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error) || resolved.components.empty())
    {
        if (win32Error && *win32Error == ERROR_SUCCESS)
        {
            *win32Error = ERROR_ALREADY_EXISTS;
        }
        return false;
    }

    if (m_externalFolder.Get() && IsExternalMountRoot(resolved))
    {
        SetWin32Error(win32Error, ERROR_ALREADY_EXISTS);
        return false;
    }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        if (IsDeletePendingLocked(resolved.canonical, true))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
    }
    DWORD existingError = ERROR_SUCCESS;
    if (GetGuestFileAttributes(path, &existingError) != INVALID_FILE_ATTRIBUTES)
    {
        SetWin32Error(win32Error, ERROR_ALREADY_EXISTS);
        return false;
    }

    std::vector<std::wstring> physical = PhysicalComponents(resolved);
    const std::wstring leaf = physical.back();
    physical.pop_back();
    StorageFolder^ parent = nullptr;
    if (!GetFolder(physical, true, &parent, win32Error)) return false;

    try
    {
        create_task(parent->CreateFolderAsync(ref new String(leaf.c_str()), CreationCollisionOption::FailIfExists)).get();
        SetLowerLayerTombstone(resolved.canonical, false);
        StoreAttributeOverride(resolved.canonical, FILE_ATTRIBUTE_DIRECTORY);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        NotifyGuestDirectoryChange(resolved.canonical, FILE_ACTION_ADDED,
            FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_CREATION);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::DeleteGuestFile(LPCWSTR path, DWORD* win32Error, bool nativeDelete)
{
    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error) || resolved.components.empty())
    {
        if (win32Error && *win32Error == ERROR_SUCCESS)
        {
            *win32Error = ERROR_ACCESS_DENIED;
        }
        return false;
    }
    if (m_externalFolder.Get() && IsExternalMountRoot(resolved))
    {
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        if (IsDeletePendingLocked(resolved.canonical, true))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
    }
    if (nativeDelete)
    {
        const DWORD attributes = GetGuestFileAttributes(resolved.canonical.c_str(), win32Error);
        if (attributes == INVALID_FILE_ATTRIBUTES) return false;
        if (attributes & FILE_ATTRIBUTE_DIRECTORY) return MarkOrRemoveDirectoryLocked(resolved, win32Error);
        if (attributes & FILE_ATTRIBUTE_READONLY)
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
    }
    return DeleteGuestFileLocked(resolved, win32Error);
}

bool GuestStorageContext::DeleteGuestFileLocked(const GuestPath& resolved, DWORD* win32Error)
{
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        bool open = false;
        for (const auto& entry : m_sharedFiles->descriptions)
        {
            const auto& record = entry.second;
            if (!record || record->retiredReplacement ||
                _wcsicmp(record->canonicalPath.c_str(), resolved.canonical.c_str()) != 0)
                continue;
            if ((record->shareMode & FILE_SHARE_DELETE) == 0 &&
                ShareAccessFor(record->desiredAccess, record->deleteOnClose).Participates())
            {
                SetWin32Error(win32Error, ERROR_SHARING_VIOLATION);
                return false;
            }
            open = true;
        }
        if (open)
        {
            m_deletePending.insert(MetadataKey(resolved.canonical));
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        m_deletePending.erase(MetadataKey(resolved.canonical));
    }

    GuestPath authorizedParentPath = resolved;
    const std::wstring authorizedLeaf = authorizedParentPath.components.back();
    authorizedParentPath.components.pop_back();
    authorizedParentPath.canonical = authorizedParentPath.canonical.substr(
        0, authorizedParentPath.canonical.find_last_of(L'\\'));
    StorageFolder^ authorizedParent = nullptr;
    bool lowerLayerFileExists = false;
    if (GetAuthorizedFolder(authorizedParentPath, &authorizedParent))
    {
        try
        {
            IStorageItem^ lower = create_task(authorizedParent->GetItemAsync(
                ref new String(authorizedLeaf.c_str()))).get();
            lowerLayerFileExists = lower->IsOfType(StorageItemTypes::File);
        }
        catch (...) { }
    }

    StorageFolder^ parent = nullptr;
    std::wstring leaf;
    if (!GetParentFolder(resolved, &parent, &leaf, win32Error))
    {
        if (!lowerLayerFileExists) return false;
        try
        {
            IStorageItem^ item = create_task(authorizedParent->GetItemAsync(
                ref new String(authorizedLeaf.c_str()))).get();
            if (!item->IsOfType(StorageItemTypes::File))
            {
                SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
                return false;
            }
            SetLowerLayerTombstone(resolved.canonical, true);
            RemoveAttributeOverrides(resolved.canonical, false);
            SetWin32Error(win32Error, ERROR_SUCCESS);
            NotifyGuestDirectoryChange(resolved.canonical, FILE_ACTION_REMOVED,
                FILE_NOTIFY_CHANGE_FILE_NAME);
            return true;
        }
        catch (Exception^ exception)
        {
            SetWin32Error(win32Error, ErrorFromException(exception));
            return false;
        }
    }

    try
    {
        IStorageItem^ item = create_task(parent->GetItemAsync(ref new String(leaf.c_str()))).get();
        if (!item->IsOfType(StorageItemTypes::File))
        {
            SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
            return false;
        }
        create_task(item->DeleteAsync()).get();
        if (lowerLayerFileExists)
            SetLowerLayerTombstone(resolved.canonical, true);
        RemoveAttributeOverrides(resolved.canonical, false);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        NotifyGuestDirectoryChange(resolved.canonical, FILE_ACTION_REMOVED,
            FILE_NOTIFY_CHANGE_FILE_NAME);
        return true;
    }
    catch (Exception^ exception)
    {
        const DWORD error = ErrorFromException(exception);
        if (lowerLayerFileExists &&
            (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND))
        {
            SetLowerLayerTombstone(resolved.canonical, true);
            RemoveAttributeOverrides(resolved.canonical, false);
            SetWin32Error(win32Error, ERROR_SUCCESS);
            NotifyGuestDirectoryChange(resolved.canonical, FILE_ACTION_REMOVED,
                FILE_NOTIFY_CHANGE_FILE_NAME);
            return true;
        }
        SetWin32Error(win32Error, error);
        return false;
    }
}

bool GuestStorageContext::MoveGuestPath(
    LPCWSTR existingPath,
    LPCWSTR newPath,
    DWORD flags,
    DWORD* win32Error)
{
    // This path implements rename. The Win32 adapter handles copy-and-delete
    // when the operation crosses between storage providers.
    const DWORD supportedFlags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH |
        MOVEFILE_COPY_ALLOWED;
    if ((flags & ~supportedFlags) != 0)
    {
        SetWin32Error(win32Error, ERROR_NOT_SUPPORTED);
        return false;
    }

    GuestPath source;
    GuestPath destination;
    if (!Resolve(existingPath, &source, win32Error) ||
        !Resolve(newPath, &destination, win32Error) ||
        source.components.empty() || destination.components.empty())
    {
        if (win32Error && *win32Error == ERROR_SUCCESS)
        {
            *win32Error = ERROR_ACCESS_DENIED;
        }
        return false;
    }
    if (m_externalFolder.Get() &&
        (IsExternalMountRoot(source) || IsExternalMountRoot(destination)))
    {
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }
    if (m_externalFolder.Get() &&
        IsExternalMountPath(PhysicalComponents(source)) != IsExternalMountPath(PhysicalComponents(destination)))
    {
        SetWin32Error(win32Error, ERROR_NOT_SAME_DEVICE);
        return false;
    }

    bool sourceWasLowerLayerFile = false;
    {
        StorageFolder^ localSourceParent = nullptr;
        std::wstring localSourceName;
        DWORD probeError = ERROR_SUCCESS;
        bool localSourceExists = false;
        if (GetParentFolder(source, &localSourceParent, &localSourceName, &probeError))
        {
            try
            {
                IStorageItem^ local = create_task(localSourceParent->GetItemAsync(
                    ref new String(localSourceName.c_str()))).get();
                localSourceExists = local != nullptr;
            }
            catch (...) { }
        }
        if (!localSourceExists)
        {
            const DWORD sourceAttributes = GetGuestFileAttributes(existingPath, &probeError);
            sourceWasLowerLayerFile = sourceAttributes != INVALID_FILE_ATTRIBUTES &&
                (sourceAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
            if (sourceWasLowerLayerFile)
            {
                HANDLE materialized = INVALID_HANDLE_VALUE;
                if (!CreateFile(existingPath, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr,
                    &materialized, win32Error))
                    return false;
                DWORD closeError = ERROR_SUCCESS;
                CloseFile(materialized, &closeError);
            }
        }
    }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    return MoveGuestPathLocked(source, destination, flags, sourceWasLowerLayerFile, nullptr, win32Error);
}

bool GuestStorageContext::RenameFile(HANDLE guestHandle, HANDLE root, LPCWSTR name, bool replace,
    bool nativeName, DWORD* win32Error)
{
    if (!name || !*name)
    { SetWin32Error(win32Error, ERROR_INVALID_NAME); return false; }
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    const auto record = LookupFile(guestHandle);
    if (!record || record->closed)
    { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    if (record->retiredReplacement || !(record->desiredAccess & (DELETE | GENERIC_ALL)))
    { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
    try
    {
        GuestPath source, destination;
        if (!Resolve(record->canonicalPath.c_str(), &source, win32Error)) return false;
        std::wstring path = name;
        if (path.front() == L':')
        { SetWin32Error(win32Error, ERROR_NOT_SUPPORTED); return false; }
        const bool ntDosPath = path.compare(0, 4, L"\\??\\") == 0;
        if (ntDosPath) path.erase(0, 4);
        if (root)
        {
            const auto directory = LookupFile(root);
            if (!directory || directory->closed)
            { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
            if (!directory->directory || directory->retiredReplacement ||
                path.empty() || path.front() == L'\\' || path.front() == L'/' ||
                path.find(L':') != std::wstring::npos || ntDosPath)
            { SetWin32Error(win32Error, ERROR_INVALID_PARAMETER); return false; }
            path = ChildCanonicalPath(directory->canonicalPath, path);
        }
        else if (nativeName && !ntDosPath && path.find_first_of(L"\\/:") == std::wstring::npos)
        {
            path = source.canonical.substr(0, source.canonical.find_last_of(L'\\') + 1) + path;
        }
        if (!Resolve(path.c_str(), &destination, win32Error)) return false;
        if (source.components.empty() || destination.components.empty() ||
            (m_externalFolder.Get() && (IsExternalMountRoot(source) || IsExternalMountRoot(destination))))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        if (m_externalFolder.Get() &&
            IsExternalMountPath(PhysicalComponents(source)) != IsExternalMountPath(PhysicalComponents(destination)))
        { SetWin32Error(win32Error, ERROR_NOT_SAME_DEVICE); return false; }
        return MoveGuestPathLocked(source, destination, replace ? MOVEFILE_REPLACE_EXISTING : 0,
            false, record.get(), win32Error);
    }
    catch (const std::bad_alloc&) { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); return false; }
}

bool GuestStorageContext::MoveGuestPathLocked(const GuestPath& source, const GuestPath& destination,
    DWORD flags, bool sourceWasLowerLayerFile, const FileRecord* initiator, DWORD* win32Error)
{
    StorageFolder^ sourceParent = nullptr;
    StorageFolder^ destinationParent = nullptr;
    std::wstring sourceName;
    std::wstring destinationName;
    if (!GetParentFolder(source, &sourceParent, &sourceName, win32Error))
    {
        return false;
    }
    try
    {
        IStorageItem^ item = create_task(sourceParent->GetItemAsync(ref new String(sourceName.c_str()))).get();
        const bool directory = item->IsOfType(StorageItemTypes::Folder);
        const bool samePath = _wcsicmp(source.canonical.c_str(), destination.canonical.c_str()) == 0;
        const bool replacing = (flags & MOVEFILE_REPLACE_EXISTING) != 0;
        std::vector<std::pair<std::shared_ptr<FileRecord>, std::wstring>> renamedDescriptions;
        {
            std::lock_guard<std::mutex> guard(m_handlesLock);
            if (IsDeletePendingLocked(source.canonical, true) || IsDeletePendingLocked(destination.canonical, true))
            {
                SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
                return false;
            }
            for (const auto& entry : m_sharedFiles->descriptions)
            {
                const auto& record = entry.second;
                if (record->retiredReplacement) continue;
                const auto& path = record->canonicalPath;
                if ((directory && IsDescendantPath(path, source.canonical)) ||
                    (replacing && !samePath && _wcsicmp(path.c_str(), destination.canonical.c_str()) == 0))
                {
                    SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
                    return false;
                }
                if (_wcsicmp(path.c_str(), source.canonical.c_str()) != 0) continue;
                if (record.get() != initiator && (record->shareMode & FILE_SHARE_DELETE) == 0 &&
                    ShareAccessFor(record->desiredAccess, record->deleteOnClose).Participates())
                {
                    SetWin32Error(win32Error, ERROR_SHARING_VIOLATION);
                    return false;
                }
                renamedDescriptions.emplace_back(record, destination.canonical);
            }
        }
        const auto commitRename = [&]
        {
            // The existing descriptions retain their streams, completion
            // associations and byte-range state. Publish the new name only
            // after the storage provider succeeds, before another open.
            std::lock_guard<std::mutex> guard(m_handlesLock);
            for (auto& entry : renamedDescriptions)
                entry.first->canonicalPath.swap(entry.second);
        };
        const NameCollisionOption collision = (flags & MOVEFILE_REPLACE_EXISTING) != 0
            ? NameCollisionOption::ReplaceExisting
            : NameCollisionOption::FailIfExists;
        if (replacing && !samePath)
        {
            const DWORD attributes = GetGuestFileAttributes(destination.canonical.c_str(), nullptr);
            if (attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)))
            { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        }
        if (!GetParentFolder(destination, &destinationParent, &destinationName, win32Error))
        {
            if (initiator) return false;
            std::vector<std::wstring> physical = PhysicalComponents(destination);
            destinationName = physical.back();
            physical.pop_back();
            if (!GetFolder(physical, true, &destinationParent, win32Error)) return false;
        }

        if (item->IsOfType(StorageItemTypes::File))
        {
            StorageFile^ file = safe_cast<StorageFile^>(item);
            create_task(file->MoveAsync(destinationParent, ref new String(destinationName.c_str()), collision)).get();
            commitRename();
            MoveAttributeOverrides(source.canonical, destination.canonical);
            if (sourceWasLowerLayerFile)
                SetLowerLayerTombstone(source.canonical, true);
            SetLowerLayerTombstone(destination.canonical, false);
            SetWin32Error(win32Error, ERROR_SUCCESS);
            NotifyGuestDirectoryRename(source.canonical, destination.canonical,
                FILE_NOTIFY_CHANGE_FILE_NAME);
            return true;
        }

        if (directory)
        {
            bool sameParent = source.components.size() == destination.components.size();
            if (sameParent)
            {
                for (size_t index = 0; index + 1 < source.components.size(); ++index)
                {
                    if (_wcsicmp(source.components[index].c_str(), destination.components[index].c_str()) != 0)
                    {
                        sameParent = false;
                        break;
                    }
                }
            }
            if (!sameParent)
            {
                if (destination.components.size() >= source.components.size() &&
                    std::equal(source.components.begin(), source.components.end(),
                        destination.components.begin(), [](const std::wstring& left,
                            const std::wstring& right)
                        {
                            return _wcsicmp(left.c_str(), right.c_str()) == 0;
                        }))
                {
                    SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
                    return false;
                }
                MoveStorageFolderTree(safe_cast<StorageFolder^>(item), destinationParent,
                    destinationName, 0);
                commitRename();
                MoveAttributeOverrides(source.canonical, destination.canonical);
                SetWin32Error(win32Error, ERROR_SUCCESS);
                RuntimeDiagnostics::Record(L"STORAGE: moved a virtual directory tree.");
                NotifyGuestDirectoryRename(source.canonical, destination.canonical,
                    FILE_NOTIFY_CHANGE_DIR_NAME);
                return true;
            }

            StorageFolder^ folder = safe_cast<StorageFolder^>(item);
            create_task(folder->RenameAsync(ref new String(destinationName.c_str()),
                NameCollisionOption::FailIfExists)).get();
            commitRename();
            MoveAttributeOverrides(source.canonical, destination.canonical);
            SetWin32Error(win32Error, ERROR_SUCCESS);
            NotifyGuestDirectoryRename(source.canonical, destination.canonical,
                FILE_NOTIFY_CHANGE_DIR_NAME);
            return true;
        }

        SetWin32Error(win32Error, ERROR_NOT_SUPPORTED);
        return false;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::ReplaceGuestFile(
    LPCWSTR replaced, LPCWSTR replacement, LPCWSTR backup, DWORD* win32Error)
{
    GuestPath target, incoming, saved;
    const bool keepBackup = backup != nullptr;
    if (!Resolve(replaced, &target, win32Error) || !Resolve(replacement, &incoming, win32Error) ||
        (keepBackup && !Resolve(backup, &saved, win32Error))) return false;
    if (target.components.empty() || incoming.components.empty() ||
        (keepBackup && saved.components.empty()))
    {
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }

    const auto sameName = [](const std::wstring& left, const std::wstring& right)
    { return _wcsicmp(left.c_str(), right.c_str()) == 0; };
    if (sameName(target.canonical, incoming.canonical))
    { SetWin32Error(win32Error, ERROR_SHARING_VIOLATION); return false; }
    if (keepBackup && sameName(target.canonical, saved.canonical))
    { SetWin32Error(win32Error, ERROR_UNABLE_TO_MOVE_REPLACEMENT); return false; }
    if (keepBackup && sameName(incoming.canonical, saved.canonical))
    { SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED); return false; }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    try
    {
        const bool externalVolume = m_externalFolder.Get() &&
            IsExternalMountPath(PhysicalComponents(target));
        if (m_externalFolder.Get() &&
            (externalVolume != IsExternalMountPath(PhysicalComponents(incoming)) ||
                (keepBackup && externalVolume != IsExternalMountPath(PhysicalComponents(saved)))))
        { SetWin32Error(win32Error, ERROR_NOT_SAME_DEVICE); return false; }

        const DWORD targetAttributes = GetGuestFileAttributes(target.canonical.c_str(), win32Error);
        if (targetAttributes == INVALID_FILE_ATTRIBUTES) return false;
        const DWORD incomingAttributes = GetGuestFileAttributes(incoming.canonical.c_str(), win32Error);
        if (incomingAttributes == INVALID_FILE_ATTRIBUTES) return false;
        if ((targetAttributes | incomingAttributes) & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        if (keepBackup)
        {
            const DWORD savedAttributes = GetGuestFileAttributes(saved.canonical.c_str(), nullptr);
            if (savedAttributes != INVALID_FILE_ATTRIBUTES &&
                (savedAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)))
            { SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED); return false; }
        }

        using Rename = std::pair<std::shared_ptr<FileRecord>, std::wstring>;
        std::vector<Rename> targetHandles, incomingHandles;
        {
            std::lock_guard<std::mutex> guard(m_handlesLock);
            if (IsDeletePendingLocked(target.canonical, true) || IsDeletePendingLocked(incoming.canonical, true))
            { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
            if (keepBackup && IsDeletePendingLocked(saved.canonical, true))
            { SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED); return false; }
            for (const auto& entry : m_sharedFiles->descriptions)
            {
                const auto& record = entry.second;
                if (record->retiredReplacement) continue;
                const bool participates = ShareAccessFor(record->desiredAccess, record->deleteOnClose).Participates();
                if (sameName(record->canonicalPath, target.canonical))
                {
                    constexpr DWORD RequiredShare = FILE_SHARE_READ | FILE_SHARE_DELETE;
                    if (participates && (record->shareMode & RequiredShare) != RequiredShare)
                    { SetWin32Error(win32Error, ERROR_SHARING_VIOLATION); return false; }
                    targetHandles.emplace_back(record, saved.canonical);
                }
                else if (sameName(record->canonicalPath, incoming.canonical))
                {
                    if (participates)
                    { SetWin32Error(win32Error, ERROR_SHARING_VIOLATION); return false; }
                    incomingHandles.emplace_back(record, target.canonical);
                }
                else if (keepBackup && sameName(record->canonicalPath, saved.canonical))
                { SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED); return false; }
            }
        }

        struct Location
        {
            StorageFolder^ parent = nullptr;
            StorageFile^ file = nullptr;
            std::wstring name;
            bool lowerExists = false;
        };
        const auto locate = [&](const GuestPath& path, bool needFile, Location& location)
        {
            GuestPath parentPath = path;
            location.name = parentPath.components.back();
            parentPath.components.pop_back();
            parentPath.canonical.resize(path.canonical.find_last_of(L'\\'));
            const auto name = ref new String(location.name.c_str());
            StorageFolder^ lower = nullptr;
            StorageFile^ lowerFile = nullptr;
            if (!IsLowerLayerTombstoned(path.canonical) && GetAuthorizedFolder(parentPath, &lower))
            {
                const auto item = create_task(lower->TryGetItemAsync(name)).get();
                if (item && item->IsOfType(StorageItemTypes::File)) lowerFile = safe_cast<StorageFile^>(item);
            }
            location.lowerExists = lowerFile != nullptr;
            if (!GetParentFolder(path, &location.parent, &location.name, win32Error) &&
                (!lower || !GetFolder(PhysicalComponents(parentPath), true, &location.parent, win32Error)))
                return false;
            if (!needFile) return true;
            const auto local = create_task(location.parent->TryGetItemAsync(name)).get();
            if (local && local->IsOfType(StorageItemTypes::File)) location.file = safe_cast<StorageFile^>(local);
            if (!location.file && lowerFile)
                location.file = create_task(lowerFile->CopyAsync(location.parent, name,
                    NameCollisionOption::FailIfExists)).get();
            if (location.file) return true;
            SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
            return false;
        };
        Location oldLocation, newLocation, backupLocation;
        if (!locate(target, true, oldLocation) || !locate(incoming, true, newLocation)) return false;
        if (keepBackup && !locate(saved, false, backupLocation))
        { SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED); return false; }

        std::shared_ptr<ReplacedGuestFile> retired;
        const auto publishTarget = [&]
        {
            for (auto& entry : targetHandles)
            {
                if (keepBackup) entry.first->canonicalPath.swap(entry.second);
                else entry.first->retiredReplacement = retired;
            }
        };
        if (!keepBackup && targetHandles.empty())
        {
            create_task(newLocation.file->MoveAndReplaceAsync(oldLocation.file)).get();
        }
        else
        {
            StorageFolder^ stagingParent = backupLocation.parent;
            std::wstring stagingName = backupLocation.name;
            NameCollisionOption stagingCollision = NameCollisionOption::ReplaceExisting;
            if (!keepBackup)
            {
                // In this case WinRT refuses MoveAndReplaceAsync while the old
                // stream is open. Keep that stream alive outside drive_c.
                if (externalVolume)
                { SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED); return false; }
                stagingParent = create_task(m_localFolder.Get()->CreateFolderAsync(
                    ref new String(L"Win32Bridge-ReplacedFiles"), CreationCollisionOption::OpenIfExists)).get();
                stagingName = L"replaced";
                stagingCollision = NameCollisionOption::GenerateUniqueName;
                retired = std::make_shared<ReplacedGuestFile>(oldLocation.file, targetAttributes);
            }
            try
            {
                create_task(oldLocation.file->MoveAsync(stagingParent,
                    ref new String(stagingName.c_str()), stagingCollision)).get();
            }
            catch (Exception^ exception)
            {
                RecordStorageException(L"stage original for ReplaceFile", exception);
                SetWin32Error(win32Error, ERROR_UNABLE_TO_REMOVE_REPLACED);
                return false;
            }
            try
            {
                create_task(newLocation.file->MoveAsync(oldLocation.parent,
                    ref new String(oldLocation.name.c_str()), NameCollisionOption::FailIfExists)).get();
            }
            catch (Exception^ exception)
            {
                RecordStorageException(L"install replacement for ReplaceFile", exception);
                try
                {
                    create_task(oldLocation.file->MoveAsync(oldLocation.parent,
                        ref new String(oldLocation.name.c_str()), NameCollisionOption::FailIfExists)).get();
                    SetWin32Error(win32Error, ERROR_UNABLE_TO_MOVE_REPLACEMENT);
                }
                catch (Exception^ rollbackError)
                {
                    RecordStorageException(L"restore original after ReplaceFile", rollbackError);
                    // A recovery file without a guest-visible backup name must
                    // be retained, even after all guest handles close.
                    if (retired) retired->file = nullptr;
                    {
                        std::lock_guard<std::mutex> guard(m_handlesLock);
                        publishTarget();
                    }
                    if (oldLocation.lowerExists) SetLowerLayerTombstone(target.canonical, true);
                    if (keepBackup)
                    {
                        MoveAttributeOverrides(target.canonical, saved.canonical);
                        SetLowerLayerTombstone(saved.canonical, false);
                        NotifyGuestDirectoryRename(target.canonical, saved.canonical, FILE_NOTIFY_CHANGE_FILE_NAME);
                    }
                    SetWin32Error(win32Error, ERROR_UNABLE_TO_MOVE_REPLACEMENT_2);
                }
                return false;
            }
        }

        {
            std::lock_guard<std::mutex> guard(m_handlesLock);
            publishTarget();
            for (auto& entry : incomingHandles) entry.first->canonicalPath.swap(entry.second);
        }
        if (keepBackup)
        {
            MoveAttributeOverrides(target.canonical, saved.canonical);
            SetLowerLayerTombstone(saved.canonical, false);
            NotifyGuestDirectoryRename(target.canonical, saved.canonical, FILE_NOTIFY_CHANGE_FILE_NAME);
        }
        else NotifyGuestDirectoryChange(target.canonical, FILE_ACTION_REMOVED, FILE_NOTIFY_CHANGE_FILE_NAME);
        RemoveAttributeOverrides(incoming.canonical, false);
        const DWORD preserved = (targetAttributes & VirtualMutableFileAttributes & ~FILE_ATTRIBUTE_NORMAL) |
            FILE_ATTRIBUTE_ARCHIVE;
        StoreAttributeOverride(target.canonical, preserved);
        if (newLocation.lowerExists) SetLowerLayerTombstone(incoming.canonical, true);
        SetLowerLayerTombstone(target.canonical, false);
        NotifyGuestDirectoryRename(incoming.canonical, target.canonical, FILE_NOTIFY_CHANGE_FILE_NAME);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception) { SetWin32Error(win32Error, ErrorFromException(exception)); }
    catch (const std::bad_alloc&) { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); }
    return false;
}

bool GuestStorageContext::RemoveGuestDirectory(LPCWSTR path, DWORD* win32Error)
{
    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error) || resolved.components.empty())
    {
        if (win32Error && *win32Error == ERROR_SUCCESS)
        {
            *win32Error = ERROR_ACCESS_DENIED;
        }
        return false;
    }
    if (m_externalFolder.Get() && IsExternalMountRoot(resolved))
    {
        SetWin32Error(win32Error, ERROR_ACCESS_DENIED);
        return false;
    }

    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    return MarkOrRemoveDirectoryLocked(resolved, win32Error);
}

bool GuestStorageContext::MarkOrRemoveDirectoryLocked(const GuestPath& resolved, DWORD* win32Error)
{
    bool open = false;
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        if (IsDeletePendingLocked(resolved.canonical, true))
        { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }
        for (const auto& entry : m_sharedFiles->descriptions)
        {
            const auto& record = entry.second;
            if (record->retiredReplacement) continue;
            if (_wcsicmp(record->canonicalPath.c_str(), resolved.canonical.c_str()) != 0) continue;
            if ((record->shareMode & FILE_SHARE_DELETE) == 0 &&
                ShareAccessFor(record->desiredAccess, record->deleteOnClose).Participates())
            { SetWin32Error(win32Error, ERROR_SHARING_VIOLATION); return false; }
            open = true;
        }
    }
    if (!RemoveGuestDirectoryLocked(resolved, open, win32Error)) return false;
    if (open)
    {
        try
        {
            std::lock_guard<std::mutex> guard(m_handlesLock);
            m_deletePending.insert(MetadataKey(resolved.canonical));
        }
        catch (const std::bad_alloc&)
        { SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY); return false; }
    }
    return true;
}

bool GuestStorageContext::RemoveGuestDirectoryLocked(const GuestPath& resolved, bool validateOnly, DWORD* win32Error)
{
    StorageFolder^ folder = nullptr;
    DWORD localError = ERROR_SUCCESS;
    const bool haveLocalFolder = GetDirectoryFolder(resolved, &folder, &localError);
    StorageFolder^ lowerFolder = nullptr;
    const bool haveLowerFolder = GetAuthorizedFolder(resolved, &lowerFolder);
    if (!haveLocalFolder && !haveLowerFolder)
    {
        SetWin32Error(win32Error, localError == ERROR_SUCCESS
            ? ERROR_PATH_NOT_FOUND : localError);
        return false;
    }

    try
    {
        if (haveLocalFolder)
        {
            auto items = create_task(folder->GetItemsAsync()).get();
            if (items->Size != 0)
            {
                SetWin32Error(win32Error, ERROR_DIR_NOT_EMPTY);
                return false;
            }
        }
        if (haveLowerFolder)
        {
            auto items = create_task(lowerFolder->GetItemsAsync()).get();
            for (IStorageItem^ item : items)
            {
                const std::wstring child = resolved.canonical + L"\\" +
                    std::wstring(item->Name->Data());
                if (!IsLowerLayerTombstoned(child))
                {
                    SetWin32Error(win32Error, ERROR_DIR_NOT_EMPTY);
                    return false;
                }
            }
        }
        if (validateOnly)
        {
            SetWin32Error(win32Error, ERROR_SUCCESS);
            return true;
        }
        if (haveLocalFolder) create_task(folder->DeleteAsync()).get();
        if (haveLowerFolder) SetLowerLayerTombstone(resolved.canonical, true);
        RemoveAttributeOverrides(resolved.canonical, true);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        NotifyGuestDirectoryChange(resolved.canonical, FILE_ACTION_REMOVED,
            FILE_NOTIFY_CHANGE_DIR_NAME);
        return true;
    }
    catch (Exception^ exception)
    {
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

DWORD GuestStorageContext::GetGuestFileAttributes(LPCWSTR path, DWORD* win32Error)
{
    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error))
    {
        return INVALID_FILE_ATTRIBUTES;
    }
    if (IsLowerLayerTombstoned(resolved.canonical))
    {
        SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
        return INVALID_FILE_ATTRIBUTES;
    }

    if (resolved.components.empty())
    {
        StorageFolder^ root = nullptr;
        if (!GetDirectoryFolder(resolved, &root, win32Error))
        {
            return INVALID_FILE_ATTRIBUTES;
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return ApplyAttributeOverride(resolved.canonical, FILE_ATTRIBUTE_DIRECTORY);
    }

    if (m_externalFolder.Get() && IsExternalMountRoot(resolved))
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return ApplyAttributeOverride(resolved.canonical, FILE_ATTRIBUTE_DIRECTORY);
    }

    const bool authorizedRoot = m_moduleSourceFolder.Get() &&
        _wcsicmp(resolved.canonical.c_str(), m_authorizedDirectory.c_str()) == 0;
    const auto authorizedRootAttributes = [&]()
    {
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return ApplyAttributeOverride(resolved.canonical, FILE_ATTRIBUTE_DIRECTORY);
    };
    StorageFolder^ parent = nullptr;
    std::wstring leaf;
    if (!GetParentFolder(resolved, &parent, &leaf, win32Error))
    {
        if (authorizedRoot) return authorizedRootAttributes();
        StorageFolder^ authorizedParent = nullptr;
        GuestPath parentPath = resolved;
        parentPath.components.pop_back();
        parentPath.canonical = parentPath.canonical.substr(0, parentPath.canonical.find_last_of(L'\\'));
        if (!GetAuthorizedFolder(parentPath, &authorizedParent))
            return INVALID_FILE_ATTRIBUTES;
        parent = authorizedParent;
    }

    try
    {
        IStorageItem^ item = create_task(parent->GetItemAsync(ref new String(leaf.c_str()))).get();
        const DWORD attributes = ApplyAttributeOverride(
            resolved.canonical,
            MapFileAttributes(item, item->IsOfType(StorageItemTypes::Folder)));
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return attributes;
    }
    catch (Exception^ exception)
    {
        const DWORD error = ErrorFromException(exception);
        if (authorizedRoot && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND))
            return authorizedRootAttributes();
        StorageFolder^ authorizedParent = nullptr;
        GuestPath parentPath = resolved;
        parentPath.components.pop_back();
        parentPath.canonical = parentPath.canonical.substr(0, parentPath.canonical.find_last_of(L'\\'));
        if (GetAuthorizedFolder(parentPath, &authorizedParent))
        {
            try
            {
                IStorageItem^ item = create_task(authorizedParent->GetItemAsync(
                    ref new String(leaf.c_str()))).get();
                SetWin32Error(win32Error, ERROR_SUCCESS);
                return MapFileAttributes(item, item->IsOfType(StorageItemTypes::Folder));
            }
            catch (...) { }
        }
        SetWin32Error(win32Error, error);
        return INVALID_FILE_ATTRIBUTES;
    }
}

bool GuestStorageContext::SetGuestFileAttributes(
    LPCWSTR path,
    DWORD attributes,
    DWORD* win32Error)
{
    if (!path || attributes == 0 ||
        (attributes & ~VirtualMutableFileAttributes) != 0 ||
        ((attributes & FILE_ATTRIBUTE_NORMAL) != 0 && attributes != FILE_ATTRIBUTE_NORMAL))
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }

    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error)) return false;
    std::lock_guard<std::mutex> namespaceGuard(m_sharedFiles->namespaceOperations);
    try
    {
        bool isDirectory = resolved.components.empty();
        if (isDirectory)
        {
            StorageFolder^ root = nullptr;
            if (!GetDirectoryFolder(resolved, &root, win32Error)) return false;
        }
        else
        {
            StorageFolder^ parent = nullptr;
            std::wstring leaf;
            if (!GetParentFolder(resolved, &parent, &leaf, win32Error)) return false;
            IStorageItem^ item = create_task(
                parent->GetItemAsync(ref new String(leaf.c_str()))).get();
            isDirectory = item->IsOfType(StorageItemTypes::Folder);
        }

        DWORD normalized = attributes & ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_NORMAL);
        if (isDirectory) normalized |= FILE_ATTRIBUTE_DIRECTORY;
        if (normalized == 0) normalized = FILE_ATTRIBUTE_NORMAL;
        StoreAttributeOverride(resolved.canonical, normalized);
        SetWin32Error(win32Error, ERROR_SUCCESS);
        NotifyGuestDirectoryChange(resolved.canonical, FILE_ACTION_MODIFIED,
            FILE_NOTIFY_CHANGE_ATTRIBUTES);
        return true;
    }
    catch (Exception^ exception)
    {
        RecordStorageException(L"SetFileAttributesW item lookup", exception);
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::FindFirstGuestFile(
    LPCWSTR searchPattern,
    WIN32_FIND_DATAW* findData,
    HANDLE* guestHandle,
    DWORD* win32Error)
{
    if (!findData || !guestHandle)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }
    *guestHandle = INVALID_HANDLE_VALUE;

    std::wstring directory;
    std::wstring pattern;
    if (!SplitSearchPattern(searchPattern, &directory, &pattern, win32Error))
    {
        return false;
    }

    GuestPath resolvedDirectory;
    if (!Resolve(directory.c_str(), &resolvedDirectory, win32Error))
    {
        return false;
    }

    std::vector<WIN32_FIND_DATAW> matches;
    if (!CollectDirectoryEntries(resolvedDirectory, CompileSearchPattern(pattern), matches, win32Error)) return false;
    if (matches.empty())
    {
        SetWin32Error(win32Error, ERROR_FILE_NOT_FOUND);
        return false;
    }
    *findData = matches.front();
    return AddFind(std::make_shared<FindRecord>(std::move(matches)), guestHandle, win32Error);
}

bool GuestStorageContext::CollectDirectoryEntries(const GuestPath& resolvedDirectory,
    const std::wstring& expression, std::vector<WIN32_FIND_DATAW>& matches, DWORD* win32Error,
    bool includeDotEntries)
{
    StorageFolder^ folder = nullptr;
    const bool haveLocalFolder = GetDirectoryFolder(resolvedDirectory, &folder, win32Error);
    StorageFolder^ authorizedFolder = nullptr;
    const bool haveAuthorizedFolder = GetAuthorizedFolder(resolvedDirectory, &authorizedFolder);
    if (!haveLocalFolder && !haveAuthorizedFolder) return false;

    try
    {
        if (includeDotEntries && !resolvedDirectory.components.empty())
        {
            for (const wchar_t* name : {L".", L".."})
            {
                if (!WildcardMatch(expression, name)) continue;
                WIN32_FIND_DATAW entry{};
                entry.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
                wcsncpy_s(entry.cFileName, name, _TRUNCATE);
                matches.push_back(entry);
            }
        }
        const bool exact = expression.find_first_of(L"*?<>\"") == std::wstring::npos;
        std::unordered_set<std::wstring> seen;
        const auto appendItem = [&](IStorageItem^ item, bool lowerLayer)
        {
            if (!item) return true;
            const std::wstring name(item->Name->Data());
            if (!WildcardMatch(expression, name)) return true;
            const auto canonical = ChildCanonicalPath(resolvedDirectory.canonical, name);
            if (lowerLayer && IsLowerLayerTombstoned(canonical)) return true;
            if (!seen.emplace(MetadataKey(name)).second) return true;
            WIN32_FIND_DATAW entry{};
            if (!FillFindData(item, &entry, win32Error)) return false;
            entry.dwFileAttributes = ApplyAttributeOverride(canonical, entry.dwFileAttributes);
            matches.push_back(entry);
            return true;
        };
        const auto appendMatches = [&](StorageFolder^ source, bool lowerLayer)
        {
            if (!source) return true;
            if (exact)
            {
                if (expression.empty()) return true;
                try
                {
                    auto item = create_task(source->TryGetItemAsync(
                        ref new String(expression.c_str()))).get();
                    if (item) return appendItem(item, lowerLayer);
                }
                catch (Exception^)
                {
                    // A provider can support directory enumeration without
                    // supporting lookup by name.
                }
            }
            auto items = create_task(source->GetItemsAsync()).get();
            for (unsigned int index = 0; index < items->Size; ++index)
            {
                if (!appendItem(items->GetAt(index), lowerLayer)) return false;
            }
            return true;
        };
        if ((haveLocalFolder && !appendMatches(folder, false)) ||
            (haveAuthorizedFolder && !appendMatches(authorizedFolder, true))) return false;

        // The mount root is virtual, so it has no backing child inside the
        // LocalStorage Documents directory. Materialize it in directory
        // enumeration so file managers can discover and open it normally.
        if (m_externalFolder.Get() &&
            _wcsicmp(resolvedDirectory.canonical.c_str(),
                L"C:\\Users\\Default\\Documents") == 0 &&
            WildcardMatch(expression, L"external"))
        {
            const bool duplicate = std::any_of(matches.begin(), matches.end(),
                [](const WIN32_FIND_DATAW& entry)
                { return _wcsicmp(entry.cFileName, L"external") == 0; });
            if (!duplicate)
            {
                WIN32_FIND_DATAW mount = {};
                mount.dwFileAttributes = ApplyAttributeOverride(
                    L"C:\\Users\\Default\\Documents\\external",
                    FILE_ATTRIBUTE_DIRECTORY);
                wcsncpy_s(mount.cFileName, L"external", _TRUNCATE);
                matches.push_back(mount);
            }
        }

        if (g_storageEnumerationDiagnostics < 64)
        {
            ++g_storageEnumerationDiagnostics;
            RuntimeDiagnostics::Record(
                L"STORAGE: directory query produced " + std::to_wstring(matches.size()) + L" matching item(s).");
        }
        SetWin32Error(win32Error, ERROR_SUCCESS);
        return true;
    }
    catch (Exception^ exception)
    {
        RecordStorageException(L"GetItemsAsync during directory enumeration", exception);
        SetWin32Error(win32Error, ErrorFromException(exception));
        return false;
    }
}

bool GuestStorageContext::QueryDirectory(HANDLE directory, bool restart,
    const std::function<bool(std::wstring&, DWORD*)>& capturePattern,
    const std::function<void(const std::vector<WIN32_FIND_DATAW>&, size_t&, bool)>& read,
    DWORD* win32Error)
{
    const auto record = LookupFile(directory);
    if (!record || record->closed)
    { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    if (!record->directory)
    { SetWin32Error(win32Error, ERROR_DIRECTORY); return false; }
    if (!HasReadAccess(record->desiredAccess) && !(record->desiredAccess & MAXIMUM_ALLOWED))
    { SetWin32Error(win32Error, ERROR_ACCESS_DENIED); return false; }

    std::lock_guard<std::mutex> scanGuard(record->directoryScanLock);
    if (record->closed) { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
    const bool first = !record->directoryScanInitialized;
    if (first || restart)
    {
        std::wstring path, expression;
        if (first)
        {
            if (!capturePattern(expression, win32Error)) return false;
        }
        else expression = record->directoryExpression;
        if (!GetFilePath(directory, &path, win32Error)) return false;
        GuestPath resolved;
        if (!Resolve(path.c_str(), &resolved, win32Error)) return false;
        std::vector<WIN32_FIND_DATAW> entries;
        if (!CollectDirectoryEntries(resolved, expression, entries, win32Error, true)) return false;
        if (record->closed) { SetWin32Error(win32Error, ERROR_INVALID_HANDLE); return false; }
        record->directoryExpression = std::move(expression);
        record->directoryEntries = std::move(entries);
        record->nextDirectoryEntry = 0;
        record->directoryScanInitialized = true;
    }

    read(record->directoryEntries, record->nextDirectoryEntry, first);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

ULONGLONG GuestStorageContext::GetDirectoryEntryId(const std::wstring& directoryPath, const wchar_t* name)
{
    const auto path = ChildCanonicalPath(directoryPath, name);
    struct EntryHandle
    {
        GuestStorageContext& storage;
        HANDLE handle = INVALID_HANDLE_VALUE;
        ~EntryHandle() { if (handle != INVALID_HANDLE_VALUE) storage.CloseFile(handle, nullptr); }
    } entry{*this};
    DWORD error = ERROR_SUCCESS;
    if (!CreateFile(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr, &entry.handle, &error)) return 0;
    FILE_ID_INFO identity{};
    ULONGLONG id = 0;
    if (GetFileId(entry.handle, identity, nullptr))
        std::memcpy(&id, identity.FileId.Identifier, sizeof(id));
    return id;
}

bool GuestStorageContext::FindNextGuestFile(HANDLE guestHandle, WIN32_FIND_DATAW* findData, DWORD* win32Error)
{
    if (!findData)
    {
        SetWin32Error(win32Error, ERROR_INVALID_PARAMETER);
        return false;
    }

    auto record = LookupFind(guestHandle);
    if (!record)
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    std::lock_guard<std::mutex> guard(record->lock);
    if (record->next >= record->entries.size())
    {
        SetWin32Error(win32Error, ERROR_NO_MORE_FILES);
        return false;
    }

    *findData = record->entries[record->next++];
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::CloseFindHandle(HANDLE guestHandle, DWORD* win32Error)
{
    const ULONG_PTR token = reinterpret_cast<ULONG_PTR>(guestHandle);
    std::lock_guard<std::mutex> guard(m_handlesLock);
    const auto found = m_finds.find(token);
    if (found == m_finds.end())
    {
        SetWin32Error(win32Error, ERROR_INVALID_HANDLE);
        return false;
    }

    m_finds.erase(found);
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

HANDLE GuestStorageContext::OpenVolumeSearch(DWORD* win32Error)
{
    std::lock_guard<std::mutex> guard(m_handlesLock);
    ULONG_PTR token = 0;
    if (!AllocateHandleLocked(&token))
    {
        SetWin32Error(win32Error, ERROR_TOO_MANY_OPEN_FILES);
        return INVALID_HANDLE_VALUE;
    }
    try { m_volumeSearches.insert(token); }
    catch (const std::bad_alloc&)
    {
        SetWin32Error(win32Error, ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return reinterpret_cast<HANDLE>(token);
}

DWORD GuestStorageContext::VolumeSearchStatus(HANDLE handle) const
{
    std::lock_guard<std::mutex> guard(m_handlesLock);
    return m_volumeSearches.count(reinterpret_cast<ULONG_PTR>(handle))
        ? ERROR_NO_MORE_FILES : ERROR_INVALID_HANDLE;
}

bool GuestStorageContext::CloseVolumeSearch(HANDLE handle)
{
    std::lock_guard<std::mutex> guard(m_handlesLock);
    return m_volumeSearches.erase(reinterpret_cast<ULONG_PTR>(handle)) != 0;
}

bool GuestStorageContext::SetCurrentDirectory(LPCWSTR path, DWORD* win32Error)
{
    GuestPath resolved;
    if (!Resolve(path, &resolved, win32Error))
    {
        return false;
    }

    const DWORD attributes = GetGuestFileAttributes(resolved.canonical.c_str(), win32Error);
    if (attributes == INVALID_FILE_ATTRIBUTES) return false;
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
    {
        SetWin32Error(win32Error, ERROR_DIRECTORY);
        return false;
    }

    std::wstring ignored;
    if (!m_paths.SetCurrentDirectoryPath(resolved, &ignored))
    {
        SetWin32Error(win32Error, ERROR_INVALID_NAME);
        return false;
    }
    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

bool GuestStorageContext::ResetCurrentDirectory(DWORD* win32Error)
{
    GuestPath initial;
    std::wstring ignored;
    if (!m_paths.Resolve(m_initialCurrentDirectory.c_str(), &initial, &ignored) ||
        !m_paths.SetCurrentDirectoryPath(initial, &ignored))
    {
        SetWin32Error(win32Error, ERROR_INVALID_NAME);
        return false;
    }

    SetWin32Error(win32Error, ERROR_SUCCESS);
    return true;
}

std::wstring GuestStorageContext::CurrentDirectory() const
{
    return m_paths.CurrentDirectory();
}

void GuestStorageContext::CloseAll()
{
    std::unordered_map<ULONG_PTR, std::shared_ptr<FileRecord>> files;
    {
        std::lock_guard<std::mutex> guard(m_handlesLock);
        // Detach the table without allocating a second vector during teardown.
        files.swap(m_files); m_fileFlags.clear(); m_finds.clear(); m_volumeSearches.clear();
        for (const auto& entry : files) --entry.second->handleReferences;
    }
    for (const auto& entry : files)
    {
        const auto& record = entry.second;
        ReleaseFileRanges(record);
        bool final = false;
        {
            std::lock_guard<std::mutex> guard(m_handlesLock);
            if (!record->handleReferences && !record->closeScheduled)
            { record->closeScheduled = true; final = true; }
        }
        if (final)
        {
            try { DWORD ignored = ERROR_SUCCESS; CloseDescription(record, &ignored); }
            catch (...) { /* Process teardown cannot throw into the host. */ }
        }
    }
}

GuestStorageContext* Win32Bridge::Bridge::CurrentGuestStorageContext()
{
    return g_currentGuestStorage;
}

GuestStorageScope::GuestStorageScope(GuestStorageContext* context)
    : m_previous(g_currentGuestStorage)
{
    g_currentGuestStorage = context;
}

GuestStorageScope::~GuestStorageScope()
{
    g_currentGuestStorage = m_previous;
}
