"""Read PE32 or PE32+ imports and audit source registrations. Not a linker/runtime test."""
import argparse,hashlib,json,re,struct
from pathlib import Path

def layout(data):
    pe=struct.unpack_from('<I',data,60)[0];opt=pe+24
    machine,magic=struct.unpack_from('<H',data,pe+4)[0],struct.unpack_from('<H',data,opt)[0]
    if data[:2]!=b'MZ' or data[pe:pe+4]!=b'PE\0\0' or (machine,magic) not in ((0x14c,0x10b),(0x8664,0x20b)):
        raise ValueError('Expected i386 PE32 or x64 PE32+')
    return pe,opt,4 if magic==0x10b else 8

def imports(path):
    data=path.read_bytes(); pe,opt,width=layout(data)
    directories=opt+(96 if width==4 else 112)
    count=struct.unpack_from('<I',data,directories-4)[0]
    sections=[]
    for i in range(struct.unpack_from('<H',data,pe+6)[0]):
        offset=opt+struct.unpack_from('<H',data,pe+20)[0]+40*i
        size,va,raw_size,raw=struct.unpack_from('<IIII',data,offset+8)
        sections.append((va,max(size,raw_size),raw))
    def at(rva):
        for va,size,raw in sections:
            if va<=rva<va+size:return raw+rva-va
        return rva
    def text(rva):
        start=at(rva)
        return data[start:data.index(b'\0',start)].decode('ascii')
    result=[]
    for delay,index in [(False,1),(True,13)]:
        if index>=count:continue
        rva,size=struct.unpack_from('<II',data,directories+index*8)
        if not rva:continue
        offset=at(rva)
        while True:
            if delay:
                fields=struct.unpack_from('<8I',data,offset);offset+=32
                if not any(fields):break
                if not fields[0]&1:raise ValueError('VA-based delay descriptors are unsupported')
                name,iat,lookup=fields[1],fields[3],fields[4]
            else:
                fields=struct.unpack_from('<5I',data,offset);offset+=20
                if not any(fields):break
                lookup,name,iat=fields[0],fields[3],fields[4];lookup=lookup or iat
            i=0
            while True:
                thunk=struct.unpack_from('<I' if width==4 else '<Q',data,at(lookup)+i*width)[0]
                if not thunk:break
                symbol='#'+str(thunk&65535) if thunk>>(8*width-1) else text(thunk+2)
                result.append({'library':text(name),'name':symbol,'delay':delay});i+=1
    return result

def canonical(library):
    name=library.replace('/','\\').split('\\')[-1].lower()
    if name.startswith('api-ms-win-crt-'):return 'ucrtbase.dll'
    for prefix,host in [('ext-ms-win-cmd-util-','cmdext.dll'),('ext-ms-win-branding-winbrand-','winbrand.dll'),('ext-ms-win-appmodel-shellexecute-','shell32.dll'),('api-ms-win-core-winrt-','combase.dll')]:
        if name.startswith(prefix):return host
    if not name.startswith(('api-ms-win-','ext-ms-win-')):return name
    for token,host in [('-ntuser-','user32.dll'),('-gdi-','gdi32.dll'),('-shell-','shell32.dll'),('-shcore-','shcore.dll'),('-com-','ole32.dll'),('-ole-','ole32.dll'),('-security-','advapi32.dll'),('-service-','advapi32.dll'),('-eventing-','advapi32.dll'),('-registry-','advapi32.dll'),('-advapi32-','advapi32.dll'),('-version-','version.dll'),('-commctrl-','comctl32.dll'),('-comdlg-','comdlg32.dll')]:
        if token in name:return host
    if name.startswith(('api-ms-win-core-','api-ms-win-downlevel-kernel','api-ms-win-appmodel-')):return 'kernel32.dll'
    if name.startswith(('api-ms-win-ro-','api-ms-win-rtcore-')):return 'combase.dll'
    return name

