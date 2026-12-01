namespace Win32Bridge { namespace Bridge {
HANDLE WINAPI BridgeCreateEventExW(LPSECURITY_ATTRIBUTES security, LPCWSTR name, DWORD flags, DWORD access)
{
    DWORD error = ERROR_SUCCESS, inheritance = 0;
    if (flags & ~(CREATE_EVENT_MANUAL_RESET | CREATE_EVENT_INITIAL_SET))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    if (!ReadHandleSecurityAttributes(security, &inheritance, &error))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    const HANDLE handle = kernel->CreateEvent((flags & CREATE_EVENT_MANUAL_RESET) != 0,
        (flags & CREATE_EVENT_INITIAL_SET) != 0, name, &error, inheritance != 0, access);
    SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI BridgeCreateMutexExW(LPSECURITY_ATTRIBUTES security, LPCWSTR name, DWORD flags, DWORD access)
{
    // CREATE_MUTEX_INITIAL_OWNER can be absent from the UWP SDK partition.
    constexpr DWORD InitialOwner = 1;
    DWORD error = ERROR_SUCCESS, inheritance = 0;
    if (flags & ~InitialOwner)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    if (!ReadHandleSecurityAttributes(security, &inheritance, &error))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    const HANDLE handle = kernel->CreateMutex((flags & InitialOwner) != 0, name, &error, inheritance != 0, access);
    SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI BridgeCreateSemaphoreExW(LPSECURITY_ATTRIBUTES security, LONG initial, LONG maximum,
    LPCWSTR name, DWORD flags, DWORD access)
{
    DWORD error = ERROR_SUCCESS, inheritance = 0;
    if (flags)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    if (!ReadHandleSecurityAttributes(security, &inheritance, &error))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    const HANDLE handle = kernel->CreateSemaphore(initial, maximum, name, &error, inheritance != 0, access);
    SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI BridgeOpenMutexW(DWORD access, BOOL inherit, LPCWSTR name)
{
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HANDLE handle = kernel->OpenMutex(access, inherit, name, &error);
    SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI BridgeOpenSemaphoreW(DWORD access, BOOL inherit, LPCWSTR name)
{
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HANDLE handle = kernel->OpenSemaphore(access, inherit, name, &error);
    SetGuestLastError(error);
    return handle;
}

template<class Call>
HANDLE WithAnsiSynchronizationName(LPCSTR name, const Call& call)
{
    if (!name) return call(nullptr);
    try
    {
        const int length = BridgeMultiByteToWideChar(CP_ACP, 0, name, -1, nullptr, 0);
        if (!length) return nullptr;
        std::wstring wide(static_cast<size_t>(length), L'\0');
        if (BridgeMultiByteToWideChar(CP_ACP, 0, name, -1, &wide[0], length) != length) return nullptr;
        return call(wide.c_str());
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

HANDLE WINAPI BridgeCreateEventA(LPSECURITY_ATTRIBUTES security, BOOL manual, BOOL initial, LPCSTR name)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateEventW(security, manual, initial, wide); }); }
HANDLE WINAPI BridgeCreateEventExA(LPSECURITY_ATTRIBUTES security, LPCSTR name, DWORD flags, DWORD access)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateEventExW(security, wide, flags, access); }); }
HANDLE WINAPI BridgeOpenEventA(DWORD access, BOOL inherit, LPCSTR name)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeOpenEventW(access, inherit, wide); }); }
HANDLE WINAPI BridgeCreateMutexA(LPSECURITY_ATTRIBUTES security, BOOL initial, LPCSTR name)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateMutexW(security, initial, wide); }); }
HANDLE WINAPI BridgeCreateMutexExA(LPSECURITY_ATTRIBUTES security, LPCSTR name, DWORD flags, DWORD access)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateMutexExW(security, wide, flags, access); }); }
HANDLE WINAPI BridgeOpenMutexA(DWORD access, BOOL inherit, LPCSTR name)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeOpenMutexW(access, inherit, wide); }); }
HANDLE WINAPI BridgeCreateSemaphoreA(LPSECURITY_ATTRIBUTES security, LONG initial, LONG maximum, LPCSTR name)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateSemaphoreW(security, initial, maximum, wide); }); }
HANDLE WINAPI BridgeCreateSemaphoreExA(LPSECURITY_ATTRIBUTES security, LONG initial, LONG maximum,
    LPCSTR name, DWORD flags, DWORD access)
{
    return WithAnsiSynchronizationName(name, [&](LPCWSTR wide)
    { return BridgeCreateSemaphoreExW(security, initial, maximum, wide, flags, access); });
}
HANDLE WINAPI BridgeOpenSemaphoreA(DWORD access, BOOL inherit, LPCSTR name)
{ return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeOpenSemaphoreW(access, inherit, wide); }); }

namespace
{
    constexpr DWORD GuestTimerManualReset = 0x1;
    constexpr DWORD GuestTimerHighResolution = 0x2;

    BOOL SetGuestWaitableTimer(HANDLE handle, const LARGE_INTEGER* dueTime, LONG period,
        GuestKernelContext::WaitableTimerApc::Procedure callback, void* parameter, ULONG tolerableDelay,
        bool resume)
    {
        const auto kernel = CurrentKernelOrFail();
        if (!kernel) return FALSE;
        if (!dueTime)
        {
            SetGuestLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        LARGE_INTEGER due{};
        if (!CopyConsoleBytes(&due, dueTime, sizeof(due)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        DWORD error = ERROR_SUCCESS;
        const bool armed = ArmGuestWaitableTimer(*kernel, handle, due.QuadPart, period, callback,
            parameter, tolerableDelay, error);
        if (error == ERROR_INVALID_FUNCTION) error = ERROR_INVALID_HANDLE;
        // The guest can schedule a timer but cannot resume the host from sleep.
        SetGuestLastError(armed && resume ? ERROR_NOT_SUPPORTED : error);
        return armed ? TRUE : FALSE;
    }
}

HANDLE WINAPI BridgeCreateWaitableTimerExW(LPSECURITY_ATTRIBUTES security, LPCWSTR name, DWORD flags, DWORD access)
{
    if (flags & ~(GuestTimerManualReset | GuestTimerHighResolution))
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    DWORD error = ERROR_SUCCESS, inheritance = 0;
    if (!ReadHandleSecurityAttributes(security, &inheritance, &error))
    {
        SetGuestLastError(error);
        return nullptr;
    }
    const HANDLE handle = kernel->CreateTimerObject((flags & GuestTimerManualReset) != 0, name, &error,
        inheritance != 0, access);
    SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI BridgeCreateWaitableTimerW(LPSECURITY_ATTRIBUTES security, BOOL manual, LPCWSTR name)
{
    return BridgeCreateWaitableTimerExW(security, name, manual ? GuestTimerManualReset : 0, GENERIC_ALL);
}

HANDLE WINAPI BridgeOpenWaitableTimerW(DWORD access, BOOL inherit, LPCWSTR name)
{
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return nullptr;
    DWORD error = ERROR_SUCCESS;
    const HANDLE handle = kernel->OpenTimerObject(access, inherit, name, &error);
    if (!handle) SetGuestLastError(error);
    return handle;
}

HANDLE WINAPI BridgeCreateWaitableTimerA(LPSECURITY_ATTRIBUTES security, BOOL manual, LPCSTR name)
{
    return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateWaitableTimerW(security, manual, wide); });
}

HANDLE WINAPI BridgeCreateWaitableTimerExA(LPSECURITY_ATTRIBUTES security, LPCSTR name, DWORD flags, DWORD access)
{
    return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeCreateWaitableTimerExW(security, wide, flags, access); });
}

HANDLE WINAPI BridgeOpenWaitableTimerA(DWORD access, BOOL inherit, LPCSTR name)
{
    return WithAnsiSynchronizationName(name, [&](LPCWSTR wide) { return BridgeOpenWaitableTimerW(access, inherit, wide); });
}

BOOL WINAPI BridgeSetWaitableTimer(HANDLE handle, const LARGE_INTEGER* dueTime, LONG period,
    GuestKernelContext::WaitableTimerApc::Procedure callback, void* parameter, BOOL resume)
{
    return SetGuestWaitableTimer(handle, dueTime, period, callback, parameter, 0, resume != FALSE);
}

BOOL WINAPI BridgeSetWaitableTimerEx(HANDLE handle, const LARGE_INTEGER* dueTime, LONG period,
    GuestKernelContext::WaitableTimerApc::Procedure callback, void* parameter, PREASON_CONTEXT, ULONG tolerableDelay)
{
    return SetGuestWaitableTimer(handle, dueTime, period, callback, parameter, tolerableDelay, false);
}

BOOL WINAPI BridgeCancelWaitableTimer(HANDLE handle)
{
    const auto kernel = CurrentKernelOrFail();
    if (!kernel) return FALSE;
    DWORD error = ERROR_SUCCESS;
    if (kernel->CancelTimerObject(handle, &error)) return TRUE;
    SetGuestLastError(error == ERROR_INVALID_FUNCTION ? ERROR_INVALID_HANDLE : error);
    return FALSE;
}

