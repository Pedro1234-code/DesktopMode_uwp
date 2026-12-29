#include "GuestX86Files.h"
#include "GuestX86Gui.h"
#include "Bridge/Advapi32Shims.h"
#include "Bridge/CommonControlsShims.h"
#include "Bridge/OleShims.h"
#include "Bridge/Shell32Shims.h"
#include <memory>
#include "Bridge/RuntimeDiagnostics.h"
#include <cstring>
#include <cwchar>

namespace Win32Bridge { namespace Bridge {
ImportResolution ResolveRuntimeImport(const ImportedSymbol&);
namespace I386 {
struct Fault { DWORD code; };

// One activation per trap, including re-entry from a guest window procedure.
// All addresses on the i386 stack are offsets, never host pointers.
struct Desktop
{
    Gui& g;
    Files& files;
    Heap& heap;
    std::function<bool(DWORD,DWORD)>& commit;
    const DWORD* a;
    std::wstring_view n;
    x86_context* c;
    static constexpr DWORD GlobalOwner = 0x7f0d0000;
    static constexpr DWORD TaskOwner = 0x7f0e0000;

    template<class T> T* ptr(DWORD p, size_t count=1, bool output=false)
    {
        if (!p) return nullptr;
        if (count > MAXDWORD/sizeof(T)) throw Fault{ERROR_NOACCESS};
        DWORD size = DWORD(count*sizeof(T));
        if (!x86_span_mapped(c,p,size ? size : 1)) throw Fault{ERROR_NOACCESS};
        if (output && size) NoteWrite(c,p,size);
        return reinterpret_cast<T*>(c->mem.base+p);
    }
    template<class T> T* out(DWORD p, size_t count=1) { return ptr<T>(p,count,true); }
    template<class T> T read(DWORD p)
    {
        T data{};
        if(!g.Read(p,data)) throw Fault{ERROR_NOACCESS};
        return data;
    }
    template<class T> T* required(DWORD p, size_t count=1)
    {
        if (!p) throw Fault{ERROR_INVALID_PARAMETER};
        return out<T>(p,count);
    }
    template<class T> const T* string(DWORD p)
    {
        if (!p) return nullptr;
        for (DWORD i=0; i<0x100000 && i <= (MAXDWORD-p)/sizeof(T); ++i)
            if (!read<T>(p+i*DWORD(sizeof(T)))) return ptr<T>(p);
        throw Fault{ERROR_NOACCESS};
    }
    LPCWSTR w(DWORD p) { return string<WCHAR>(p); }
    LPCWSTR id(DWORD p) { return p<=65535 ? MAKEINTRESOURCEW(p) : w(p); }
    HWND window(DWORD p)
    {
        HWND h=g.Get<HWND>(Gui::Window,p);
        if (p && !h) throw Fault{ERROR_INVALID_WINDOW_HANDLE};
        return h;
    }
    HINSTANCE instance(DWORD p)
    {
        if (!p || p==c->image_va) return nullptr;
        throw Fault{ERROR_MOD_NOT_FOUND};
    }
    template<class Fn> Fn resolve(LPCWSTR library)
    {
        ImportedSymbol s{};
        s.name.assign(n.data(),n.size());
        s.library=library;
        const auto address=ResolveRuntimeImport(s).targetAddress;
        if (!address) throw Fault{ERROR_PROC_NOT_FOUND};
        return reinterpret_cast<Fn>(address);
    }
    DWORD store(HANDLE h)
    {
        if (!h || h==INVALID_HANDLE_VALUE) return 0;
        DWORD token=files.Insert(h);
        if (token!=MAXDWORD) return token;
        BridgeCloseHandle(h);
        throw Fault{ERROR_NOT_ENOUGH_MEMORY};
    }
    DWORD alloc(DWORD owner,DWORD bytes,bool zero=false)
    {
        DWORD p=heap.Allocate(c,owner,bytes,zero,commit);
        if (!p) throw Fault{ERROR_NOT_ENOUGH_MEMORY};
        return p;
    }
    DWORD kernel()
    {
        const DWORD x=a[1],y=a[2],z=a[3];
        if(n==L"lstrlenA") return x ? DWORD(strlen(string<char>(x))) : 0;
        if(n==L"lstrlenW") return x ? DWORD(wcslen(w(x))) : 0;
        if(n==L"lstrcpyA")
        {
            auto src=string<char>(y);
            if(!src) return 0;
            auto len=strlen(src)+1;
            memmove(required<char>(x,len),src,len);
            return x;
        }
        if(n==L"lstrcatW" || n==L"lstrcpynW")
        {
            if (!x || !y) return 0;
            const bool cat=n==L"lstrcatW";
            const size_t offset=cat ? wcslen(w(x)) : 0;
            if (!cat && LONG(z)<=0) return x;
            auto src=w(y);
            size_t len=wcslen(src);
            if(!cat && len>=z) len=z-1;
            auto dest=required<WCHAR>(x,offset+len+1)+offset;
            memmove(dest,src,len*2); dest[len]=0; return x;
        }
        if(n==L"lstrcmpiA" || n==L"lstrcmpW" || n==L"lstrcmpiW")
        {
            if (!x || !y) return DWORD((x!=0)-(y!=0));
            const int r=n==L"lstrcmpiA" ? compareAnsi(x,y)
                : ::CompareStringEx(LOCALE_NAME_USER_DEFAULT,n==L"lstrcmpW"?0:NORM_IGNORECASE,w(x),-1,w(y),-1,nullptr,nullptr,0);
            return DWORD(r-CSTR_EQUAL);
        }
        if (n==L"GlobalAlloc")
        {
            const DWORD p=alloc(GlobalOwner,y,(x&0x40)!=0);
            if(x&2) g.locks[p]=0;
            return p;
        }
        if(n==L"GlobalLock" || n==L"GlobalUnlock" || n==L"GlobalFree")
        {
            if(!x && n==L"GlobalFree") return 0;
            if(heap.Size(GlobalOwner,x)==MAXDWORD)
            { BridgeSetLastError(ERROR_INVALID_HANDLE); return n==L"GlobalFree"?x:0; }
            if(n==L"GlobalFree"){ g.locks.erase(x); heap.Free(GlobalOwner,x); return 0; }
            auto it=g.locks.find(x);
            if(n==L"GlobalLock"){ if(it!=g.locks.end()) ++it->second; return x; }
            if(it==g.locks.end()) return TRUE;
            if(!it->second) throw Fault{ERROR_NOT_LOCKED};
            BridgeSetLastError(0); return --it->second!=0;
        }
        if(n==L"GetVersionExW")
        {
            DWORD size=read<DWORD>(x);
            if(size!=sizeof(OSVERSIONINFOW) && size!=sizeof(OSVERSIONINFOEXW)) throw Fault{ERROR_INVALID_PARAMETER};
            return BridgeGetVersionExW(reinterpret_cast<OSVERSIONINFOW*>(required<BYTE>(x,size)));
        }
        if(n==L"GetModuleFileNameW") return BridgeGetModuleFileNameW(instance(x),out<WCHAR>(y,z),z);
        if(n==L"GetWindowsDirectoryW") return BridgeGetWindowsDirectoryW(out<WCHAR>(x,y),y);
        if(n==L"GetSystemDirectoryW") return BridgeGetSystemDirectoryW(out<WCHAR>(x,y),y);
        if(n==L"GetTempFileNameW") return resolve<UINT(WINAPI*)(LPCWSTR,LPCWSTR,UINT,LPWSTR)>(L"kernel32.dll")(w(x),w(y),z,required<WCHAR>(a[4],MAX_PATH));
        if(n==L"ExpandEnvironmentStringsW") return BridgeExpandEnvironmentStringsW(w(x),out<WCHAR>(y,z),z);
        if(n==L"SetEnvironmentVariableW") return BridgeSetEnvironmentVariableW(w(x),w(y));
        if(n==L"GetShortPathNameW") return resolve<DWORD(WINAPI*)(LPCWSTR,LPWSTR,DWORD)>(L"kernel32.dll")(w(x),out<WCHAR>(y,z),z);
        if(n==L"GetFullPathNameW" || n==L"SearchPathW")
        {
            const bool search=n==L"SearchPathW";
            DWORD capacity=search?a[4]:y, p=search?a[5]:z;
            auto dest=out<WCHAR>(p,capacity);
            auto offset=out<DWORD>(search?a[6]:a[4]);
            LPWSTR file=nullptr;
            DWORD result=search?resolve<DWORD(WINAPI*)(LPCWSTR,LPCWSTR,LPCWSTR,DWORD,LPWSTR,LPWSTR*)>(L"kernel32.dll")(w(x),w(y),w(z),capacity,dest,&file)
                : BridgeGetFullPathNameW(w(x),capacity,dest,&file);
            if(offset && result && result<capacity) *offset=file?p+DWORD(file-dest)*2:0;
            return result;
        }
        if(n==L"GetPrivateProfileStringW") return resolve<DWORD(WINAPI*)(LPCWSTR,LPCWSTR,LPCWSTR,LPWSTR,DWORD,LPCWSTR)>(L"kernel32.dll")(w(x),w(y),w(z),out<WCHAR>(a[4],a[5]),a[5],w(a[6]));
        if(n==L"WritePrivateProfileStringW") return resolve<BOOL(WINAPI*)(LPCWSTR,LPCWSTR,LPCWSTR,LPCWSTR)>(L"kernel32.dll")(w(x),w(y),w(z),w(a[4]));
        if(n==L"CreateDirectoryW")
        {
            if(y && read<DWORD>(y+4)) throw Fault{ERROR_NOT_SUPPORTED};
            return BridgeCreateDirectoryW(w(x),nullptr);
        }
        if(n==L"SetCurrentDirectoryW") return BridgeSetCurrentDirectoryW(w(x));
        if(n==L"RemoveDirectoryW") return BridgeRemoveDirectoryW(w(x));
        if(n==L"CopyFileW") return BridgeCopyFileExW(w(x),w(y),nullptr,nullptr,nullptr,z?1:0);
        if(n==L"MoveFileW") return BridgeMoveFileW(w(x),w(y));
        if(n==L"MoveFileExW") return BridgeMoveFileExW(w(x),w(y),z);
        if(n==L"SetFileAttributesW") return BridgeSetFileAttributesW(w(x),y);
        if(n==L"GetDiskFreeSpaceW") return BridgeGetDiskFreeSpaceW(w(x),out<DWORD>(y),out<DWORD>(z),out<DWORD>(a[4]),out<DWORD>(a[5]));
        if(n==L"FindFirstFileW")
        {
            auto h=BridgeFindFirstFileW(w(x),required<WIN32_FIND_DATAW>(y));
            if(!h || h==INVALID_HANDLE_VALUE) return MAXDWORD;
            std::shared_ptr<void> owner(h,[](HANDLE v){BridgeFindClose(v);});
            DWORD t=g.Token(Gui::Search,h); g.owned[t]=std::move(owner); return t;
        }
        if(n==L"FindNextFileW") return BridgeFindNextFileW(g.Get<HANDLE>(Gui::Search,x),required<WIN32_FIND_DATAW>(y));
        if(n==L"FindClose")
        {
            if(!g.Get<HANDLE>(Gui::Search,x)) throw Fault{ERROR_INVALID_HANDLE};
            g.handles.erase(x); g.owned.erase(x); return TRUE;
        }
        if(n==L"SetFileTime") return BridgeSetFileTime(files.Lookup(x),ptr<FILETIME>(y),ptr<FILETIME>(z),ptr<FILETIME>(a[4]));
        if(n==L"GetExitCodeProcess") return BridgeGetExitCodeProcess(x==MAXDWORD?INVALID_HANDLE_VALUE:files.Lookup(x),required<DWORD>(y));
        if(n==L"WaitForSingleObject") return BridgeWaitForSingleObject(files.Lookup(x),y);
        if(n==L"CreateProcessW")
        {
            if(z || a[4] || a[7]) throw Fault{ERROR_NOT_SUPPORTED};
            auto si=ptr<DWORD>(a[9],17);
            auto pi=required<DWORD>(a[10],4);
            if(!si || si[0]<68 || si[13]) throw Fault{ERROR_INVALID_PARAMETER};
            STARTUPINFOW info{}; info.cb=sizeof(info);
            info.lpDesktop=const_cast<LPWSTR>(w(si[2])); info.lpTitle=const_cast<LPWSTR>(w(si[3]));
            memcpy(&info.dwX,si+4,32);
            info.hStdInput=files.Lookup(si[14]); info.hStdOutput=files.Lookup(si[15]); info.hStdError=files.Lookup(si[16]);
            PROCESS_INFORMATION result{};
            if(!BridgeCreateProcessW(w(x),const_cast<LPWSTR>(w(y)),nullptr,nullptr,a[5],a[6],nullptr,w(a[8]),&info,&result)) return FALSE;
            pi[0]=store(result.hProcess); pi[1]=store(result.hThread); pi[2]=result.dwProcessId; pi[3]=result.dwThreadId; return TRUE;
        }
        throw Fault{ERROR_NOT_SUPPORTED};
    }

