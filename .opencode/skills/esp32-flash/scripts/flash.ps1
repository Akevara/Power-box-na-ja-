#requires -Version 5.1
<#
.SYNOPSIS
    Compile and flash the PowerBox ESP32 firmware over USB, then show the boot log.

.DESCRIPTION
    Finds arduino-cli, locates the sketch (folder containing esp32\), auto-detects the
    ESP32 USB serial port (CP210x / CH340 / native USB), compiles with the huge_app
    partition scheme, uploads with esptool's auto-reset (no BOOT press), and reads the
    serial log to prove the new firmware is running.

    Uploading does NOT erase NVS, so saved Wi-Fi and AI settings survive.

.PARAMETER Port
    Serial port, e.g. COM5. Omit to auto-detect the one ESP32 USB serial adapter.

.PARAMETER UploadSpeed
    0 = board default (921600). Use 115200 when the link is flaky.

.PARAMETER SkipCompile
    Upload the existing artifacts in esp32\build.

.PARAMETER SkipUpload
    Compile only.

.PARAMETER NoVerify
    Do not read the serial log after uploading.

.PARAMETER EraseFlash
    Destructive: wipes NVS (Wi-Fi credentials + saved API settings) before flashing.

.PARAMETER RepoRoot
    Folder containing esp32\powerbox_esp32. Auto-detected when omitted.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1 -SkipCompile -NoVerify

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1 -UploadSpeed 115200
#>
[CmdletBinding()]
param(
    [string]$Port,
    [string]$Fqbn = 'esp32:esp32:esp32:PartitionScheme=huge_app',
    [int]$UploadSpeed = 0,
    [switch]$SkipCompile,
    [switch]$SkipUpload,
    [switch]$NoVerify,
    [switch]$EraseFlash,
    [string]$RepoRoot
)

$ErrorActionPreference = 'Stop'

function Write-Step([string]$Text) { Write-Host "==> $Text" -ForegroundColor Cyan }

function Get-RepoRootCandidate([string]$Dir) {
    if (Test-Path (Join-Path $Dir 'esp32\powerbox_esp32\powerbox_esp32.ino')) { return $Dir }
    $nested = Join-Path $Dir 'powerbox-main'
    if (Test-Path (Join-Path $nested 'esp32\powerbox_esp32\powerbox_esp32.ino')) { return $nested }
    return $null
}

function Find-RepoRoot([string]$Start) {
    $dir = $Start
    while ($dir) {
        $hit = Get-RepoRootCandidate $dir
        if ($hit) { return (Resolve-Path $hit).Path }
        $parent = Split-Path -Parent $dir
        if (-not $parent -or $parent -eq $dir) { break }
        $dir = $parent
    }
    return $null
}

function Find-ArduinoCli {
    $paths = @(
        (Join-Path $env:LOCALAPPDATA 'Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe'),
        (Join-Path $env:ProgramFiles 'Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe')
    )
    foreach ($p in $paths) {
        if ($p -and (Test-Path $p)) { return $p }
    }
    $cmd = Get-Command arduino-cli.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw 'arduino-cli.exe not found. Install the Arduino IDE or add arduino-cli to PATH.'
}

function Resolve-Esp32Port {
    $found = @()
    $devices = @(Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '\(COM\d+\)' -and $_.DeviceID -match 'VID_(10C4|1A86|303A)' })
    foreach ($d in $devices) {
        if ($d.Name -match '\((COM\d+)\)') {
            $com = $Matches[1]
            $score = 9
            if ($d.DeviceID -match 'VID_10C4') { $score = 0 }       # CP210x
            elseif ($d.DeviceID -match 'VID_1A86') { $score = 1 }   # CH340
            elseif ($d.DeviceID -match 'VID_303A') { $score = 2 }   # native USB-JTAG
            $found += [pscustomobject]@{ Port = $com; Name = $d.Name; Score = $score }
        }
    }
    if ($found.Count -eq 0) { return $null }
    $bestScore = ($found | Measure-Object -Property Score -Minimum).Minimum
    $best = @($found | Where-Object { $_.Score -eq $bestScore })
    if ($best.Count -gt 1) {
        $names = ($found | ForEach-Object { "$($_.Port) [$($_.Name)]" }) -join '; '
        throw "Multiple ESP32 USB serial ports found: $names. Re-run with -Port COMx."
    }
    Write-Host "    port: $($best[0].Port)  ($($best[0].Name))"
    return $best[0].Port
}

function Get-EsptoolPath {
    $toolDir = Join-Path $env:LOCALAPPDATA 'Arduino15\packages\esp32\tools\esptool_py'
    if (-not (Test-Path $toolDir)) { return $null }
    $exe = Get-ChildItem $toolDir -Recurse -Filter esptool.exe -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($exe) { return $exe.FullName }
    return $null
}

