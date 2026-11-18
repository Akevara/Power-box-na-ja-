# Upload troubleshooting (ESP32 / CP210x)

Work top to bottom. Each step is cheap; hardware is the last resort.

## Port not found

| Check | Command |
|---|---|
| Device present? | `Get-CimInstance Win32_PnPEntity \| Where-Object Name -match 'COM\d+'` |
| Arduino view | `& $cli board list` |
| Driver | CP210x = `VID_10C4&PID_EA60`; CH340 = `VID_1A86&PID_7523` |

- No COM port at all → cable is charge-only, bad cable, or a hub. Try another
  cable/port. Windows shows "Unknown device" for a missing CP210x driver.
- Port number changed (COM7, COM9, …) → just pass `-Port COMx`; the script
  auto-detects CP210x/CH340/native USB but cannot tell two identical boards
  apart.
- Bluetooth links also appear as `COMx`; never flash those. Look for
  `protocol: "serial"` with `properties.vid`, or "USB" in the label.

## `Failed to connect ... No serial data received` / `Wrong boot mode`

1. **Something holds the port.** Close the Arduino IDE Serial Monitor, PuTTY,
   `arduino-cli monitor`, VS Code serial extension, or another `flash.ps1`.
   Windows error is `Access to the port 'COM5' is denied`.
2. **Slow the sync down:**

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1 -UploadSpeed 115200
   ```

   This appends `UploadSpeed=115200` to the FQBN. 115200 is slow but reliable.
3. **Auto-reset circuit did not work** (only now touch the board): hold **BOOT
   (IO0)**, tap **EN/RST**, release BOOT, start the upload, then press EN once
   more if it still waits. Mention to the user that this is the fallback, not
   the normal path.
4. **Brownout / flaky USB power**: the ESP32 drops out during TX at 921600.
   Use a powered hub or a short cable, or fall back to 115200.

## Upload succeeds but the old behavior persists

- Assets were not regenerated: run `py tools\embed_assets.py` then recompile.
  The board serves `powerbox_assets.h` from flash, so a stale header looks like
  a failed flash.
- You uploaded a stale `--input-dir`: recompile without `-SkipCompile`.
- Verify with the serial log; the `[adc]` line format changes between firmware
  versions and tells you which build is running.

## Board stuck in bootloader (no normal boot)

- Power-cycle the board (unplug/replug USB). esptool normally resets via RTS at
  the end; a stuck board means the auto-reset transistor path is flaky.
- Re-run the upload; if it connects immediately at a "waiting for download"
  state, that is actually convenient — the flash will start instantly.

## `erase_flash` (destructive — ask the user first)

Wipes NVS: saved Wi-Fi SSID/password and any API settings entered in the UI.
Only for "board keeps connecting to a network that no longer exists" or a
corrupted NVS.

```powershell
$esp = Get-ChildItem "$env:LOCALAPPDATA\Arduino15\packages\esp32\tools\esptool_py" -Recurse -Filter esptool.exe |
       Select-Object -First 1 -ExpandProperty FullName
& $esp --port COM5 erase_flash
powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1
```

After erasing, the board boots into the `PowerBox_AP` setup hotspot
(`12345678`, <http://192.168.4.1>).

## Compile failures worth knowing

- `powerbox_assets.h: No such file` → run `py tools\embed_assets.py`.
- `Sketch too big` → the FQBN lost `PartitionScheme=huge_app`.
- `secrets.h` errors → delete the hand-made `secrets.h` or fix its defines; the
  sketch falls back to `secrets.example.h` when the file is absent.
- Build artifacts live in `esp32\build` (README flow) — keep that directory as
  `--output-dir` so `--input-dir` matches.