    int compareAnsi(DWORD x,DWORD y)
    {
        std::wstring left,right;
        auto l=g.Text(x,true,left), r=g.Text(y,true,right);
        if(!l||!r) throw Fault{ERROR_NOACCESS};
        return ::CompareStringEx(LOCALE_NAME_USER_DEFAULT,NORM_IGNORECASE,l,-1,r,-1,nullptr,nullptr,0);
    }
    DWORD registry()
    {
        DWORD x=a[1],y=a[2],z=a[3];
        if(n==L"LookupPrivilegeValueW") return BridgeLookupPrivilegeValueW(w(x),w(y),required<LUID>(z));
        if(n==L"OpenProcessToken")
        {
            auto dest=required<DWORD>(z);
            HANDLE h=nullptr;
            if(!BridgeOpenProcessToken(x==MAXDWORD?BridgeGetCurrentProcess():files.Lookup(x),y,&h)) return FALSE;
            *dest=store(h); return TRUE;
        }
        if(n==L"AdjustTokenPrivileges")
        {
            size_t size=z?4+12ull*read<DWORD>(z):0;
            return BridgeAdjustTokenPrivileges(files.Lookup(x),y,reinterpret_cast<PTOKEN_PRIVILEGES>(ptr<BYTE>(z,size)),a[4],
                reinterpret_cast<PTOKEN_PRIVILEGES>(out<BYTE>(a[5],a[4])),out<DWORD>(a[6]));
        }
        HKEY key=(x>=0x80000000u && x<=0x80000006u) ? reinterpret_cast<HKEY>(LONG_PTR(LONG(x))) : g.Get<HKEY>(Gui::Key,x);
        if(!key) return ERROR_INVALID_HANDLE;
        if(n==L"RegCloseKey")
        {
            if(g.owned.erase(x)){g.handles.erase(x);return 0;}
            return BridgeRegCloseKey(key);
        }
        if(n==L"RegOpenKeyExW" || n==L"RegCreateKeyExW")
        {
            const bool create=n==L"RegCreateKeyExW";
            if(create && a[7]) return ERROR_NOT_SUPPORTED;
            auto result=required<DWORD>(create?a[8]:a[5]);
            HKEY h=nullptr;
            auto status=create?BridgeRegCreateKeyExW(key,w(y),z,const_cast<LPWSTR>(w(a[4])),a[5],a[6],nullptr,&h,out<DWORD>(a[9]))
                :BridgeRegOpenKeyExW(key,w(y),z,a[4],&h);
            if(!status)
            {
                *result=g.Token(Gui::Key,h);
                if(*result && !g.owned.count(*result)) g.owned[*result]=std::shared_ptr<void>(h,[](HKEY k){BridgeRegCloseKey(k);});
            }
            return status;
        }
        if(n==L"RegDeleteKeyW") return BridgeRegDeleteKeyW(key,w(y));
        if(n==L"RegDeleteValueW") return BridgeRegDeleteValueW(key,w(y));
        if(n==L"RegSetValueExW") return BridgeRegSetValueExW(key,w(y),z,a[4],ptr<BYTE>(a[5],a[6]),a[6]);
        if(n==L"RegEnumKeyW")
        {
            DWORD length=a[4];
            return BridgeRegEnumKeyExW(key,y,out<WCHAR>(z,length),&length,nullptr,nullptr,nullptr,nullptr);
        }
        if(n==L"RegEnumValueW")
        {
            auto length=required<DWORD>(a[4]),bytes=out<DWORD>(a[8]);
            if(a[5] || (a[7]&&!bytes)) return ERROR_INVALID_PARAMETER;
            return BridgeRegEnumValueW(key,y,out<WCHAR>(z,*length),length,nullptr,out<DWORD>(a[6]),out<BYTE>(a[7],bytes?*bytes:0),bytes);
        }
        if(n==L"RegQueryValueExW")
        {
            auto bytes=out<DWORD>(a[6]);
            if(z || (a[5]&&!bytes)) return ERROR_INVALID_PARAMETER;
            return BridgeRegQueryValueExW(key,w(y),nullptr,out<DWORD>(a[4]),out<BYTE>(a[5],bytes?*bytes:0),bytes);
        }
        return ERROR_NOT_SUPPORTED;
    }