function Read-SerialLog {
    param([string]$PortName, [int]$Baud = 115200, [int]$Seconds = 8)

    $lines = New-Object System.Collections.Generic.List[string]
    $sp = New-Object System.IO.Ports.SerialPort $PortName, $Baud, ([System.IO.Ports.Parity]::None), 8, ([System.IO.Ports.StopBits]::One)
    $sp.ReadTimeout = 1000
    try {
        $sp.Open()
        Start-Sleep -Milliseconds 1500
        $sp.DiscardInBuffer()
        $deadline = (Get-Date).AddSeconds($Seconds)
        while ((Get-Date) -lt $deadline) {
            try {
                $line = $sp.ReadLine()
                if ($line) { $lines.Add($line.TrimEnd()) }
            } catch [System.TimeoutException] { }
        }
    } catch {
        Write-Warning "Could not read ${PortName}: $($_.Exception.Message)"
        return @()
    } finally {
        if ($sp.IsOpen) { $sp.Close() }
        $sp.Dispose()
    }
    return $lines.ToArray()
}

# ---------------------------------------------------------------- locate stuff
Write-Step 'Locating project'
$root = $null
foreach ($start in @($RepoRoot, $PSScriptRoot, (Get-Location).Path)) {
    if (-not $start) { continue }
    $root = Find-RepoRoot $start
    if ($root) { break }
}
if (-not $root) {
    throw 'Sketch not found. Pass -RepoRoot <folder containing esp32\powerbox_esp32>.'
}

$sketch   = Join-Path $root 'esp32\powerbox_esp32'
$buildDir = Join-Path $root 'esp32\build'
Write-Host "    root:   $root"
Write-Host "    sketch: $sketch"

$cli = Find-ArduinoCli
Write-Host "    cli:    $cli"

$fqbn = $Fqbn
if ($UploadSpeed -gt 0) { $fqbn = "$Fqbn,UploadSpeed=$UploadSpeed" }
Write-Host "    fqbn:   $fqbn"

if (-not $SkipUpload -and -not $Port) {
    $Port = Resolve-Esp32Port
    if (-not $Port) {
        throw 'No ESP32 USB serial port found (CP210x/CH340/native USB). Check the cable, or pass -Port COMx.'
    }
}

# ------------------------------------------------------------------- compile
if (-not $SkipCompile) {
    Write-Step 'Compiling'
    & $cli compile --fqbn $fqbn --output-dir $buildDir $sketch
    if ($LASTEXITCODE -ne 0) { throw "Compile failed (exit $LASTEXITCODE)." }
} else {
    $appBin = Join-Path $buildDir 'powerbox_esp32.ino.bin'
    if (-not (Test-Path $appBin)) {
        throw "No build artifacts in $buildDir. Run without -SkipCompile first."
    }
    Write-Host '    (skipping compile)'
}

# -------------------------------------------------------------------- upload
if ($SkipUpload) {
    Write-Step 'Done (compile only)'
    return
}

if ($EraseFlash) {
    $esp = Get-EsptoolPath
    if (-not $esp) {
        throw 'esptool.exe not found under Arduino15\packages\esp32\tools\esptool_py.'
    }
    Write-Step "Erasing flash on $Port (NVS / Wi-Fi credentials will be lost)"
    & $esp --port $Port erase_flash
    if ($LASTEXITCODE -ne 0) { throw "erase_flash failed (exit $LASTEXITCODE)." }
}

Write-Step "Uploading to $Port (auto-reset, no BOOT press needed)"
& $cli upload -p $Port --fqbn $fqbn --input-dir $buildDir $sketch
if ($LASTEXITCODE -ne 0) {
    throw "Upload failed (exit $LASTEXITCODE). Do NOT ask for BOOT yet - close any serial monitor, then retry with -UploadSpeed 115200. See references\troubleshooting.md."
}

# -------------------------------------------------------------------- verify
if ($NoVerify) {
    Write-Step 'Done (verify skipped)'
    return
}

Write-Step 'Reading boot log'
$log = @(Read-SerialLog -PortName $Port -Seconds 8)
if ($log.Count -eq 0) {
    Write-Warning 'No serial output. The board is still flashed and running; check the monitor separately.'
} else {
    $log | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
    $alive = $log | Where-Object { $_ -match '\[adc\]|\[wifi\]|PowerBox|rst:' }
    if ($alive) {
        Write-Host '    -> firmware is running' -ForegroundColor Green
    } else {
        Write-Warning 'Serial output did not look like the PowerBox firmware. Check baud/port.'
    }
}

Write-Step 'Done'
