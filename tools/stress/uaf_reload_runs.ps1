# Lifetime stress: fast save-reload runs (uaf_reload.py) per graphics API, optionally followed by a D3D12 beam soak
# (uaf_soak.py). Background -GAUTOMATION only, the game never takes focus.
# Flow: back up the game folder's ddraw.dll/pdb, Gothic.ini, GD3D11\UserSettings.ini and GD3D11\shaders and write a
# SHA-256 manifest -> deploy the build -> runs -> restore (always) -> manifest diff.
# Per run a sampler writes Gothic2.exe private bytes / virtual size / working set every 5 s to mem.csv.
# Results: <OutDir>\<RunPrefix>N\ (driver.txt, mem.csv, soak.txt, Log_full.txt, result.json, new crash dumps).
#
# Example (5 runs per API):
#   .\uaf_reload_runs.ps1 -Apis 'D3D12,D3D12,D3D12,D3D12,D3D12,Vulkan,Vulkan,Vulkan,Vulkan,Vulkan,D3D11,D3D11,D3D11,D3D11,D3D11' -NoSoak
param(
    [string]$GameSystem = 'B:\D\Spiele\Gothic 2 GOG\System',   # Gothic 2 System folder the build is deployed into
    [string]$Repo = (Resolve-Path "$PSScriptRoot\..\..").Path,   # GD3D11 checkout (shaders come from D3D11Engine\shaders)
    [string]$Bin = '',                                           # folder with ddraw.dll + ddraw.pdb (default <Repo>\Release_AVX2)
    [string]$OutDir = '',                                        # results + backup (default <Repo>\_out)
    [string]$Python = 'python',
    [string]$Apis = 'D3D12,Vulkan,D3D11',                        # one run per entry, repeat an API for more runs
    [string]$Slots = '7,5',                                      # savegame slots the reloads alternate between
    [double]$Duration = 260,
    [double]$ReloadEvery = 20,
    [double]$BeamEvery = 5,
    [switch]$NoQuarantine,
    [switch]$NoSoak,
    [double]$SoakDuration = 540,
    [string]$RunPrefix = 'reload_run'
)
$ErrorActionPreference = 'Stop'
if (-not $Bin) { $Bin = "$Repo\Release_AVX2" }
if (-not $OutDir) { $OutDir = "$Repo\_out" }
$sys = $GameSystem
$bak = "$OutDir\backup"
$crash = "$sys\GD3D11\Crashes"
$autoOut = "$Repo\tools\auto_out"

function Write-Manifest([string]$path) {
    $files = @('ddraw.dll', 'ddraw.pdb', 'Gothic.ini', 'GD3D11\UserSettings.ini') | ForEach-Object { Join-Path $sys $_ } |
             Where-Object { Test-Path $_ }
    $files += (Get-ChildItem "$sys\GD3D11\shaders" -Recurse -File | Sort-Object FullName).FullName
    $files | ForEach-Object { '{0}  {1}' -f (Get-FileHash $_ -Algorithm SHA256).Hash, $_.Substring($sys.Length + 1) } |
        Set-Content $path -Encoding utf8
}

function Start-MemSampler([string]$csv) {
    Start-Job -ArgumentList $csv -ScriptBlock {
        param($csv)
        $ci = [Globalization.CultureInfo]::InvariantCulture
        'time,pid,private_mb,virtual_mb,workingset_mb' | Set-Content $csv
        while ($true) {
            foreach ($p in @(Get-Process Gothic2 -ErrorAction SilentlyContinue)) {
                [string]::Format($ci, '{0},{1},{2:F1},{3:F1},{4:F1}', (Get-Date -Format HH:mm:ss), $p.Id,
                    ($p.PrivateMemorySize64 / 1MB), ($p.VirtualMemorySize64 / 1MB), ($p.WorkingSet64 / 1MB)) | Add-Content $csv
            }
            Start-Sleep -Seconds 5
        }
    }
}

