<#
.SYNOPSIS
  Fetch msquic (OpenSSL build) from NuGet, pinned by version and SHA-256.
  Output: qr/.deps/msquic-<version>/ with include/, lib/x64/, bin/x64/.
  The OpenSSL build, not Schannel: Schannel QUIC needs Windows 11 / Server 2022, and hosts
  include Windows 10 and Server 2016/2019 terminal servers. OpenSSL is linked into msquic.dll.
  msquic is MIT-licensed (https://github.com/microsoft/msquic); its LICENSE and
  THIRD-PARTY-NOTICES (OpenSSL, Apache-2.0) are copied alongside.
#>
[CmdletBinding()]
param(
    [string]$Version = '2.6.5',
    [string]$Sha256 = '60b524e059bd6be05838171866f3da9f8b16746fbb4d07688836ee113415c20a',
    [string]$DepsDir = ''
)
$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 leaves $PSScriptRoot empty inside param defaults.
if (-not $DepsDir) { $DepsDir = Join-Path (Split-Path $PSScriptRoot -Parent) '.deps' }
$dest = Join-Path $DepsDir "msquic-openssl-$Version"
$stamp = Join-Path $dest '.stamp'
if ((Test-Path -LiteralPath $stamp) -and ((Get-Content -Raw -LiteralPath $stamp).Trim() -eq $Sha256)) {
    Write-Output $dest
    exit 0
}
New-Item -ItemType Directory -Force $DepsDir | Out-Null
$pkg = Join-Path $DepsDir "msquic-openssl-$Version.nupkg.zip"   # .zip: Expand-Archive refuses other extensions
$url = "https://api.nuget.org/v3-flatcontainer/microsoft.native.quic.msquic.openssl/$Version/microsoft.native.quic.msquic.openssl.$Version.nupkg"
if (-not (Test-Path -LiteralPath $pkg) -or (Get-FileHash -Algorithm SHA256 -LiteralPath $pkg).Hash.ToLowerInvariant() -ne $Sha256) {
    & curl.exe -fLsS --retry 3 -o "$pkg.tmp" $url
    if ($LASTEXITCODE -ne 0) { throw "download failed: $url" }
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath "$pkg.tmp").Hash.ToLowerInvariant()
    if ($actual -ne $Sha256) { Remove-Item -Force "$pkg.tmp"; throw "SHA-256 mismatch for msquic $Version (expected $Sha256, got $actual)" }
    Move-Item -Force "$pkg.tmp" $pkg
}
$tmp = Join-Path $DepsDir "msquic-openssl-$Version.extract"
if (Test-Path -LiteralPath $tmp) { Remove-Item -Recurse -Force $tmp }
Expand-Archive -LiteralPath $pkg -DestinationPath $tmp -Force
if (Test-Path -LiteralPath $dest) { Remove-Item -Recurse -Force $dest }
New-Item -ItemType Directory -Force $dest | Out-Null
$native = Join-Path $tmp 'build\native'
Copy-Item -Recurse (Join-Path $native 'include') (Join-Path $dest 'include')
New-Item -ItemType Directory -Force (Join-Path $dest 'lib'), (Join-Path $dest 'bin') | Out-Null
Copy-Item -Recurse (Join-Path $native 'lib\x64') (Join-Path $dest 'lib\x64')
Copy-Item -Recurse (Join-Path $native 'bin\x64') (Join-Path $dest 'bin\x64')
Copy-Item (Join-Path $tmp 'LICENSE') (Join-Path $dest 'LICENSE')
Copy-Item (Join-Path $tmp 'THIRD-PARTY-NOTICES') (Join-Path $dest 'THIRD-PARTY-NOTICES')
Remove-Item -Recurse -Force $tmp
Set-Content -LiteralPath $stamp -Value $Sha256 -NoNewline
Write-Output $dest
