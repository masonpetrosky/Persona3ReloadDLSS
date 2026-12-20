# Builds Persona3ReloadDLSS.addon64 with the newest installed Visual Studio (x64, Release).
param([string]$Config = 'Release', [switch]$Developer)
$ErrorActionPreference = 'Stop'

$sdk = Join-Path $PSScriptRoot 'third_party/dlss'
if (-not (Test-Path "$sdk/lib/nvsdk_ngx_s.lib") -or
    (Get-Content "$sdk/VERSION" -ErrorAction SilentlyContinue) -ne 'v310.9.16' -or
    -not (Test-Path "$sdk/bin/rel/nvngx_dlss.dll") -or -not (Test-Path "$sdk/bin/rel/nvngx_dlssd.dll")) {
  & "$PSScriptRoot\tools\fetch_dlss_sdk.ps1" | Out-Null
}
if (-not (Test-Path "$PSScriptRoot\third_party\nvapi\amd64\nvapi64.lib")) {
  & "$PSScriptRoot\tools\fetch_nvapi.ps1" | Out-Null
}

$hdr = Join-Path $PSScriptRoot 'third_party/reno_bridge'
if ((Get-Content "$hdr/renodx/VERSION" -ErrorAction SilentlyContinue) -ne '6451b51f7aa0557ad564d25e6db29eab3f2b5757' -or
    (Get-Content "$hdr/gtl/VERSION" -ErrorAction SilentlyContinue) -ne '51eb683658378d67086d8fc04d5fd162a0ae30c5') {
  & "$PSScriptRoot\tools\fetch_reno_headers.ps1"
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ x64 toolset was not found.' }

$env:PATH = "$(Split-Path $vswhere);$env:PATH"
$devShell = Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
Import-Module $devShell
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

Push-Location $PSScriptRoot
try {
  # A Visual Studio update can remove the versioned cl.exe cached by CMake.
  $tree = if ($Developer) { 'build/diagnostics' } else { 'build' }
  $configure = @()
  if (Test-Path -LiteralPath "$tree/CMakeCache.txt") {
    $compiler = Select-String -Path "$tree/CMakeCache.txt" -Pattern '^CMAKE_CXX_COMPILER:[^=]+=(.+)$'
    if ($compiler -and !(Test-Path -LiteralPath $compiler.Matches[0].Groups[1].Value)) {
      $configure += '--fresh'
    }
  }
  $diagnostics = if ($Developer) { 'ON' } else { 'OFF' }
  cmake -S . -B $tree -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DP3R_DEVELOPER=$diagnostics" @configure
  if ($LASTEXITCODE) { throw 'CMake configure failed.' }
  cmake --build $tree
  if ($LASTEXITCODE) { throw 'Build failed.' }
  Get-Item "$tree\Persona3ReloadDLSS.addon64", "$tree\Persona3ReloadHudFix.addon64"
} finally {
  Pop-Location
}
