#include "pch.h"
#include "Bridge/FileStreams.h"
#include "Bridge/Kernel32Shims.h"
#include "Bridge/GuestModule.h"
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <limits>
#include <cstring>
#include <string>

using namespace Win32Bridge::Bridge;
namespace
{
    struct FileStorage
    {
        std::shared_ptr<GuestStorageContext> context;
        HANDLE file = INVALID_HANDLE_VALUE;
        bool owned = false;
        DWORD access = GENERIC_READ;
        bool shell = false;
        DWORD shellMode = 0;
        std::wstring name;
        std::mutex mutex;
        ~FileStorage() { GuestStorageScope scope(context.get()); if (owned) BridgeCloseHandle(file); }
    };
    HRESULT FileError() { return HRESULT_FROM_WIN32(BridgeGetLastError()); }

    HRESULT StorageFileError(DWORD error)
    {
        switch (error)
        {
        case ERROR_SUCCESS: return E_FAIL;
        case ERROR_FILE_NOT_FOUND: return STG_E_FILENOTFOUND;
        case ERROR_PATH_NOT_FOUND: return STG_E_PATHNOTFOUND;
        case ERROR_ACCESS_DENIED: return STG_E_ACCESSDENIED;
        case ERROR_INVALID_HANDLE: return STG_E_INVALIDHANDLE;
        case ERROR_SHARING_VIOLATION: return STG_E_SHAREVIOLATION;
        case ERROR_LOCK_VIOLATION: return STG_E_LOCKVIOLATION;
        case ERROR_READ_FAULT: return STG_E_READFAULT;
        case ERROR_WRITE_FAULT: return STG_E_WRITEFAULT;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS: return STG_E_FILEALREADYEXISTS;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return STG_E_MEDIUMFULL;
        case ERROR_DIRECTORY:
        case ERROR_DIRECTORY_NOT_SUPPORTED:
        case ERROR_INVALID_NAME: return STG_E_INVALIDNAME;
        default: return HRESULT_FROM_WIN32(error);
        }
    }

    class FileLockBytes final : public ILockBytes
    {
    public:
        FileLockBytes(std::shared_ptr<GuestStorageContext> context, LPCWSTR path, DWORD mode)
            : m_context(std::move(context)), m_path(path), m_mode(mode) {}

        ~FileLockBytes()
        {
            if (m_file == INVALID_HANDLE_VALUE) return;
            DWORD error = ERROR_SUCCESS;
            m_context->CloseFile(m_file, &error);
        }

        HRESULT Open(DWORD share, DWORD disposition)
        {
            const DWORD access = GENERIC_READ | (Writable() ? GENERIC_WRITE : 0);
            const DWORD flags = FILE_ATTRIBUTE_NORMAL |
                ((m_mode & STGM_DELETEONRELEASE) ? FILE_FLAG_DELETE_ON_CLOSE : 0);
            const GuestStorageContext::NativeFileOpen regular{GuestStorageContext::FileObjectType::RegularFile};
            DWORD error = ERROR_SUCCESS;
            return m_context->CreateFile(m_path.c_str(), access, share, disposition, flags, nullptr,
                &m_file, &error, &regular) ? S_OK : StorageFileError(error);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(ILockBytes)) return E_NOINTERFACE;
            *result = static_cast<ILockBytes*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG refs = --m_refs;
            if (!refs) delete this;
            return refs;
        }

