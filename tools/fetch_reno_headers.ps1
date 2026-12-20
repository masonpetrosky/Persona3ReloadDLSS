# Header-only access to the same material textures as RenoDX UE Extended. Pin both
# repositories to the source of the supported build. No HDR add-on is downloaded.
$ErrorActionPreference = 'Stop'
$root = Join-Path $PSScriptRoot '..\third_party\reno_bridge'
$inputs = @(
  @{
    Repo = 'marat569/renodx'
    Ref = '6451b51f7aa0557ad564d25e6db29eab3f2b5757'
    Directory = 'renodx'
    Paths = @('LICENSE') + @('resource', 'cross_addon', 'platform', 'data', 'hash', 'log', 'format', 'bitwise').ForEach({
      "src/utils/$_.hpp"
    })
  }
  @{
    Repo = 'greg7mdp/gtl'
    Ref = '51eb683658378d67086d8fc04d5fd162a0ae30c5'
    Directory = 'gtl'
    Paths = @('LICENSE') + @('phmap', 'phmap_fwd_decl', 'phmap_utils', 'gtl_base', 'gtl_config', 'bits').ForEach({
      "include/gtl/$_.hpp"
    })
  }
)
foreach ($inputRepo in $inputs) {
  $target = Join-Path $root $inputRepo.Directory
  $base = "https://raw.githubusercontent.com/$($inputRepo.Repo)/$($inputRepo.Ref)"
  foreach ($file in $inputRepo.Paths) {
    $dst = Join-Path $target $file
    New-Item -ItemType Directory -Force -Path (Split-Path $dst) | Out-Null
    Invoke-WebRequest -Uri "$base/$file" -OutFile $dst -TimeoutSec 45
  }
  Set-Content -LiteralPath "$target\VERSION" -Value $inputRepo.Ref -Encoding ascii
}
