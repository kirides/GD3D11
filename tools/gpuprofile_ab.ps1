<#
.SYNOPSIS
  GPU A/B profiling of GD3D11 settings in real Gothic 2 runs (-GPUTIMERS zones, background automation).

.DESCRIPTION
  For every repeat, API and variant: one background launch (-GAUTOMATION, never takes focus or input) that loads a
  save (or starts a new game), visits the spots, measures the GPU zones per spot and grabs one screenshot per spot.
  Launches are interleaved (rep 1: A B, rep 2: B A, ...) so drift (heat, clocks, background load) hits every variant
  alike; the summary uses medians over the repeats. Restart-only settings (VisibilityBuffer, AccurateNormals, ...)
  work because every variant is its own launch.

  UserSettings.ini and Gothic.ini are backed up (SHA-256 noted) and restored at the end, also after errors/Ctrl+C.
  With -Deploy the files of a build folder (ddraw.dll, GD3D11\shaders, ...) are copied over the game's System folder
  for the run and the originals are put back afterwards (keep them with -KeepDeployed).

  Results: <Out>\<api>_<variant>_r<n>\ (Log.txt, spots.txt, PNGs) plus SUMMARY.md, summary.csv, zones_long.csv
  (tools\gpuprofile_extract.py; rerun it on a result folder at any time).

  Needs: Python 3 on PATH (or -Python), Pillow + numpy for screenshots/image diffs (pip install pillow numpy),
  Gothic 2 NotR 2.6 with a GD3D11 build that has -GAUTOMATION and -GPUTIMERS.

  Notebook (Radeon 680M) run, from the unpacked bundle folder in PowerShell (plug in the charger, close other GPU users):

    powershell -ExecutionPolicy Bypass -File .\tools\gpuprofile_ab.ps1 -GameSystem "<your Gothic 2 folder>\System" -Deploy .\System

  That compares VisibilityBuffer+VisBufferResolve off vs on, D3D12 and Vulkan, 3 repeats, 6 Khorinis spots from a
  new game, at the resolution in your UserSettings.ini (-Width 1920 -Height 1080 to force one); ~60-80 min.
  Load a save instead of a new game with -Save <slot>. Quick functional check first: -Repeats 1 -Spot market -Dwell 10

.EXAMPLE
  .\tools\gpuprofile_ab.ps1 -GameSystem 'D:\Games\Gothic II\System' -Api D3D12 -Repeats 1 -Spot market -Dwell 10
.EXAMPLE
  .\tools\gpuprofile_ab.ps1 -Variant 'visonly=Display.VisibilityBuffer=1;Display.VisBufferResolve=0','full=Display.VisibilityBuffer=1;Display.VisBufferResolve=1' -Save 7
.EXAMPLE
  # Gothic2NB city with absolute camera poses:  name=cam X Y Z yawDeg pitchDeg
  .\tools\gpuprofile_ab.ps1 -GameSystem 'B:\D\Spiele\Gothic2NB\System' -Save 13 -Spot 'city=cam 5946 2600 -1800 0 25'
#>
[CmdletBinding()]
param(
    # Gothic 2 System folder (the one with Gothic2.exe). Default: $env:G2_SYSTEM_PATH.
    [string]$GameSystem = $env:G2_SYSTEM_PATH,
    [string[]]$Api = @('D3D12', 'Vulkan'),
    # name=Section.Key=Value[;Section.Key=Value...]; the first one is the baseline. Several variants: comma list.
    [string[]]$Variant = @('off=Display.VisibilityBuffer=0;Display.VisBufferResolve=0',
                           'on=Display.VisibilityBuffer=1;Display.VisBufferResolve=1'),
    # Settings for every launch. VSync off: with VSync the GPU idles and clocks down, which inflates GPU zone times.
    [string[]]$Common = @('Display.VSync=0'),
    # 0 = keep the resolution in UserSettings.ini. The real back-buffer size of each launch is in SUMMARY.md.
    [int]$Width = 0,
    [int]$Height = 0,
    # Spot = NAME (beam the hero to a waypoint alias from tools\gothic_waypoints.json or a raw waypoint name)
    #      | NAME=beam WP | NAME=at WP dx dy dz yaw pitch | NAME=cam X Y Z yaw pitch
    [string[]]$Spot = @('market', 'upper_quarter', 'harbor', 'xardas_tower', 'onars_farm', 'forest'),
    # Savegame slot to load (Saves\savegameN); -1 = new game.
    [int]$Save = -1,
    [int]$Repeats = 3,
    [double]$Settle = 8,
    [double]$Dwell = 25,
    [string]$Out = '',
    # Folder laid out like the game's System folder (ddraw.dll, ddraw.pdb, GD3D11\shaders\...) to install for the run.
    [string]$Deploy = '',
    [switch]$KeepDeployed,
    # Extra Gothic command line for every launch, e.g. '-VKNODESCHEAP'.
    [string]$ExtraArgs = '',
    [string]$Python = 'python',
    # Optional exclusive lock file shared with other runners on the same game folder.
    [string]$LockFile = '',
    # Skip the GPU-load / power checks before starting.
    [switch]$NoChecks
)
$ErrorActionPreference = 'Stop'
$tools = $PSScriptRoot
if (-not $GameSystem) { throw 'Pass -GameSystem <Gothic 2>\System (or set G2_SYSTEM_PATH).' }
$GameSystem = (Resolve-Path $GameSystem).Path
if (-not (Test-Path "$GameSystem\Gothic2.exe")) { throw "No Gothic2.exe in $GameSystem" }
if (-not $Out) { $Out = Join-Path $tools ("auto_out\gpuprofile_" + (Get-Date -Format 'yyyyMMdd_HHmmss')) }
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path