        HRESULT STDMETHODCALLTYPE ReadAt(ULARGE_INTEGER offset, void* buffer, ULONG bytes, ULONG* count) override
        {
            return Transfer<false>(offset, static_cast<BYTE*>(buffer), bytes, count);
        }
        HRESULT STDMETHODCALLTYPE WriteAt(ULARGE_INTEGER offset, const void* buffer, ULONG bytes, ULONG* count) override
        {
            return Transfer<true>(offset, static_cast<const BYTE*>(buffer), bytes, count);
        }
        HRESULT STDMETHODCALLTYPE Flush() override
        {
            if (!Writable()) return S_OK;
            DWORD error = ERROR_SUCCESS;
            return m_context->FlushFile(m_file, &error) ? S_OK : StorageFileError(error);
        }
        HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER size) override
        {
            if (!Writable()) return STG_E_ACCESSDENIED;
            if (size.QuadPart > MaxOffset) return STG_E_INVALIDFUNCTION;
            LARGE_INTEGER length{};
            length.QuadPart = static_cast<LONGLONG>(size.QuadPart);
            DWORD error = ERROR_SUCCESS;
            return m_context->SetFileSize(m_file, length, &error) ? S_OK : StorageFileError(error);
        }
        HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override
        {
            return STG_E_INVALIDFUNCTION;
        }
        HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override
        {
            return STG_E_INVALIDFUNCTION;
        }
        HRESULT STDMETHODCALLTYPE Stat(STATSTG* result, DWORD flags) override
        {
            if (!result) return STG_E_INVALIDPOINTER;
            *result = STATSTG{};
            if (flags > STATFLAG_NOOPEN) return STG_E_INVALIDFLAG;
            BY_HANDLE_FILE_INFORMATION info{};
            DWORD error = ERROR_SUCCESS;
            if (!m_context->GetFileInformation(m_file, &info, &error)) return StorageFileError(error);
            if (!(flags & STATFLAG_NONAME))
            {
                const size_t bytes = (m_path.size() + 1) * sizeof(wchar_t);
                result->pwcsName = static_cast<LPWSTR>(::CoTaskMemAlloc(bytes));
                if (!result->pwcsName) return E_OUTOFMEMORY;
                std::memcpy(result->pwcsName, m_path.c_str(), bytes);
            }
            result->type = STGTY_LOCKBYTES;
            result->cbSize.LowPart = info.nFileSizeLow;
            result->cbSize.HighPart = info.nFileSizeHigh;
            result->ctime = info.ftCreationTime;
            result->atime = info.ftLastAccessTime;
            result->mtime = info.ftLastWriteTime;
            result->grfMode = m_mode;
            return S_OK;
        }

    private:
        static constexpr ULONGLONG MaxOffset = (std::numeric_limits<LONGLONG>::max)();
        bool Writable() const { return (m_mode & 3) != STGM_READ; }

        template<bool Writing, typename Buffer>
        HRESULT Transfer(ULARGE_INTEGER offset, Buffer buffer, ULONG bytes, ULONG* count)
        {
            if (count) *count = 0;
            if (bytes && !buffer) return STG_E_INVALIDPOINTER;
            if (Writing && !Writable()) return STG_E_ACCESSDENIED;
            if (offset.QuadPart > MaxOffset || bytes > MaxOffset - offset.QuadPart) return STG_E_INVALIDFUNCTION;
            ULONG transferred = 0;
            while (transferred < bytes)
            {
                const DWORD chunk = (std::min)(bytes - transferred, GuestStorageContext::MaximumTransferSize());
                DWORD actual = 0, error = ERROR_SUCCESS;
                bool ok;
                if constexpr (Writing)
                    ok = m_context->WriteFileAt(m_file, buffer + transferred, chunk, offset.QuadPart + transferred, &actual, &error);
                else
                    ok = m_context->ReadFileAt(m_file, buffer + transferred, chunk, offset.QuadPart + transferred, &actual, &error);
                transferred += actual;
                if (count) *count = transferred;
                if (!ok) return StorageFileError(error);
                if (actual != chunk) return Writing ? STG_E_MEDIUMFULL : S_OK;
            }
            return S_OK;
        }

        std::atomic<ULONG> m_refs{1};
        std::shared_ptr<GuestStorageContext> m_context;
        std::wstring m_path;
        DWORD m_mode;
        HANDLE m_file = INVALID_HANDLE_VALUE;
    };

    class FileStream final : public IStream
    {
    public:
        explicit FileStream(std::shared_ptr<FileStorage> storage, ULONGLONG position = 0)
            : m_storage(std::move(storage)), m_position(position) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(IStream) && iid != __uuidof(ISequentialStream)) return E_NOINTERFACE;
            *result = static_cast<IStream*>(this); AddRef(); return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
        ULONG STDMETHODCALLTYPE Release() override { const ULONG refs = --m_refs; if (!refs) delete this; return refs; }
        HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG bytes, ULONG* count) override
        {
            if (count) *count = 0;
            if (bytes && !buffer) return STG_E_INVALIDPOINTER;
            if (m_storage->shell && (m_storage->shellMode & 0xf) == STGM_WRITE)
                return bytes ? S_FALSE : S_OK;
            GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
            LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(m_position);
            if (!BridgeSetFilePointerEx(m_storage->file, position, nullptr, FILE_BEGIN)) return FileError();
            DWORD read = 0;
            if (!BridgeReadFile(m_storage->file, buffer, bytes, &read, nullptr)) return FileError();
            m_position += read;
            if (count) *count = read;
            return read == bytes ? S_OK : S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Write(const void* buffer, ULONG bytes, ULONG* count) override
        {
            if (m_storage->shell && (m_storage->shellMode & 0xf) == STGM_READ)
                return STG_E_ACCESSDENIED;
            if (count) *count = 0;
            if (bytes && !buffer) return STG_E_INVALIDPOINTER;
            GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
            LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(m_position);
            if (!BridgeSetFilePointerEx(m_storage->file, position, nullptr, FILE_BEGIN)) return FileError();
            DWORD written = 0;
            if (!BridgeWriteFile(m_storage->file, buffer, bytes, &written, nullptr)) return FileError();
            m_position += written;
            if (count) *count = written;
            return written == bytes ? S_OK : STG_E_MEDIUMFULL;
        }
        HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* result) override
        {
            GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
            LONGLONG base = 0;
            if (origin == STREAM_SEEK_CUR) base = static_cast<LONGLONG>(m_position);
            else if (origin == STREAM_SEEK_END)
            {
                LARGE_INTEGER size{};
                if (!BridgeGetFileSizeEx(m_storage->file, &size)) return FileError();
                base = size.QuadPart;
            }
            else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
            if ((move.QuadPart < 0 && move.QuadPart < -base) ||
                (move.QuadPart > 0 && base > (std::numeric_limits<LONGLONG>::max)() - move.QuadPart)) return STG_E_INVALIDFUNCTION;
            m_position = static_cast<ULONGLONG>(base + move.QuadPart);
            if (result) result->QuadPart = m_position;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER size) override
        {
            if (size.QuadPart > static_cast<ULONGLONG>((std::numeric_limits<LONGLONG>::max)())) return STG_E_INVALIDFUNCTION;
            if (m_storage->shell && (m_storage->shellMode & 0xf) == STGM_READ)
                return S_OK;
            GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
            LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(size.QuadPart);
            if (!BridgeSetFilePointerEx(m_storage->file, position, nullptr, FILE_BEGIN) ||
                !BridgeSetEndOfFile(m_storage->file)) return FileError();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE CopyTo(IStream* target, ULARGE_INTEGER requested, ULARGE_INTEGER* read, ULARGE_INTEGER* written) override
        {
            if (read) read->QuadPart = 0;
            if (written) written->QuadPart = 0;
            if (!target) return STG_E_INVALIDPOINTER;
            ULONGLONG limit = 0;
            {
                GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
                LARGE_INTEGER size{};
                if (!BridgeGetFileSizeEx(m_storage->file, &size)) return FileError();
                limit = m_position < static_cast<ULONGLONG>(size.QuadPart) ? size.QuadPart - m_position : 0;
            }
            limit = (std::min)(limit, requested.QuadPart);
            ULONGLONG totalRead = 0, totalWritten = 0;
            HRESULT status = S_OK;
            BYTE buffer[4096];
            while (totalRead < limit)
            {
                ULONG received = 0, sent = 0;
                const ULONG chunk = static_cast<ULONG>((std::min)(limit - totalRead, static_cast<ULONGLONG>(sizeof(buffer))));
                status = Read(buffer, chunk, &received); totalRead += received;
                if (FAILED(status) || !received) break;
                status = target->Write(buffer, received, &sent); totalWritten += sent;
                if (FAILED(status)) break;
                if (sent != received) { status = STG_E_MEDIUMFULL; break; }
            }
            if (read) read->QuadPart = totalRead;
            if (written) written->QuadPart = totalWritten;
            return SUCCEEDED(status) && totalRead < requested.QuadPart ? S_FALSE : status;
        }
        HRESULT STDMETHODCALLTYPE Commit(DWORD) override
        {
            if (m_storage->shell && (m_storage->shellMode & 0xf) == STGM_READ) return S_OK;
            GuestStorageScope scope(m_storage->context.get());
            return BridgeFlushFileBuffers(m_storage->file) ? S_OK : FileError();
        }
        HRESULT STDMETHODCALLTYPE Revert() override { return m_storage->shell ? E_NOTIMPL : STG_E_INVALIDFUNCTION; }
        HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER offset, ULARGE_INTEGER size, DWORD type) override
        {
            if (!m_storage->shell || (type & ~(LOCK_EXCLUSIVE | LOCK_WRITE))) return STG_E_INVALIDFUNCTION;
            GuestStorageScope scope(m_storage->context.get());
            DWORD error = ERROR_SUCCESS;
            if (m_storage->context->LockFileRange(m_storage->file, offset.QuadPart, size.QuadPart,
                (type & LOCK_EXCLUSIVE) != 0, true, &error)) return S_OK;
            return error == ERROR_LOCK_VIOLATION ? STG_E_LOCKVIOLATION : HRESULT_FROM_WIN32(error);
        }
        HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER offset, ULARGE_INTEGER size, DWORD type) override
        {
            if (!m_storage->shell || (type & ~(LOCK_EXCLUSIVE | LOCK_WRITE))) return STG_E_INVALIDFUNCTION;
            GuestStorageScope scope(m_storage->context.get());
            DWORD error = ERROR_SUCCESS;
            if (m_storage->context->UnlockFileRange(m_storage->file, offset.QuadPart, size.QuadPart, &error))
                return S_OK;
            return error == ERROR_NOT_LOCKED ? STG_E_LOCKVIOLATION : HRESULT_FROM_WIN32(error);
        }
        HRESULT STDMETHODCALLTYPE Stat(STATSTG* result, DWORD flags) override
        {
            if (!result) return STG_E_INVALIDPOINTER;
            *result = STATSTG{};
            if (!m_storage->shell && flags > STATFLAG_NOOPEN) return STG_E_INVALIDFLAG;
            GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
            if (m_storage->shell)
            {
                BY_HANDLE_FILE_INFORMATION data{};
                if (!BridgeGetFileInformationByHandle(m_storage->file, &data)) return FileError();
                if (!(flags & STATFLAG_NONAME))
                {
                    const size_t bytes = (m_storage->name.size() + 1) * sizeof(wchar_t);
                    result->pwcsName = static_cast<LPWSTR>(::CoTaskMemAlloc(bytes));
                    if (!result->pwcsName) return E_OUTOFMEMORY;
                    std::memcpy(result->pwcsName, m_storage->name.c_str(), bytes);
                }
                result->type = STGTY_STREAM;
                result->cbSize.LowPart = data.nFileSizeLow;
                result->cbSize.HighPart = data.nFileSizeHigh;
                result->ctime = data.ftCreationTime;
                result->atime = data.ftLastAccessTime;
                result->mtime = data.ftLastWriteTime;
                result->grfMode = m_storage->shellMode;
                return S_OK;
            }
            LARGE_INTEGER size{};
            if (!BridgeGetFileSizeEx(m_storage->file, &size)) return FileError();
            result->type = STGTY_STREAM; result->cbSize.QuadPart = size.QuadPart;
            result->grfMode = (m_storage->access & GENERIC_WRITE) ?
                ((m_storage->access & GENERIC_READ) ? STGM_READWRITE : STGM_WRITE) : STGM_READ;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Clone(IStream** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (m_storage->shell) return E_NOTIMPL;
            GuestStorageScope scope(m_storage->context.get());
            std::lock_guard<std::mutex> lock(m_storage->mutex);
            *result = new (std::nothrow) FileStream(m_storage, m_position);
            return *result ? S_OK : E_OUTOFMEMORY;
        }
    private:
        std::atomic<ULONG> m_refs{1};
        std::shared_ptr<FileStorage> m_storage;
        ULONGLONG m_position;
    };
    HRESULT MakeFileStream(HANDLE file, bool owned, DWORD access, IStream** result, const std::shared_ptr<GuestStorageContext>& context)
    {
        if (!result) { if (owned) BridgeCloseHandle(file); return E_POINTER; }
        *result = nullptr;
        std::shared_ptr<FileStorage> storage;
        try { storage = std::make_shared<FileStorage>(); }
        catch (const std::bad_alloc&) { if (owned) BridgeCloseHandle(file); return E_OUTOFMEMORY; }
        storage->context = context; storage->file = file; storage->owned = owned; storage->access = access;
        *result = new (std::nothrow) FileStream(std::move(storage));
        return *result ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT WINAPI BridgeSHCreateStreamOnFileEx(LPCWSTR path, DWORD mode, DWORD attributes,
        BOOL create, IStream* sourceTemplate, IStream** result) try
    {
        if (!result) return E_INVALIDARG;
        *result = nullptr;
        if (!path || sourceTemplate || (mode & STGM_TRANSACTED)) return E_INVALIDARG;
        if (!*path) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        DWORD access = 0;
        switch (mode & 0xf)
        {
        case STGM_READ: access = GENERIC_READ; break;
        case STGM_WRITE: access = GENERIC_WRITE; break;
        case STGM_READWRITE: access = GENERIC_READ | GENERIC_WRITE; break;
        default: return E_INVALIDARG;
        }
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        switch (mode & 0x70)
        {
        case STGM_SHARE_EXCLUSIVE: share = 0; break;
        case STGM_SHARE_DENY_WRITE: share = FILE_SHARE_READ; break;
        case STGM_SHARE_DENY_READ: share = FILE_SHARE_WRITE; break;
        }
        const DWORD disposition = (mode & STGM_CREATE) ? CREATE_ALWAYS : (create ? CREATE_NEW : OPEN_EXISTING);
        const auto loader = CurrentGuestModuleLoader();
        const auto context = loader ? loader->StorageContext() : nullptr;
        if (!context) return E_UNEXPECTED;
        auto data = std::make_shared<FileStorage>();
        data->context = context;
        data->access = access;
        data->shell = true;
        data->shellMode = mode;
        data->name = path;
        auto stream = std::make_unique<FileStream>(data);
        if (disposition == CREATE_ALWAYS) access |= GENERIC_WRITE;
        const GuestStorageContext::NativeFileOpen regular{GuestStorageContext::FileObjectType::RegularFile};
        DWORD error = ERROR_SUCCESS;
        // The Shell stream operations are synchronous.
        if (!context->CreateFile(path, access, share, disposition, attributes & ~FILE_FLAG_OVERLAPPED,
            nullptr, &data->file, &error, &regular))
            return HRESULT_FROM_WIN32(error);
        data->owned = true;
        *result = stream.release();
        return S_OK;
    }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

    HRESULT WINAPI BridgeSHCreateStreamOnFileW(LPCWSTR path, DWORD mode, IStream** result)
    {
        if (!result) return E_INVALIDARG;
        *result = nullptr;
        if (mode & (STGM_CONVERT | STGM_DELETEONRELEASE | STGM_TRANSACTED)) return E_INVALIDARG;
        return BridgeSHCreateStreamOnFileEx(path, mode, 0, FALSE, nullptr, result);
    }

    HRESULT WINAPI BridgeSHCreateStreamOnFileA(LPCSTR path, DWORD mode, IStream** result) try
    {
        if (!result) return E_INVALIDARG;
        *result = nullptr;
        if (!path) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        const int characters = BridgeMultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
        if (!characters) return FileError();
        std::wstring wide(static_cast<size_t>(characters), L'\0');
        if (!BridgeMultiByteToWideChar(CP_ACP, 0, path, -1, wide.data(), characters)) return FileError();
        return BridgeSHCreateStreamOnFileW(wide.c_str(), mode, result);
    }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
HRESULT Win32Bridge::Bridge::OpenGuestFileStream(LPCWSTR path, DWORD access, IStream** result, const std::shared_ptr<GuestStorageContext>& storage)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    auto context = storage ? storage : (CurrentGuestModuleLoader() ? CurrentGuestModuleLoader()->StorageContext() : nullptr);
    if (!context) return E_UNEXPECTED;
    GuestStorageScope scope(context.get());
    if (!path || !*path || !access || (access & ~(GENERIC_READ | GENERIC_WRITE))) return E_INVALIDARG;
    HANDLE file = BridgeCreateFileW(path, access, FILE_SHARE_READ, nullptr,
        (access & GENERIC_WRITE) ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return FileError();
    return MakeFileStream(file, true, access, result, context);
}
HRESULT Win32Bridge::Bridge::BorrowGuestFileStream(HANDLE file, IStream** result, const std::shared_ptr<GuestStorageContext>& storage)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    auto context = storage ? storage : (CurrentGuestModuleLoader() ? CurrentGuestModuleLoader()->StorageContext() : nullptr);
    if (!context) return E_UNEXPECTED;
    GuestStorageScope scope(context.get());
    LARGE_INTEGER size{};
    if (!BridgeGetFileSizeEx(file, &size)) return FileError();
    return MakeFileStream(file, false, GENERIC_READ, result, context);
}

