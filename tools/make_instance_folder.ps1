<#
.SYNOPSIS
Creates a cheap per-run copy of a Gothic game folder so several Gothic instances can run at once.

.DESCRIPTION
Why: Union (System\Shw32.dll) extracts its plugin DLLs from the VDFs into <game>\Data\$Templates$\ at every start
(fopen "w+b"), then LoadLibrary's them. A second instance that shares that folder (the same game folder, or a copy whose
Data is a junction to the original) gets ACCESS_DENIED on the DLLs the first instance has mapped, fopen returns NULL and
Union fwrite()s into the NULL FILE* -> MSVCR100 invalid parameter -> exit c0000417 (Shw32 UnionCore::LoadLibraryAST).
So every instance needs its own Data\$Templates$ - and with it its own Data directory.

Layout of the copy (same volume as the source, hard links need that; otherwise symlinks):
  Data\                 real directory; every file hard-linked (VDF/mod archives, nothing copied), except
  Data\$Templates$\     its own empty directory (Union fills it)
  System\               top-level files copied (ini files and DLLs get written/swapped); files larger than
                        -LinkAboveMB hard-linked instead (never deploy over those, see below)
  System\GD3D11\        copied, except Textures\ + Meshes\ (hard-linked: the normal/replacement texture packs),
                        cache\ (junction to the source: SQLite WAL DBs are multi-process safe, the other caches
                        are written temp+rename) and Crashes\ (empty)
  System\Autorun\       copied: a test plugin put there must never land in the source
  System\<other dirs>   junctions to the source
  _work, Miles          junctions to the source (read-only at runtime)
  saves\                copied (-NoSaves: empty)
  root files            copied (uninstallers skipped)

Never write through a hard-linked file: replacing it with a copy (Copy-Item over it) writes into the source too.
Delete the link first, then copy. Files that builds deploy (ddraw.*, GDX_Fixes.*, GothicAutomation.*, GD3D11\*) are copied, not linked.

.EXAMPLE
  powershell -File tools\make_instance_folder.ps1 -Dest B:\DevDrive\sacred-work\inst-a
  $env:G2_SYSTEM_PATH = 'B:\DevDrive\sacred-work\inst-a\System'; python tools\gothic_auto.py run ...
.EXAMPLE
  powershell -File tools\make_instance_folder.ps1 -Dest B:\DevDrive\sacred-work\inst-a -Remove