    DWORD graphics()
    {
        DWORD x=a[1], y=a[2];
        if(n==L"InitCommonControls"){ BridgeInitCommonControls(); return 0; }
        if(n==L"ImageList_Create") return g.Token(Gui::Images,BridgeImageListCreate(x,y,a[3],a[4],a[5]));
        if(n==L"ImageList_Destroy")
        {
            if(!BridgeImageListDestroy(g.Get<HANDLE>(Gui::Images,x))) return FALSE;
            g.handles.erase(x);return TRUE;
        }
        if(n==L"ImageList_AddMasked") return BridgeImageListAddMasked(g.Get<HANDLE>(Gui::Images,x),g.Get<HBITMAP>(Gui::Object,y),a[3]);
        if(n==L"CreateFontIndirectW")
        {
            static_assert(sizeof(GuestAbi::LogFontW)==92,"LOGFONTW");
            return g.Token(Gui::Object,BridgeCreateFontIndirectW(ptr<GuestAbi::LogFontW>(x)));
        }
        if(n==L"CreateBrushIndirect")
        {
            auto p=ptr<DWORD>(x,3);
            if(!p) throw Fault{ERROR_INVALID_PARAMETER};
            struct Brush {UINT style; COLORREF color; ULONG_PTR hatch;};
            Brush b{p[0],p[1],p[2]};
            if(b.style==3) b.hatch=reinterpret_cast<ULONG_PTR>(g.Get<HBITMAP>(Gui::Object,p[2]));
            else if(b.style>2) throw Fault{ERROR_NOT_SUPPORTED};
            return g.Token(Gui::Object,resolve<HBRUSH(WINAPI*)(const Brush*)>(L"gdi32.dll")(&b));
        }
        throw Fault{ERROR_NOT_SUPPORTED};
    }
    LPCWSTR multi(DWORD p)
    {
        if(!p) return nullptr;
        auto start=w(p);
        for(size_t i=0;i<32768;)
        {
            auto part=w(p+DWORD(i)*2);
            if(!*part) return start;
            i+=wcslen(part)+1;
        }
        throw Fault{ERROR_INVALID_PARAMETER};
    }
    DWORD shell()
    {
        DWORD x=a[1];
        if(n==L"SHGetPathFromIDListW")
            return BridgeSHGetPathFromIDListW(g.Get<void*>(Gui::Pidl,x),required<WCHAR>(a[2],MAX_PATH));
        if(n==L"SHBrowseForFolderW")
        {
            auto p=required<DWORD>(x,8);
            struct Browse { HWND owner; void* root; LPWSTR display; LPCWSTR title; UINT flags; void* callback; LPARAM param; int image; };
            Browse b{window(p[0]),g.Get<void*>(Gui::Pidl,p[1]),out<WCHAR>(p[2],MAX_PATH),w(p[3]),p[4],nullptr,LONG(p[6]),0};
            auto h=BridgeSHBrowseForFolderW(&b);
            if(!h) return 0;
            p[7]=b.image;
            auto t=g.Token(Gui::Pidl,h);
            g.owned[t]=std::shared_ptr<void>(h,BridgeCoTaskMemFree);
            return t;
        }
        if(n==L"SHFileOperationW")
        {
            // SHFILEOPSTRUCT is packed to one byte on i386.
            auto p=required<BYTE>(x,30);
            struct Op {HWND owner; UINT op; LPCWSTR from,to; WORD flags; BOOL aborted; void* mappings; LPCWSTR title;};
            Op op{window(read<DWORD>(x)),read<DWORD>(x+4),multi(read<DWORD>(x+8)),multi(read<DWORD>(x+12)),
                read<WORD>(x+16),FALSE,nullptr,w(read<DWORD>(x+26))};
            if(op.flags&0x20) return ERROR_NOT_SUPPORTED;
            int result=BridgeSHFileOperationW(&op);
            memcpy(p+18,&op.aborted,4);
            return result;
        }
        if(n==L"SHGetFileInfoW")
        {
            struct Info {HICON icon; int index; DWORD attributes; WCHAR display[260], type[80];} info{};
            auto p=out<BYTE>(a[3],a[4]);
            if((p && a[4]<692) || (a[5]&8)) throw Fault{ERROR_INVALID_PARAMETER};
            auto result=BridgeSHGetFileInfoW(w(x),a[2],p?&info:nullptr,sizeof(info),a[5]);
            if(result && p)
            {
                auto icon=g.Token(Gui::Icon,info.icon);
                memcpy(p,&icon,4);memcpy(p+4,&info.index,688);
            }
            return (a[5]&0x4000) && result>1?g.Token(Gui::Images,reinterpret_cast<void*>(result)):DWORD(result);
        }
        if(n==L"ShellExecuteExW")
        {
            auto p=required<DWORD>(x,15);
            if(p[0]<60 || p[9] || p[11] || p[13]) throw Fault{ERROR_NOT_SUPPORTED};
            struct Exec {DWORD size,mask; HWND owner; LPCWSTR verb,file,params,dir; INT show; HINSTANCE result;
                void* list; LPCWSTR cls; HKEY key; DWORD hot; HANDLE icon,process;};
            Exec e{sizeof(Exec),p[1],window(p[2]),w(p[3]),w(p[4]),w(p[5]),w(p[6]),INT(p[7]),nullptr,nullptr,w(p[10]),nullptr,p[12],nullptr,nullptr};
            BOOL result=BridgeShellExecuteExW(&e);
            p[8]=DWORD(reinterpret_cast<ULONG_PTR>(e.result)); p[14]=e.process?store(e.process):0;
            return result;
        }
        throw Fault{ERROR_NOT_SUPPORTED};
    }

