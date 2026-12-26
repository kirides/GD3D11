<#
.SYNOPSIS
Fills RenderHost\runtime with the x64 DLLs GD3D11RenderHost64.exe needs next to it. Downloads only what is missing or wrong.
.DESCRIPTION
- AMD FidelityFX SDK (FSR 2/3, frame generation): AMD's signed DLLs. The v2.4.0 release has no attached files, so they come from the tag's own
  commit; pinned by commit and SHA-256.
- D3D12 Agility SDK and DirectStorage: the NuGet packages and versions the normal package uses, read from
  .github\actions\package-artifacts\action.yml.
On Windows every DLL's signature must be valid too. Nothing downloaded is executed. Any failure ends the build.
#>
param( [string]$Runtime )
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Windows PowerShell downloads many times slower with the progress bar
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$repo = Split-Path $PSScriptRoot
if ( -not $Runtime ) { $Runtime = Join-Path $repo 'RenderHost/runtime' }
$onWindows = $PSVersionTable.PSEdition -ne 'Core' -or $IsWindows

$ffx = 'https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/signedbin/'
$amdFiles = [ordered]@{
    'amd_fidelityfx_loader_dx12.dll'   = 'E2191D3C0828BE45EB8AFFD4E3EC0378F2293ADC345B772A7170EDCF3B021ECB'
    'amd_fidelityfx_framegeneration_dx12.dll' = 'E6843252F58B0341A0D80F6A20BC0D840643EE95BC48C22CAC08745344577BB6'
    'amd_fidelityfx_upscaler_dx12.dll' = 'AAD4FCCCCB29084A655F9A4F9F613BD22C8C03FB4A0F8840148CC6543B4CCACE'
}
$action = Get-Content (Join-Path $repo '.github/actions/package-artifacts/action.yml') -Raw
function Get-PinnedVersion([string]$name) {
    if ( $action -notmatch "${name}: '([\d.]+)'" ) { throw "$name not found in package-artifacts/action.yml" }
    $Matches[1]
}
$packages = @(
    @{ Id = 'Microsoft.Direct3D.D3D12'; Version = Get-PinnedVersion 'AGILITY_SDK_VERSION'; From = 'build/native/bin/x64/'; To = 'GD3D11/D3D12'
       Files = 'D3D12Core.dll', 'd3d12SDKLayers.dll', 'D3D12StateObjectCompiler.dll' }
    @{ Id = 'Microsoft.Direct3D.DirectStorage'; Version = Get-PinnedVersion 'DSTORAGE_VERSION'; From = 'native/bin/x64/'; To = 'GD3D11/DirectStorage'
       Files = 'dstorage.dll', 'dstoragecore.dll' }
)

function Get-Sha([string]$path) { if ( Test-Path -LiteralPath $path ) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash } }
function Save-Url([string]$url, [string]$path) {
    Write-Host "Downloading $url"
    try { Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $path }
    catch { throw "Render host runtime: download failed: $url ($($_.Exception.Message))" }
}
function Assert-Signature([string]$path, [string]$signer) {
    if ( -not $onWindows ) { return }
    $s = Get-AuthenticodeSignature -LiteralPath $path
    if ( $s.Status -ne 'Valid' -or $s.SignerCertificate.Subject -notlike "CN=$signer*" ) {
        throw "Render host runtime: $(Split-Path $path -Leaf) has no valid signature of $signer (status $($s.Status), $($s.SignerCertificate.Subject))"
    }
}

New-Item -ItemType Directory -Force $Runtime | Out-Null
$stampPath = "$Runtime.sha256"   # what the NuGet packages contained: '<package> <version> <file> <hash>'
$stamp = @( if ( Test-Path -LiteralPath $stampPath ) { Get-Content -LiteralPath $stampPath } )
$temp = Join-Path ([IO.Path]::GetTempPath()) "gd3d11-runtime-$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory $temp | Out-Null
try {
    foreach ( $name in $amdFiles.Keys ) {
        $target = Join-Path $Runtime $name
        if ( (Get-Sha $target) -eq $amdFiles[$name] ) { continue }
        $file = Join-Path $temp $name
        Save-Url "$ffx$name" $file
        $got = Get-Sha $file
        if ( $got -ne $amdFiles[$name] ) { throw "Render host runtime: $name has SHA-256 $got, expected $($amdFiles[$name])" }
        Assert-Signature $file 'Advanced Micro Devices'
        Move-Item -LiteralPath $file $target -Force
    }
    foreach ( $p in $packages ) {
        $dir = Join-Path $Runtime $p.To
        $key = "$($p.Id) $($p.Version)"
        $missing = $p.Files | Where-Object { $sha = Get-Sha (Join-Path $dir $_); -not $sha -or $stamp -notcontains "$key $_ $sha" }
        if ( -not $missing ) { continue }
        $nupkg = Join-Path $temp "$($p.Id).zip"
        Save-Url "https://www.nuget.org/api/v2/package/$($p.Id)/$($p.Version)" $nupkg
        New-Item -ItemType Directory -Force $dir | Out-Null
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $zip = [IO.Compression.ZipFile]::OpenRead( $nupkg )
        try {
            foreach ( $name in $p.Files ) {
                $entry = $zip.Entries | Where-Object { $_.FullName -ieq "$($p.From)$name" }
                if ( -not $entry ) { throw "Render host runtime: '$($p.From)$name' is not in $key" }
                $file = Join-Path $temp $name
                [IO.Compression.ZipFileExtensions]::ExtractToFile( $entry, $file, $true )
                Assert-Signature $file 'Microsoft'
                Move-Item -LiteralPath $file (Join-Path $dir $name) -Force
                $stamp = @( $stamp | Where-Object { $_ -notlike "$($p.Id) * $name *" } ) + "$key $name $(Get-Sha (Join-Path $dir $name))"
            }
        } finally { $zip.Dispose() }
        Set-Content -LiteralPath $stampPath $stamp
    }
    Copy-Item -LiteralPath (Join-Path $repo 'RenderHost/amd_fidelityfx_LICENSE.txt') $Runtime -Force
    Write-Host "Render host runtime complete: $Runtime"
} finally { Remove-Item -LiteralPath $temp -Recurse -Force }