HRESULT Win32Bridge::Bridge::OpenGuestFileLockBytes(LPCWSTR path, DWORD mode, DWORD share,
    DWORD disposition, ILockBytes** result) try
{
    if (!result) return STG_E_INVALIDPOINTER;
    *result = nullptr;
    if (!path || !*path) return STG_E_INVALIDNAME;
    const auto loader = CurrentGuestModuleLoader();
    auto context = loader ? loader->StorageContext() : nullptr;
    if (!context) return E_UNEXPECTED;
    auto bytes = std::make_unique<FileLockBytes>(std::move(context), path, mode);
    const HRESULT opened = bytes->Open(share, disposition);
    if (FAILED(opened)) return opened;
    *result = bytes.release();
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

ImportResolution Win32Bridge::Bridge::ResolveFileStreamImport(const ImportedSymbol& symbol)
{
    auto result = CompatibilityCatalog::Resolve(symbol);
    if (symbol.importedByOrdinal || (_wcsicmp(symbol.library.c_str(), L"shcore.dll") != 0 &&
        _wcsicmp(symbol.library.c_str(), L"shlwapi.dll") != 0)) return result;
    if (symbol.name == L"SHCreateStreamOnFileEx") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHCreateStreamOnFileEx);
    else if (symbol.name == L"SHCreateStreamOnFileW") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHCreateStreamOnFileW);
    else if (symbol.name == L"SHCreateStreamOnFileA") result.targetAddress = reinterpret_cast<ULONGLONG>(&BridgeSHCreateStreamOnFileA);
    if (result.targetAddress)
    {
        result.disposition = ImportDisposition::NeedsBridge;
        result.note = L"Shell stream backed by the guest filesystem.";
    }
    return result;
}
