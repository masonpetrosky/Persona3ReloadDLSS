# Run before a deployment. The loader's version resource cannot distinguish
# the full add-on build. Confirm registration in ReShade.log after launching.
param([Parameter(Mandatory)][string]$Win64)
$ErrorActionPreference = 'Stop'
$loader = Join-Path $Win64 'dxgi.dll'
$version = (Get-Item -LiteralPath $loader -ErrorAction SilentlyContinue).VersionInfo
if ($version.ProductName -ne 'ReShade' -or $version.FileVersionRaw -lt [version]'6.9.1.0') {
  throw "Install ReShade 6.9.1 or newer with full add-on support as $loader before deploying."
}
