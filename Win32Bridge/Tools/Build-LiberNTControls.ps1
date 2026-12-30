# Builds a standalone guest DLL from LiberNT's ReactOS/Wine-derived comctl32 sources.
# Run from an x64 Visual Studio developer shell with LLVM lld-link on PATH.
param(
    [string]$SourceRoot = "$PSScriptRoot\..\reactos-master",
    [string]$Output = "$env:TEMP\Bridge-LiberNT-cc-x64",
    [string]$Graphics,
    [switch]$NativeReference
)
$ErrorActionPreference = 'Stop'
$Output = [IO.Path]::GetFullPath($Output)
if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64') { throw 'Use the x64 Native Tools shell.' }
$root = (Resolve-Path $SourceRoot).Path
$src = Join-Path $root 'dll\win32\comctl32'
if ($NativeReference -and !$Graphics) { throw 'NativeReference requires -Graphics.' }
$providers = 'libernt-user32.dll','libernt-gdi32.dll','bridgewin32u.dll'
if ($Graphics) {
    $Graphics = (Resolve-Path -LiteralPath $Graphics).Path
    foreach ($name in $providers) {
        if (!(Test-Path -LiteralPath (Join-Path $Graphics $name))) { throw "Missing $name in $Graphics" }
    }
}
$work = New-Item -ItemType Directory -Path (Join-Path $env:TEMP ("Bridge-controls-" + [guid]::NewGuid().ToString()))
# SDK equivalents of Wine annotations, internal control messages and debug macros.
@'
#define __WINE_ALLOC_SIZE(x)
#define __WINE_DEALLOC(x)
#define __WINE_MALLOC
#define COBJMACROS
#define OEMRESOURCE
#include <windows.h>
#include <wine/debug.h>
#undef __WINE_IS_DEBUG_ON
#define __WINE_IS_DEBUG_ON(dbcl,dbch) 0
#define ros_dbg_log(...) 0
#define __wine_dbg_get_channel_flags(channel) 0
#define ARRAY_SIZE(x) ARRAYSIZE(x)
#define NMTBWRAPHOTITEM struct { NMHDR hdr; INT idNew; INT iDirection; DWORD dwReason; }
#define LPTBSAVEPARAMSW TBSAVEPARAMSW*
#define TB_UNKWN464 (WM_USER+100)
#define SB_SETBORDERS (WM_USER+5)
#define NMTBINITCUSTOMIZE struct { NMHDR hdr; HWND hwndDialog; }
#define DRAGLISTMSGSTRINGW L"commctrl_DragListMsg"
#define DCX_USESTYLE 0x10000
#define PSH_WIZARD97_OLD 0x2000
#define PSH_WIZARD97_NEW 0x1000000
#define LPLVFINDINFOW LVFINDINFOW*
#define LPLVFINDINFOA LVFINDINFOA*
'@ | Set-Content "$work/compat.h" -Encoding ascii

