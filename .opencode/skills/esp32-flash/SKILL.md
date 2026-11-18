---
name: ESP32 Flash & Build
description: Build and upload the PowerBox ESP32 firmware over USB on COM5 with auto-reset (no BOOT press), then verify the new firmware is actually running from the serial log.
---

# ESP32 Flash & Build (PowerBox)

Use this skill whenever the task is *"upload / flash / re-flash the ESP32"* or a
firmware change must reach the board. The board auto-resets into the bootloader
over DTR/RTS, so **do not tell the user to hold BOOT** unless the fallback in
`references/troubleshooting.md` is needed.

## One command

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1
```

> Windows PowerShell 5.1 is the shell on this machine (`pwsh` is not installed),
> so use `powershell ... -File`, or call `.\scripts\flash.ps1` directly when the
> execution policy allows it.

The script finds `arduino-cli`, locates the sketch, auto-detects the ESP32 USB
port (CP210x / CH340 / native USB), compiles, uploads, and reads the boot log.
Useful switches: `-SkipCompile`, `-SkipUpload` (compile only), `-NoVerify`,
`-Port COM5`, `-UploadSpeed 115200` (slow fallback), `-EraseFlash` (destructive,
always ask first).

## Manual equivalent

```powershell
$cli  = "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
$fqbn = "esp32:esp32:esp32:PartitionScheme=huge_app"
$root = "D:\powerbox-main\powerbox-main"   # folder containing esp32\

& $cli compile --fqbn $fqbn --output-dir "$root\esp32\build" "$root\esp32\powerbox_esp32"
& $cli upload  -p COM5 --fqbn $fqbn --input-dir "$root\esp32\build" "$root\esp32\powerbox_esp32"
```

Run these from the folder that contains `esp32\`, or pass absolute paths as
above. Do **not** run `arduino-cli monitor` at the same time as `upload` — the
monitor holds the COM port open and the upload fails with "access denied".

## Board facts (this machine, verify if hardware changed)

| Item | Value |
|---|---|
| Chip | ESP32-D0WD-V3 (rev 3.1), 240 MHz |
| USB bridge | Silicon Labs CP210x `VID_10C4&PID_EA60` |
| Port | **COM5** (can renumber — auto-detect, don't hardcode) |
| FQBN | `esp32:esp32:esp32:PartitionScheme=huge_app` |
| Core | esp32 3.3.10, arduino-cli 1.5.0 |
| Flash size | 4 MB, app ~1.25 MB (39% of 3 MB) |

`huge_app` is required: the app image is ~1.25 MB and the web UI is embedded in
PROGMEM, so the default 1.31 MB app partition leaves no headroom.

## Why no BOOT press is needed

The CP210x `DTR`/`RTS` lines are wired to the ESP32 `EN` and `IO0` auto-reset
circuit. esptool toggles them at the start of the upload, so the chip enters the
serial bootloader by itself. A successful run ends with
`Hard resetting via RTS pin...` and the firmware starts on its own. Pressing
BOOT is only a fallback for a broken auto-reset circuit or a wrong port.

## Before compiling

- If `powerbox-control.html` / `powerbox-control.js` changed, regenerate the
  embedded assets **first**, otherwise the board keeps serving the old UI:

  ```powershell
  py tools\embed_assets.py      # from the folder that contains tools\
  ```

  The script writes `esp32\powerbox_esp32\powerbox_assets.h`. It is not
  automatic: an out-of-date header is the most common "my UI change did not
  show up" cause.
- `secrets.h` is git-ignored and may be missing. Without it the sketch falls
  back to `secrets.example.h` (empty `DEFAULT_API_KEY`). Uploading does **not**
  erase NVS, so Wi-Fi credentials and any key saved from the Settings UI still
  survive. Never commit real keys; do not create `secrets.h` unless the user
  asks.

## Verify the upload

The script prints the last serial lines. A good result contains a fresh boot
banner plus `[adc] ...` lines, and the format matches the code you just built
(e.g. `amp=0.40A (ac 0.40 dc -0.40)` after the ACS712 DC-wire change).

Manual check:

```powershell
$p = New-Object System.IO.Ports.SerialPort COM5,115200,None,8,one
$p.ReadTimeout = 1000; $p.Open(); Start-Sleep 1; $p.DiscardInBuffer()
$end = (Get-Date).AddSeconds(8)
while ((Get-Date) -lt $end) { try { $p.ReadLine() } catch {} }
$p.Close()
```

Report what the log shows. Normal-but-notable lines:

- `[wifi] retrying "<ssid>"` / `reason 201` = saved AP not found. The board
  still serves `PowerBox_AP` at <http://192.168.4.1>; user must re-save Wi-Fi
  via the UI (or the AP is simply out of range).
- `[wifi] STA disconnected (reason 36)` right after boot is a transient
  reconnect, not a flash failure.
- `bat=-1%` = battery chemistry not configured; not related to flashing.

## Rules

1. Always compile before uploading so a broken edit fails at build time, not on
   the board. Report compiler errors verbatim.
2. If the port is not found or the upload fails to connect, work through
   `references/troubleshooting.md` before touching hardware. Check the USB
   cable and close serial monitors first.
3. `-EraseFlash` / `erase_flash` wipes NVS (Wi-Fi + saved API settings). Only do
   it when the user explicitly agrees.
4. Confirm success with the serial log, not just exit code 0 — `Hash of data
   verified` proves the write, the log proves the boot.