DWORD WINAPI BridgeGetModuleFileNameA(HMODULE module,LPSTR output,DWORD length){
    if(!output||!length){SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);return 0;}
    std::vector<wchar_t> wide(32768);DWORD size=BridgeGetModuleFileNameW(module,wide.data(),static_cast<DWORD>(wide.size()));if(!size)return 0;
    int required=BridgeWideCharToMultiByte(CP_ACP,0,wide.data(),static_cast<int>(size),nullptr,0,nullptr,nullptr);if(required<=0)return 0;
    std::vector<char> bytes(required);if(!BridgeWideCharToMultiByte(CP_ACP,0,wide.data(),size,bytes.data(),required,nullptr,nullptr))return 0;
    DWORD copied=(std::min)(length-1,static_cast<DWORD>(required));if(!CopyConsoleBytes(output,bytes.data(),copied)||!CopyConsoleBytes(output+copied,"",1)){SetGuestLastError(ERROR_NOACCESS);return 0;}
    SetGuestLastError(static_cast<DWORD>(required)>=length?ERROR_INSUFFICIENT_BUFFER:0);return static_cast<DWORD>(required)>=length?length:copied;
}
LCID WINAPI BridgeGetThreadLocale(){return ::GetThreadLocale();}
BOOL WINAPI BridgeSetThreadLocale(LCID locale){BOOL ok=::SetThreadLocale(locale);SetGuestLastError(ok? 0 : ::GetLastError());return ok;}
void WINAPI BridgeGetSystemTime(LPSYSTEMTIME time){if(time)::GetSystemTime(time);}
BOOL WINAPI BridgeSystemTimeToFileTime(const SYSTEMTIME* time,LPFILETIME file){if(!time||!file){SetGuestLastError(ERROR_INVALID_PARAMETER);return FALSE;}BOOL ok=::SystemTimeToFileTime(time,file);SetGuestLastError(ok? 0 : ::GetLastError());return ok;}
BOOL WINAPI BridgeSetLocalTime(const SYSTEMTIME*){SetGuestLastError(ERROR_PRIVILEGE_NOT_HELD);return FALSE;} // The guest cannot change the host clock.
void WINAPI BridgeDebugBreak(){BridgeRaiseException(EXCEPTION_BREAKPOINT,0,0,nullptr);}
SIZE_T WINAPI BridgeVirtualQuery(LPCVOID address,PMEMORY_BASIC_INFORMATION result,SIZE_T length){SIZE_T size=::VirtualQuery(address,result,length);SetGuestLastError(size? 0 : ::GetLastError());return size;}
BOOL WINAPI BridgeReadProcessMemory(HANDLE process,LPCVOID source,LPVOID target,SIZE_T count,SIZE_T* copied){
    if(copied)*copied=0;if(process!=BridgeGetCurrentProcess()){SetGuestLastError(ERROR_INVALID_HANDLE);return FALSE;}
    SYSTEM_INFO info{};BridgeGetSystemInfo(&info);const SIZE_T pageSize=info.dwPageSize;
    if(!pageSize){SetGuestLastError(ERROR_INVALID_PARAMETER);return FALSE;}
    const SIZE_T sourceBase=reinterpret_cast<SIZE_T>(source),targetBase=reinterpret_cast<SIZE_T>(target);
    if(count&&((count-1)>(std::numeric_limits<SIZE_T>::max)()-sourceBase||(count-1)>(std::numeric_limits<SIZE_T>::max)()-targetBase)){SetGuestLastError(ERROR_PARTIAL_COPY);return FALSE;}
    SIZE_T done=0;while(done<count){const SIZE_T address=sourceBase+done,destination=targetBase+done;
        const SIZE_T chunk=(std::min)((std::min)(count-done,pageSize-address%pageSize),pageSize-destination%pageSize);
        if(!CopyConsoleBytes(reinterpret_cast<void*>(destination),reinterpret_cast<const void*>(address),chunk)){if(copied)*copied=done;SetGuestLastError(ERROR_PARTIAL_COPY);return FALSE;}done+=chunk;}
    if(copied)*copied=done;SetGuestLastError(0);return TRUE;
}
BOOL WINAPI BridgeGetVolumePathNameW(LPCWSTR path,LPWSTR output,DWORD length){
    auto storage=CurrentGuestStorageContext();std::wstring resolved;DWORD error=0;
    if(!output||length<4){SetGuestLastError(ERROR_FILENAME_EXCED_RANGE);return FALSE;}
    if(!storage||!storage->CanonicalPath(path,&resolved,&error)){SetGuestLastError(storage?error:ERROR_INVALID_HANDLE);return FALSE;}
    std::wstring root=resolved.substr(0,3);if(!CopyConsoleBytes(output,root.c_str(),4*sizeof(wchar_t))){SetGuestLastError(ERROR_NOACCESS);return FALSE;}SetGuestLastError(0);return TRUE;
}
BOOL WINAPI BridgeGetVolumePathNameA(LPCSTR path, LPSTR output, DWORD length)
{
    std::wstring widePath;
    if (!DecodeGuestAnsiPath(path, widePath)) return FALSE;
    wchar_t root[4]{};
    if (!BridgeGetVolumePathNameW(path ? widePath.c_str() : nullptr, root, ARRAYSIZE(root))) return FALSE;
    if (!output || length < ARRAYSIZE(root))
    { SetGuestLastError(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    const char ansiRoot[]{static_cast<char>(root[0]), ':', '\\', '\0'};
    if (CopyConsoleBytes(output, ansiRoot, sizeof(ansiRoot))) return TRUE;
    SetGuestLastError(ERROR_NOACCESS);
    return FALSE;
}

namespace
{
    template<typename Char>
    bool CopyGuestVolumeName(Char* output, DWORD capacity)
    {
        constexpr size_t count = ARRAYSIZE(GuestVolumeGuidPath);
        if (!output || capacity < count)
        {
            SetGuestLastError(output ? ERROR_FILENAME_EXCED_RANGE : ERROR_INVALID_PARAMETER);
            return false;
        }
        Char volume[count]{};
        for (size_t index = 0; index < count; ++index)
            volume[index] = static_cast<Char>(GuestVolumeGuidPath[index]);
        if (CopyConsoleBytes(output, volume, sizeof(volume))) return true;
        SetGuestLastError(ERROR_NOACCESS);
        return false;
    }

    template<typename Char>
    HANDLE OpenGuestVolumeSearch(Char* output, DWORD capacity)
    {
        const auto storage = CurrentStorageOrFail();
        if (!storage || !CopyGuestVolumeName(output, capacity)) return INVALID_HANDLE_VALUE;
        DWORD error = ERROR_SUCCESS;
        const HANDLE handle = storage->OpenVolumeSearch(&error);
        if (handle == INVALID_HANDLE_VALUE) SetGuestLastError(error);
        return handle;
    }

    template<typename Char>
    BOOL CopyGuestVolumeMountPaths(LPCWSTR volume, Char* paths, DWORD capacity, DWORD* required)
    {
        if (!volume || !required || _wcsicmp(volume, GuestVolumeGuidPath) != 0)
        {
            SetGuestLastError(volume && required && _wcsnicmp(volume, L"\\\\?\\Volume{", 11) == 0
                ? ERROR_FILE_NOT_FOUND : ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        constexpr Char roots[] = {'C', ':', '\\', 0, 0};
        constexpr DWORD count = ARRAYSIZE(roots);
        if (!CopyConsoleBytes(required, &count, sizeof(count)))
        {
            SetGuestLastError(ERROR_NOACCESS);
            return FALSE;
        }
        if (capacity < count)
        {
            SetGuestLastError(ERROR_MORE_DATA);
            return FALSE;
        }
        if (paths && CopyConsoleBytes(paths, roots, sizeof(roots))) return TRUE;
        SetGuestLastError(paths ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
}

HANDLE WINAPI BridgeFindFirstVolumeW(LPWSTR output, DWORD capacity)
{
    return OpenGuestVolumeSearch(output, capacity);
}

HANDLE WINAPI BridgeFindFirstVolumeA(LPSTR output, DWORD capacity)
{
    return OpenGuestVolumeSearch(output, capacity);
}

BOOL WINAPI BridgeFindNextVolumeW(HANDLE handle, LPWSTR, DWORD)
{
    const auto storage = CurrentGuestStorageContext();
    SetGuestLastError(storage ? storage->VolumeSearchStatus(handle) : ERROR_INVALID_HANDLE);
    return FALSE;
}

BOOL WINAPI BridgeFindNextVolumeA(HANDLE handle, LPSTR, DWORD)
{
    return BridgeFindNextVolumeW(handle, nullptr, 0);
}

BOOL WINAPI BridgeFindVolumeClose(HANDLE handle)
{
    const auto storage = CurrentGuestStorageContext();
    if (storage && storage->CloseVolumeSearch(handle)) return TRUE;
    SetGuestLastError(ERROR_INVALID_HANDLE);
    return FALSE;
}

BOOL WINAPI BridgeGetVolumeNameForVolumeMountPointW(LPCWSTR root, LPWSTR output, DWORD capacity)
{
    if (!root || !*root || root[wcslen(root) - 1] != L'\\' || !IsVirtualDriveRoot(root))
    {
        SetGuestLastError(ERROR_PATH_NOT_FOUND);
        return FALSE;
    }
    return CopyGuestVolumeName(output, capacity);
}

BOOL WINAPI BridgeGetVolumeNameForVolumeMountPointA(LPCSTR root, LPSTR output, DWORD capacity)
{
    std::wstring wide;
    if (!DecodeGuestAnsiPath(root, wide)) return FALSE;
    wchar_t name[ARRAYSIZE(GuestVolumeGuidPath)]{};
    return BridgeGetVolumeNameForVolumeMountPointW(root ? wide.c_str() : nullptr, name, ARRAYSIZE(name)) &&
        CopyGuestVolumeName(output, capacity);
}

BOOL WINAPI BridgeGetVolumePathNamesForVolumeNameW(LPCWSTR volume, LPWSTR paths, DWORD count, DWORD* required)
{
    return CopyGuestVolumeMountPaths(volume, paths, count, required);
}

BOOL WINAPI BridgeGetVolumePathNamesForVolumeNameA(LPCSTR volume, LPSTR paths, DWORD count, DWORD* required)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(volume, wide) &&
        CopyGuestVolumeMountPaths(volume ? wide.c_str() : nullptr, paths, count, required);
}

HANDLE WINAPI BridgeFindFirstChangeNotificationA(LPCSTR path, BOOL watchSubtree, DWORD filter)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(path, wide)
        ? BridgeFindFirstChangeNotificationW(path ? wide.c_str() : nullptr, watchSubtree, filter)
        : INVALID_HANDLE_VALUE;
}

BOOL WINAPI BridgeGetVolumeInformationByHandleW(HANDLE file, LPWSTR name, DWORD nameSize,
    LPDWORD serial, LPDWORD maxComponent, LPDWORD flags, LPWSTR fileSystem, DWORD fileSystemSize)
{
    const auto storage = CurrentGuestStorageContext();
    DWORD access = 0, error = ERROR_INVALID_HANDLE;
    if (!storage || !storage->GetFileGrantedAccess(file, &access, &error))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    return BridgeGetVolumeInformationW(nullptr, name, nameSize, serial, maxComponent, flags,
        fileSystem, fileSystemSize);
}

HANDLE WINAPI BridgeReOpenFile(HANDLE original, DWORD access, DWORD sharing, DWORD flags)
{
    const auto storage = CurrentGuestStorageContext();
    DWORD error = ERROR_INVALID_HANDLE;
    HANDLE file = INVALID_HANDLE_VALUE;
    try
    {
        if (storage && storage->ReopenFile(original, access, sharing, flags, &file, &error)) return file;
    }
    catch (const std::bad_alloc&)
    {
        error = ERROR_NOT_ENOUGH_MEMORY;
    }
    SetGuestLastError(error);
    return INVALID_HANDLE_VALUE;
}

BOOL WINAPI BridgeNeedCurrentDirectoryForExePathW(LPCWSTR name)
{
    if (!name) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const auto loader = CurrentGuestModuleLoader();
    try { return !loader || loader->NeedsCurrentDirectoryForExecutable(name); }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
}

BOOL WINAPI BridgeNeedCurrentDirectoryForExePathA(LPCSTR name)
{
    std::wstring wide;
    return DecodeGuestAnsiPath(name, wide) && BridgeNeedCurrentDirectoryForExePathW(name ? wide.c_str() : nullptr);
}
BOOL WINAPI BridgeSetEnvironmentStringsW(LPWCH block)
{
    const auto environment = NativeProcessEnvironment();
    if (!block || !environment)
    {
        SetGuestLastError(block ? ERROR_INVALID_FUNCTION : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try
    {
        const LONG status = CaptureEnvironmentBlock(block, 32767, *environment);
        SetGuestLastError(GuestRtlNtStatusToDosError(status));
        return status == 0;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
}
BOOL WINAPI BridgeSetSearchPathMode(DWORD flags)
{
    const auto loader = CurrentGuestModuleLoader();
    DWORD error = ERROR_INVALID_FUNCTION;
    if (loader && loader->SetSearchPathMode(flags, &error)) return TRUE;
    SetGuestLastError(error);
    return FALSE;
}

bool FindGuestSearchPath(LPCWSTR search, LPCWSTR file, LPCWSTR extension, std::wstring& full, size_t& part)
{
    if (!file || !*file) { SetGuestLastError(ERROR_INVALID_PARAMETER); return false; }
    const auto storage = CurrentGuestStorageContext();
    if (!storage) { SetGuestLastError(ERROR_INVALID_HANDLE); return false; }
    const auto loader = CurrentGuestModuleLoader();
    std::wstring name(file);
    const auto last = name.find_last_not_of(L' ');
    if (last == std::wstring::npos) { SetGuestLastError(ERROR_INVALID_PARAMETER); return false; }
    name.resize(last + 1);
    const auto tryCandidate = [&](const std::wstring& candidate)
    {
        if (!BuildGuestFullPath(candidate.c_str(), full, part)) return false;
        DWORD error = ERROR_SUCCESS;
        const auto attributes = storage->GetGuestFileAttributes(full.c_str(), &error);
        return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    };
    const bool explicitFile = ClassifyDosPath(name) != GuestDosPathType::Relative ||
        name.compare(0, 2, L".\\") == 0 || name.compare(0, 2, L"./") == 0 ||
        name.compare(0, 3, L"..\\") == 0 || name.compare(0, 3, L"../") == 0;
    if (explicitFile && tryCandidate(name)) return true;

    const size_t leaf = name.find_last_of(L"\\/");
    const bool append = extension && *extension &&
        name.find(L'.', leaf == std::wstring::npos ? 0 : leaf + 1) == std::wstring::npos;
    if (append) name += extension;
    if (explicitFile)
    {
        if (append && tryCandidate(name)) return true;
    }
    else
    {
        std::vector<std::wstring> directories;
        if (search)
        {
            const std::wstring_view paths(search);
            size_t offset = 0;
            do
            {
                const auto separator = paths.find(L';', offset);
                directories.emplace_back(paths.substr(offset, separator - offset));
                if (separator == std::wstring_view::npos) break;
                offset = separator + 1;
            } while (offset <= paths.size());
        }
        else
        {
            if (name.find_first_of(L"\\/") == std::wstring::npos &&
                ResolveGuestActivationContextModule(name.c_str(), &full))
            {
                const auto separator = full.find_last_of(L"\\/");
                part = separator == std::wstring::npos ? 0 : separator + 1;
                return true;
            }
            const auto& module = storage->ModulePath();
            const auto separator = module.find_last_of(L"\\/");
            if (separator != std::wstring::npos) directories.push_back(module.substr(0, separator + 1));
            const bool safe = loader && loader->UsesSafeSearchPath();
            const auto current = storage->CurrentDirectory();
            if (!safe) directories.push_back(current);
            directories.insert(directories.end(), {GuestSystemDirectory, L"C:\\Windows\\System", GuestWindowsDirectory});
            if (safe) directories.push_back(current);
            if (loader)
            {
                const auto path = loader->Environment().SearchDirectories();
                directories.insert(directories.end(), path.begin(), path.end());
            }
        }
        for (auto& directory : directories)
        {
            if (directory.size() > 1 && directory.front() == L'"' && directory.back() == L'"')
                directory = directory.substr(1, directory.size() - 2);
            if (!directory.empty() && !IsDosSeparator(directory.back()) && directory.back() != L':')
                directory += L'\\';
            if (tryCandidate(directory + name)) return true;
        }
    }
    SetGuestLastError(ERROR_FILE_NOT_FOUND);
    return false;
}

DWORD WINAPI BridgeSearchPathW(LPCWSTR search, LPCWSTR file, LPCWSTR extension, DWORD capacity,
    LPWSTR output, LPWSTR* filePart)
{
    if (filePart) *filePart = nullptr;
    if (capacity && !output) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
    try
    {
        std::wstring full;
        size_t part = std::wstring::npos;
        if (!FindGuestSearchPath(search, file, extension, full, part)) return 0;
        const auto required = static_cast<DWORD>(full.size() + 1);
        if (capacity < required) return required;
        memcpy(output, full.c_str(), required * sizeof(wchar_t));
        if (filePart && part != std::wstring::npos) *filePart = output + part;
        SetGuestLastError(ERROR_SUCCESS);
        return required - 1;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
}

DWORD WINAPI BridgeSearchPathA(LPCSTR search, LPCSTR file, LPCSTR extension, DWORD capacity,
    LPSTR output, LPSTR* filePart)
{
    if (filePart) *filePart = nullptr;
    if (capacity && !output) { SetGuestLastError(ERROR_INVALID_PARAMETER); return 0; }
    try
    {
        std::wstring directories, name, suffix, full;
        if (!DecodeGuestAnsiPath(search, directories) || !DecodeGuestAnsiPath(file, name) ||
            !DecodeGuestAnsiPath(extension, suffix)) return 0;
        size_t part = std::wstring::npos;
        if (!FindGuestSearchPath(search ? directories.c_str() : nullptr, file ? name.c_str() : nullptr,
            extension ? suffix.c_str() : nullptr, full, part)) return 0;
        const DWORD length = CopyGuestAnsiString(full.c_str(), capacity, output);
        if (filePart && length && length < capacity && part != std::wstring::npos)
        {
            const int prefix = part ? BridgeWideCharToMultiByte(CP_ACP, 0, full.c_str(),
                static_cast<int>(part), nullptr, 0, nullptr, nullptr) : 0;
            if (part && !prefix) return 0;
            *filePart = output + prefix;
        }
        return length;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
}
BOOL WINAPI BridgeGetLogicalProcessorInformation(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION buffer, PDWORD length)
{
    if (!length) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const BOOL result = ::GetLogicalProcessorInformation(buffer, length);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

BOOL WINAPI BridgeGetLogicalProcessorInformationEx(LOGICAL_PROCESSOR_RELATIONSHIP relationship,
    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX buffer, PDWORD length)
{
    if (!length) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const BOOL result = ::GetLogicalProcessorInformationEx(relationship, buffer, length);
    if (!result) SetGuestLastError(::GetLastError());
    return result;
}

bool ReadProcessorTopology(LOGICAL_PROCESSOR_RELATIONSHIP relationship,
    std::vector<ULONG_PTR>& storage, DWORD& length)
{
    length = 0;
    ::GetLogicalProcessorInformationEx(relationship, nullptr, &length);
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || !length)
    {
        SetGuestLastError(::GetLastError());
        return false;
    }
    try
    {
        for (unsigned attempt = 0; attempt < 3; ++attempt)
        {
            storage.resize((static_cast<size_t>(length) + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR));
            const DWORD capacity = length;
            if (::GetLogicalProcessorInformationEx(relationship,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(storage.data()), &length))
                return true;
            const DWORD error = ::GetLastError();
            if (error != ERROR_INSUFFICIENT_BUFFER || length <= capacity)
            {
                SetGuestLastError(error);
                return false;
            }
        }
        SetGuestLastError(ERROR_INSUFFICIENT_BUFFER);
    }
    catch (const std::bad_alloc&)
    {
        SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY);
    }
    return false;
}

const GROUP_RELATIONSHIP* ReadProcessorGroups(std::vector<ULONG_PTR>& storage)
{
    DWORD length = 0;
    if (!ReadProcessorTopology(RelationGroup, storage, length)) return nullptr;
    const auto* record = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(storage.data());
    constexpr size_t header = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group) +
        offsetof(GROUP_RELATIONSHIP, GroupInfo);
    if (length < header || record->Relationship != RelationGroup || record->Size > length ||
        record->Size < header ||
        record->Group.ActiveGroupCount > (record->Size - header) / sizeof(PROCESSOR_GROUP_INFO))
    {
        SetGuestLastError(ERROR_INVALID_DATA);
        return nullptr;
    }
    return &record->Group;
}

DWORD CountGuestProcessors(WORD group, bool maximum)
{
    std::vector<ULONG_PTR> storage;
    const auto* groups = ReadProcessorGroups(storage);
    if (!groups) return 0;
    if (group != ALL_PROCESSOR_GROUPS && group >= groups->ActiveGroupCount)
    {
        SetGuestLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const WORD first = group == ALL_PROCESSOR_GROUPS ? 0 : group;
    const WORD end = group == ALL_PROCESSOR_GROUPS ? groups->ActiveGroupCount : group + 1;
    DWORD count = 0;
    for (WORD index = first; index < end; ++index)
    {
        const auto& info = groups->GroupInfo[index];
        count += maximum ? info.MaximumProcessorCount : info.ActiveProcessorCount;
    }
    return count;
}

DWORD WINAPI BridgeGetActiveProcessorCount(WORD group) { return CountGuestProcessors(group, false); }
DWORD WINAPI BridgeGetMaximumProcessorCount(WORD group) { return CountGuestProcessors(group, true); }

WORD WINAPI BridgeGetActiveProcessorGroupCount()
{
    std::vector<ULONG_PTR> storage;
    const auto* groups = ReadProcessorGroups(storage);
    return groups ? groups->ActiveGroupCount : 0;
}

WORD WINAPI BridgeGetMaximumProcessorGroupCount()
{
    std::vector<ULONG_PTR> storage;
    const auto* groups = ReadProcessorGroups(storage);
    return groups ? groups->MaximumGroupCount : 0;
}

bool ReadNumaTopology(USHORT node, DWORD& highest, GROUP_AFFINITY& affinity)
{
    std::vector<ULONG_PTR> storage;
    DWORD length = 0;
    if (!ReadProcessorTopology(RelationNumaNode, storage, length)) return false;
    const auto* bytes = reinterpret_cast<const BYTE*>(storage.data());
    constexpr size_t header = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, NumaNode) +
        offsetof(NUMA_NODE_RELATIONSHIP, GroupMask) + sizeof(GROUP_AFFINITY);
    bool found = false;
    for (DWORD offset = 0; offset < length;)
    {
        const auto* record = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(bytes + offset);
        if (length - offset < header || record->Size < header || record->Size > length - offset ||
            record->Size % alignof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX) || record->Relationship != RelationNumaNode)
        {
            SetGuestLastError(ERROR_INVALID_DATA);
            return false;
        }
        highest = (std::max)(highest, record->NumaNode.NodeNumber);
        if (record->NumaNode.NodeNumber == node)
        {
            affinity.Mask = record->NumaNode.GroupMask.Mask;
            affinity.Group = record->NumaNode.GroupMask.Group;
            found = true;
        }
        offset += record->Size;
    }
    if (node == MAXWORD || found) return true;
    SetGuestLastError(ERROR_INVALID_PARAMETER);
    return false;
}

BOOL WINAPI BridgeGetNumaHighestNodeNumber(PULONG highest)
{
    DWORD result = 0;
    GROUP_AFFINITY unused{};
    if (!highest) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!ReadNumaTopology(MAXWORD, result, unused)) return FALSE;
    if (CopyConsoleBytes(highest, &result, sizeof(result))) return TRUE;
    SetGuestLastError(ERROR_NOACCESS);
    return FALSE;
}

BOOL WINAPI BridgeGetNumaNodeProcessorMaskEx(USHORT node, PGROUP_AFFINITY affinity)
{
    DWORD unused = 0;
    GROUP_AFFINITY result{};
    if (!affinity || node == MAXWORD) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!ReadNumaTopology(node, unused, result)) return FALSE;
    if (CopyConsoleBytes(affinity, &result, sizeof(result))) return TRUE;
    SetGuestLastError(ERROR_NOACCESS);
    return FALSE;
}

BOOL WINAPI BridgeGetThreadGroupAffinity(HANDLE thread, PGROUP_AFFINITY affinity)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD id = 0, error = ERROR_INVALID_HANDLE;
    if (thread != BridgeGetCurrentThread() &&
        (!kernel || !kernel->GetCompletionId(thread, false, &id, &error, THREAD_QUERY_LIMITED_INFORMATION)))
    {
        SetGuestLastError(error);
        return FALSE;
    }
    if (!affinity) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    PROCESSOR_NUMBER current{};
    ::GetCurrentProcessorNumberEx(&current);
    const GROUP_AFFINITY result{info.dwActiveProcessorMask, current.Group, {}};
    if (CopyConsoleBytes(affinity, &result, sizeof(result))) return TRUE;
    SetGuestLastError(ERROR_NOACCESS);
    return FALSE;
}
BOOLEAN WINAPI BridgeCreateSymbolicLinkW(LPCWSTR,LPCWSTR,DWORD){SetGuestLastError(ERROR_NOT_SUPPORTED);return FALSE;}
LONG WINAPI BridgeApiSetQueryApiSetPresence(const GuestUnicodeString* contract,BOOLEAN* present){
    if(!contract||!present)return NtInvalidParameter;*present=FALSE;GuestUnicodeString copy{};
    if(!CopyConsoleBytes(&copy,contract,sizeof(copy))||!copy.buffer||!copy.length||copy.length%2||copy.maximumLength<copy.length)return NtInvalidParameter;
    std::wstring name(copy.length/2,L'\0');if(!CopyConsoleBytes(&name[0],copy.buffer,copy.length))return NtInvalidParameter;
    if(name.find(L'.')==std::wstring::npos)name+=L".dll";
    const std::wstring host=ApiSetHostLibrary(name);*present=FindBridgeSystemModule(host.c_str())?TRUE:FALSE;return 0;
}
PVOID WINAPI BridgeDelayLoadFailureHook(LPCSTR dll,LPCSTR procedure){
    if(!dll||!procedure){SetGuestLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    HMODULE module=BridgeLoadLibraryA(dll);if(!module)return nullptr;
    FARPROC address=BridgeGetProcAddress(module,procedure);if(!address)BridgeFreeLibrary(module);return reinterpret_cast<PVOID>(address);
}
bool PatchGuestDelayPointer(void* slot,void* value){
    DWORD previous=0;if(!BridgeVirtualProtect(slot,sizeof(value),PAGE_READWRITE,&previous))return false;
    const bool copied=CopyConsoleBytes(slot,&value,sizeof(value));DWORD ignored=0;
    const bool restored=BridgeVirtualProtect(slot,sizeof(value),previous,&ignored)!=FALSE;
    return copied&&restored;
}
PVOID WINAPI BridgeResolveDelayLoadedAPI(PVOID parent,PCIMAGE_DELAYLOAD_DESCRIPTOR descriptor,PDELAYLOAD_FAILURE_DLL_CALLBACK dllHook,
    PVOID(WINAPI* systemHook)(LPCSTR,LPCSTR),PIMAGE_THUNK_DATA thunk,ULONG flags){
    if(!parent||!descriptor||!thunk||flags){SetGuestLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    const BYTE* base=nullptr;size_t size=0;auto runtime=CurrentGuestRuntime();auto loader=CurrentGuestModuleLoader();
    if(runtime&&parent==runtime->ImageBase()){base=runtime->ImageBase();size=runtime->ImageSize();}
    else if(!loader||!loader->GetMappedImage(static_cast<HMODULE>(parent),&base,&size)){SetGuestLastError(ERROR_INVALID_HANDLE);return nullptr;}
    auto contains=[&](const void* ptr,size_t length){const auto delta=reinterpret_cast<uintptr_t>(ptr)-reinterpret_cast<uintptr_t>(base);return delta<=size&&length<=size-delta;};
    IMAGE_DELAYLOAD_DESCRIPTOR copy{};
    if(!contains(descriptor,sizeof(copy))||!CopyConsoleBytes(&copy,descriptor,sizeof(copy))||!copy.Attributes.RvaBased){SetGuestLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    auto address=[&](DWORD rva,size_t length)->BYTE*{return rva<=size&&length<=size-rva?const_cast<BYTE*>(base)+rva:nullptr;};
    auto slot=address(copy.ModuleHandleRVA,sizeof(HMODULE));auto iat=address(copy.ImportAddressTableRVA,sizeof(ULONG_PTR));auto names=address(copy.ImportNameTableRVA,sizeof(ULONG_PTR));auto dll=address(copy.DllNameRVA,1);
    if(!slot||!iat||!names||!dll||!contains(thunk,sizeof(*thunk))||reinterpret_cast<BYTE*>(thunk)<iat){SetGuestLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    const size_t delta=reinterpret_cast<BYTE*>(thunk)-iat;if(delta%sizeof(ULONG_PTR)||!contains(names+delta,sizeof(ULONG_PTR))){SetGuestLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    const char* library=reinterpret_cast<const char*>(dll);if(!memchr(library,0,size-(dll-base))){SetGuestLastError(ERROR_INVALID_NAME);return nullptr;}
    ULONG_PTR entry=0;CopyConsoleBytes(&entry,names+delta,sizeof(entry));const char* proc;
    if(entry&IMAGE_ORDINAL_FLAG64)proc=reinterpret_cast<const char*>(entry&65535);
    else {if(entry>MAXDWORD){SetGuestLastError(ERROR_INVALID_PARAMETER);return nullptr;}auto name=address(static_cast<DWORD>(entry),3);if(!name||!memchr(name+2,0,size-(name+2-base))){SetGuestLastError(ERROR_INVALID_NAME);return nullptr;}proc=reinterpret_cast<const char*>(name+2);}
    HMODULE module=nullptr;CopyConsoleBytes(&module,slot,sizeof(module));
    if(!module){module=BridgeLoadLibraryA(library);if(module&&!PatchGuestDelayPointer(slot,module)){BridgeFreeLibrary(module);return nullptr;}}
    void* target=module?reinterpret_cast<void*>(BridgeGetProcAddress(module,proc)):nullptr;
    if(target){if(!PatchGuestDelayPointer(thunk,target))return nullptr;return target;}
    DELAYLOAD_INFO failure{};failure.Size=sizeof(failure);failure.DelayloadDescriptor=descriptor;failure.ThunkAddress=thunk;failure.TargetDllName=library;
    failure.TargetApiDescriptor.ImportDescribedByName=(entry&IMAGE_ORDINAL_FLAG64)==0;
    if(failure.TargetApiDescriptor.ImportDescribedByName)failure.TargetApiDescriptor.Description.Name=proc;else failure.TargetApiDescriptor.Description.Ordinal=static_cast<ULONG>(entry&65535);
    failure.TargetModuleBase=module;failure.LastError=static_cast<ULONG>(NativeStatus(BridgeGetLastError()));
    if(dllHook){void* result=nullptr;if(InvokeCrtFunction<void*>(&result,dllHook,DELAYLOAD_GPA_FAILURE,&failure))return result;return nullptr;}
    if(systemHook){void* result=nullptr;if(InvokeCrtFunction<void*>(&result,systemHook,library,proc))return result;}
    return nullptr;
}
struct GuestWaitInvocation
{
    PTP_WAIT_CALLBACK callback;
    void* context;
    PTP_WAIT wait;
    DWORD result;
};

thread_local HANDLE g_activeGuestThreadpoolCallback = nullptr;

DWORD WINAPI InvokeGuestWaitCallback(void* value)
{
    const auto invocation = static_cast<GuestWaitInvocation*>(value);
    g_activeGuestThreadpoolCallback = invocation->wait;
    invocation->callback(nullptr, invocation->context, invocation->wait, invocation->result);
    g_activeGuestThreadpoolCallback = nullptr;
    return 0;
}

void InvokeGuestThreadpoolWorker(GuestRuntime& runtime, GuestKernelContext& kernel,
    LPTHREAD_START_ROUTINE entry, void* context)
{
    DWORD status = ERROR_SUCCESS;
    const HANDLE thread = runtime.LaunchThread(0, entry, context, 0, nullptr, &status);
    if (!thread) return;
    kernel.WaitForSingleObject(thread, INFINITE, &status);
    kernel.CloseHandle(thread, nullptr);
}

struct GuestTimerInvocation
{
    PTP_TIMER_CALLBACK callback;
    void* context;
    PTP_TIMER timer;
};

DWORD WINAPI InvokeGuestTimerCallback(void* value)
{
    const auto invocation = static_cast<GuestTimerInvocation*>(value);
    g_activeGuestThreadpoolCallback = invocation->timer;
    invocation->callback(nullptr, invocation->context, invocation->timer);
    g_activeGuestThreadpoolCallback = nullptr;
    return 0;
}

PTP_TIMER WINAPI BridgeCreateThreadpoolTimer(PTP_TIMER_CALLBACK callback, void* context,
    PTP_CALLBACK_ENVIRON environment)
{
    const auto runtime = CurrentGuestRuntime();
    const auto kernel = CurrentGuestKernelContext();
    if (!callback || !kernel || !runtime || environment)
    {
        SetGuestLastError(environment ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try
    {
        DWORD error = ERROR_SUCCESS;
        const auto timer = kernel->CreateThreadpoolTimer([runtime, kernel, callback, context](HANDLE handle, DWORD)
        {
            GuestTimerInvocation invocation{callback, context, reinterpret_cast<PTP_TIMER>(handle)};
            InvokeGuestThreadpoolWorker(*runtime, *kernel, &InvokeGuestTimerCallback, &invocation);
        }, &error);
        if (!timer) SetGuestLastError(error);
        return timer;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

void WINAPI BridgeSetThreadpoolTimer(PTP_TIMER timer, PFILETIME due, DWORD period, DWORD)
{
    FILETIME copy{};
    if (due && !CopyConsoleBytes(&copy, due, sizeof(copy)))
    { SetGuestLastError(ERROR_NOACCESS); return; }
    LARGE_INTEGER time{};
    time.LowPart = copy.dwLowDateTime;
    time.HighPart = static_cast<LONG>(copy.dwHighDateTime);
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->SetThreadpoolTimer(timer, due ? &time.QuadPart : nullptr, period, &error))
        SetGuestLastError(error);
}

BOOL WINAPI BridgeIsThreadpoolTimerSet(PTP_TIMER timer)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const bool armed = kernel && kernel->IsThreadpoolTimerSet(timer, &error);
    if (error) SetGuestLastError(error);
    return armed;
}

void WINAPI BridgeWaitForThreadpoolTimerCallbacks(PTP_TIMER timer, BOOL cancel)
{
    if (timer && timer == g_activeGuestThreadpoolCallback)
    { SetGuestLastError(ERROR_POSSIBLE_DEADLOCK); return; }
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->WaitForThreadpoolCallbacks(timer, cancel != FALSE, &error))
        SetGuestLastError(error);
}

void WINAPI BridgeCloseThreadpoolTimer(PTP_TIMER timer)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->CloseThreadpoolTimer(timer, &error)) SetGuestLastError(error);
}

PTP_WAIT WINAPI BridgeCreateThreadpoolWait(PTP_WAIT_CALLBACK callback, void* context, PTP_CALLBACK_ENVIRON environment)
{
    const auto runtime = CurrentGuestRuntime();
    const auto kernel = CurrentGuestKernelContext();
    if (!callback || !runtime || !kernel || environment)
    {
        SetGuestLastError(environment ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try
    {
        DWORD error = ERROR_SUCCESS;
        const auto wait = kernel->CreateThreadpoolWait([runtime, kernel, callback, context](HANDLE handle, DWORD result)
        {
            GuestWaitInvocation invocation{callback, context, reinterpret_cast<PTP_WAIT>(handle), result};
            InvokeGuestThreadpoolWorker(*runtime, *kernel, &InvokeGuestWaitCallback, &invocation);
        }, &error);
        if (!wait) SetGuestLastError(error);
        return wait;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

void WINAPI BridgeSetThreadpoolWait(PTP_WAIT wait, HANDLE target, PFILETIME due)
{
    FILETIME captured{};
    if (target && due && !CopyConsoleBytes(&captured, due, sizeof(captured)))
    { SetGuestLastError(ERROR_NOACCESS); return; }
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->SetThreadpoolWait(wait, target, target && due ? &captured : nullptr, &error))
        SetGuestLastError(error);
}

void WINAPI BridgeWaitForThreadpoolWaitCallbacks(PTP_WAIT wait, BOOL cancel)
{
    if (wait && wait == g_activeGuestThreadpoolCallback)
    { SetGuestLastError(ERROR_POSSIBLE_DEADLOCK); return; }
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->WaitForThreadpoolCallbacks(wait, cancel != FALSE, &error))
        SetGuestLastError(error);
}

void WINAPI BridgeCloseThreadpoolWait(PTP_WAIT wait)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->CloseThreadpoolWait(wait, &error)) SetGuestLastError(error);
}

struct GuestRegisteredWaitInvocation
{
    WAITORTIMERCALLBACK callback;
    void* context;
    PTP_WAIT wait;
    BOOLEAN timedOut;
};

DWORD WINAPI InvokeGuestRegisteredWaitCallback(void* value)
{
    const auto invocation = static_cast<GuestRegisteredWaitInvocation*>(value);
    g_activeGuestThreadpoolCallback = invocation->wait;
    invocation->callback(invocation->context, invocation->timedOut);
    g_activeGuestThreadpoolCallback = nullptr;
    return 0;
}

HANDLE WINAPI BridgeRegisterWaitForSingleObjectEx(HANDLE target, WAITORTIMERCALLBACK callback,
    void* context, ULONG milliseconds, ULONG flags)
{
    constexpr ULONG Supported = WT_EXECUTEONLYONCE | WT_EXECUTELONGFUNCTION | WT_EXECUTEINIOTHREAD;
    const auto runtime = CurrentGuestRuntime();
    const auto kernel = CurrentGuestKernelContext();
    if (!target || !callback || !runtime || !kernel || (flags & ~Supported))
    {
        SetGuestLastError((flags & ~Supported) ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try
    {
        const GuestKernelContext::RegisteredWaitOptions options{milliseconds, !(flags & WT_EXECUTEONLYONCE)};
        DWORD error = ERROR_SUCCESS;
        const auto wait = kernel->CreateThreadpoolWait([runtime, kernel, callback, context](HANDLE handle, DWORD result)
        {
            GuestRegisteredWaitInvocation invocation{
                callback, context, reinterpret_cast<PTP_WAIT>(handle), static_cast<BOOLEAN>(result == WAIT_TIMEOUT)};
            InvokeGuestThreadpoolWorker(*runtime, *kernel, &InvokeGuestRegisteredWaitCallback, &invocation);
        }, &error, &options);
        if (wait)
        {
            if (kernel->SetThreadpoolWait(wait, target, nullptr, &error, true)) return wait;
            kernel->UnregisterThreadpoolWait(wait, nullptr);
        }
        SetGuestLastError(error);
        return nullptr;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

BOOL WINAPI BridgeRegisterWaitForSingleObject(PHANDLE output, HANDLE target, WAITORTIMERCALLBACK callback,
    void* context, ULONG milliseconds, ULONG flags)
{
    const HANDLE empty = nullptr;
    if (!output) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!CopyConsoleBytes(output, &empty, sizeof(empty)))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    const HANDLE wait = BridgeRegisterWaitForSingleObjectEx(target, callback, context, milliseconds, flags);
    if (!wait) return FALSE;
    if (CopyConsoleBytes(output, &wait, sizeof(wait))) return TRUE;
    CurrentGuestKernelContext()->UnregisterThreadpoolWait(reinterpret_cast<PTP_WAIT>(wait), INVALID_HANDLE_VALUE);
    SetGuestLastError(ERROR_NOACCESS);
    return FALSE;
}

BOOL WINAPI BridgeUnregisterWaitEx(HANDLE handle, HANDLE completion)
{
    const auto wait = reinterpret_cast<PTP_WAIT>(handle);
    if (wait && wait == g_activeGuestThreadpoolCallback && completion == INVALID_HANDLE_VALUE)
    { SetGuestLastError(ERROR_POSSIBLE_DEADLOCK); return FALSE; }
    const auto kernel = CurrentGuestKernelContext();
    const DWORD error = kernel ? kernel->UnregisterThreadpoolWait(wait, completion) : ERROR_INVALID_HANDLE;
    if (error) SetGuestLastError(error);
    return error == ERROR_SUCCESS;
}

BOOL WINAPI BridgeUnregisterWait(HANDLE wait)
{
    return BridgeUnregisterWaitEx(wait, nullptr);
}

struct GuestThreadpoolWorkInvocation
{
    PTP_WORK_CALLBACK callback;
    void* context;
    PTP_WORK work;
};

DWORD WINAPI InvokeGuestWorkCallback(void* value)
{
    const auto invocation = static_cast<GuestThreadpoolWorkInvocation*>(value);
    g_activeGuestThreadpoolCallback = invocation->work;
    invocation->callback(nullptr, invocation->context, invocation->work);
    g_activeGuestThreadpoolCallback = nullptr;
    return 0;
}

PTP_WORK WINAPI BridgeCreateThreadpoolWork(PTP_WORK_CALLBACK callback, void* context,
    PTP_CALLBACK_ENVIRON environment)
{
    const auto runtime = CurrentGuestRuntime();
    const auto kernel = CurrentGuestKernelContext();
    if (!callback || !runtime || !kernel || environment)
    {
        SetGuestLastError(environment ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try
    {
        DWORD error = ERROR_SUCCESS;
        const auto work = kernel->CreateThreadpoolWork([runtime, kernel, callback, context](HANDLE handle, DWORD)
        {
            GuestThreadpoolWorkInvocation invocation{callback, context, reinterpret_cast<PTP_WORK>(handle)};
            InvokeGuestThreadpoolWorker(*runtime, *kernel, &InvokeGuestWorkCallback, &invocation);
        }, &error);
        if (!work) SetGuestLastError(error);
        return work;
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
}

void WINAPI BridgeSubmitThreadpoolWork(PTP_WORK work)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->SubmitThreadpoolWork(work, false, &error)) SetGuestLastError(error);
}

void WINAPI BridgeWaitForThreadpoolWorkCallbacks(PTP_WORK work, BOOL cancel)
{
    if (work && work == g_activeGuestThreadpoolCallback)
    { SetGuestLastError(ERROR_POSSIBLE_DEADLOCK); return; }
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->WaitForThreadpoolCallbacks(work, cancel != FALSE, &error))
        SetGuestLastError(error);
}

void WINAPI BridgeCloseThreadpoolWork(PTP_WORK work)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (!kernel || !kernel->CloseThreadpoolWork(work, &error)) SetGuestLastError(error);
}

template<typename Callback>
BOOL SubmitGuestThreadpoolOnce(Callback callback)
{
    const auto runtime = CurrentGuestRuntime();
    const auto kernel = CurrentGuestKernelContext();
    if (!runtime || !kernel) { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    try
    {
        DWORD error = ERROR_SUCCESS;
        const auto work = kernel->CreateThreadpoolWork([runtime, kernel, callback](HANDLE, DWORD)
        {
            callback(*runtime, *kernel);
        }, &error);
        if (work && kernel->SubmitThreadpoolWork(work, true, &error)) return TRUE;
        if (work) kernel->CloseThreadpoolWork(work, nullptr);
        SetGuestLastError(error);
    }
    catch (const std::bad_alloc&) { SetGuestLastError(ERROR_NOT_ENOUGH_MEMORY); }
    return FALSE;
}

struct GuestSimpleCallbackInvocation
{
    PTP_SIMPLE_CALLBACK callback;
    void* context;
};

DWORD WINAPI InvokeGuestSimpleCallback(void* value)
{
    const auto invocation = static_cast<GuestSimpleCallbackInvocation*>(value);
    invocation->callback(nullptr, invocation->context);
    return 0;
}

BOOL WINAPI BridgeTrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK callback, void* context,
    PTP_CALLBACK_ENVIRON environment)
{
    if (!callback || environment)
    {
        SetGuestLastError(environment ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return SubmitGuestThreadpoolOnce([callback, context](GuestRuntime& runtime, GuestKernelContext& kernel)
    {
        GuestSimpleCallbackInvocation invocation{callback, context};
        InvokeGuestThreadpoolWorker(runtime, kernel, &InvokeGuestSimpleCallback, &invocation);
    });
}

BOOL WINAPI BridgeQueueUserWorkItem(LPTHREAD_START_ROUTINE callback, void* context, ULONG flags)
{
    constexpr ULONG Supported = WT_EXECUTELONGFUNCTION | WT_EXECUTEINIOTHREAD;
    if (!callback || (flags & ~Supported))
    {
        SetGuestLastError((flags & ~Supported) ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return SubmitGuestThreadpoolOnce([callback, context](GuestRuntime& runtime, GuestKernelContext& kernel)
    {
        InvokeGuestThreadpoolWorker(runtime, kernel, callback, context);
    });
}

HANDLE WINAPI BridgeOpenThread(DWORD access, BOOL inherit, DWORD id)
{
    auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    const HANDLE handle = kernel ? kernel->OpenCompletion(id, false, inherit != FALSE, &error, access) : nullptr;
    SetGuestLastError(error);
    return handle;
}
BOOL WINAPI BridgeCreateProcessAsUserW(HANDLE token,LPCWSTR app,LPWSTR command,LPSECURITY_ATTRIBUTES process,LPSECURITY_ATTRIBUTES thread,BOOL inherit,DWORD flags,void* environment,LPCWSTR directory,LPSTARTUPINFOW startup,LPPROCESS_INFORMATION information){
    // Only the guest's existing identity is available. Never impersonate a host user.
    if(token){DWORD size=0;BridgeGetTokenInformation(token,TokenUser,nullptr,0,&size);if(!size){SetGuestLastError(ERROR_INVALID_HANDLE);return FALSE;}}
    return BridgeCreateProcessW(app,command,process,thread,inherit,flags,environment,directory,startup,information);
}
BOOL WINAPI BridgeInitializeProcThreadAttributeList(void* list, DWORD count, DWORD flags, SIZE_T* size)
{
    if (!size || flags || count > MaximumGuestAttributes)
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const SIZE_T required = sizeof(GuestAttributeListHeader) + count * sizeof(GuestAttributeEntry);
    SIZE_T supplied = 0;
    if ((list && !CopyConsoleBytes(&supplied, size, sizeof(supplied))) ||
        !CopyConsoleBytes(size, &required, sizeof(required)))
    { SetGuestLastError(ERROR_NOACCESS); return FALSE; }
    if (!list || supplied < required)
    { SetGuestLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    const GuestAttributeListHeader header{GuestAttributeListMagic, count, 0};
    const bool copied = CopyConsoleBytes(list, &header, sizeof(header));
    SetGuestLastError(copied ? ERROR_SUCCESS : ERROR_NOACCESS);
    return copied;
}
BOOL WINAPI BridgeUpdateProcThreadAttribute(void* list, DWORD flags, ULONG_PTR attribute, void* value,
    SIZE_T size, void* previous, SIZE_T* returned)
{
    if (flags || !value || previous || returned)
    { SetGuestLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    GuestAttributeListHeader header{};
    const DWORD status = ReadGuestAttributeList(list, header);
    if (status != ERROR_SUCCESS) { SetGuestLastError(status); return FALSE; }
    if (attribute != GuestProcThreadAttributeHandleList)
    { SetGuestLastError(ERROR_NOT_SUPPORTED); return FALSE; }
    if (!size || size % sizeof(HANDLE)) { SetGuestLastError(ERROR_BAD_LENGTH); return FALSE; }
    if (header.count >= header.capacity) { SetGuestLastError(ERROR_GEN_FAILURE); return FALSE; }
    if (header.count) { SetGuestLastError(ERROR_OBJECT_NAME_EXISTS); return FALSE; }
    const GuestAttributeEntry entry{attribute, size, value};
    ++header.count;
    const bool copied = CopyConsoleBytes(static_cast<BYTE*>(list) + sizeof(header), &entry, sizeof(entry)) &&
        CopyConsoleBytes(list, &header, sizeof(header));
    SetGuestLastError(copied ? ERROR_SUCCESS : ERROR_NOACCESS);
    return copied;
}
void WINAPI BridgeDeleteProcThreadAttributeList(void* list)
{
    const GuestAttributeListHeader empty{};
    if (list) CopyConsoleBytes(list, &empty, sizeof(empty));
}
int WINAPI BridgeGetThreadPriority(HANDLE thread)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    int priority = THREAD_PRIORITY_ERROR_RETURN;
    if (kernel && kernel->ThreadPriority(thread, priority, false, &error)) return priority;
    SetGuestLastError(error);
    return THREAD_PRIORITY_ERROR_RETURN;
}

BOOL WINAPI BridgeSetThreadPriority(HANDLE thread, int priority)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (kernel && kernel->ThreadPriority(thread, priority, true, &error)) return TRUE;
    SetGuestLastError(error);
    return FALSE;
}

BOOL WINAPI BridgeGetThreadPriorityBoost(HANDLE thread, PBOOL disabled)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    BOOL result = FALSE;
    if (!disabled)
        error = ERROR_INVALID_PARAMETER;
    else if (kernel && kernel->ThreadPriorityBoost(thread, result, false, &error))
    {
        if (CopyConsoleBytes(disabled, &result, sizeof(result))) return TRUE;
        error = ERROR_NOACCESS;
    }
    SetGuestLastError(error);
    return FALSE;
}

BOOL WINAPI BridgeSetThreadPriorityBoost(HANDLE thread, BOOL disabled)
{
    const auto kernel = CurrentGuestKernelContext();
    DWORD error = ERROR_INVALID_HANDLE;
    if (kernel && kernel->ThreadPriorityBoost(thread, disabled, true, &error)) return TRUE;
    SetGuestLastError(error);
    return FALSE;
}

ImportResolution ResolveExtendedKernelImport(const ImportedSymbol& symbol){
    ImportResolution result{ImportDisposition::Unsupported,L"No extended kernel adapter.",0};
    static const struct { const wchar_t* name; ULONGLONG address; } exports[] = {
#define KERNEL_EXTRA(exportName,function) {L##exportName, reinterpret_cast<ULONGLONG>(&function)},
    KERNEL_EXTRA("ApiSetQueryApiSetPresence",BridgeApiSetQueryApiSetPresence)
    KERNEL_EXTRA("ResolveDelayLoadedAPI",BridgeResolveDelayLoadedAPI)
    KERNEL_EXTRA("GetThreadPriority",BridgeGetThreadPriority)
    KERNEL_EXTRA("SetThreadPriority",BridgeSetThreadPriority)
    KERNEL_EXTRA("GetThreadPriorityBoost",BridgeGetThreadPriorityBoost)
    KERNEL_EXTRA("SetThreadPriorityBoost",BridgeSetThreadPriorityBoost)
    KERNEL_EXTRA("SwitchToThread",::SwitchToThread)
    KERNEL_EXTRA("DelayLoadFailureHook",BridgeDelayLoadFailureHook)
    KERNEL_EXTRA("CreateThreadpoolTimer",BridgeCreateThreadpoolTimer)
    KERNEL_EXTRA("SetThreadpoolTimer",BridgeSetThreadpoolTimer)
    KERNEL_EXTRA("IsThreadpoolTimerSet",BridgeIsThreadpoolTimerSet)
    KERNEL_EXTRA("WaitForThreadpoolTimerCallbacks",BridgeWaitForThreadpoolTimerCallbacks)
    KERNEL_EXTRA("CloseThreadpoolTimer",BridgeCloseThreadpoolTimer)
    KERNEL_EXTRA("WaitForThreadpoolWorkCallbacks",BridgeWaitForThreadpoolWorkCallbacks)
    KERNEL_EXTRA("TrySubmitThreadpoolCallback",BridgeTrySubmitThreadpoolCallback)
    KERNEL_EXTRA("QueueUserWorkItem",BridgeQueueUserWorkItem)
    KERNEL_EXTRA("CreateThreadpoolWait",BridgeCreateThreadpoolWait)
    KERNEL_EXTRA("SetThreadpoolWait",BridgeSetThreadpoolWait)
    KERNEL_EXTRA("WaitForThreadpoolWaitCallbacks",BridgeWaitForThreadpoolWaitCallbacks)
    KERNEL_EXTRA("CloseThreadpoolWait",BridgeCloseThreadpoolWait)
    KERNEL_EXTRA("RegisterWaitForSingleObject",BridgeRegisterWaitForSingleObject)
    KERNEL_EXTRA("RegisterWaitForSingleObjectEx",BridgeRegisterWaitForSingleObjectEx)
    KERNEL_EXTRA("UnregisterWait",BridgeUnregisterWait)
    KERNEL_EXTRA("UnregisterWaitEx",BridgeUnregisterWaitEx)
    KERNEL_EXTRA("OpenThread",BridgeOpenThread)
    KERNEL_EXTRA("CreateProcessAsUserW",BridgeCreateProcessAsUserW)
    KERNEL_EXTRA("InitializeProcThreadAttributeList",BridgeInitializeProcThreadAttributeList)
    KERNEL_EXTRA("UpdateProcThreadAttribute",BridgeUpdateProcThreadAttribute)
    KERNEL_EXTRA("DeleteProcThreadAttributeList",BridgeDeleteProcThreadAttributeList)
    KERNEL_EXTRA("AcquireSRWLockShared",BridgeAcquireSRWLockShared)
    KERNEL_EXTRA("ReleaseSRWLockShared",BridgeReleaseSRWLockShared)
    KERNEL_EXTRA("TryAcquireSRWLockShared",BridgeTryAcquireSRWLockShared)
    KERNEL_EXTRA("InitializeSRWLock",BridgeInitializeSRWLock)
    KERNEL_EXTRA("InitializeConditionVariable",BridgeInitializeConditionVariable)
    KERNEL_EXTRA("SleepConditionVariableCS",BridgeSleepConditionVariableCS)
    KERNEL_EXTRA("WakeConditionVariable",BridgeWakeConditionVariable)
    KERNEL_EXTRA("WaitOnAddress",BridgeWaitOnAddress)
    KERNEL_EXTRA("WakeByAddressSingle",BridgeWakeByAddressSingle)
    KERNEL_EXTRA("WakeByAddressAll",BridgeWakeByAddressAll)
    KERNEL_EXTRA("TryEnterCriticalSection",BridgeTryEnterCriticalSection)
    KERNEL_EXTRA("SetCriticalSectionSpinCount",BridgeSetCriticalSectionSpinCount)
    KERNEL_EXTRA("InitOnceInitialize",BridgeInitOnceInitialize)
    KERNEL_EXTRA("InitOnceExecuteOnce",BridgeInitOnceExecuteOnce)
    KERNEL_EXTRA("CreateMutexExW",BridgeCreateMutexExW)
    KERNEL_EXTRA("CreateEventA",BridgeCreateEventA)
    KERNEL_EXTRA("CreateEventExA",BridgeCreateEventExA)
    KERNEL_EXTRA("CreateEventExW",BridgeCreateEventExW)
    KERNEL_EXTRA("OpenEventA",BridgeOpenEventA)
    KERNEL_EXTRA("CreateMutexA",BridgeCreateMutexA)
    KERNEL_EXTRA("CreateMutexExA",BridgeCreateMutexExA)
    KERNEL_EXTRA("OpenMutexA",BridgeOpenMutexA)
    KERNEL_EXTRA("OpenMutexW",BridgeOpenMutexW)
    KERNEL_EXTRA("CreateSemaphoreA",BridgeCreateSemaphoreA)
    KERNEL_EXTRA("CreateSemaphoreExA",BridgeCreateSemaphoreExA)
    KERNEL_EXTRA("OpenSemaphoreA",BridgeOpenSemaphoreA)
    KERNEL_EXTRA("CreateSemaphoreExW",BridgeCreateSemaphoreExW)
    KERNEL_EXTRA("OpenSemaphoreW",BridgeOpenSemaphoreW)
    KERNEL_EXTRA("CreateWaitableTimerA",BridgeCreateWaitableTimerA)
    KERNEL_EXTRA("CreateWaitableTimerW",BridgeCreateWaitableTimerW)
    KERNEL_EXTRA("CreateWaitableTimerExA",BridgeCreateWaitableTimerExA)
    KERNEL_EXTRA("CreateWaitableTimerExW",BridgeCreateWaitableTimerExW)
    KERNEL_EXTRA("OpenWaitableTimerA",BridgeOpenWaitableTimerA)
    KERNEL_EXTRA("OpenWaitableTimerW",BridgeOpenWaitableTimerW)
    KERNEL_EXTRA("SetWaitableTimer",BridgeSetWaitableTimer)
    KERNEL_EXTRA("SetWaitableTimerEx",BridgeSetWaitableTimerEx)
    KERNEL_EXTRA("CancelWaitableTimer",BridgeCancelWaitableTimer)
    KERNEL_EXTRA("CreateIoCompletionPort",BridgeCreateIoCompletionPort)
    KERNEL_EXTRA("PostQueuedCompletionStatus",BridgePostQueuedCompletionStatus)
    KERNEL_EXTRA("GetQueuedCompletionStatus",BridgeGetQueuedCompletionStatus)
    KERNEL_EXTRA("GetQueuedCompletionStatusEx",BridgeGetQueuedCompletionStatusEx)
    KERNEL_EXTRA("SetFileCompletionNotificationModes",BridgeSetFileCompletionNotificationModes)
    KERNEL_EXTRA("CancelIoEx",BridgeCancelIoEx)
    KERNEL_EXTRA("ReadFileEx",BridgeReadFileEx)
    KERNEL_EXTRA("WriteFileEx",BridgeWriteFileEx)
    KERNEL_EXTRA("GetModuleFileNameA",BridgeGetModuleFileNameA)
    KERNEL_EXTRA("GetThreadLocale",BridgeGetThreadLocale)
    KERNEL_EXTRA("SetThreadLocale",BridgeSetThreadLocale)
    KERNEL_EXTRA("CompareStringA",BridgeCompareStringA)
    KERNEL_EXTRA("ConvertDefaultLocale",BridgeConvertDefaultLocale)
    KERNEL_EXTRA("GetUserDefaultLocaleName",BridgeGetUserDefaultLocaleName)
    KERNEL_EXTRA("GetSystemDefaultLocaleName",BridgeGetSystemDefaultLocaleName)
    KERNEL_EXTRA("GetSystemDefaultLCID",BridgeGetSystemDefaultLCID)
    KERNEL_EXTRA("LCIDToLocaleName",BridgeLCIDToLocaleName)
    KERNEL_EXTRA("LocaleNameToLCID",BridgeLocaleNameToLCID)
    KERNEL_EXTRA("ResolveLocaleName",BridgeResolveLocaleName)
    KERNEL_EXTRA("IsValidLocaleName",BridgeIsValidLocaleName)
    KERNEL_EXTRA("FindNLSStringEx",BridgeFindNLSStringEx)
    KERNEL_EXTRA("FindStringOrdinal",BridgeFindStringOrdinal)
    KERNEL_EXTRA("FoldStringA",BridgeFoldStringA)
    KERNEL_EXTRA("NormalizeString",BridgeNormalizeString)
    KERNEL_EXTRA("IsNormalizedString",BridgeIsNormalizedString)
    KERNEL_EXTRA("GetNLSVersion",BridgeGetNLSVersion)
    KERNEL_EXTRA("GetNLSVersionEx",BridgeGetNLSVersionEx)
    KERNEL_EXTRA("GetCPInfoExA",BridgeGetCPInfoExA)
    KERNEL_EXTRA("GetCPInfoExW",BridgeGetCPInfoExW)
    KERNEL_EXTRA("GetDateFormatA",BridgeGetDateFormatA)
    KERNEL_EXTRA("GetTimeFormatA",BridgeGetTimeFormatA)
    KERNEL_EXTRA("GetNumberFormatA",BridgeGetNumberFormatA)
    KERNEL_EXTRA("GetNumberFormatW",BridgeGetNumberFormatW)
    KERNEL_EXTRA("GetNumberFormatEx",BridgeGetNumberFormatEx)
    KERNEL_EXTRA("GetCurrencyFormatA",BridgeGetCurrencyFormatA)
    KERNEL_EXTRA("GetCurrencyFormatW",BridgeGetCurrencyFormatW)
    KERNEL_EXTRA("GetCurrencyFormatEx",BridgeGetCurrencyFormatEx)
    KERNEL_EXTRA("GetPrivateProfileIntA",BridgeGetPrivateProfileIntA)
    KERNEL_EXTRA("GetPrivateProfileIntW",BridgeGetPrivateProfileIntW)
    KERNEL_EXTRA("GetPrivateProfileStringA",BridgeGetPrivateProfileStringA)
    KERNEL_EXTRA("GetPrivateProfileStringW",BridgeGetPrivateProfileStringW)
    KERNEL_EXTRA("GetPrivateProfileSectionA",BridgeGetPrivateProfileSectionA)
    KERNEL_EXTRA("GetPrivateProfileSectionW",BridgeGetPrivateProfileSectionW)
    KERNEL_EXTRA("GetPrivateProfileSectionNamesA",BridgeGetPrivateProfileSectionNamesA)
    KERNEL_EXTRA("GetPrivateProfileSectionNamesW",BridgeGetPrivateProfileSectionNamesW)
    KERNEL_EXTRA("GetPrivateProfileStructA",BridgeGetPrivateProfileStructA)
    KERNEL_EXTRA("GetPrivateProfileStructW",BridgeGetPrivateProfileStructW)
    KERNEL_EXTRA("WritePrivateProfileStringA",BridgeWritePrivateProfileStringA)
    KERNEL_EXTRA("WritePrivateProfileStringW",BridgeWritePrivateProfileStringW)
    KERNEL_EXTRA("WritePrivateProfileSectionA",BridgeWritePrivateProfileSectionA)
    KERNEL_EXTRA("WritePrivateProfileSectionW",BridgeWritePrivateProfileSectionW)
    KERNEL_EXTRA("WritePrivateProfileStructA",BridgeWritePrivateProfileStructA)
    KERNEL_EXTRA("WritePrivateProfileStructW",BridgeWritePrivateProfileStructW)
    KERNEL_EXTRA("GetProfileIntA",BridgeGetProfileIntA)
    KERNEL_EXTRA("GetProfileIntW",BridgeGetProfileIntW)
    KERNEL_EXTRA("GetProfileStringA",BridgeGetProfileStringA)
    KERNEL_EXTRA("GetProfileStringW",BridgeGetProfileStringW)
    KERNEL_EXTRA("GetProfileSectionA",BridgeGetProfileSectionA)
    KERNEL_EXTRA("GetProfileSectionW",BridgeGetProfileSectionW)
    KERNEL_EXTRA("WriteProfileStringA",BridgeWriteProfileStringA)
    KERNEL_EXTRA("WriteProfileStringW",BridgeWriteProfileStringW)
    KERNEL_EXTRA("WriteProfileSectionA",BridgeWriteProfileSectionA)
    KERNEL_EXTRA("WriteProfileSectionW",BridgeWriteProfileSectionW)
    KERNEL_EXTRA("GetSystemTime",BridgeGetSystemTime)
    KERNEL_EXTRA("SystemTimeToFileTime",BridgeSystemTimeToFileTime)
    KERNEL_EXTRA("SetLocalTime",BridgeSetLocalTime)
    KERNEL_EXTRA("DebugBreak",BridgeDebugBreak)
    KERNEL_EXTRA("VirtualQuery",BridgeVirtualQuery)
    KERNEL_EXTRA("ReadProcessMemory",BridgeReadProcessMemory)
    KERNEL_EXTRA("GetVolumePathNameW",BridgeGetVolumePathNameW)
    KERNEL_EXTRA("GetVolumePathNameA",BridgeGetVolumePathNameA)
    KERNEL_EXTRA("FindFirstVolumeW",BridgeFindFirstVolumeW)
    KERNEL_EXTRA("FindFirstVolumeA",BridgeFindFirstVolumeA)
    KERNEL_EXTRA("FindNextVolumeW",BridgeFindNextVolumeW)
    KERNEL_EXTRA("FindNextVolumeA",BridgeFindNextVolumeA)
    KERNEL_EXTRA("FindVolumeClose",BridgeFindVolumeClose)
    KERNEL_EXTRA("GetVolumeNameForVolumeMountPointW",BridgeGetVolumeNameForVolumeMountPointW)
    KERNEL_EXTRA("GetVolumeNameForVolumeMountPointA",BridgeGetVolumeNameForVolumeMountPointA)
    KERNEL_EXTRA("GetVolumePathNamesForVolumeNameW",BridgeGetVolumePathNamesForVolumeNameW)
    KERNEL_EXTRA("GetVolumePathNamesForVolumeNameA",BridgeGetVolumePathNamesForVolumeNameA)
    KERNEL_EXTRA("FindFirstChangeNotificationA",BridgeFindFirstChangeNotificationA)
    KERNEL_EXTRA("GetVolumeInformationByHandleW",BridgeGetVolumeInformationByHandleW)
    KERNEL_EXTRA("ReOpenFile",BridgeReOpenFile)
    KERNEL_EXTRA("NeedCurrentDirectoryForExePathW",BridgeNeedCurrentDirectoryForExePathW)
    KERNEL_EXTRA("NeedCurrentDirectoryForExePathA",BridgeNeedCurrentDirectoryForExePathA)
    KERNEL_EXTRA("SetSearchPathMode",BridgeSetSearchPathMode)
    KERNEL_EXTRA("SetEnvironmentStringsW",BridgeSetEnvironmentStringsW)
    KERNEL_EXTRA("SearchPathW",BridgeSearchPathW)
    KERNEL_EXTRA("SearchPathA",BridgeSearchPathA)
    KERNEL_EXTRA("GetNumaHighestNodeNumber",BridgeGetNumaHighestNodeNumber)
    KERNEL_EXTRA("GetNumaNodeProcessorMaskEx",BridgeGetNumaNodeProcessorMaskEx)
    KERNEL_EXTRA("GetLogicalProcessorInformation",BridgeGetLogicalProcessorInformation)
    KERNEL_EXTRA("GetLogicalProcessorInformationEx",BridgeGetLogicalProcessorInformationEx)
    KERNEL_EXTRA("GetActiveProcessorCount",BridgeGetActiveProcessorCount)
    KERNEL_EXTRA("GetActiveProcessorGroupCount",BridgeGetActiveProcessorGroupCount)
    KERNEL_EXTRA("GetMaximumProcessorCount",BridgeGetMaximumProcessorCount)
    KERNEL_EXTRA("GetMaximumProcessorGroupCount",BridgeGetMaximumProcessorGroupCount)
    KERNEL_EXTRA("GetCurrentProcessorNumber",::GetCurrentProcessorNumber)
    KERNEL_EXTRA("GetCurrentProcessorNumberEx",::GetCurrentProcessorNumberEx)
    KERNEL_EXTRA("GetThreadGroupAffinity",BridgeGetThreadGroupAffinity)
    KERNEL_EXTRA("CreateSymbolicLinkW",BridgeCreateSymbolicLinkW)
#undef KERNEL_EXTRA
    };
    for (const auto& entry : exports)
    {
        if (symbol.name != entry.name) continue;
        result.targetAddress = entry.address;
        break;
    }
    if(result.targetAddress){result.disposition=ImportDisposition::NeedsBridge;result.note=L"Guest kernel adapter; privileged/unsupported operations report explicit Win32 failure.";}return result;
}
} }