    // Callback target and arguments remain inside the interpreter. A callback
    // must return through its own stdcall frame before we resume the caller.
    static LONG invoke(Gui& gui,DWORD target,DWORD h,DWORD msg,DWORD wp,DWORD lp)
    {
        auto cpu=gui.cpu;
        if(!cpu->running || gui.cancelled.load() || cpu->execution!=X86_EXEC_OK) return 0;
        const auto saved=cpu->regs;
        DWORD frame[]={cpu->seh_sentinel,h,msg,wp,lp};
        if(gui.depth>=64 || !target || !x86_span_mapped(cpu,target,1) ||
            saved.esp<sizeof(frame) || !gui.Write(saved.esp-DWORD(sizeof(frame)),frame))
        {cpu->execution=X86_EXEC_GUEST_ERROR;return 0;}
        cpu->regs.esp-=sizeof(frame); cpu->regs.eip=target;
        ++gui.depth;
        const bool ok=Execute(cpu,gui.cancelled);
        --gui.depth;
        if(!ok || !cpu->running) return 0;
        if(cpu->regs.esp!=saved.esp){cpu->execution=X86_EXEC_GUEST_ERROR;return 0;}
        LONG ret=cpu->regs.eax;
        cpu->regs=saved;
        return ret;
    }
    static INT_PTR CALLBACK dialog(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp)
    {
        auto gui=CurrentGui();
        if(!gui) return 0;
        if(msg==0x110 && gui->pendingDialog) gui->dialogs[hwnd]=gui->pendingDialog;
        auto it=gui->dialogs.find(hwnd);
        if(it==gui->dialogs.end()) return 0;
        const DWORD target=it->second;
        DWORD h=gui->Token(Gui::Window,hwnd), x=DWORD(wp), y=DWORD(lp);
        if(msg==0x110 || msg==7 || msg==8) x=gui->Token(Gui::Window,reinterpret_cast<HWND>(wp));
        else if(msg==0x111 || msg==0x6) y=gui->Token(Gui::Window,reinterpret_cast<HWND>(lp));
        else if(msg>=0x132 && msg<=0x138)
        {
            x=gui->Token(Gui::Dc,reinterpret_cast<HDC>(wp));
            y=gui->Token(Gui::Window,reinterpret_cast<HWND>(lp));
        }
        else if(msg==0x14) x=gui->Token(Gui::Dc,reinterpret_cast<HDC>(wp));
        else if(!Gui::Scalar(msg) && msg!=0x10 && msg!=0x82 && msg<0x400) return 0;
        LONG r=invoke(*gui,target,h,msg,x,y);
        if(msg==0x82){gui->ForgetTimers(hwnd);gui->dialogs.erase(hwnd);gui->handles.erase(h);}
        if(msg>=0x132 && msg<=0x138) return reinterpret_cast<INT_PTR>(gui->Brush(r));
        return r;
    }
    static void CALLBACK timer(HWND hwnd,UINT msg,UINT_PTR key,DWORD time)
    {
        auto gui=CurrentGui(); if(!gui) return;
        auto it=gui->timers.find({hwnd,key});
        if(it!=gui->timers.end()) invoke(*gui,it->second,gui->Token(Gui::Window,hwnd),msg,DWORD(key),time);
    }
    DWORD user()
    {
        const DWORD x=a[1],y=a[2],z=a[3];
        if(n==L"wsprintfW" || n==L"wsprintfA") return format(n.back()==L'W');
        if(n==L"CharNextW") return x && read<WCHAR>(x)?x+2:x;
        if(n==L"CharPrevW") return y>x?y-2:x;
        if(n==L"CharNextA")
        {
            if(!x || !read<BYTE>(x)) return x;
            return x+1+(::IsDBCSLeadByteEx(BridgeGetACP(),read<BYTE>(x)) && read<BYTE>(x+1));
        }
        if(n==L"ExitWindowsEx") return BridgeExitWindowsEx(x,y);
        if(n==L"OpenClipboard") return BridgeOpenClipboard(window(x));
        if(n==L"CloseClipboard") return BridgeCloseClipboard();
        if(n==L"EmptyClipboard") return BridgeEmptyClipboard();
        if(n==L"SetClipboardData")
        {
            if(!y){BridgeSetClipboardData(x,nullptr);return 0;}
            DWORD size=heap.Size(GlobalOwner,y);
            if(size==MAXDWORD || !size) throw Fault{ERROR_INVALID_HANDLE};
            auto src=ptr<BYTE>(y,size);
            auto h=BridgeGlobalAlloc(0,size);
            if(!h) return 0;
            memcpy(h,src,size);
            if(!BridgeSetClipboardData(x,h)){auto e=BridgeGetLastError(); BridgeGlobalFree(h);throw Fault{e};}
            g.locks.erase(y);heap.Free(GlobalOwner,y);return y;
        }
        if(n==L"MessageBoxIndirectW")
        {
            auto p=ptr<DWORD>(x,10);
            if(!p || p[0]!=40) throw Fault{ERROR_INVALID_PARAMETER};
            return BridgeMessageBoxW(window(p[1]),w(p[3]),w(p[4]),p[5]);
        }
        if(n==L"SetCursor") return g.Token(Gui::Cursor,BridgeSetCursor(g.Get<HCURSOR>(Gui::Cursor,x)));
        if(n==L"LoadImageW")
        {
            auto h=BridgeLoadImageW(instance(x),id(y),z,a[4],a[5],a[6]);
            return g.Token(z==1?Gui::Icon:z==2?Gui::Cursor:Gui::Object,h);
        }
        if(n==L"SystemParametersInfoW")
        {
            if(x==0x30 && !z) return BridgeSystemParametersInfoW(x,y,nullptr,a[4]);
            alignas(8) BYTE data[1024]{};
            const DWORD size=x==0x30?16:4;
            auto dest=out<BYTE>(z,size);
            if(!BridgeSystemParametersInfoW(x,y,z?data:nullptr,a[4])) return 0;
            if(dest) memcpy(dest,data,size);
            return TRUE;
        }
        if(n==L"CreatePopupMenu") return g.Token(Gui::Menu,BridgeCreatePopupMenu());
        if(n==L"GetSystemMenu") return g.Token(Gui::Menu,resolve<HMENU(WINAPI*)(HWND,BOOL)>(L"user32.dll")(window(x),y));
        if(n==L"EnableMenuItem") return BridgeEnableMenuItem(g.Get<HMENU>(Gui::Menu,x),y,z);
        if(n==L"AppendMenuW")
        {
            UINT_PTR item=(y&0x10)?reinterpret_cast<UINT_PTR>(g.Get<HMENU>(Gui::Menu,z)):z;
            auto text=(y&4)?reinterpret_cast<LPCWSTR>(g.Get<HBITMAP>(Gui::Object,a[4])):
                (y&0x100)?reinterpret_cast<LPCWSTR>(ULONG_PTR(a[4])):w(a[4]);
            return BridgeAppendMenuW(g.Get<HMENU>(Gui::Menu,x),y,item,text);
        }
        if(n==L"TrackPopupMenu") return BridgeTrackPopupMenu(g.Get<HMENU>(Gui::Menu,x),y,z,a[4],a[5],window(a[6]),ptr<RECT>(a[7]));
        if(n==L"DrawTextW")
        {
            if(LONG(z)<-1) throw Fault{ERROR_INVALID_PARAMETER};
            size_t len=z==MAXDWORD?(y?wcslen(w(y)):0):z;
            bool modify=(a[5]&0x10000)!=0;
            auto text=ptr<WCHAR>(y,len+(z==MAXDWORD?1:0)+(modify?4:0),modify);
            return BridgeDrawTextW(g.Get<HDC>(Gui::Dc,x),text,z,required<RECT>(a[4]),a[5]);
        }
        if(n==L"FindWindowExW")
            return g.Token(Gui::Window,resolve<HWND(WINAPI*)(HWND,HWND,LPCWSTR,LPCWSTR)>(L"user32.dll")(window(x),window(y),id(z),w(a[4])));
        if(n==L"GetClassInfoW")
        {
            auto p=required<DWORD>(z,10);
            GuestAbi::WndClassW cls{};
            if(!BridgeGetClassInfoW(instance(x),id(y),&cls)) return 0;
            DWORD proc=0;
            for(auto& item:g.classes)
                if(y<=65535?item.atom==y:!_wcsicmp(item.name.c_str(),w(y))) {proc=item.procedure;break;}
            if(!proc && cls.lpfnWndProc) proc=g.Token(Gui::NativeProc,reinterpret_cast<void*>(cls.lpfnWndProc));
            DWORD fields[]={cls.style,proc,DWORD(cls.cbClsExtra),DWORD(cls.cbWndExtra),x,
                g.Token(Gui::Icon,cls.hIcon),g.Token(Gui::Cursor,cls.hCursor),g.Token(Gui::Object,cls.hbrBackground),0,y};
            memcpy(p,fields,sizeof(fields)); return TRUE;
        }
        if(n==L"CallWindowProcW")
        {
            auto proc=g.Get<void*>(Gui::NativeProc,x);
            if(!proc) return invoke(g,x,y,z,a[4],a[5]);
            if(!Gui::Scalar(z) && z!=0x111) throw Fault{ERROR_NOT_SUPPORTED};
            return DWORD(BridgeCallWindowProcW(reinterpret_cast<GuestAbi::WndProc>(proc),window(y),z,a[4],
                z==0x111?reinterpret_cast<LPARAM>(window(a[5])):LONG(a[5])));
        }
        if(n==L"DialogBoxParamW" || n==L"CreateDialogParamW")
        {
            if(a[4] && !x86_span_mapped(c,a[4],1)) throw Fault{ERROR_INVALID_PARAMETER};
            struct Restore { DWORD& slot; DWORD old; ~Restore(){slot=old;} } saved{g.pendingDialog,g.pendingDialog};
            g.pendingDialog=a[4];
            if(n==L"DialogBoxParamW") return DWORD(BridgeDialogBoxParamW(instance(x),id(y),window(z),dialog,LONG(a[5])));
            auto fn=resolve<HWND(WINAPI*)(HINSTANCE,LPCWSTR,HWND,DLGPROC,LPARAM)>(L"user32.dll");
            return g.Token(Gui::Window,fn(instance(x),id(y),window(z),dialog,LONG(a[5])));
        }
        auto hwnd=window(x);
        if(n==L"EndDialog") return BridgeEndDialog(hwnd,LONG(y));
        if(n==L"SetWindowPos")
        {
            HWND after=(a[7]&4)?nullptr:(y<=1 || y>=0xfffffffe)?reinterpret_cast<HWND>(LONG_PTR(LONG(y))):window(y);
            return BridgeSetWindowPos(hwnd,after,z,a[4],a[5],a[6],a[7]);
        }
        if(n==L"KillTimer")
        {
            BOOL killed=BridgeKillTimer(hwnd,y);
            if(killed) g.timers.erase({hwnd,y});
            return killed;
        }
        if(n==L"SetTimer")
        {
            if(a[4] && !x86_span_mapped(c,a[4],1)) throw Fault{ERROR_INVALID_PARAMETER};
            auto key=BridgeSetTimer(hwnd,y,z,a[4]?timer:nullptr);
            if(key && a[4]) { g.dispatchTimer=timer; g.timers[{hwnd,key}]=a[4]; }
            else if(key) g.timers.erase({hwnd,key});
            return DWORD(key);
        }
        if(n==L"GetWindowLongW" || n==L"SetWindowLongW")
        {
            bool set=n==L"SetWindowLongW";
            if(LONG(y)==-4)
            {
                auto it=g.procedures.find(hwnd);
                auto old=it!=g.procedures.end()?it->second:g.Token(Gui::NativeProc,reinterpret_cast<void*>(BridgeGetWindowLongPtrW(hwnd,-4)));
                if(set)
                {
                    auto native=g.Get<void*>(Gui::NativeProc,z);
                    if(!native && !x86_span_mapped(c,z,1)) throw Fault{ERROR_INVALID_PARAMETER};
                    BridgeSetWindowLongPtrW(hwnd,-4,native?reinterpret_cast<LONG_PTR>(native):reinterpret_cast<LONG_PTR>(Gui::Procedure));
                    if(native) g.procedures.erase(hwnd); else g.procedures[hwnd]=z;
                }
                return old;
            }
            if(LONG(y)==-8)
            {
                LONG_PTR old=set?BridgeSetWindowLongPtrW(hwnd,-8,reinterpret_cast<LONG_PTR>(window(z))):BridgeGetWindowLongPtrW(hwnd,-8);
                return g.Token(Gui::Window,reinterpret_cast<void*>(old));
            }
            if(LONG(y)==-6) { if(set) instance(z); return c->image_va; }
            return set?BridgeSetWindowLongW(hwnd,y,z):BridgeGetWindowLongW(hwnd,y);
        }
        if(n==L"SetClassLongW")
        {
            if(LONG(y)==-24 || LONG(y)==-8 || LONG(y)==-16) throw Fault{ERROR_NOT_SUPPORTED};
            if(LONG(y)==-14 || LONG(y)==-34 || LONG(y)==-12 || LONG(y)==-10)
            {
                auto kind=LONG(y)==-12?Gui::Cursor:LONG(y)==-10?Gui::Object:Gui::Icon;
                void* value=kind==Gui::Object?g.Brush(z):g.Get<void*>(kind,z);
                return g.Token(kind,reinterpret_cast<void*>(BridgeSetClassLongPtrW(hwnd,y,reinterpret_cast<LONG_PTR>(value))));
            }
            return BridgeSetClassLongW(hwnd,y,z);
        }
        if(n==L"SendMessageTimeoutW")
        {
            auto result=out<DWORD>(a[7]);
            if(!Gui::Scalar(y))
            {
                DWORD send[]={0,x,y,z,a[4]};
                BridgeSetLastError(0);
                auto value=g.Call(L"SendMessageW",send);
                if(result) *result=value;
                return BridgeGetLastError()==0;
            }
            DWORD_PTR value=0;
            auto fn=resolve<LRESULT(WINAPI*)(HWND,UINT,WPARAM,LPARAM,UINT,UINT,PDWORD_PTR)>(L"user32.dll");
            auto ok=fn(hwnd,y,z,LONG(a[4]),a[5],a[6],&value);
            if(result) *result=DWORD(value);
            return DWORD(ok);
        }
        throw Fault{ERROR_NOT_SUPPORTED};
    }

