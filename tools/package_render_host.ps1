<#
.SYNOPSIS
Makes the self-contained package of the 64-bit renderer: a copy of the normal package plus GD3D11RenderHost64.exe, its x64
runtime DLLs and enabled.txt, which turns it on. The normal package is only read.
.EXAMPLE
  tools\package_render_host.ps1 -Package GD3D11-v1 -HostBuild RenderHost\x64\Release -Destination GD3D11-v1-64bit-renderer
#>
param(
    [Parameter(Mandatory)][string]$Package,      # unpacked normal package: System\, Data\
    [Parameter(Mandatory)][string]$HostBuild,    # folder with GD3D11RenderHost64.exe/.pdb and enabled.txt
    [Parameter(Mandatory)][string]$Destination,
    [switch]$Pdbs
)
$ErrorActionPreference = 'Stop'
if ( Test-Path -LiteralPath $Destination ) { throw "$Destination already exists" }
if ( Test-Path "$Package/System/GD3D11/RenderHost" ) { throw "$Package already contains a render host" }
& "$PSScriptRoot/fetch_render_host_runtime.ps1"
Copy-Item -LiteralPath $Package $Destination -Recurse
$dir = New-Item -ItemType Directory "$Destination/System/GD3D11/RenderHost"
Copy-Item "$PSScriptRoot/../RenderHost/runtime/*" $dir -Recurse
foreach ( $name in 'GD3D11RenderHost64.exe', 'GD3D11RenderHost64.pdb', 'enabled.txt' ) { Copy-Item -LiteralPath "$HostBuild/$name" $dir }
Copy-Item "$PSScriptRoot/../RenderHost/shaders/*" "$Destination/System/GD3D11/shaders" -Recurse -Force   # shaders only this renderer uses
if ( -not $Pdbs ) { Get-ChildItem $Destination -Recurse -Filter *.pdb | Remove-Item }
Write-Host "Created $Destination"