def registered(text):
    names=set(re.findall(r'\bsymbol\.name\s*==\s*L"([^"]+)"',text))
    # Exception helper lookup uses its own `name` parameter instead of symbol.name.
    names.update(re.findall(r'std::wcscmp\(name,\s*L"([^"]+)"',text))
    names.update(re.findall(r'\{\s*L"([^"]+)"\s*,\s*reinterpret_cast',text))
    # Named resolver macros may generate narrow and wide variants from one call.
    for line in text.splitlines():
        if re.match(r'\s*(?:CRT_\w+|KERNEL_EXTRA|NATIVE_EXPORT)\(',line):
            names.update(re.findall(r'"([^"]+)"',line))
    insensitive=set(re.findall(r'_wcsicmp\((?:symbol|canonical)\.name\.c_str\(\),\s*L"([^"]+)"',text))
    insensitive.update(re.findall(r'\bName\(symbol\.name,\s*L"([^"]+)"',text))
    return names,{name.lower() for name in insensitive}

def x86_inventory(root):
    source=(root/'X86/GuestX86Imports.h').read_text(encoding='utf-8-sig')
    generated=(root/'X86/GeneratedScalarAdapters.inl').read_text(encoding='utf-8-sig')
    groups={key:set() for key in ('KERNEL','USER','GDI','CRT')}
    for name,extra in re.findall(r'\{L"([^"]+)",\s*\d+([^}]*)\}',source):
        key='CRT' if 'true' in extra else 'USER' if 'UserToken' in extra else 'GDI' if 'GdiToken' in extra else 'KERNEL'
        groups[key].add(name)
    for key,name in re.findall(r'^X86_(\w+)\(L"([^"]+)"',generated,re.M):
        groups[key].add(name)
    fields=source.split('CrtVariables[] = {',1)[1].split('};',1)[0]
    groups['CRT'].update(re.findall(r'L"([^"]+)"',fields))
    groups['CRT'].update(re.findall(r'X86_TEXT\(L"([^"]+)"',source))
    groups['CRT'].update(re.findall(r'X86_IO\(L"([^"]+)"',source))
    result={'kernel32.dll':groups['KERNEL'],'kernelbase.dll':groups['KERNEL'],
            'user32.dll':groups['USER'],'gdi32.dll':groups['GDI'],
            'msvcrt.dll':groups['CRT'] | {'_iob'},'ucrtbase.dll':groups['CRT']}
    modules={'Kernel32':'kernel32','User':'user32','Gdi':'gdi32','Controls':'comctl32',
             'Advapi':'advapi32','Shell':'shell32','Ole':'ole32'}
    for name,module in re.findall(r'DesktopEntry\(L"([^"]+)",\s*\d+,\s*(\w+)Token\)',source):
        result.setdefault(modules[module]+'.dll',set()).add(name)
    return result

def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('pe',type=Path);parser.add_argument('--output',type=Path);args=parser.parse_args()
    root=Path(__file__).resolve().parents[1]/'Bridge'
    if layout(args.pe.read_bytes())[2]==4:
        inventory=x86_inventory(root)
        def covered(library,name):
            host=canonical(library)
            if '.' not in host:host+='.dll'
            return name in inventory.get(host,())
        return report_imports(args,covered,'i386')
    return report_imports(args,x64_checker(root),'x64')