function Invoke-Run([int]$n, [string]$kind, [string]$api, [string]$dirName, [string]$filter, [string[]]$pyArgs) {
    $rd = "$OutDir\$dirName"; New-Item -ItemType Directory -Force $rd | Out-Null
    if (Get-Process Gothic2 -ErrorAction SilentlyContinue) { "Gothic2.exe running before run $n - stopping"; $script:stop = $true; return }
    $before = @(Get-ChildItem $crash -File -ErrorAction SilentlyContinue | Select-Object -Expand Name)
    "== run $n $kind $api  $(Get-Date -Format HH:mm:ss)"
    $job = Start-MemSampler "$rd\mem.csv"
    try { & $Python -I @pyArgs 2>&1 | Tee-Object "$rd\driver.txt" }
    finally { Stop-Job $job; Remove-Job $job -Force }
    $run = Get-ChildItem $autoOut -Directory -Filter $filter | Sort-Object LastWriteTime | Select-Object -Last 1
    if ($run) { Copy-Item "$($run.FullName)\*" $rd -Recurse -Force }
    $new = Get-ChildItem $crash -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name }
    foreach ($d in $new) { Copy-Item $d.FullName $rd; "new dump: $($d.Name)" }
    if ($new) { Copy-Item "$Bin\ddraw.pdb" $rd }
}

if (Get-Process Gothic2 -ErrorAction SilentlyContinue) { throw 'Gothic2.exe is running - game folder busy, not deploying.' }
if (Test-Path $bak) { throw "backup folder $bak already exists - rename it first, refusing to overwrite it" }
foreach ($f in "$Bin\ddraw.dll", "$Bin\ddraw.pdb", "$Repo\D3D11Engine\shaders", "$Repo\tools\gothic_auto.py") {
    if (-not (Test-Path $f)) { throw "missing $f" }
}

New-Item -ItemType Directory -Force $bak | Out-Null
Write-Manifest "$bak\manifest_before.txt"
Copy-Item "$sys\ddraw.dll", "$sys\ddraw.pdb", "$sys\Gothic.ini", "$sys\GD3D11\UserSettings.ini" $bak -Force
robocopy "$sys\GD3D11\shaders" "$bak\shaders" /E /NFL /NDL /NJH /NJS | Out-Null
"backup + manifest_before in $bak"

try {
    Copy-Item "$Bin\ddraw.dll", "$Bin\ddraw.pdb" $sys -Force
    robocopy "$Repo\D3D11Engine\shaders" "$sys\GD3D11\shaders" /E /NFL /NDL /NJH /NJS | Out-Null
    "deployed: " + (Get-FileHash "$sys\ddraw.dll").Hash + "  build: " + (Get-FileHash "$Bin\ddraw.dll").Hash

    $env:G2_SYSTEM_PATH = $sys
    $common = @('--tools-dir', "$Repo\tools")
    $n = 0; $script:stop = $false
    foreach ($api in $Apis.Split(',')) {
        $n++
        $py = @("$PSScriptRoot\uaf_reload.py", $api, "reload_$api", '--duration', $Duration, '--slots', $Slots,
                '--reload-every', $ReloadEvery, '--beam-every', $BeamEvery) + $common
        if ($NoQuarantine) { $py += '--no-quarantine' }
        Invoke-Run $n 'reload' $api "$RunPrefix$n" "*_reload_$api" $py
        if ($script:stop) { break }
    }
    if (-not $script:stop -and -not $NoSoak) {
        $n++
        Invoke-Run $n 'soak' 'D3D12' 'soak_run1' '*_uaf_D3D12' (@("$PSScriptRoot\uaf_soak.py", 'D3D12', 'uaf_D3D12', '--duration', $SoakDuration, '--poison') + $common)
    }
}
finally {
    if (Get-Process Gothic2 -ErrorAction SilentlyContinue) { Write-Warning "Gothic2.exe still running - NOT restoring; restore by hand from $bak" }
    else {
        Copy-Item "$bak\ddraw.dll", "$bak\ddraw.pdb", "$bak\Gothic.ini" $sys -Force
        Copy-Item "$bak\UserSettings.ini" "$sys\GD3D11\UserSettings.ini" -Force
        robocopy "$bak\shaders" "$sys\GD3D11\shaders" /MIR /NFL /NDL /NJH /NJS | Out-Null
        Write-Manifest "$bak\manifest_after.txt"
        $d = Compare-Object (Get-Content "$bak\manifest_before.txt") (Get-Content "$bak\manifest_after.txt")
        if ($d) { 'MANIFEST DIFFERS after restore:'; $d | Format-Table -AutoSize | Out-String -Width 300 }
        else { 'RESTORED: manifest after restore == before' }
    }
}