# 'powershell -File' hands a comma list over as one string: split every list parameter on commas here.
$Api = @($Api -split ',' | % Trim | ? { $_ })
$Spot = @($Spot -split ',' | % Trim | ? { $_ })
$variants = foreach ($v in @($Variant -split ',' | % Trim | ? { $_ })) {
    $name, $sets = $v.Split('=', 2)
    if (-not $sets -or $name -notmatch '^[A-Za-z0-9][A-Za-z0-9.-]*$') { throw "Bad -Variant '$v' (want name=Sec.Key=V[;Sec.Key=V], name without '_')" }
    [pscustomobject]@{ Name = $name; Sets = @($sets.Split(';') | % Trim | ? { $_ }) }
}
$common = @($Common -split '[,;]' | % Trim | ? { $_ })
if ($Width -gt 0 -and $Height -gt 0) { $common += "Display.Width=$Width", "Display.Height=$Height" }
$ini = "$GameSystem\GD3D11\UserSettings.ini"
$gini = "$GameSystem\Gothic.ini"
$bak = "$Out\_backup"

function Get-Sha([string]$p) { if (Test-Path $p) { (Get-FileHash $p -Algorithm SHA256).Hash } else { '-' } }

# ---- checks -------------------------------------------------------------------------------------------------------
if (Get-Process Gothic2 -ErrorAction SilentlyContinue) { throw 'Gothic2.exe is already running; close it first.' }
function Test-Python([string]$code) {
    $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    try { & $Python -c $code 2>$null | Out-Null; $LASTEXITCODE -eq 0 } catch { $false } finally { $ErrorActionPreference = $old }
}
if (-not (Test-Python 'import sys; assert sys.version_info >= (3, 8)')) { throw "Python 3.8+ not found as '$Python' (pass -Python <path to python.exe>)." }
if (-not (Test-Python 'import PIL, numpy')) { Write-Warning 'Pillow/numpy missing (pip install pillow numpy): timings work, screenshots and image diffs do not.' }
if ($Save -ge 0 -and -not (Test-Path (Join-Path (Split-Path $GameSystem) "Saves\savegame$Save"))) { throw "No Saves\savegame$Save next to $GameSystem" }
if (-not $NoChecks) {
    $bat = Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue
    if ($bat -and ($bat | ? { $_.BatteryStatus -ne 2 -and $_.BatteryStatus -notin 6..9 })) {
        Write-Warning 'Running on battery: an iGPU clocks very differently on battery. Plug in the charger for comparable numbers.'
    }
    try {
        $s = (Get-Counter '\GPU Engine(*)\Utilization Percentage' -SampleInterval 1 -MaxSamples 3 -ErrorAction Stop).CounterSamples
        $busy = $s | ? { $_.InstanceName -match '^pid_(\d+)_' } | Group-Object { ($_.InstanceName -split '_')[1] } | % {
            [pscustomobject]@{ Pid = [int]$_.Name; Pct = ($_.Group | Measure-Object CookedValue -Sum).Sum / 3 } } | ? Pct -gt 5
        foreach ($b in $busy) {
            $pn = (Get-Process -Id $b.Pid -ErrorAction SilentlyContinue).ProcessName
            Write-Warning ("GPU busy: {0} (pid {1}) uses ~{2:N0}% of a GPU engine. Close it, or the timings are noise." -f $pn, $b.Pid, $b.Pct)
        }
    } catch { Write-Warning "GPU load check skipped ($($_.Exception.Message))" }
    try { if ((query user 2>$null) -match 'rdp-tcp') { Write-Warning 'A Remote Desktop session is active: it changes presentation and timings.' } } catch { }
}