    DWORD format(bool wide)
    {
        std::wstring fmt;
        auto text=g.Text(a[2],!wide,fmt);
        if(!text) throw Fault{ERROR_NOACCESS};
        std::wstring result;
        // wsprintf is cdecl. ESP points at the two fixed arguments here.
        DWORD cursor=c->regs.esp+8;
        auto word=[&](){auto value=read<DWORD>(cursor);cursor+=4;return value;};
        while(*text && result.size()<1024)
        {
            if(*text!=L'%'){result+=*text++;continue;}
            ++text;
            if(*text==L'%'){result+=*text++;continue;}
            bool left=false,zero=false,alternate=false;
            while(*text==L'-'||*text==L'0'||*text==L'#')
            {left|=*text==L'-';zero|=*text==L'0';alternate|=*text==L'#';++text;}
            auto number=[&](){int v=0;while(*text>=L'0' && *text<=L'9') v=(std::min)(1024,10*v+*text++-L'0');return v;};
            int width=number(),precision=-1;
            if(*text==L'.'){++text;precision=number();}
            wchar_t modifier=0;
            if(*text==L'h'||*text==L'l'||*text==L'w') modifier=*text++;
            bool large=false;
            if(*text==L'I')
            {
                ++text;
                if(!wcsncmp(text,L"64",2)){large=true;text+=2;}
                else if(!wcsncmp(text,L"32",2)) text+=2;
            }
            if(!*text) break;
            wchar_t type=*text++;
            std::wstring part,prefix;
            if(type==L's'||type==L'S'||type==L'c'||type==L'C')
            {
                bool ansi=modifier?modifier==L'h':(type==L'S'||type==L'C')==wide;
                DWORD value=word();
                if(type==L's'||type==L'S')
                {
                    std::wstring converted;
                    auto str=g.Text(value,ansi,converted);
                    if(value&&!str) throw Fault{ERROR_NOACCESS};
                    if(str) part.assign(str,wcsnlen_s(str,precision<0?1024:precision));
                }
                else if(ansi)
                {
                    char ch=char(value);WCHAR outChar{};
                    if(BridgeMultiByteToWideChar(BridgeGetACP(),0,&ch,1,&outChar,1)) part+=outChar;
                }
                else part+=WCHAR(value);
                zero=false;
            }
            else if(wcschr(L"diuxXp",type))
            {
                ULONGLONG v=word();
                if(large) v|=ULONGLONG(word())<<32;
                bool hex=type==L'x'||type==L'X'||type==L'p';
                if(type==L'd'||type==L'i')
                {
                    if(!large) v=ULONGLONG(LONG(v));
                    if(LONGLONG(v)<0){prefix=L"-";v=0-v;}
                }
                if(hex && alternate) prefix=type==L'x'?L"0x":L"0X";
                if(type==L'p') precision=8;
                wchar_t digits[32]{};
                _ui64tow_s(v,digits,ARRAYSIZE(digits),hex?16:10);
                part=digits;
                if(type==L'X'||type==L'p') for(auto& ch:part) if(ch>=L'a'&&ch<=L'f') ch-=32;
                if(precision>int(part.size())) part.insert(0,precision-part.size(),L'0');
            }
            else { result+=type;continue; }
            int padding=width-int(prefix.size()+part.size());
            if(padding>0 && !left && !zero) result.append(padding,L' ');
            result+=prefix;
            if(padding>0 && !left && zero) result.append(padding,L'0');
            result+=part;
            if(padding>0 && left) result.append(padding,L' ');
        }
        if(result.size()>=1024) throw Fault{ERROR_INSUFFICIENT_BUFFER};
        if(wide)
        {
            memcpy(required<WCHAR>(a[1],result.size()+1),result.c_str(),(result.size()+1)*2);
            return DWORD(result.size());
        }
        char bytes[1024];
        int len=BridgeWideCharToMultiByte(BridgeGetACP(),0,result.c_str(),-1,bytes,1024,nullptr,nullptr);
        if(!len) throw Fault{ERROR_INSUFFICIENT_BUFFER};
        memcpy(required<char>(a[1],len),bytes,len);return len-1;
    }

