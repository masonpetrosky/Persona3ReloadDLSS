# Build the two standalone archives and a complete shadows + AO candidate from the
# same Release binaries. The enhanced profile explicitly opts into RT. Standalone
# upgrades keep the old DLAA defaults. ReShade and RenoDX are separate downloads.
[CmdletBinding()]
param([ValidateRange(0, 999)][int]$EnhancedBeta = 0)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$version = [regex]::Match((Get-Content (Join-Path $root 'CMakeLists.txt') -Raw),
  'project\(Persona3ReloadDLSS VERSION ([\d.]+)').Groups[1].Value
if (-not $version) { throw 'CMakeLists.txt has no project version.' }
$package = Join-Path $root 'package'
$dist = Join-Path $root 'dist'
$cache = Get-Content -LiteralPath (Join-Path $root 'build\CMakeCache.txt')
if ($cache -notcontains 'P3R_DEVELOPER:BOOL=OFF' -or $cache -notcontains 'CMAKE_BUILD_TYPE:STRING=Release') {
  throw 'Run build.ps1 without -Developer before packaging.'
}
$addons = @('Persona3ReloadDLSS', 'Persona3ReloadHudFix')
foreach ($id in $addons) {
  $addon = Get-Item -LiteralPath (Join-Path $root "build\$id.addon64")
  if ($addon.VersionInfo.FileVersion -ne $version) { throw "Rebuild $id for $version." }
}
$libs = [ordered]@{
  'nvngx_dlss.dll'  = 'D00B5B0AB29C3CA101B70C3A5ECB3A01B7EF33766A3383A28A18623083E6123E'
  'nvngx_dlssd.dll' = 'B49435AE346F227FEAFE7BBE937D88277EA0EE7323975EC06488F377FDB46CEE'
}
$sdk = Join-Path $root 'third_party\dlss\bin\rel'
foreach ($name in $libs.Keys) {
  $file = Join-Path $sdk $name
  if ((Get-FileHash -LiteralPath $file).Hash -ne $libs[$name] -or
      (Get-AuthenticodeSignature -LiteralPath $file).Status -ne 'Valid') {
    throw "Expected signed NVIDIA DLSS 310.9.16 release binary $name."
  }
}

function Write-PackageText([string]$File, [string]$Text) {
  $text = $Text.Replace('@VERSION@', $version).Replace("`r`n", "`n").Replace("`n", "`r`n")
  Set-Content -LiteralPath $File -Value $text -Encoding utf8NoBOM -NoNewline
}

function Copy-ReleaseAddon([string]$Id, [string]$Win64, [bool]$Enhanced) {
  Copy-Item -LiteralPath (Join-Path $root "build\$Id.addon64") -Destination $Win64
  $folder = Join-Path $Win64 $Id
  $licenses = Join-Path $folder 'licenses'
  New-Item -ItemType Directory -Path $licenses -Force | Out-Null
  $notices = @{
    'LICENSE.txt'        = 'LICENSE'
    'ReShade-LICENSE.md' = 'third_party\reshade\LICENSE.md'
    'ImGui-LICENSE.txt'  = 'third_party\imgui\LICENSE.txt'
  }
  $readme = 'README-HudFix.txt'
  if ($Id -eq 'Persona3ReloadDLSS') {
    $readme = 'README-DLSS.txt'
    $ini = Get-Content -LiteralPath (Join-Path $package "$Id.ini") -Raw
    if ($Enhanced) {
      foreach ($key in 'Mode', 'RayTracedShadows', 'RayTracedAO', 'RayReconstruction') {
        $match = "(?m)^$key=0(?=\r?$)"
        if ([regex]::Matches($ini, $match).Count -ne 1) { throw "Check the standalone default for $key." }
        $ini = $ini -replace $match, "$key=1"
      }
    }
    Write-PackageText (Join-Path $Win64 "$Id.ini") $ini
    foreach ($name in $libs.Keys) { Copy-Item -LiteralPath (Join-Path $sdk $name) -Destination $folder }
    $notices['NVIDIA-RTX-SDKs-LICENSE.txt'] = 'third_party\dlss\LICENSE.txt'
    $notices['NVAPI-LICENSE.txt'] = 'third_party\nvapi\License.txt'
    $notices['RenoDX-LICENSE.txt'] = 'third_party\reno_bridge\renodx\LICENSE'
    $notices['gtl-LICENSE.txt'] = 'third_party\reno_bridge\gtl\LICENSE'
    $notices['BSL-1.0.txt'] = 'package\BSL-1.0.txt'
    $notices['MaterialNotices.txt'] = 'package\MaterialNotices.txt'
  }
  Write-PackageText (Join-Path $folder 'README.txt') (Get-Content -LiteralPath (Join-Path $package $readme) -Raw)
  foreach ($name in $notices.Keys) {
    Copy-Item -LiteralPath (Join-Path $root $notices[$name]) -Destination (Join-Path $licenses $name)
  }
}

New-Item -ItemType Directory -Path $dist -Force | Out-Null
if ((Get-Item -LiteralPath $dist).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Check dist path.' }
$stage = Join-Path $dist ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null
try {
  foreach ($name in $addons + 'Persona3ReloadEnhanced') {
    $enhanced = $name -eq 'Persona3ReloadEnhanced'
    $folder = Join-Path $stage $name
    $archiveVersion = $version
    $win64 = Join-Path $folder 'P3R\Binaries\Win64'
    New-Item -ItemType Directory -Path $win64 -Force | Out-Null
    foreach ($id in $addons) {
      if ($name -eq $id -or $enhanced) { Copy-ReleaseAddon $id $win64 $enhanced }
    }
    if ($enhanced) {
      $manual = Get-Content -LiteralPath (Join-Path $package 'README-Enhanced.txt') -Raw
      $channel = 'Private test build'
      if ($EnhancedBeta) {
        $archiveVersion = "$version-beta.$EnhancedBeta"
        $channel = "Public beta $EnhancedBeta"
      }
      Write-PackageText (Join-Path $folder 'START HERE.txt') ($manual.Replace('@CHANNEL@', $channel))
    }
    $zip = Join-Path $stage "$name-$archiveVersion.zip"
    [IO.Compression.ZipFile]::CreateFromDirectory($folder, $zip)
    $dest = Join-Path $dist "$name-$archiveVersion.zip"
    [IO.File]::Move($zip, $dest, $true)
    "$name-$archiveVersion.zip  $((Get-FileHash -LiteralPath $dest).Hash)"
  }
} finally {
  # Only the private staging directory created above, never an existing release folder.
  $path = (Resolve-Path -LiteralPath $stage).Path
  if ($path -ne $stage -or (Split-Path -Parent $path) -ne $dist -or (Split-Path -Leaf $path) -notmatch '^[a-f0-9]{32}$') {
    throw 'Unexpected staging directory.'
  }
  Remove-Item -LiteralPath $path -Recurse -Force
}
