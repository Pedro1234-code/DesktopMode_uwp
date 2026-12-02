// Guest-only in-process activation. Registry discovery and server loading follow
// ReactOS ole32/compobj.c and combase: CLSID -> InprocServer32 -> DllGetClassObject.
namespace
{
    HRESULT WINAPI BridgeStgOpenStorage(LPCOLESTR path, IStorage* priority, DWORD mode, SNB exclude,
        DWORD reserved, IStorage** storage);

    struct RegisteredGuestClass
    {
        GuestModuleLoader* loader;
        CLSID clsid;
        DWORD contexts;
        DWORD apartment;
        DWORD flags;
        IUnknown* object = nullptr;
        DWORD cookie = 0;
        bool suspended = false;
        bool consumed = false;
        bool claiming = false;
        ~RegisteredGuestClass() { GuestComRelease(object); }
    };

    std::mutex g_classObjectsLock;
    std::list<std::shared_ptr<RegisteredGuestClass>> g_classObjects;
    class GuestComContext;
    void RetireGuestComContext(GuestComContext*& context);
    thread_local GuestComContext* g_staContext = nullptr;
    thread_local IUnknown* g_staMessageFilter = nullptr;
    thread_local GUID g_logicalThreadId{};
    thread_local bool g_hasLogicalThreadId = false;
    thread_local DWORD g_comThreadSequence = 0;
    std::atomic<DWORD> g_nextComThreadSequence{1};
    struct GuestComProcess
    {
        size_t mtaThreads = 0;
        size_t mtaHolds = 0;
        size_t staThreads = 0;
        DWORD mainSta = 0;
        GuestComContext* mtaContext = nullptr;
        std::vector<std::pair<IID, CLSID>> proxyClasses;
    };
    std::unordered_map<GuestModuleLoader*, GuestComProcess> g_comProcesses;
    std::unordered_map<ULONG_PTR, GuestModuleLoader*> g_mtaUsageCookies;
    ULONG_PTR g_nextMtaCookie = 0;
    DWORD g_nextClassCookie = 0;

    DWORD GuestApartmentKey()
    {
        return g_comCount && g_comApartment == COINIT_APARTMENTTHREADED ? ::GetCurrentThreadId() : 0;
    }

    bool GuestComInitializedLocked(GuestModuleLoader* loader)
    {
        if (g_comCount) return true;
        const auto process = g_comProcesses.find(loader);
        return process != g_comProcesses.end() && (process->second.mtaThreads || process->second.mtaHolds);
    }

    bool GuestComInitialized()
    {
        if (g_comCount) return true;
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        return GuestComInitializedLocked(CurrentGuestModuleLoader());
    }

    HRESULT EnterGuestComApartment(DWORD apartment)
    {
        auto* loader = CurrentGuestModuleLoader();
        if (!loader) return S_OK;
        try
        {
            std::lock_guard<std::mutex> lock(g_classObjectsLock);
            auto& process = g_comProcesses[loader];
            if (apartment == COINIT_MULTITHREADED) ++process.mtaThreads;
            else
            {
                ++process.staThreads;
                if (!process.mainSta) process.mainSta = ::GetCurrentThreadId();
            }
            return S_OK;
        }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }

    void RetireGuestClassObjects(GuestModuleLoader* loader, const DWORD* apartment,
        std::list<std::shared_ptr<RegisteredGuestClass>>& revoked)
    {
        for (auto entry = g_classObjects.begin(); entry != g_classObjects.end();)
        {
            const auto current = entry++;
            if ((*current)->loader == loader && (!apartment || (*current)->apartment == *apartment))
                revoked.splice(revoked.end(), g_classObjects, current);
        }
    }

    HRESULT QueryGuestComInterface(IUnknown* object, REFIID iid, void** result);

    HRESULT LookupRegisteredGuestClass(REFCLSID clsid, DWORD contexts, REFIID iid, void** result, bool* matched)
    {
        auto* loader = CurrentGuestModuleLoader();
        const DWORD apartment = GuestApartmentKey();
        std::shared_ptr<RegisteredGuestClass> entry;
        {
            std::lock_guard<std::mutex> lock(g_classObjectsLock);
            for (const auto& candidate : g_classObjects)
            {
                if (candidate->loader != loader || candidate->apartment != apartment || candidate->clsid != clsid ||
                    !(candidate->contexts & contexts) || candidate->suspended || candidate->consumed || candidate->claiming) continue;
                entry = candidate;
                entry->claiming = entry->flags == REGCLS_SINGLEUSE;
                break;
            }
        }
        *matched = entry != nullptr;
        if (!entry) return REGDB_E_CLASSNOTREG;
        HRESULT status = QueryGuestComInterface(entry->object, iid, result);
        if (SUCCEEDED(status) && !*result) status = E_UNEXPECTED;
        if (entry->flags == REGCLS_SINGLEUSE)
        {
            std::lock_guard<std::mutex> lock(g_classObjectsLock);
            entry->consumed = SUCCEEDED(status);
            entry->claiming = false;
        }
        return status;
    }

    HRESULT ReadGuestComValue(HKEY key, LPCWSTR name, std::wstring* value, DWORD* valueType = nullptr)
    {
        value->clear();
        DWORD bytes = 0, type = REG_NONE;
        LSTATUS status = BridgeRegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes);
        if (status != ERROR_SUCCESS) return (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) ? REGDB_E_CLASSNOTREG : REGDB_E_READREGDB;
        if ((type != REG_SZ && type != REG_EXPAND_SZ) || bytes % sizeof(wchar_t) || bytes > 65536)
            return REGDB_E_READREGDB;
        std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 1, L'\0');
        status = BridgeRegQueryValueExW(key, name, nullptr, &type,
            reinterpret_cast<BYTE*>(buffer.data()), &bytes);
        if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes % sizeof(wchar_t))
            return REGDB_E_READREGDB;
        value->assign(buffer.data());
        if (valueType) *valueType = type;
        return S_OK;
    }

    HRESULT ReadGuestComStringFromRoot(HKEY root, const std::wstring& path, LPCWSTR name, std::wstring* value,
        DWORD* valueType = nullptr)
    {
        value->clear();
        HKEY key = nullptr;
        const LSTATUS status = BridgeRegOpenKeyExW(root, path.c_str(), 0, KEY_READ, &key);
        if (status != ERROR_SUCCESS) return (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) ? REGDB_E_CLASSNOTREG : REGDB_E_READREGDB;
        const auto close = [](void* handle) { BridgeRegCloseKey(static_cast<HKEY>(handle)); };
        const std::unique_ptr<void, decltype(close)> guard(key, close);
        return ReadGuestComValue(key, name, value, valueType);
    }

    HRESULT ReadGuestComString(const std::wstring& path, LPCWSTR name, std::wstring* value,
        DWORD* valueType = nullptr)
    {
        const HRESULT user = ReadGuestComStringFromRoot(HKEY_CURRENT_USER,
            L"Software\\Classes\\" + path, name, value, valueType);
        if (user != REGDB_E_CLASSNOTREG) return user;
        return ReadGuestComStringFromRoot(HKEY_CLASSES_ROOT, path, name, value, valueType);
    }

    std::wstring GuestClsidKey(REFCLSID clsid)
    {
        wchar_t text[39]{};
        FormatGuestGuid(clsid, text, 39);
        return std::wstring(L"CLSID\\") + text;
    }

    class GuestBuiltinClassFactory final : public IClassFactory
    {
    public:
        explicit GuestBuiltinClassFactory(REFCLSID clsid) : m_clsid(clsid) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(IClassFactory)) return E_NOINTERFACE;
            *result = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG count = --m_references;
            if (!count) delete this;
            return count;
        }
        HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** result) override
        { return CreateBuiltinGuestComInstance(m_clsid, outer, CLSCTX_INPROC_SERVER, iid, result); }
        // Built-in implementations live for the entire runtime process.
        HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
    private:
        std::atomic<ULONG> m_references{ 1 };
        CLSID m_clsid;
    };

    using GuestDllGetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    HRESULT CallGuestClassObject(GuestDllGetClassObject procedure, REFCLSID clsid, REFIID iid, void** result)
    {
        __try { return procedure(clsid, iid, result); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *result = nullptr; return CO_E_ERRORINDLL; }
    }
    HRESULT CallGuestFactory(IClassFactory* factory, IUnknown* outer, REFIID iid, void** result)
    {
        __try { return factory->CreateInstance(outer, iid, result); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *result = nullptr; return CO_E_ERRORINDLL; }
    }
}

