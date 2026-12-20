<#
.SYNOPSIS
Builds GD3D11_Snow.vdf: the snow footstep crunches (SNOW_WALK_01..16, SNOW_RUN_01..12) for SnowTracks::StepSound.

.DESCRIPTION
The WAVs sit in the volume under _WORK\DATA\SOUND\SFX\GD3D11\, where the engine's sound search (DIR_SOUND) finds
them. Put the volume in the game's Data folder. By default the set is synthesised by tools\gen_snow_steps.py; pass
-SourceDir to pack recordings instead (same file names: 44.1 kHz or 22.05 kHz, mono, 16-bit PCM WAV).
Packing uses vdfsbuilder (https://github.com/kirides/vdfsbuilder).

.EXAMPLE
tools\build_snow_steps.ps1 -VdfsBuilder B:\G\go\vdfsbuilder\vdfsbuilder.exe -Out B:\tmp\GD3D11_Snow.vdf
#>
param(
    [string]$Out = "GD3D11_Snow.vdf",
    [string]$SourceDir = "",
    [string]$VdfsBuilder = "vdfsbuilder.exe",
    [string]$GameDir = ""   # optional: also copy the volume into <GameDir>\Data
)
$ErrorActionPreference = "Stop"
$stage = Join-Path ([IO.Path]::GetTempPath()) ("gd3d11_snowsteps_" + [Guid]::NewGuid().ToString("N"))
$sfx = Join-Path $stage "_WORK\DATA\SOUND\SFX\GD3D11"
New-Item -ItemType Directory -Force $sfx | Out-Null
try {
    if ($SourceDir) {
        Copy-Item (Join-Path $SourceDir "SNOW_*.WAV") $sfx
    } else {
        python (Join-Path $PSScriptRoot "gen_snow_steps.py") $sfx
        if ($LASTEXITCODE -ne 0) { throw "gen_snow_steps.py failed" }
    }
    $count = (Get-ChildItem $sfx -Filter "SNOW_*.WAV").Count
    if ($count -ne 28) { throw "expected 28 SNOW_*.WAV files, found $count" }
    $outFull = [IO.Path]::GetFullPath($Out)
    $vm = Join-Path $stage "snow.vm"
    @"
[BEGINVDF]
Comment=GD3D11 snow footsteps
BaseDir=.\
VDFName=.\GD3D11_Snow.vdf
[FILES]
_WORK\DATA\SOUND\SFX\GD3D11\*.WAV
[EXCLUDE]
[INCLUDE]
[ENDVDF]
"@ | Set-Content -Encoding ascii $vm
    & $VdfsBuilder -b "$stage\" -o $outFull $vm
    if ($LASTEXITCODE -ne 0) { throw "vdfsbuilder failed" }
    Write-Host "packed $count files into $outFull"
    if ($GameDir) {
        $target = Join-Path $GameDir "Data\GD3D11_Snow.vdf"
        # Never write through a hard link into another game folder (instance copies hard-link Data\*)
        if ((Test-Path $target) -and ((fsutil hardlink list $target | Measure-Object).Count -gt 1)) { throw "$target is hard-linked; not overwriting" }
        Copy-Item $outFull $target -Force
        Write-Host "copied to $target"
    }
} finally {
    Remove-Item -Recurse -Force $stage
}