    static bool supported(const GUID& iid)
    {
        GUID expected={iid.Data1,0,0,{0xc0,0,0,0,0,0,0,0x46}};
        return IsEqualGUID(iid,expected) && (iid.Data1==0 || iid.Data1==0x214f9 || iid.Data1==0x10b || iid.Data1==0x10c);
    }
    DWORD proxy(IUnknown* obj,DWORD iid)
    {
        std::shared_ptr<void> ref(obj,[](IUnknown* p){p->Release();});
        for(auto& item:g.proxies)
            if(item.second.object.get()==obj && item.second.iid==iid)
            { ++item.second.refs; return item.first; }
        DWORD slots=iid==0x214f9?21:iid==0x10b?9:iid==0x10c?4:3;
        DWORD p=alloc(0x7f100000,4*(slots+1));
        auto table=required<DWORD>(p,slots+1);
        table[0]=p+4;
        for(DWORD i=0;i<slots;++i)
            table[i+1]=TrapBase+DWORD(FirstCom+i+(i>=3 && iid!=0x214f9?18:0))*4;
        g.proxies.emplace(p,Gui::Proxy{iid,1,std::move(ref)});
        return p;
    }
    DWORD ole()
    {
        if(n==L"OleInitialize") return a[1]?E_INVALIDARG:BridgeOleInitialize(nullptr);
        if(n==L"OleUninitialize"){BridgeOleUninitialize();return 0;}
        if(n==L"CoTaskMemFree")
        {
            if(g.Get<void*>(Gui::Pidl,a[1])){g.owned.erase(a[1]);g.handles.erase(a[1]);}
            else if(a[1]) heap.Free(TaskOwner,a[1]);
            return 0;
        }
        if(n==L"IIDFromString") return resolve<HRESULT(WINAPI*)(LPCWSTR,IID*)>(L"ole32.dll")(w(a[1]),required<IID>(a[2]));
        auto result=required<DWORD>(a[5]); *result=0;
        if(a[2]) return CLASS_E_NOAGGREGATION;
        auto iid=read<GUID>(a[4]),clsid=read<GUID>(a[1]);
        if(!supported(iid)) return E_NOINTERFACE;
        void* obj=nullptr;
        HRESULT hr=BridgeCoCreateInstance(clsid,nullptr,a[3],iid,&obj);
        if(SUCCEEDED(hr) && obj) *result=proxy(static_cast<IUnknown*>(obj),iid.Data1);
        return hr;
    }
    DWORD method(DWORD index)
    {
        auto it=g.proxies.find(a[1]);
        if(it==g.proxies.end()) return E_POINTER;
        auto& ref=it->second;
        IUnknown* obj=static_cast<IUnknown*>(ref.object.get());
        if(index==0)
        {
            auto iid=read<GUID>(a[2]);
            auto result=required<DWORD>(a[3]);*result=0;
            if(!supported(iid)) return E_NOINTERFACE;
            void* next=nullptr;
            auto hr=obj->QueryInterface(iid,&next);
            if(SUCCEEDED(hr) && next) *result=proxy(static_cast<IUnknown*>(next),iid.Data1);
            return hr;
        }
        if(index==1) return ++ref.refs;
        if(index==2)
        {
            auto left=--ref.refs;
            if(!left){g.proxies.erase(it);heap.Free(0x7f100000,a[1]);}
            return left;
        }
        const bool link=ref.iid==0x214f9;
        if(index<21?!link:!(ref.iid==0x10b || (index==21 && ref.iid==0x10c))) return E_NOINTERFACE;
        // Select the method from the retained host object, never a guest vtable.
        auto fn=(*reinterpret_cast<void***>(obj))[link?index:index-18];
        const DWORD x=a[2],y=a[3],z=a[4];
        switch(index)
        {
        case 3: return reinterpret_cast<HRESULT(WINAPI*)(void*,LPWSTR,int,WIN32_FIND_DATAW*,DWORD)>(fn)(obj,out<WCHAR>(x,y),y,out<WIN32_FIND_DATAW>(z),a[5]);
        case 6:case 8:case 10: return reinterpret_cast<HRESULT(WINAPI*)(void*,LPWSTR,int)>(fn)(obj,out<WCHAR>(x,y),y);
        case 7:case 9:case 11:case 20:case 25: return reinterpret_cast<HRESULT(WINAPI*)(void*,LPCWSTR)>(fn)(obj,w(x));
        case 12:return reinterpret_cast<HRESULT(WINAPI*)(void*,WORD*)>(fn)(obj,required<WORD>(x));
        case 13:case 15:return reinterpret_cast<HRESULT(WINAPI*)(void*,int)>(fn)(obj,x);
        case 14:return reinterpret_cast<HRESULT(WINAPI*)(void*,int*)>(fn)(obj,required<int>(x));
        case 16:return reinterpret_cast<HRESULT(WINAPI*)(void*,LPWSTR,int,int*)>(fn)(obj,out<WCHAR>(x,y),y,out<int>(z));
        case 17:case 18:case 23:case 24:return reinterpret_cast<HRESULT(WINAPI*)(void*,LPCWSTR,DWORD)>(fn)(obj,w(x),y);
        case 19:return reinterpret_cast<HRESULT(WINAPI*)(void*,HWND,DWORD)>(fn)(obj,window(x),y);
        case 21:return reinterpret_cast<HRESULT(WINAPI*)(void*,CLSID*)>(fn)(obj,required<CLSID>(x));
        case 22:return reinterpret_cast<HRESULT(WINAPI*)(void*)>(fn)(obj);
        case 26:
        {
            auto result=required<DWORD>(x);*result=0;
            LPWSTR path=nullptr;
            auto hr=reinterpret_cast<HRESULT(WINAPI*)(void*,LPWSTR*)>(fn)(obj,&path);
            if(path)
            {
                std::shared_ptr<void> owned(path,BridgeCoTaskMemFree);
                DWORD size=DWORD(wcslen(path)+1)*2;
                *result=alloc(TaskOwner,size);
                memcpy(required<BYTE>(*result,size),path,size);
            }
            return hr;
        }
        default:return E_NOTIMPL;
        }
    }
    DWORD Call(const Entry& entry)
    {
        switch(entry.module)
        {
        case Kernel32Token:return kernel();
        case UserToken:return user();
        case ControlsToken:case GdiToken:return graphics();
        case AdvapiToken:return registry();
        case ShellToken:return shell();
        case OleToken:return ole();
        case ComMethod:return method(DWORD(&entry-entries-FirstCom));
        default:throw Fault{ERROR_NOT_SUPPORTED};
        }
    }
};

DWORD Gui::DesktopCall(const Entry& entry,const DWORD* args,Files& files,Heap& heap,std::function<bool(DWORD,DWORD)> commit)
{
    const DWORD saved=BridgeGetLastError();
    BridgeSetLastError(x86_mem_read32(cpu,error));
    DWORD value=0, failure=0;
    try
    {
        Desktop d{*this,files,heap,commit,args,entry.name,cpu};
        value=d.Call(entry);
    }
    catch(const Fault& fault){failure=fault.code;}
    catch(const std::bad_alloc&){failure=ERROR_NOT_ENOUGH_MEMORY;}
    if(failure)
    {
        BridgeSetLastError(failure);
        std::wstring_view name(entry.name);
        if(entry.module==OleToken || entry.module==ComMethod) value=HRESULT_FROM_WIN32(failure);
        else if(name.substr(0,3)==L"Reg" || name==L"SHFileOperationW") value=failure;
        else if(name==L"DialogBoxParamW" || name==L"FindFirstFileW" || name==L"WaitForSingleObject" ||
            name==L"ImageList_AddMasked" || name==L"EnableMenuItem") value=MAXDWORD;
        RuntimeDiagnostics::Record(std::wstring(L"PE32: ")+entry.name+L" failed error="+std::to_wstring(failure));
    }
    x86_mem_write32(cpu,error,BridgeGetLastError());
    BridgeSetLastError(saved);
    return value;
}
}}}