void Win32Bridge::Bridge::EndGuestComApartment()
{
    if (!g_comCount) return;
    const DWORD apartment = GuestApartmentKey();
    auto* loader = CurrentGuestModuleLoader();
    g_comCount = 0;
    g_comApartment = 0xffffffffu;
    const std::unique_ptr<IUnknown, decltype(&GuestComRelease)> filter(
        std::exchange(g_staMessageFilter, nullptr), GuestComRelease);
    if (!loader) return;
    std::list<std::shared_ptr<RegisteredGuestClass>> revoked;
    {
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        const auto process = g_comProcesses.find(loader);
        if (process == g_comProcesses.end()) return;
        if (!apartment)
        {
            if (!process->second.mtaThreads || --process->second.mtaThreads || process->second.mtaHolds) return;
            RetireGuestComContext(process->second.mtaContext);
        }
        else
        {
            RetireGuestComContext(g_staContext);
            if (process->second.staThreads) --process->second.staThreads;
            if (process->second.mainSta == apartment) process->second.mainSta = 0;
        }
        RetireGuestClassObjects(loader, &apartment, revoked);
        if (!process->second.staThreads && !process->second.mtaThreads && !process->second.mtaHolds)
            process->second.proxyClasses.clear();
    }
}

void Win32Bridge::Bridge::ReleaseGuestComClassObjects(GuestModuleLoader* loader)
{
    std::list<std::shared_ptr<RegisteredGuestClass>> revoked;
    {
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        const auto process = g_comProcesses.find(loader);
        if (process != g_comProcesses.end())
        {
            RetireGuestComContext(process->second.mtaContext);
            g_comProcesses.erase(process);
        }
        for (auto cookie = g_mtaUsageCookies.begin(); cookie != g_mtaUsageCookies.end();)
        {
            if (cookie->second == loader) cookie = g_mtaUsageCookies.erase(cookie);
            else ++cookie;
        }
        RetireGuestClassObjects(loader, nullptr, revoked);
    }
}

static HRESULT WINAPI BridgeCoGetApartmentType(APTTYPE* type, APTTYPEQUALIFIER* qualifier)
{
    if (!type || !qualifier) return E_INVALIDARG;
    *type = APTTYPE_CURRENT;
    *qualifier = APTTYPEQUALIFIER_NONE;
    std::lock_guard<std::mutex> lock(g_classObjectsLock);
    const auto process = g_comProcesses.find(CurrentGuestModuleLoader());
    if (g_comCount)
    {
        if (g_comApartment == COINIT_MULTITHREADED) *type = APTTYPE_MTA;
        else *type = process != g_comProcesses.end() && process->second.mainSta == ::GetCurrentThreadId()
            ? APTTYPE_MAINSTA : APTTYPE_STA;
        return S_OK;
    }
    if (process == g_comProcesses.end() || (!process->second.mtaThreads && !process->second.mtaHolds))
        return CO_E_NOTINITIALIZED;
    *type = APTTYPE_MTA;
    *qualifier = APTTYPEQUALIFIER_IMPLICIT_MTA;
    return S_OK;
}

// IMessageFilter is a desktop interface. These pointers only use its IUnknown slots.
static HRESULT WINAPI BridgeCoRegisterMessageFilter(IUnknown* filter, IUnknown** previous)
{
    if (!GuestApartmentKey()) return CO_E_NOT_SUPPORTED;
    if (filter && !GuestComAddRef(filter)) return E_INVALIDARG;
    auto* replaced = std::exchange(g_staMessageFilter, filter);
    if (previous) *previous = replaced;
    else GuestComRelease(replaced);
    return S_OK;
}

static HRESULT WINAPI BridgeCoRegisterPSClsid(REFIID iid, REFCLSID clsid) try
{
    auto* loader = CurrentGuestModuleLoader();
    std::lock_guard<std::mutex> lock(g_classObjectsLock);
    const auto process = g_comProcesses.find(loader);
    if (process == g_comProcesses.end() || !GuestComInitializedLocked(loader)) return CO_E_NOTINITIALIZED;
    auto& entries = process->second.proxyClasses;
    const auto entry = std::find_if(entries.begin(), entries.end(), [&iid](const auto& pair) { return pair.first == iid; });
    if (entry == entries.end()) entries.emplace_back(iid, clsid);
    else entry->second = clsid;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoGetPSClsid(REFIID iid, CLSID* clsid) try
{
    auto* loader = CurrentGuestModuleLoader();
    {
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        const auto process = g_comProcesses.find(loader);
        if (process == g_comProcesses.end() || !GuestComInitializedLocked(loader)) return CO_E_NOTINITIALIZED;
        if (!clsid) return E_INVALIDARG;
        for (const auto& entry : process->second.proxyClasses)
        {
            if (entry.first != iid) continue;
            *clsid = entry.second;
            return S_OK;
        }
    }
    wchar_t guid[39]{};
    FormatGuestGuid(iid, guid, ARRAYSIZE(guid));
    std::wstring text;
    const HRESULT status = ReadGuestComString(std::wstring(L"Interface\\") + guid + L"\\ProxyStubClsid32", nullptr, &text);
    CLSID registered{};
    if (FAILED(status) || !ParseGuestGuid(text.c_str(), &registered)) return REGDB_E_IIDNOTREG;
    *clsid = registered;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoGetTreatAsClass(REFCLSID original, CLSID* replacement) try
{
    if (!replacement) return E_INVALIDARG;
    *replacement = original;
    std::wstring text;
    const HRESULT status = ReadGuestComString(GuestClsidKey(original) + L"\\TreatAs", nullptr, &text);
    if (status == REGDB_E_CLASSNOTREG) return S_FALSE;
    if (FAILED(status)) return status;
    CLSID redirected{};
    if (!ParseGuestGuid(text.c_str(), &redirected)) return CO_E_CLASSSTRING;
    *replacement = redirected;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoTreatAsClass(REFCLSID original, REFCLSID replacement) try
{
    const auto key = GuestClsidKey(original);
    HKEY classKey = nullptr;
    constexpr REGSAM access = KEY_READ | KEY_WRITE;
    LSTATUS opened = BridgeRegOpenKeyExW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + key).c_str(),
        0, access, &classKey);
    if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND)
        opened = BridgeRegOpenKeyExW(HKEY_CLASSES_ROOT, key.c_str(), 0, access, &classKey);
    if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND) return REGDB_E_CLASSNOTREG;
    if (opened != ERROR_SUCCESS) return REGDB_E_WRITEREGDB;
    const auto close = [](void* handle) { BridgeRegCloseKey(static_cast<HKEY>(handle)); };
    const std::unique_ptr<void, decltype(close)> classGuard(classKey, close);

    CLSID redirected = replacement;
    if (original == replacement)
    {
        std::wstring text;
        const HRESULT status = ReadGuestComString(GuestClsidKey(original) + L"\\AutoTreatAs", nullptr, &text);
        redirected = GUID{};
        CLSID automatic{};
        if (SUCCEEDED(status) && ParseGuestGuid(text.c_str(), &automatic)) redirected = automatic;
    }
    if (redirected == GUID{})
    {
        const LSTATUS removed = BridgeRegDeleteKeyW(classKey, L"TreatAs");
        return removed == ERROR_SUCCESS || removed == ERROR_FILE_NOT_FOUND || removed == ERROR_PATH_NOT_FOUND
            ? S_OK : REGDB_E_WRITEREGDB;
    }

    HKEY treatAs = nullptr;
    if (BridgeRegCreateKeyExW(classKey, L"TreatAs", 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE, nullptr, &treatAs, nullptr) != ERROR_SUCCESS) return REGDB_E_WRITEREGDB;
    const std::unique_ptr<void, decltype(close)> treatAsGuard(treatAs, close);
    wchar_t value[39]{};
    FormatGuestGuid(redirected, value, ARRAYSIZE(value));
    return BridgeRegSetValueExW(treatAs, nullptr, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(value), sizeof(value)) == ERROR_SUCCESS ? S_OK : REGDB_E_WRITEREGDB;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