def x64_checker(root):
    groups={
      'kernel32.dll':['Kernel32Shims.cpp','Kernel32CoreShims.inl','ExtendedKernelShims.inl','ConsoleShims.inl','PipeShims.inl','EnvironmentShims.inl'],
      'ntdll.dll':['Kernel32Shims.cpp','Kernel32CoreShims.inl','NativeGuestShims.inl'],
      'advapi32.dll':['Advapi32Shims.cpp','NativeGuestShims.inl','OptionalContracts.inl'],
      'ucrtbase.dll':['CRT/MsvcrtShims.cpp','CRT/CrtExceptions.cpp','CRT/CrtDataExports.inl','CRT/CrtStartup.inl','CRT/CrtFileShims.inl','CRT/CrtStdioShims.inl','CRT/CrtFormattingShims.inl','CRT/CrtScanningShims.inl','CRT/CrtConsoleProcess.inl','CRT/CrtHeapShims.inl','CRT/CrtLocaleExports.inl'],
      'combase.dll':['OleShims.cpp'], 'ole32.dll':['OleShims.cpp'],
      'shell32.dll':['Shell32Shims.cpp'], 'cmdext.dll':['OptionalContracts.inl'],
      'msvcp140.dll':['CRT/CrtExceptionPtr.inl'], 'msvcp140_app.dll':['CRT/CrtExceptionPtr.inl'],
      'winbrand.dll':['OptionalContracts.inl'], 'wldp.dll':['OptionalContracts.inl'],
      'user32.dll':['User32Shims.cpp','User32CompatibilityShims.inl','Win32Shims.cpp'],
      'uxtheme.dll':['CommonControlsShims.cpp'],
      'shlwapi.dll':['Win32Shims.cpp'],
      'gdi32.dll':['GDI/Gdi32Shims.cpp','GDI/Gdi32CompatibilityShims.inl'],
      'mpr.dll':['MprShims.cpp']}
    inventory={key:registered('\n'.join((root/name).read_text(encoding='utf-8-sig') for name in files)) for key,files in groups.items()}
    hybrid=(root/'HybridKernel.inl').read_text(encoding='utf-8-sig')
    for family,dll in (('NT','ntdll.dll'),('KERNEL','kernel32.dll')):
        inventory[dll][0].update(re.findall(r'HYBRID_'+family+r'\("([^"]+)"',hybrid))
        inventory[dll][0].update(registered(hybrid)[0])
    inventory['kernelbase.dll']=inventory['kernel32.dll'];inventory['msvcrt.dll']=inventory['ucrtbase.dll']
    # Only the explicitly forwarded memory functions and the exception surface.
    crt=(root/'CRT/MsvcrtShims.cpp').read_text(encoding='utf-8-sig')
    forwarded=crt.split('else if (vcruntime && (',1)[1].split('ImportedSymbol data',1)[0]
    exceptions=(root/'CRT/CrtExceptions.cpp').read_text(encoding='utf-8-sig')
    vcrt=set(re.findall(r'CRT_EH_EXPORT\("([^"]+)"',exceptions))
    vcrt.update(registered(forwarded)[0])
    vcrt.update({'__C_specific_handler','_CxxThrowException'})
    for dll in ('vcruntime140.dll','vcruntime140_1.dll','vcruntime140_app.dll','vcruntime140_1_app.dll'):
        inventory[dll]=(vcrt,set())
    redirects={}
    for dll,name,ordinal,host,target,target_ordinal in re.findall(r'\{ L"([^"]+)", L"([^"]*)", (\d+), L"([^"]+)", L"([^"]*)", (\d+) \}',(root/'GeneratedExportAliases.inl').read_text(encoding='utf-8-sig')):
        redirects[(dll.lower(),'#'+ordinal if int(ordinal) else name)]=(host,'#'+target_ordinal if int(target_ordinal) else target)
    def covered(library,name,visited=()):
        library=canonical(library);key=(library,name)
        if key in visited or len(visited)>=32:return False
        if library=='wldp.dll' and name in ['#2','#10']:return True
        known,insensitive=inventory.get(library,(set(),set()))
        if name in known or name.lower() in insensitive:return True
        if library=='ucrtbase.dll' and name.startswith('_o_') and not name[3:].startswith('_o_') and len(name)>3:
            return covered(library,name[3:],visited+(key,))
        target=redirects.get(key)
        return covered(*target,visited+(key,)) if target else False
    return covered

def report_imports(args,covered,arch):
    rows=imports(args.pe)
    for row in rows:row['source_registration_candidate']=covered(row['library'],row['name'])
    missing=[row for row in rows if not row['source_registration_candidate']]
    report={'pe':str(args.pe),'sha256':hashlib.sha256(args.pe.read_bytes()).hexdigest(),'verification':'Static source-registration audit only: no C++ build, address resolution or guest execution. Conditional DLL guards and native linking require runtime validation.','regular':sum(not row['delay'] for row in rows),'delay':sum(row['delay'] for row in rows),'uncovered':missing,'imports':rows}
    report['architecture']=arch
    if arch=='i386':
        report['verification']='Static x86 function and data adapters only. Guest DLLs, CLR startup and runtime behavior are not evaluated.'
    if args.output:args.output.write_text(json.dumps(report,indent=2),encoding='utf-8')
    print(f"Static audit: {report['regular']} regular; {report['delay']} delay; {len(missing)} symbol names without source-registration candidates.")
    for row in missing:print(row['library']+'!'+row['name'])
    raise SystemExit(bool(missing))

if __name__=='__main__':main()
