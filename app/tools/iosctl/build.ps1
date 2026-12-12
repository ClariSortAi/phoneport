param([string] $OutDir = (Join-Path $PSScriptRoot '..\..\build\Release\bin'))
$ErrorActionPreference = 'Stop'
$compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path -LiteralPath $compiler)) { throw '.NET Framework 4.x C# compiler is required.' }
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
$output = Join-Path $OutDir 'iosctl.exe'
$cmake = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\..\CMakeLists.txt') -Raw
$version = [regex]::Match($cmake, 'project\(AirWindows VERSION ([0-9.]+)').Groups[1].Value
$suffix = [regex]::Match($cmake, 'set\(AIRWINDOWS_VERSION_SUFFIX "([a-z0-9.\-]*)"\)').Groups[1].Value
if (-not $version) { throw 'Cannot read the application version.' }
$versionSource = Join-Path $OutDir 'iosctl-version.cs'
@("[assembly:System.Reflection.AssemblyVersion(`"$version.0`")]", "[assembly:System.Reflection.AssemblyFileVersion(`"$version.0`")]", "[assembly:System.Reflection.AssemblyInformationalVersion(`"$version$suffix`")]") |
    Set-Content -LiteralPath $versionSource -Encoding utf8
$sources = @(Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*.cs' | Select-Object -ExpandProperty FullName)
# UpdateWatch.cs uses Windows.ApplicationModel.PackageCatalog. These files are part of Windows
# itself; no Windows SDK is needed.
$framework = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319'
$winRuntime = @(
    (Join-Path $env:WINDIR 'System32\WinMetadata\Windows.ApplicationModel.winmd'),
    (Join-Path $env:WINDIR 'System32\WinMetadata\Windows.Foundation.winmd'),
    (Join-Path $framework 'System.Runtime.WindowsRuntime.dll'),
    (Join-Path $framework 'System.Runtime.dll'),
    (Join-Path $framework 'System.Runtime.InteropServices.WindowsRuntime.dll')
)
foreach ($reference in $winRuntime) {
    if (-not (Test-Path -LiteralPath $reference)) { throw "Windows Runtime reference not found: $reference" }
}
$references = @($winRuntime | ForEach-Object { "/r:$_" })
& $compiler /nologo /optimize /platform:x64 /codepage:65001 /warnaserror /target:exe "/out:$output" "/win32manifest:$PSScriptRoot\iosctl.manifest" /r:System.Drawing.dll /r:System.Web.Extensions.dll $references $sources $versionSource
if ($LASTEXITCODE -ne 0) { throw 'iosctl build failed.' }
Write-Host "Built $output"