# ---- lock, backup, deploy -----------------------------------------------------------------------------------------
Start-Transcript -Path "$Out\gpuprofile.log" -Append | Out-Null
$lockStream = $null
if ($LockFile) {
    try { $lockStream = [IO.File]::Open($LockFile, 'OpenOrCreate', 'ReadWrite', 'None') } catch { throw "Lock $LockFile is held by another runner." }
    $lb = [Text.Encoding]::UTF8.GetBytes("gpuprofile_ab pid $PID $(Get-Date -Format s)"); $lockStream.SetLength(0); $lockStream.Write($lb, 0, $lb.Length); $lockStream.Flush()
}
New-Item -ItemType Directory -Force $bak | Out-Null
$before = @{ ini = (Get-Sha $ini); gini = (Get-Sha $gini) }
if (Test-Path $ini) { Copy-Item $ini "$bak\UserSettings.ini" -Force }
if (Test-Path $gini) { Copy-Item $gini "$bak\Gothic.ini" -Force }
"UserSettings.ini SHA-256 $($before.ini)`nGothic.ini SHA-256 $($before.gini)" | Set-Content "$bak\manifest.txt"
$deployed = @(); $created = @()
try {
    if ($Deploy) {
        $Deploy = (Resolve-Path $Deploy).Path
        if (-not (Test-Path "$Deploy\ddraw.dll")) { throw "-Deploy $Deploy has no ddraw.dll" }
        foreach ($f in Get-ChildItem $Deploy -Recurse -File) {
            $rel = $f.FullName.Substring($Deploy.Length).TrimStart('\')
            $dst = Join-Path $GameSystem $rel
            if (Test-Path $dst) {
                if ((Get-Item $dst).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "$dst is a symlink; not deploying over it." }
                $b = Join-Path "$bak\system" $rel
                New-Item -ItemType Directory -Force (Split-Path $b) | Out-Null
                Copy-Item $dst $b -Force
                $deployed += $rel
            } else { $created += $rel }
            New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
            Copy-Item $f.FullName $dst -Force
        }
        $deployed | Set-Content "$bak\replaced.txt"; $created | Set-Content "$bak\created.txt"
        "deployed $($deployed.Count + $created.Count) files from $Deploy (ddraw.dll $((Get-Sha "$GameSystem\ddraw.dll").Substring(0, 12)))"
    }
    "game: $GameSystem   ddraw.dll $((Get-Item "$GameSystem\ddraw.dll").LastWriteTime)"
    "plan: $Repeats x $($Api -join ',') x $($variants.Name -join ',') = $($Repeats * $Api.Count * $variants.Count) launches; spots: $($Spot -join ', ')"

    # ---- launches ---------------------------------------------------------------------------------------------------
    $n = 0
    for ($r = 1; $r -le $Repeats; $r++) {
        foreach ($a in $Api) {
            $order = @($variants)
            if ($r % 2 -eq 0) { [array]::Reverse($order) }
            foreach ($v in $order) {
                $n++
                $dir = "$Out\$($a)_$($v.Name)_r$r"
                "== [$n] $a $($v.Name) rep $r  $(Get-Date -Format HH:mm:ss)"
                $py = @("$tools\gpuprofile_run.py", '--api', $a, '--out', $dir, '--system', $GameSystem,
                        '--save', $Save, '--settle', $Settle, '--dwell', $Dwell, "--args=$ExtraArgs")
                foreach ($s in $common + $v.Sets) { $py += '--set', $s }
                foreach ($s in $Spot) { $py += '--spot', $s }
                & $Python @py
                if ($LASTEXITCODE -ne 0) { Write-Warning "launch $n ended with an error (see $dir\run.txt)" }
                for ($w = 0; $w -lt 30 -and (Get-Process Gothic2 -ErrorAction SilentlyContinue); $w++) { Start-Sleep 1 }
                if (Get-Process Gothic2 -ErrorAction SilentlyContinue) { throw 'Gothic2.exe did not exit after a launch; stopping.' }
                if ((Test-Path "$dir\Log.txt") -and (Select-String "$dir\Log.txt" -Pattern 'DEVICE_HUNG|DEVICE_REMOVED|VK_ERROR_DEVICE_LOST' -Quiet)) {
                    throw "GPU device lost in $dir; stopping."
                }
            }
        }
    }
}
finally {
    for ($w = 0; $w -lt 30 -and (Get-Process Gothic2 -ErrorAction SilentlyContinue); $w++) { Start-Sleep 1 }
    if (Get-Process Gothic2 -ErrorAction SilentlyContinue) {
        Write-Warning "Gothic2.exe still running: NOT restoring. Restore by hand from $bak"
    } else {
        if (Test-Path "$bak\UserSettings.ini") { Copy-Item "$bak\UserSettings.ini" $ini -Force }
        if (Test-Path "$bak\Gothic.ini") { Copy-Item "$bak\Gothic.ini" $gini -Force }
        if ($Deploy -and -not $KeepDeployed) {
            foreach ($rel in $deployed) { Copy-Item (Join-Path "$bak\system" $rel) (Join-Path $GameSystem $rel) -Force }
            foreach ($rel in $created) { Remove-Item (Join-Path $GameSystem $rel) -Force -ErrorAction SilentlyContinue }
            "restored $($deployed.Count) replaced files, removed $($created.Count) added ones"
        }
        $after = @{ ini = (Get-Sha $ini); gini = (Get-Sha $gini) }
        if ($after.ini -eq $before.ini -and $after.gini -eq $before.gini) { 'RESTORED: UserSettings.ini and Gothic.ini match the backup (SHA-256)' }
        else { Write-Warning "ini files differ from the backup after restore; copies are in $bak" }
    }
    if ($lockStream) { $lockStream.Dispose(); Remove-Item $LockFile -ErrorAction SilentlyContinue }
}

& $Python "$tools\gpuprofile_extract.py" $Out --baseline $variants[0].Name | Select-Object -Last 3
"results: $Out\SUMMARY.md"
Stop-Transcript | Out-Null