# Keep the checkout intact. The Windows SDK omits the optional critical-section debug label.
(Get-Content "$src/animate.c") -replace '^.*cs.DebugInfo->Spare\[0\].*$','' | Set-Content "$work/animate.c" -Encoding ascii
foreach ($file in 'imagelist.c','treeview.c') {
    $contents = Get-Content "$src/$file" -Raw
    $contents = $contents.Replace('#include "wine/exception.h"', '#define __TRY __try')
    $contents = $contents.Replace('__EXCEPT_PAGE_FAULT',
        '__except(GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)')
    $contents.Replace('__ENDTRY','') | Set-Content "$work/$file" -Encoding utf8
}
(Get-Content "$src/rsrc.rc") -replace '#include "wine/wine_common_ver.rc"', '1 VERSIONINFO FILEVERSION WINE_FILEVERSION PRODUCTVERSION WINE_PRODUCTVERSION BEGIN END' | Set-Content "$work/rsrc.rc" -Encoding ascii
$files = Get-Content "$src/CMakeLists.txt" | Select-String '^    ([a-z0-9_]+\.c)\)?$' | ForEach-Object {
    $file = $_.Matches[0].Groups[1].Value
    if (Test-Path "$work/$file") { "$work/$file" } else { "$src/$file" }
}
if ($files.Count -ne 29) { throw 'Review the changed LiberNT comctl32 source list.' }
Push-Location $work
try {
    if ($Graphics) {
        python "$PSScriptRoot\Build-LiberNTMmio.py" --source $root --out $work.FullName
        if ($LASTEXITCODE) { throw 'MMIO provider build failed' }
    }
    cl.exe /nologo /O2 "$root\sdk\tools\spec2def\spec2def.c"
    if ($LASTEXITCODE) { throw 'Building spec2def failed' }
    & .\spec2def.exe '-a=x86_64' '--ms' '-d=comctl32.def' "$src\comctl32.spec"
    if ($LASTEXITCODE) { throw 'Export generation failed' }
    (Get-Content comctl32.def) -replace '^NAME ', 'LIBRARY ' | Set-Content controls.def -Encoding ascii
    rc.exe /nologo /dLANGUAGE_EN_US /dUNICODE /d__WINE_COMCTL32_VERSION=5 "/i$src" "/i$root\sdk\include" /fo comctl32.res rsrc.rc
    if ($LASTEXITCODE) { throw 'Resource compilation failed' }
    $flags = @('/nologo','/c','/MD','/Gy','/MP4','/O2','/W3','/DNDEBUG','/D_CRT_SECURE_NO_WARNINGS',
        '/DUNICODE','/D_UNICODE','/D__REACTOS__','/D_WINE','/D_COMCTL32_','/D__WINE_COMCTL32_VERSION=5',
        '/I.','/FIcompat.h',"/I$src","/I$root\sdk\include\reactos","/I$root\sdk\include")
    cl.exe @flags @files > compile.log
    if ($LASTEXITCODE) { throw "Compilation failed. See $work\compile.log" }
    $objects = $files | ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) + '.obj' }
    $libraries = 'user32.lib gdi32.lib advapi32.lib usp10.lib imm32.lib oleaut32.lib kernel32.lib ntdll.lib oleacc.lib winmm.lib uxtheme.lib ole32.lib uuid.lib shlwapi.lib'.Split(' ')
    # The Windows reference has no guest resolver. Give it the same named
    # subset via import libraries. Xbox keeps normal USER32/GDI32 imports.
    $referenceLibs = @()
    if ($NativeReference) {
        $referenceLibs += 'libernt-mmio.lib'
        $exports = Get-Content -LiteralPath "$PSScriptRoot\..\Bridge\LiberNTGraphics.inc"
        foreach ($kind in 'USER','GDI') {
            $dll = 'libernt-' + $kind.ToLowerInvariant() + '32.dll'
            $names = foreach ($line in $exports) {
                if ($line -match "^LIBERNT_$kind\((\w+)\)$") { $Matches[1] }
            }
            if (!$names) { throw "Missing $kind exports" }
            @("LIBRARY $dll", 'EXPORTS') + $names | Set-Content "$dll.def" -Encoding ascii
            lib.exe /nologo /machine:x64 "/def:$dll.def" "/out:$dll.lib"
            if ($LASTEXITCODE) { throw "Import library failed for $dll" }
            $referenceLibs += "$dll.lib"
        }
    }
    lld-link.exe /nologo /dll /out:comctl32.dll /def:controls.def comctl32.res @objects @referenceLibs @libraries /opt:ref
    if ($LASTEXITCODE) { throw 'Link failed' }
    $probeFlags = @()
    if ($Graphics) { $probeFlags += '/DBRIDGE_EXPECT_GRAPHICS' }
    if ($NativeReference) { $probeFlags += '/DBRIDGE_NATIVE_REFERENCE' }
    $probeLink = @()
    if ($Graphics -and !$NativeReference) { $probeLink += '/DELAYLOAD:comctl32.dll' }
    cl.exe /nologo /EHsc /MD /O2 /DUNICODE /D_UNICODE @probeFlags "$PSScriptRoot\..\GuestApps\Validation\LiberNTControls.cpp" user32.lib gdi32.lib /link /subsystem:windows @probeLink
    if ($LASTEXITCODE) { throw 'Validation executable build failed' }
    New-Item -ItemType Directory -Path $Output -Force | Out-Null
    $profile = @('comctl32.dll')
    if ($Graphics) {
        foreach ($name in $providers) {
            Copy-Item -LiteralPath (Join-Path $Graphics $name) -Destination $Output -Force
        }
        $profile += $providers
        Copy-Item -LiteralPath 'libernt-mmio.dll' -Destination $Output -Force
        $profile += 'libernt-mmio.dll'
        if (!$NativeReference -and (Test-Path -LiteralPath "$Output\ucrtbase.dll")) {
            $profile += 'ucrtbase.dll'
        }
    }
    Copy-Item LiberNTControls.exe -Destination "$Output\LiberNTControls.exe" -Force
    Copy-Item comctl32.dll -Destination "$Output\comctl32.dll" -Force
    $profile | Set-Content -LiteralPath "$Output\LiberNTControls.exe.dll-overrides" -Encoding ascii
    Write-Output "$Output\comctl32.dll"
}
finally { Pop-Location }
