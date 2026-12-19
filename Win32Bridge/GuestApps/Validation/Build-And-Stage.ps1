$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
$msbuild = & $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.Component.MSBuild -find MSBuild\Current\Bin\MSBuild.exe |
    Select-Object -First 1
if (-not $msbuild) { throw 'Visual Studio 2022 MSBuild was not found.' }

$project = Join-Path $PSScriptRoot 'Validation.vcxproj'
$apps = 'CrtValidation', 'SystemValidation', 'ConsoleValidation', 'Win32Gallery', 'FileHandleContracts', 'GraphicsContracts'
foreach ($app in $apps) {
    & $msbuild $project /nologo /m /v:minimal /t:Build /p:Configuration=Release /p:Platform=x64 "/p:ValidationApp=$app"
    if ($LASTEXITCODE -ne 0) { throw "$app failed to build." }
}
& $msbuild $project /nologo /m /v:minimal /t:Build /p:Configuration=Release /p:Platform=Win32 /p:ValidationApp=X86Dependency
if ($LASTEXITCODE -ne 0) { throw 'X86Dependency failed to build.' }
& $msbuild $project /nologo /m /v:minimal /t:Build /p:Configuration=Release /p:Platform=Win32 /p:ValidationApp=X86Validation
if ($LASTEXITCODE -ne 0) { throw 'X86Validation failed to build.' }
& $msbuild $project /nologo /m /v:minimal /t:Build /p:Configuration=Release /p:Platform=Win32 /p:ValidationApp=X86Gallery
if ($LASTEXITCODE -ne 0) { throw 'X86Gallery failed to build.' }
$stage = Join-Path $PSScriptRoot '..\Staged\TestApps'
New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Win32\Release\X86Dependency\X86Dependency.dll') -Destination $stage -Force
Copy-Item -LiteralPath (Join-Path $stage 'X86Dependency.dll') -Destination (Join-Path $stage 'X86DependencyLate.dll') -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Win32\Release\X86Validation\X86Validation.exe') -Destination $stage -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Win32\Release\X86Gallery\X86Gallery.exe') -Destination $stage -Force
foreach ($app in $apps) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "x64\Release\$app\$app.exe") -Destination $stage -Force
}