namespace
{
    // The desktop SDK exposes these COWAIT constants outside the APP partition.
    constexpr DWORD ComWaitAll = 0x1;
    constexpr DWORD ComWaitAlertable = 0x2;
    constexpr DWORD ComWaitInputAvailable = 0x4;
    constexpr DWORD ComWaitDispatchCalls = 0x8;
    constexpr DWORD ComWaitDispatchWindows = 0x10;

    HRESULT FinishComWait(DWORD result, DWORD* index, bool sta)
    {
        if (result == WAIT_TIMEOUT && sta) return RPC_S_CALLPENDING;
        *index = result;
        if (result == WAIT_TIMEOUT) return RPC_S_CALLPENDING;
        if (result == WAIT_FAILED)
        {
            const DWORD error = BridgeGetLastError();
            return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
        }
        return S_OK;
    }
}

static HRESULT WINAPI BridgeCoWaitForMultipleHandles(DWORD flags, DWORD timeout, ULONG count,
    const HANDLE* handles, DWORD* index) try
{
    if (!index) return E_INVALIDARG;
    if ((flags & ComWaitDispatchWindows) && !(flags & ComWaitDispatchCalls)) return CO_E_NOT_SUPPORTED;
    constexpr DWORD allowed = ComWaitAll | ComWaitAlertable | ComWaitInputAvailable |
        ComWaitDispatchCalls | ComWaitDispatchWindows;
    if (!handles || count > MAXIMUM_WAIT_OBJECTS || (flags & ~allowed) || !count)
    {
        *index = 0;
        return handles && !count && !(flags & ~allowed) ? RPC_E_NO_SYNC : E_INVALIDARG;
    }

    const bool waitAll = (flags & ComWaitAll) != 0;
    const bool alertable = (flags & ComWaitAlertable) != 0;
    const bool sta = GuestApartmentKey() != 0;
    auto* windows = sta && !waitAll ? CurrentGuestWindowManager() : nullptr;
    if (!windows)
        return FinishComWait(BridgeWaitForMultipleObjectsEx(count, handles, waitAll, timeout, alertable), index, sta);

    std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> captured;
    if (!CaptureGuestWaitHandles(count, handles, captured.data())) return FinishComWait(WAIT_FAILED, index, sta);
    const auto queue = windows->CurrentGuestMessageQueue();
    if (!queue) return RPC_E_DISCONNECTED;
    const bool dispatchWindows = (flags & ComWaitDispatchWindows) != 0;
    const UINT wakeMask = dispatchWindows ? QS_ALLINPUT : QS_SENDMESSAGE;
    const bool inputAvailable = (flags & ComWaitInputAvailable) != 0;
    const auto inputReady = [&]()
    {
        const DWORD status = queue->GetStatus(wakeMask, false);
        return inputAvailable ? HIWORD(status) != 0 : ((HIWORD(status) & QS_SENDMESSAGE) || LOWORD(status));
    };
    struct RestoreQuit
    {
        bool pending = false;
        int exitCode = 0;
        ~RestoreQuit() { if (pending) BridgePostQuitMessage(exitCode); }
    } quit;
    const ULONGLONG start = ::GetTickCount64();
    DWORD remaining = timeout;
    for (;;)
    {
        const DWORD waited = WaitForGuestObjectsWithInput(count, captured.data(), false, remaining,
            alertable, inputReady);
        if (waited != WAIT_OBJECT_0 + count) return FinishComWait(waited, index, sta);
        if (timeout != INFINITE && ::GetTickCount64() - start >= timeout)
            return FinishComWait(BridgeWaitForMultipleObjectsEx(count, captured.data(), FALSE, 0, alertable), index, sta);

        GuestAbi::Message message{};
        const UINT peek = GuestAbi::PeekRemove | (dispatchWindows ? 0u : (QS_SENDMESSAGE << 16));
        // Peeking dispatches sent work. Ordinary posted messages stay queued
        // unless the caller explicitly requested window-message dispatch.
        for (unsigned dispatched = 0; dispatched < 32 && windows->PeekGuestMessage(&message, nullptr, 0, 0, peek); ++dispatched)
        {
            if (message.message == GuestAbi::WmQuit)
            {
                quit.pending = true;
                quit.exitCode = static_cast<int>(message.wParam);
            }
            else if (dispatchWindows)
            {
                windows->TranslateGuestMessage(&message);
                windows->DispatchGuestMessage(&message, nullptr);
            }
        }
        if (timeout != INFINITE)
        {
            const ULONGLONG elapsed = ::GetTickCount64() - start;
            remaining = elapsed >= timeout ? 0 : timeout - static_cast<DWORD>(elapsed);
        }
    }
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoWaitForMultipleObjects(DWORD flags, DWORD timeout, ULONG count,
    const HANDLE* handles, DWORD* index)
{
    if (!index) return E_INVALIDARG;
    *index = 0;
    constexpr DWORD dispatchCalls = 0x1, dispatchWindows = 0x2;
    constexpr ULONG maxHandles = 56;
    if ((flags & ~(dispatchCalls | dispatchWindows)) || count > maxHandles) return E_INVALIDARG;
    const DWORD waitFlags = ((flags & dispatchCalls) ? ComWaitDispatchCalls : 0) |
        ((flags & dispatchWindows) ? ComWaitDispatchWindows : 0);
    return BridgeCoWaitForMultipleHandles(waitFlags, timeout, count, handles, index);
}

void Win32Bridge::Bridge::ResetGuestComLogicalThread()
{
    g_hasLogicalThreadId = false;
    g_comThreadSequence = 0;
}

static DWORD WINAPI BridgeCoGetCurrentProcess()
{
    // OLE's identifier is scoped to the calling thread despite its name.
    while (!g_comThreadSequence) g_comThreadSequence = g_nextComThreadSequence.fetch_add(1, std::memory_order_relaxed);
    return g_comThreadSequence;
}

static HRESULT WINAPI BridgeCoGetCurrentLogicalThreadId(GUID* result)
{
    if (!result) return E_INVALIDARG;
    if (!g_hasLogicalThreadId)
    {
        const HRESULT status = ::CoCreateGuid(&g_logicalThreadId);
        if (FAILED(status)) return status;
        g_hasLogicalThreadId = true;
    }
    *result = g_logicalThreadId;
    return S_OK;
}

namespace
{
    // These guest vtables are defined by objidl.h in the desktop partition.
    struct GuestContextProperty;
    struct __declspec(uuid("000001c1-0000-0000-C000-000000000046")) GuestEnumContextProps : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE Next(ULONG, GuestContextProperty*, ULONG*) = 0;
        virtual HRESULT STDMETHODCALLTYPE Skip(ULONG) = 0;
        virtual HRESULT STDMETHODCALLTYPE Reset() = 0;
        virtual HRESULT STDMETHODCALLTYPE Clone(GuestEnumContextProps**) = 0;
        virtual HRESULT STDMETHODCALLTYPE Count(ULONG*) = 0;
    };
    struct __declspec(uuid("000001c0-0000-0000-C000-000000000046")) GuestContext : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE SetProperty(REFGUID, DWORD, IUnknown*) = 0;
        virtual HRESULT STDMETHODCALLTYPE RemoveProperty(REFGUID) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetProperty(REFGUID, DWORD*, IUnknown**) = 0;
        virtual HRESULT STDMETHODCALLTYPE EnumContextProps(GuestEnumContextProps**) = 0;
    };
    struct __declspec(uuid("000001c6-0000-0000-C000-000000000046")) GuestObjectContext : GuestContext
    {
        virtual void STDMETHODCALLTYPE Reserved1() = 0;
        virtual void STDMETHODCALLTYPE Reserved2() = 0;
        virtual void STDMETHODCALLTYPE Reserved3() = 0;
        virtual void STDMETHODCALLTYPE Reserved4() = 0;
        virtual void STDMETHODCALLTYPE Reserved5() = 0;
        virtual void STDMETHODCALLTYPE Reserved6() = 0;
        virtual void STDMETHODCALLTYPE Reserved7() = 0;
    };
    enum class GuestThreadType : int { BlockMessages, ProcessMessages };
    struct __declspec(uuid("000001ce-0000-0000-C000-000000000046")) GuestComThreadingInfo : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE GetCurrentApartmentType(APTTYPE*) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetCurrentThreadType(GuestThreadType*) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetCurrentLogicalThreadId(GUID*) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetCurrentLogicalThreadId(REFGUID) = 0;
    };

    class EmptyContextProperties final : public GuestEnumContextProps
    {
    public:
        static HRESULT Create(GuestEnumContextProps** result)
        {
            if (!result) return E_POINTER;
            *result = new (std::nothrow) EmptyContextProperties;
            return *result ? S_OK : E_OUTOFMEMORY;
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(GuestEnumContextProps)) return E_NOINTERFACE;
            *result = static_cast<GuestEnumContextProps*>(this);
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
        HRESULT STDMETHODCALLTYPE Next(ULONG count, GuestContextProperty* properties, ULONG* fetched) override
        {
            if (fetched) *fetched = 0;
            if (count && (!properties || (!fetched && count != 1))) return E_POINTER;
            return count ? S_FALSE : S_OK;
        }
        HRESULT STDMETHODCALLTYPE Skip(ULONG count) override { return count ? S_FALSE : S_OK; }
        HRESULT STDMETHODCALLTYPE Reset() override { return S_OK; }
        HRESULT STDMETHODCALLTYPE Clone(GuestEnumContextProps** result) override { return Create(result); }
        HRESULT STDMETHODCALLTYPE Count(ULONG* count) override
        {
            if (!count) return E_POINTER;
            *count = 0;
            return S_OK;
        }
    private:
        std::atomic<ULONG> m_refs{1};
    };

    GuestComContext** CurrentComContextSlotLocked()
    {
        auto* loader = CurrentGuestModuleLoader();
        const auto process = g_comProcesses.find(loader);
        if (process == g_comProcesses.end() || !GuestComInitializedLocked(loader)) return nullptr;
        return GuestApartmentKey() ? &g_staContext : &process->second.mtaContext;
    }

    class GuestComContext final : public GuestObjectContext, public GuestComThreadingInfo, public IContextCallback
    {
    public:
        GuestComContext(GuestModuleLoader* process, DWORD thread) : m_process(process), m_thread(thread) {}

        void Disconnect() { m_connected = false; }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (iid == __uuidof(GuestContext)) *result = static_cast<GuestContext*>(this);
            else if (iid == __uuidof(IUnknown) || iid == __uuidof(GuestObjectContext))
                *result = static_cast<GuestObjectContext*>(this);
            else if (iid == __uuidof(GuestComThreadingInfo)) *result = static_cast<GuestComThreadingInfo*>(this);
            else if (iid == __uuidof(IContextCallback)) *result = static_cast<IContextCallback*>(this);
            else return E_NOINTERFACE;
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
        HRESULT STDMETHODCALLTYPE GetCurrentApartmentType(APTTYPE* type) override
        {
            APTTYPEQUALIFIER qualifier{};
            return BridgeCoGetApartmentType(type, &qualifier);
        }
        HRESULT STDMETHODCALLTYPE GetCurrentThreadType(GuestThreadType* type) override
        {
            if (!type) return E_POINTER;
            APTTYPE apartment = APTTYPE_CURRENT;
            const HRESULT status = GetCurrentApartmentType(&apartment);
            if (SUCCEEDED(status)) *type = (apartment == APTTYPE_STA || apartment == APTTYPE_MAINSTA)
                ? GuestThreadType::ProcessMessages : GuestThreadType::BlockMessages;
            return status;
        }
        HRESULT STDMETHODCALLTYPE GetCurrentLogicalThreadId(GUID* result) override
        {
            return BridgeCoGetCurrentLogicalThreadId(result);
        }
        HRESULT STDMETHODCALLTYPE SetCurrentLogicalThreadId(REFGUID id) override
        {
            g_logicalThreadId = id;
            g_hasLogicalThreadId = true;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE ContextCallback(PFNCONTEXTCALL callback, ComCallData* data, REFIID iid,
            int method, IUnknown* reserved) override
        {
            if (!callback || !data || iid == __uuidof(IUnknown) || method < 3 || reserved) return E_INVALIDARG;
            if (!m_connected || CurrentGuestModuleLoader() != m_process) return RPC_E_DISCONNECTED;
            bool sameContext = false;
            {
                std::lock_guard<std::mutex> lock(g_classObjectsLock);
                const auto current = CurrentComContextSlotLocked();
                if (!current) return CO_E_NOTINITIALIZED;
                sameContext = *current == this;
            }
            if (sameContext) return callback(data);
            if (!m_thread) return RPC_E_WRONG_THREAD;
            const auto windows = CurrentGuestWindowManager();
            if (!windows) return RPC_E_DISCONNECTED;
            ContextInvocation invocation{this, callback, data};
            return windows->InvokeGuestThreadCallback(m_thread, InvokeInContext, &invocation);
        }
        HRESULT STDMETHODCALLTYPE SetProperty(REFGUID, DWORD, IUnknown*) override { return E_FAIL; }
        HRESULT STDMETHODCALLTYPE RemoveProperty(REFGUID) override { return E_FAIL; }
        HRESULT STDMETHODCALLTYPE GetProperty(REFGUID, DWORD* flags, IUnknown** value) override
        {
            if (!flags || !value) return E_POINTER;
            *value = nullptr;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE EnumContextProps(GuestEnumContextProps** result) override
        {
            return EmptyContextProperties::Create(result);
        }
        void STDMETHODCALLTYPE Reserved1() override {}
        void STDMETHODCALLTYPE Reserved2() override {}
        void STDMETHODCALLTYPE Reserved3() override {}
        void STDMETHODCALLTYPE Reserved4() override {}
        void STDMETHODCALLTYPE Reserved5() override {}
        void STDMETHODCALLTYPE Reserved6() override {}
        void STDMETHODCALLTYPE Reserved7() override {}
    private:
        struct ContextInvocation
        {
            GuestComContext* context;
            PFNCONTEXTCALL callback;
            ComCallData* data;
        };
        static HRESULT CALLBACK InvokeInContext(void* argument)
        {
            const auto& invocation = *static_cast<ContextInvocation*>(argument);
            {
                std::lock_guard<std::mutex> lock(g_classObjectsLock);
                const auto current = CurrentComContextSlotLocked();
                if (!current || *current != invocation.context) return RPC_E_DISCONNECTED;
            }
            return invocation.callback(invocation.data);
        }

        std::atomic<ULONG> m_refs{1};
        std::atomic<bool> m_connected{true};
        GuestModuleLoader* const m_process;
        const DWORD m_thread;
    };

    void RetireGuestComContext(GuestComContext*& context)
    {
        if (auto* retired = std::exchange(context, nullptr))
        {
            retired->Disconnect();
            retired->Release();
        }
    }

    HRESULT GetCurrentComContextLocked(GuestComContext** result)
    {
        const auto context = CurrentComContextSlotLocked();
        if (!context) return CO_E_NOTINITIALIZED;
        if (!*context)
        {
            const DWORD thread = GuestApartmentKey() ? BridgeGetCurrentThreadId() : 0;
            *context = new (std::nothrow) GuestComContext(CurrentGuestModuleLoader(), thread);
        }
        *result = *context;
        return *result ? S_OK : E_OUTOFMEMORY;
    }

    void EnsureComStaMessageQueue()
    {
        if (GuestApartmentKey())
        {
            if (auto* windows = CurrentGuestWindowManager()) windows->CurrentGuestMessageQueue();
        }
    }
}

static HRESULT WINAPI BridgeCoGetContextToken(ULONG_PTR* token) try
{
    if (!token) return E_POINTER;
    EnsureComStaMessageQueue();
    std::lock_guard<std::mutex> lock(g_classObjectsLock);
    GuestComContext* context = nullptr;
    const HRESULT status = GetCurrentComContextLocked(&context);
    if (SUCCEEDED(status)) *token = reinterpret_cast<ULONG_PTR>(static_cast<GuestObjectContext*>(context));
    return status;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoGetObjectContext(REFIID iid, void** result) try
{
    if (!result) return E_POINTER;
    *result = nullptr;
    EnsureComStaMessageQueue();
    std::lock_guard<std::mutex> lock(g_classObjectsLock);
    GuestComContext* context = nullptr;
    const HRESULT status = GetCurrentComContextLocked(&context);
    return FAILED(status) ? status : context->QueryInterface(iid, result);
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoIncrementMTAUsage(CO_MTA_USAGE_COOKIE* cookie) try
{
    if (!cookie) return E_INVALIDARG;
    *cookie = nullptr;
    auto* loader = CurrentGuestModuleLoader();
    if (!loader) return CO_E_NOTINITIALIZED;
    std::lock_guard<std::mutex> lock(g_classObjectsLock);
    auto& process = g_comProcesses[loader];
    do { ++g_nextMtaCookie; }
    while (!g_nextMtaCookie || g_mtaUsageCookies.count(g_nextMtaCookie));
    g_mtaUsageCookies.emplace(g_nextMtaCookie, loader);
    ++process.mtaHolds;
    *cookie = reinterpret_cast<CO_MTA_USAGE_COOKIE>(g_nextMtaCookie);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoDecrementMTAUsage(CO_MTA_USAGE_COOKIE cookie)
{
    auto* loader = CurrentGuestModuleLoader();
    std::list<std::shared_ptr<RegisteredGuestClass>> revoked;
    {
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        const auto hold = g_mtaUsageCookies.find(reinterpret_cast<ULONG_PTR>(cookie));
        if (!loader || hold == g_mtaUsageCookies.end() || hold->second != loader) return E_INVALIDARG;
        const auto process = g_comProcesses.find(loader);
        g_mtaUsageCookies.erase(hold);
        if (!--process->second.mtaHolds && !process->second.mtaThreads)
        {
            RetireGuestComContext(process->second.mtaContext);
            constexpr DWORD mta = 0;
            RetireGuestClassObjects(loader, &mta, revoked);
            if (!process->second.staThreads) process->second.proxyClasses.clear();
        }
    }
    return S_OK;
}

static HRESULT WINAPI BridgeCoRegisterClassObject(REFCLSID clsid, IUnknown* object, DWORD contexts, DWORD flags,
    DWORD* cookie) try
{
    if (!cookie) return E_INVALIDARG;
    *cookie = 0;
    constexpr DWORD supportedContexts = CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER;
    constexpr DWORD supportedFlags = REGCLS_MULTIPLEUSE | REGCLS_MULTI_SEPARATE | REGCLS_SUSPENDED;
    const DWORD use = flags & (REGCLS_MULTIPLEUSE | REGCLS_MULTI_SEPARATE);
    if (!object || !contexts || (contexts & ~supportedContexts) || (flags & ~supportedFlags) ||
        use == (REGCLS_MULTIPLEUSE | REGCLS_MULTI_SEPARATE)) return E_INVALIDARG;
    auto* loader = CurrentGuestModuleLoader();
    if (!loader || !GuestComInitialized()) return CO_E_NOTINITIALIZED;
    if (use == REGCLS_MULTIPLEUSE && (contexts & CLSCTX_LOCAL_SERVER)) contexts |= CLSCTX_INPROC_SERVER;

    auto registration = std::make_shared<RegisteredGuestClass>();
    if (!GuestComAddRef(object)) return CO_E_ERRORINDLL;
    registration->object = object;
    registration->loader = loader;
    registration->clsid = clsid;
    registration->contexts = contexts;
    registration->apartment = GuestApartmentKey();
    registration->flags = use;
    registration->suspended = (flags & REGCLS_SUSPENDED) != 0;
    {
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        if (!GuestComInitializedLocked(loader)) return CO_E_NOTINITIALIZED;
        do { ++g_nextClassCookie; }
        while (!g_nextClassCookie || std::any_of(g_classObjects.begin(), g_classObjects.end(), [](const auto& entry)
            { return entry->cookie == g_nextClassCookie; }));
        registration->cookie = g_nextClassCookie;
        g_classObjects.push_front(registration);
        *cookie = registration->cookie;
    }
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCoRevokeClassObject(DWORD cookie)
{
    auto* loader = CurrentGuestModuleLoader();
    if (!loader || !GuestComInitialized()) return CO_E_NOTINITIALIZED;
    std::shared_ptr<RegisteredGuestClass> revoked;
    {
        std::lock_guard<std::mutex> lock(g_classObjectsLock);
        for (auto entry = g_classObjects.begin(); entry != g_classObjects.end(); ++entry)
        {
            if ((*entry)->loader != loader || (*entry)->cookie != cookie) continue;
            if ((*entry)->apartment != GuestApartmentKey()) return RPC_E_WRONG_THREAD;
            revoked = std::move(*entry);
            g_classObjects.erase(entry);
            break;
        }
    }
    return S_OK;
}

static HRESULT SetGuestClassRegistrationSuspended(bool suspended)
{
    auto* loader = CurrentGuestModuleLoader();
    if (!loader || !GuestComInitialized()) return CO_E_NOTINITIALIZED;
    std::lock_guard<std::mutex> lock(g_classObjectsLock);
    for (const auto& entry : g_classObjects)
        if (entry->loader == loader) entry->suspended = suspended;
    return S_OK;
}

static HRESULT WINAPI BridgeCoSuspendClassObjects() { return SetGuestClassRegistrationSuspended(true); }
static HRESULT WINAPI BridgeCoResumeClassObjects() { return SetGuestClassRegistrationSuspended(false); }

static HRESULT WINAPI BridgeCoGetClassObject(REFCLSID clsid, DWORD context, LPVOID server,
    REFIID iid, LPVOID* result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (server) return E_NOTIMPL;
    const bool initialized = GuestComInitialized();
    if (initialized)
    {
        bool matched = false;
        const HRESULT status = LookupRegisteredGuestClass(clsid, context, iid, result, &matched);
        if (matched) return status;
    }
    if (!(context & CLSCTX_INPROC_SERVER)) return REGDB_E_CLASSNOTREG;
    if (IsEqualGUID(clsid, GuestClsidShellLink) || IsGuestFileDialogClass(clsid) || IsGuestWicFactoryClass(clsid))
    {
        auto factory = new (std::nothrow) GuestBuiltinClassFactory(clsid);
        if (!factory) return E_OUTOFMEMORY;
        const HRESULT status = factory->QueryInterface(iid, result);
        factory->Release();
        return status;
    }
    if (!initialized) return CO_E_NOTINITIALIZED;
    const std::wstring key = GuestClsidKey(clsid) + L"\\InprocServer32";
    std::wstring path;
    DWORD type = REG_NONE;
    HRESULT status = ReadGuestComString(key, nullptr, &path, &type);
    if (FAILED(status)) return status;
    if (path.empty()) return REGDB_E_CLASSNOTREG;
    if (type == REG_EXPAND_SZ)
    {
        const DWORD required = BridgeExpandEnvironmentStringsW(path.c_str(), nullptr, 0);
        if (!required || required > 32768) return REGDB_E_READREGDB;
        std::vector<wchar_t> expanded(required);
        const DWORD count = BridgeExpandEnvironmentStringsW(path.c_str(), expanded.data(), required);
        if (!count || count > required) return REGDB_E_READREGDB;
        path.assign(expanded.data());
    }
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"')
        path = path.substr(1, path.size() - 2);
    std::wstring threading;
    status = ReadGuestComString(key, L"ThreadingModel", &threading);
    if (FAILED(status) && status != REGDB_E_CLASSNOTREG) return status;
    const bool apartment = threading.empty() || _wcsicmp(threading.c_str(), L"Apartment") == 0;
    const bool free = _wcsicmp(threading.c_str(), L"Free") == 0;
    const bool sta = GuestApartmentKey() != 0;
    if ((apartment && !sta) || (free && sta))
        return RPC_E_WRONG_THREAD;
    if (!apartment && !free && _wcsicmp(threading.c_str(), L"Both") != 0 &&
        _wcsicmp(threading.c_str(), L"Neutral") != 0) return REGDB_E_READREGDB;

    GuestModuleLoader* loader = CurrentGuestModuleLoader();
    if (!loader) return CO_E_DLLNOTFOUND;
    ImportedSymbol symbol;
    symbol.library = path;
    symbol.name = L"DllGetClassObject";
    DWORD error = ERROR_SUCCESS;
    // ResolveImport retains a process reference. Class objects and instances
    // may outlive this call, so their server must remain mapped until teardown.
    const auto resolution = loader->ResolveImport(symbol, 0, &error);
    if (!resolution.targetAddress)
    {
        RuntimeDiagnostics::Record(L"COM ACTIVATION FAILED: " + key + L" -> " + path +
            L" error=" + std::to_wstring(error) + L" reason='" + resolution.note + L"'.");
        return error == ERROR_MOD_NOT_FOUND ? CO_E_DLLNOTFOUND : CO_E_ERRORINDLL;
    }
    status = CallGuestClassObject(reinterpret_cast<GuestDllGetClassObject>(resolution.targetAddress),
        clsid, iid, result);
    if (SUCCEEDED(status) && !*result) return E_UNEXPECTED;
    RuntimeDiagnostics::Record(L"COM ACTIVATION: " + key + L" -> " + path +
        L" HRESULT=" + std::to_wstring(static_cast<unsigned long>(status)) + L".");
    return status;
}

HRESULT WINAPI Win32Bridge::Bridge::BridgeCoCreateInstance(REFCLSID clsid, LPUNKNOWN outer,
    DWORD context, REFIID iid, LPVOID* result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    CLSID requested = clsid;
    if (CurrentGuestModuleLoader()) BridgeCoGetTreatAsClass(clsid, &requested);
    IClassFactory* factory = nullptr;
    HRESULT status = BridgeCoGetClassObject(requested, context, nullptr, __uuidof(IClassFactory),
        reinterpret_cast<void**>(&factory));
    if (FAILED(status)) return status;
    status = CallGuestFactory(factory, outer, iid, result);
    GuestComRelease(factory);
    if (SUCCEEDED(status) && !*result) return E_UNEXPECTED;
    return status;
}

static HRESULT WINAPI BridgeCLSIDFromProgID(LPCOLESTR progId, LPCLSID clsid)
{
    if (!clsid) return E_POINTER;
    *clsid = GUID{};
    if (!progId || !*progId) return CO_E_CLASSSTRING;
    std::wstring current(progId);
    std::vector<std::wstring> visited;
    while (visited.size() < 16)
    {
        for (const auto& previous : visited)
            if (_wcsicmp(previous.c_str(), current.c_str()) == 0) return CO_E_CLASSSTRING;
        visited.push_back(current);
        std::wstring text;
        HRESULT status = ReadGuestComString(current + L"\\CLSID", nullptr, &text);
        if (SUCCEEDED(status)) return ParseGuestGuid(text.c_str(), clsid) ? S_OK : CO_E_CLASSSTRING;
        if (status != REGDB_E_CLASSNOTREG) return status;
        status = ReadGuestComString(current + L"\\CurVer", nullptr, &text);
        if (FAILED(status)) return status;
        if (text.empty()) return CO_E_CLASSSTRING;
        current = std::move(text);
    }
    return CO_E_CLASSSTRING;
}

namespace
{
    std::wstring_view TrimFileTypeField(std::wstring_view value)
    {
        while (!value.empty() && std::iswspace(value.front())) value.remove_prefix(1);
        while (!value.empty() && std::iswspace(value.back())) value.remove_suffix(1);
        return value;
    }

    int FileTypeNibble(wchar_t hex)
    {
        if (hex >= L'0' && hex <= L'9') return hex - L'0';
        if (hex >= L'a' && hex <= L'f') return hex - L'a' + 10;
        if (hex >= L'A' && hex <= L'F') return hex - L'A' + 10;
        return -1;
    }

    bool ReadFileTypeNumber(std::wstring_view field, LONGLONG* number)
    {
        if (field.empty()) return false;
        const bool negative = field.front() == L'-';
        if (negative || field.front() == L'+') field.remove_prefix(1);
        unsigned base = 10;
        if (field.size() >= 2 && field[0] == L'0' && (field[1] == L'x' || field[1] == L'X'))
        {
            base = 16;
            field.remove_prefix(2);
        }
        if (field.empty()) return false;
        const ULONGLONG limit = static_cast<ULONGLONG>((std::numeric_limits<LONGLONG>::max)()) + negative;
        ULONGLONG parsed = 0;
        for (const wchar_t digit : field)
        {
            const unsigned value = static_cast<unsigned>(FileTypeNibble(digit));
            if (value >= base || parsed > (limit - value) / base) return false;
            parsed = parsed * base + value;
        }
        if (negative && parsed > static_cast<ULONGLONG>((std::numeric_limits<LONGLONG>::max)()))
            *number = (std::numeric_limits<LONGLONG>::min)();
        else
            *number = negative ? -static_cast<LONGLONG>(parsed) : static_cast<LONGLONG>(parsed);
        return true;
    }

    int ReadFileTypeByte(std::wstring_view field, size_t offset)
    {
        const int high = FileTypeNibble(field[offset * 2]);
        const int low = FileTypeNibble(field[offset * 2 + 1]);
        return high < 0 || low < 0 ? -1 : (high << 4) | low;
    }

    bool MatchFileTypeEntry(ILockBytes* file, ULONGLONG size, std::wstring_view entry)
    {
        std::array<std::wstring_view, 4> fields{};
        size_t fieldCount = 0;
        for (;;)
        {
            if (fieldCount == fields.size()) return false;
            const size_t comma = entry.find(L',');
            fields[fieldCount++] = TrimFileTypeField(entry.substr(0, comma));
            if (comma == std::wstring_view::npos) break;
            entry.remove_prefix(comma + 1);
        }
        if (fieldCount < 3) return false;
        const auto mask = fieldCount == 4 ? fields[2] : std::wstring_view{};
        const auto value = fields[fieldCount - 1];
        LONGLONG offset = 0, length = 0;
        if (!ReadFileTypeNumber(fields[0], &offset) || !ReadFileTypeNumber(fields[1], &length) || length <= 0 ||
            (value.size() % 2) || value.size() / 2 != static_cast<ULONGLONG>(length) ||
            (!mask.empty() && mask.size() != value.size())) return false;
        const ULONGLONG distance = offset < 0 ? static_cast<ULONGLONG>(-(offset + 1)) + 1 : static_cast<ULONGLONG>(offset);
        if (distance > size) return false;
        ULARGE_INTEGER position{};
        position.QuadPart = offset < 0 ? size - distance : distance;
        if (static_cast<ULONGLONG>(length) > size - position.QuadPart) return false;

        std::vector<BYTE> bytes(static_cast<size_t>(length));
        ULONG read = 0;
        const auto requested = static_cast<ULONG>(bytes.size());
        if (FAILED(file->ReadAt(position, bytes.data(), requested, &read)) || read != requested) return false;
        for (size_t index = 0; index < bytes.size(); ++index)
        {
            const int filter = mask.empty() ? 0xff : ReadFileTypeByte(mask, index);
            const int expected = ReadFileTypeByte(value, index);
            if (filter < 0 || expected < 0 || (bytes[index] & filter) != expected) return false;
        }
        return true;
    }

    bool IsFileTypeEntryName(std::wstring_view name)
    {
        return !name.empty() && std::all_of(name.begin(), name.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
    }

    bool MatchFileTypeClass(HKEY key, ILockBytes* file, ULONGLONG size)
    {
        bool found = false;
        for (bool subkeys : {false, true})
        {
            for (DWORD index = 0;; ++index)
            {
                wchar_t name[16]{};
                DWORD count = ARRAYSIZE(name);
                const LSTATUS enumerated = subkeys
                    ? BridgeRegEnumKeyExW(key, index, name, &count, nullptr, nullptr, nullptr, nullptr)
                    : BridgeRegEnumValueW(key, index, name, &count, nullptr, nullptr, nullptr, nullptr);
                if (enumerated == ERROR_NO_MORE_ITEMS) break;
                if (enumerated == ERROR_MORE_DATA) continue;
                if (enumerated != ERROR_SUCCESS) return false;
                if (!IsFileTypeEntryName(std::wstring_view(name, count))) continue;
                std::wstring entry;
                const HRESULT read = subkeys ? ReadGuestComStringFromRoot(key, name, nullptr, &entry)
                    : ReadGuestComValue(key, name, &entry);
                if (FAILED(read) || !MatchFileTypeEntry(file, size, entry)) return false;
                found = true;
            }
        }
        return found;
    }

    bool MatchFileTypeRoot(HKEY root, LPCWSTR path, ILockBytes* file, ULONGLONG size, CLSID* clsid)
    {
        HKEY types = nullptr;
        if (BridgeRegOpenKeyExW(root, path, 0, KEY_READ, &types) != ERROR_SUCCESS) return false;
        const auto close = [](void* key) { BridgeRegCloseKey(static_cast<HKEY>(key)); };
        const std::unique_ptr<void, decltype(close)> typesGuard(types, close);
        for (DWORD index = 0;; ++index)
        {
            wchar_t name[39]{};
            DWORD count = ARRAYSIZE(name);
            const LSTATUS enumerated = BridgeRegEnumKeyExW(types, index, name, &count, nullptr, nullptr, nullptr, nullptr);
            if (enumerated == ERROR_MORE_DATA) continue;
            if (enumerated != ERROR_SUCCESS) return false;
            CLSID entry{};
            if (!ParseGuestGuid(name, &entry)) continue;
            HKEY key = nullptr;
            if (BridgeRegOpenKeyExW(types, name, 0, KEY_READ, &key) != ERROR_SUCCESS) continue;
            const std::unique_ptr<void, decltype(close)> classGuard(key, close);
            if (!MatchFileTypeClass(key, file, size)) continue;
            *clsid = entry;
            return true;
        }
    }

    bool FindGuestFileType(ILockBytes* file, CLSID* clsid)
    {
        STATSTG info{};
        if (FAILED(file->Stat(&info, STATFLAG_NONAME))) return false;
        return MatchFileTypeRoot(HKEY_CURRENT_USER, L"Software\\Classes\\FileType", file, info.cbSize.QuadPart, clsid) ||
            MatchFileTypeRoot(HKEY_CLASSES_ROOT, L"FileType", file, info.cbSize.QuadPart, clsid);
    }
}

static HRESULT WINAPI BridgeGetClassFile(LPCOLESTR path, CLSID* clsid) try
{
    if (!path || !clsid) return E_INVALIDARG;
    ILockBytes* bytes = nullptr;
    if (SUCCEEDED(OpenGuestFileLockBytes(path, STGM_READ | STGM_SHARE_DENY_NONE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &bytes)))
    {
        std::unique_ptr<ILockBytes, decltype(&GuestComRelease)> file(bytes, GuestComRelease);
        if (::StgIsStorageILockBytes(file.get()) == S_OK)
        {
            file.reset();
            IStorage* storage = nullptr;
            const HRESULT opened = BridgeStgOpenStorage(path, nullptr, STGM_READ | STGM_SHARE_DENY_WRITE,
                nullptr, 0, &storage);
            if (FAILED(opened)) return opened;
            const HRESULT read = ::ReadClassStg(storage, clsid);
            storage->Release();
            return read;
        }
        if (FindGuestFileType(file.get(), clsid)) return S_OK;
    }

    const std::wstring name(path);
    const size_t separator = name.find_last_of(L"\\/");
    const size_t dot = name.rfind(L'.');
    if (dot != std::wstring::npos && dot + 1 < name.size() &&
        (separator == std::wstring::npos || dot > separator))
    {
        std::wstring progId;
        CLSID associated{};
        if (SUCCEEDED(ReadGuestComString(name.substr(dot), nullptr, &progId)) &&
            BridgeCLSIDFromProgID(progId.c_str(), &associated) == S_OK)
        {
            *clsid = associated;
            return S_OK;
        }
    }
    return BridgeGetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES ? MK_E_CANTOPENFILE : MK_E_INVALIDEXTENSION;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

static HRESULT WINAPI BridgeCLSIDFromString(LPCOLESTR text, LPCLSID clsid)
{
    if (!clsid) return E_INVALIDARG;
    *clsid = GUID{};
    if (!text) return S_OK;
    if (text[0] == L'{') return ParseGuestGuid(text, clsid) ? S_OK : CO_E_CLASSSTRING;
    return BridgeCLSIDFromProgID(text, clsid);
}
static HRESULT WINAPI BridgeIIDFromString(LPCOLESTR text, IID* iid)
{
    if (!iid) return E_INVALIDARG;
    *iid = GUID{};
    if (!text) return S_OK;
    return ParseGuestGuid(text, iid) ? S_OK : CO_E_IIDSTRING;
}
static int WINAPI BridgeStringFromGUID2(REFGUID guid, LPOLESTR text, int count)
{ return FormatGuestGuid(guid, text, count); }
static HRESULT WINAPI BridgeStringFromCLSID(REFCLSID clsid, LPOLESTR* text)
{
    if (!text) return E_POINTER;
    *text = static_cast<LPOLESTR>(BridgeCoTaskMemAlloc(39 * sizeof(wchar_t)));
    if (!*text) return E_OUTOFMEMORY;
    FormatGuestGuid(clsid, *text, 39);
    return S_OK;
}
static HRESULT WINAPI BridgeProgIDFromCLSID(REFCLSID clsid, LPOLESTR* result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    std::wstring text;
    const HRESULT status = ReadGuestComString(GuestClsidKey(clsid) + L"\\ProgID", nullptr, &text);
    if (FAILED(status)) return status;
    *result = static_cast<LPOLESTR>(BridgeCoTaskMemAlloc((text.size() + 1) * sizeof(wchar_t)));
    if (!*result) return E_OUTOFMEMORY;
    std::memcpy(*result, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    return S_OK;
}
static HRESULT WINAPI BridgeCoCreateGuid(GUID* guid)
{
    if (!guid) return E_INVALIDARG;
    const NTSTATUS status = ::BCryptGenRandom(nullptr, reinterpret_cast<BYTE*>(guid), sizeof(*guid),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(status)) { *guid = GUID{}; return E_FAIL; }
    guid->Data3 = static_cast<USHORT>((guid->Data3 & 0x0fff) | 0x4000);
    guid->Data4[0] = static_cast<BYTE>((guid->Data4[0] & 0x3f) | 0x80);
    return S_OK;
}
static LPVOID WINAPI BridgeCoTaskMemRealloc(LPVOID memory, SIZE_T bytes)
{ return ::CoTaskMemRealloc(memory, bytes); }
struct GuestMultiQi
{
    const IID* iid;
    IUnknown* object;
    HRESULT result;
};

namespace
{
    HRESULT QueryGuestComInterface(IUnknown* object, REFIID iid, void** result)
    {
        __try { return object->QueryInterface(iid, result); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *result = nullptr; return CO_E_ERRORINDLL; }
    }

    bool InitializeGuestMultiQi(DWORD count, GuestMultiQi* interfaces)
    {
        if (!count || !interfaces) return false;
        bool valid = true;
        for (DWORD index = 0; index < count; ++index)
        {
            interfaces[index].object = nullptr;
            interfaces[index].result = E_NOINTERFACE;
            valid = valid && interfaces[index].iid;
        }
        return valid;
    }

    HRESULT CompleteGuestMultiQi(IUnknown* object, HRESULT status, DWORD count, GuestMultiQi* interfaces)
    {
        const std::unique_ptr<IUnknown, decltype(&GuestComRelease)> owned(object, GuestComRelease);
        if (FAILED(status))
        {
            for (DWORD index = 0; index < count; ++index) interfaces[index].result = status;
            return status;
        }
        DWORD succeeded = 0;
        for (DWORD index = 0; index < count; ++index)
        {
            auto& query = interfaces[index];
            query.result = QueryGuestComInterface(object, *query.iid, reinterpret_cast<void**>(&query.object));
            if (SUCCEEDED(query.result) && !query.object) query.result = E_UNEXPECTED;
            if (SUCCEEDED(query.result)) ++succeeded;
        }
        if (!succeeded) return E_NOINTERFACE;
        return succeeded == count ? S_OK : CO_S_NOTALLINTERFACES;
    }

    struct GuestIPersistStorage : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE GetClassID(CLSID*) = 0;
        virtual HRESULT STDMETHODCALLTYPE IsDirty() = 0;
        virtual HRESULT STDMETHODCALLTYPE InitNew(IStorage*) = 0;
        virtual HRESULT STDMETHODCALLTYPE Load(IStorage*) = 0;
        virtual HRESULT STDMETHODCALLTYPE Save(IStorage*, BOOL) = 0;
        virtual HRESULT STDMETHODCALLTYPE SaveCompleted(IStorage*) = 0;
        virtual HRESULT STDMETHODCALLTYPE HandsOffStorage() = 0;
    };
    constexpr IID GuestIidPersistStorage{0x0000010a, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};

    HRESULT ReadGuestStorageClass(IStorage* storage, CLSID* clsid)
    {
        __try { return ::ReadClassStg(storage, clsid); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return CO_E_ERRORINDLL; }
    }

    template<typename Interface, typename... Args>
    HRESULT LoadGuestPersistence(Interface* persist, Args... args)
    {
        __try { return persist->Load(args...); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return CO_E_ERRORINDLL; }
    }

    template<typename Interface, typename... Args>
    HRESULT InitializeGuestPersistence(IUnknown* object, REFIID iid, Args... args)
    {
        Interface* persist = nullptr;
        const HRESULT query = QueryGuestComInterface(object, iid, reinterpret_cast<void**>(&persist));
        if (FAILED(query)) return query;
        if (!persist) return E_UNEXPECTED;
        const HRESULT loaded = LoadGuestPersistence(persist, args...);
        GuestComRelease(persist);
        return loaded;
    }

    HRESULT CreateGuestMultiQiObject(REFCLSID clsid, IUnknown* outer, DWORD context, void* server,
        DWORD count, const GuestMultiQi* interfaces, IUnknown** object)
    {
        if (server) return E_NOTIMPL;
        if (outer && (count != 1 || *interfaces[0].iid != __uuidof(IUnknown))) return E_INVALIDARG;
        return BridgeCoCreateInstance(clsid, outer, context, __uuidof(IUnknown), reinterpret_cast<void**>(object));
    }
}

static HRESULT WINAPI BridgeCoCreateInstanceEx(REFCLSID clsid, IUnknown* outer, DWORD context,
    LPVOID server, DWORD count, GuestMultiQi* interfaces)
{
    if (!InitializeGuestMultiQi(count, interfaces)) return E_INVALIDARG;
    IUnknown* object = nullptr;
    const HRESULT status = CreateGuestMultiQiObject(clsid, outer, context, server, count, interfaces, &object);
    return CompleteGuestMultiQi(object, status, count, interfaces);
}

static HRESULT WINAPI BridgeCoGetInstanceFromFile(void* server, const CLSID* clsid, IUnknown* outer,
    DWORD context, DWORD mode, LPCOLESTR path, DWORD count, GuestMultiQi* interfaces)
{
    if (!InitializeGuestMultiQi(count, interfaces) || !path) return E_INVALIDARG;
    CLSID identified{};
    HRESULT status = clsid ? S_OK : BridgeGetClassFile(path, &identified);
    IUnknown* object = nullptr;
    if (SUCCEEDED(status))
        status = CreateGuestMultiQiObject(clsid ? *clsid : identified, outer, context, server, count, interfaces, &object);
    if (SUCCEEDED(status)) status = InitializeGuestPersistence<GuestIPersistFile>(object, GuestIidPersistFile, path, mode);
    return CompleteGuestMultiQi(object, status, count, interfaces);
}

static HRESULT WINAPI BridgeCoGetInstanceFromIStorage(void* server, const CLSID* clsid, IUnknown* outer,
    DWORD context, IStorage* storage, DWORD count, GuestMultiQi* interfaces)
{
    if (!InitializeGuestMultiQi(count, interfaces) || !storage) return E_INVALIDARG;
    CLSID identified{};
    HRESULT status = clsid ? S_OK : ReadGuestStorageClass(storage, &identified);
    IUnknown* object = nullptr;
    if (SUCCEEDED(status))
        status = CreateGuestMultiQiObject(clsid ? *clsid : identified, outer, context, server, count, interfaces, &object);
    if (SUCCEEDED(status)) status = InitializeGuestPersistence<GuestIPersistStorage>(object, GuestIidPersistStorage, storage);
    return CompleteGuestMultiQi(object, status, count, interfaces);
}
static BOOL WINAPI BridgeIsEqualGuid(REFGUID left, REFGUID right)
{ return IsEqualGUID(left, right); }