#>
param(
    [string]$Source = 'B:\D\Spiele\Gothic 2 GOG',
    [Parameter(Mandatory)][string]$Dest,
    [double]$LinkAboveMB = 8,
    [switch]$NoSaves,
    [switch]$Refresh,   # re-sync an existing copy: new Data files linked, System\GD3D11 + ddraw.dll copied again
    [switch]$Remove     # delete the copy (junctions are removed as links, never followed)
)
$ErrorActionPreference = 'Stop'
$Source = (Resolve-Path $Source).Path.TrimEnd('\')
$Dest = [IO.Path]::GetFullPath($Dest).TrimEnd('\')
if ($Dest -ieq $Source) { throw 'Dest is the source folder' }

function Remove-Tree([string]$p) {
    # Junctions/symlinks are deleted as links; hard links just drop a name. Nothing in the source is touched.
    if (-not (Test-Path -LiteralPath $p)) { return }
    $i = Get-Item -LiteralPath $p -Force
    if ($i.LinkType -in 'Junction', 'SymbolicLink') { $i.Attributes = 'Directory, ReparsePoint'; [IO.Directory]::Delete($p, $false); return }
    if (-not $i.PSIsContainer) { [IO.File]::SetAttributes($p, 'Normal'); [IO.File]::Delete($p); return }  # Union marks asmcl.dll read-only
    Get-ChildItem -LiteralPath $p -Force | ForEach-Object { Remove-Tree $_.FullName }
    $i.Attributes = 'Directory'  # $Templates$ is read-only/hidden
    [IO.Directory]::Delete($p, $false)
}

# Union (Shw32) on the first start of an exe path it has no HKCU\Software\Piranha Bytes\Union entry for: sets these
# AppCompat layers (DEP off, DPI aware) and, if they were missing, stops on a modal "First start!" box ("Game system
# settings have been updated ... Please restart the game!") until OK is pressed. Seeding them makes the copy start like
# the source. Union then records its version under ...\Piranha Bytes\Union (both are removed again by -Remove).
$layersKey = 'HKCU:\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers'
$unionKey = 'HKCU:\Software\Piranha Bytes\Union'
# Gothic 1 runs as GothicMod.exe (Gothic.exe is the packed retail exe that only starts GothicStarter)
$exeName = if (Test-Path (Join-Path $(if ($Remove) { $Dest } else { $Source }) 'System\Gothic2.exe')) { 'Gothic2.exe' } else { 'GothicMod.exe' }
$exeCopy = Join-Path $Dest "System\$exeName"

if ($Remove) {
    Remove-ItemProperty -Path $layersKey -Name $exeCopy -ErrorAction SilentlyContinue
    Remove-ItemProperty -Path $unionKey -Name $exeCopy -ErrorAction SilentlyContinue
    if (-not (Test-Path $exeCopy)) { throw "$Dest does not look like a game copy" }
    if (Get-Process Gothic2, GothicMod -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$Dest\*" }) { throw 'a game from this copy still runs' }
    Remove-Tree $Dest; "removed $Dest"; return
}

$sameVolume = ([IO.Path]::GetPathRoot($Source) -ieq [IO.Path]::GetPathRoot($Dest))
Add-Type -Namespace MkInst -Name Native -MemberDefinition @"
[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] public static extern bool CreateHardLinkW(string link, string target, IntPtr sa);
[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] public static extern bool CreateSymbolicLinkW(string link, string target, int flags);
"@
$stats = @{ link = 0; copy = 0; junction = 0; bytesCopied = 0 }

function New-Link([string]$src, [string]$dst) {
    if (Test-Path -LiteralPath $dst) { return }
    # Win32 calls: names like "[Design] x.vdf" are wildcards to New-Item.
    $ok = if ($sameVolume) { [MkInst.Native]::CreateHardLinkW($dst, $src, [IntPtr]::Zero) } else { [MkInst.Native]::CreateSymbolicLinkW($dst, $src, 2) }
    if (-not $ok) { throw "link $dst -> $src failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())" }
    $stats.link++
}
function Copy-One([string]$src, [string]$dst) {
    if (Test-Path -LiteralPath $dst) {
        $d = Get-Item -LiteralPath $dst -Force
        if ($d.LinkType -eq 'HardLink' -or $d.LinkType -eq 'SymbolicLink') { [IO.File]::Delete($dst) }  # never write through
    }
    Copy-Item -LiteralPath $src -Destination $dst -Force
    $stats.copy++; $stats.bytesCopied += (Get-Item -LiteralPath $src -Force).Length
}
function New-Junction([string]$src, [string]$dst) {
    if (Test-Path -LiteralPath $dst) { return }
    cmd /c mklink /J "$dst" "$src" | Out-Null
    if ($LASTEXITCODE) { throw "junction $dst -> $src failed" }
    $stats.junction++
}
function Copy-Dir([string]$src, [string]$dst, [string[]]$junctionNames = @(), [string[]]$emptyNames = @(), [string[]]$linkNames = @()) {
    New-Item -ItemType Directory -Force $dst | Out-Null
    foreach ($e in Get-ChildItem -LiteralPath $src -Force) {
        $t = Join-Path $dst $e.Name
        if ($e.PSIsContainer) {
            if ($e.Name -in $junctionNames) { New-Junction $e.FullName $t }
            elseif ($e.Name -in $emptyNames) { New-Item -ItemType Directory -Force $t | Out-Null }
            elseif ($e.Name -in $linkNames) { Link-Dir $e.FullName $t }
            else { Copy-Dir $e.FullName $t }
        } else { Copy-One $e.FullName $t }
    }
}
function Link-Dir([string]$src, [string]$dst, [string[]]$emptyNames = @()) {
    New-Item -ItemType Directory -Force $dst | Out-Null
    foreach ($e in Get-ChildItem -LiteralPath $src -Force) {
        $t = Join-Path $dst $e.Name
        if ($e.PSIsContainer) {
            if ($e.Name -in $emptyNames) { New-Item -ItemType Directory -Force $t | Out-Null }
            else { Link-Dir $e.FullName $t }
        } else { New-Link $e.FullName $t }
    }
}

if ((Test-Path $Dest) -and -not $Refresh -and (Get-ChildItem $Dest -Force | Select-Object -First 1)) {
    throw "$Dest exists; use -Refresh to re-sync or -Remove to delete it"
}
New-Item -ItemType Directory -Force $Dest | Out-Null

# Data: every file hard-linked, own empty $Templates$ (the folder Union writes its plugin DLLs to).
Link-Dir "$Source\Data" "$Dest\Data" -emptyNames '$Templates$'

# System
$sys = "$Source\System"; $dsys = "$Dest\System"
New-Item -ItemType Directory -Force $dsys | Out-Null
foreach ($e in Get-ChildItem -LiteralPath $sys -Force) {
    $t = Join-Path $dsys $e.Name
    if ($e.PSIsContainer) {
        if ($e.Name -ieq 'GD3D11') { Copy-Dir $e.FullName $t -junctionNames 'cache' -emptyNames 'Crashes' -linkNames 'Textures', 'Meshes' }
        elseif ($e.Name -ieq 'Autorun') { Copy-Dir $e.FullName $t }
        else { New-Junction $e.FullName $t }
    } elseif ($e.Length -gt $LinkAboveMB * 1MB -and $e.Name -notmatch '^(ddraw|GDX_Fixes|GothicAutomation)\.') { New-Link $e.FullName $t }
    else { Copy-One $e.FullName $t }
}

# Root
foreach ($e in Get-ChildItem -LiteralPath $Source -Force) {
    $t = Join-Path $Dest $e.Name
    if ($e.PSIsContainer) {
        if ($e.Name -in 'Data', 'System') { continue }
        if ($e.Name -ieq 'saves') {
            if ($NoSaves) { New-Item -ItemType Directory -Force $t | Out-Null } elseif (-not (Test-Path $t)) { Copy-Dir $e.FullName $t }
        } elseif ($e.Name -in '_work', 'Miles') { New-Junction $e.FullName $t }
        # other saves_* / backup dirs: left out (add them by hand when a mod needs its own saves folder)
    } elseif ($e.Name -notmatch '(?i)uninst') { Copy-One $e.FullName $t }
}

# Marker: tools/gothic_auto.py only runs the game in folders that have it.
Set-Content -LiteralPath (Join-Path $Dest '.gd3d11-instance') -Value "instance of $Source"

if (-not (Test-Path $layersKey)) { New-Item -Path $layersKey -Force | Out-Null }
New-ItemProperty -Path $layersKey -Name $exeCopy -Value 'HighDpiAware  DisableNXShowUI' -PropertyType String -Force | Out-Null

"{0}: {1} hard links{2}, {3} copied ({4:N0} MB), {5} junctions" -f $Dest, $stats.link,
    $(if ($sameVolume) { '' } else { ' (symlinks: other volume)' }), $stats.copy, ($stats.bytesCopied / 1MB), $stats.junction
