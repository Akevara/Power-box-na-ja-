# AGENTS.md

## Layout & working directory

- Git root is `D:\powerbox-main`; the actual app is nested in `powerbox-main\`.
  Run build/asset commands from `D:\powerbox-main\powerbox-main` (the folder with
  `README.md`, `powerbox-control.*`, and `esp32\`).
- `esp32\powerbox_esp32\powerbox_esp32.ino` is the only firmware entrypoint.
  The UI is plain HTML/CSS/JS (no framework, bundler, or npm project).
- Tracked scratch files at the repo root (`cue-old-commits abc1234`,
  `h origin main`, `tatus`, `.aider.*`) are not part of the app; ignore them.

## Build, flash, verify

- There is no Node/npm build and no automated test suite. Verification is
  compile + flash + serial log/HTTP endpoints.
- After editing `powerbox-control.html` or `powerbox-control.js`, regenerate the
  embedded assets **first**:

  ```powershell
  py tools\embed_assets.py
  ```

  This rewrites `esp32\powerbox_esp32\powerbox_assets.h` (tracked; never edit by
  hand). A stale header is the usual reason a UI change "did not flash".
- Preferred flash path from the repo root:

  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File .opencode\skills\esp32-flash\scripts\flash.ps1
  ```

  The script auto-detects the CP210x port (currently COM5), compiles with
  `esp32:esp32:esp32:PartitionScheme=huge_app`, uploads with auto-reset, and
  prints the boot log. See `.opencode/skills/esp32-flash/` for troubleshooting.
- Manual equivalent from the project root:

  ```powershell
  $cli = "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
  $fqbn = "esp32:esp32:esp32:PartitionScheme=huge_app"
  & $cli compile --fqbn $fqbn --output-dir esp32\build esp32\powerbox_esp32
  & $cli upload -p COM5 --fqbn $fqbn --input-dir esp32\build esp32\powerbox_esp32
  ```

- `huge_app` is required: the sketch is ~1.33 MB and the default partition is
  too small. Build output lives in `esp32\build\` and is git-ignored.
- Two third-party libraries are required on the build machine (see
  `esp32/README.md`): **`Async TCP` 3.6.1** and **`ESP Async Web Server`
  3.12.x**, both by *ESP32Async*. Do not install the older `AsyncTCP` by
  dvarrel or `ESP Async Web Server@1.2.4-fork`; they do not build with core
  3.x.
- Uploading preserves NVS (Wi-Fi + saved API settings). `-EraseFlash` wipes it;
  ask before using it.
- Do not run `arduino-cli monitor` during upload. Verify success from `[adc]` /
  `[wifi]` serial lines, not just the upload exit code.

## UI modes

- `powerbox-control.js` defines `isDeviceUi()` as false only for `file://` or
  port `5500`; those are preview/mock mode. Any other host/port is device mode
  and talks to the ESP32 `/api/*` endpoints.
- To preview without hardware, open the HTML directly or serve it on port 5500.
  Telemetry is simulated there; do not expect real sensor values.
- In device mode the UI must not invent sensor values. If `/api/status` fails it
  shows "cannot reach box" instead of fake data.
- Device mode prefers the SSE stream at `http://<box>:81/events` (same JSON as
  `/api/status`, ~1 Hz). Polling `/api/status` every 5 s is only the fallback
  when `EventSource` cannot connect or fails 3 reconnects. A hidden tab closes
  the stream and reopens it on `visibilitychange`.
- The SSE server is a separate `AsyncWebServer`; the blocking handlers
  (`/api/chat`, Wi-Fi scan, sensor recal) stay on the synchronous port-80
  server so they cannot stall the stream.
- Editing `powerbox-control.*` alone does not change what the board serves;
  regenerate assets and reflash.
- `.env` is documentation only; no script or firmware reads it. Firmware
  defaults come from `secrets.h` (git-ignored, falling back to
  `secrets.example.h`), and values saved from the UI in NVS take priority.
  `secrets.h` is absent by default; don't create it unless asked.
- AI defaults are OpenCode Go (`https://opencode.ai/inference/go/openai/v1/chat/completions`,
  model `deepseek-v4.1-flash`). `DEFAULT_AI_CONFIG.API_KEY` is intentionally
  empty — the key is entered in Settings and stored in the box's NVS; never
  commit a key there.

## Firmware / hardware gotchas

- ADC pins: AC = GPIO34, DC = GPIO35, AMP = GPIO32. All are ADC1; ADC2 does not
  work while Wi-Fi is active. Attenuation is 11 dB.
- Relays: GPIO27 (Output1 / DC), GPIO33 (Output2 / master), active-LOW,
  `OUTPUT_OPEN_DRAIN`. Output2 is inverted: logical ON energises the coil and
  **cuts** power. Boot state is master OFF (power cut), DC OFF; state is not persisted.
- Fitted current sensor is ACS712-30A (0.066 V/A at 5 V) on the battery/DC wire.
  `ACS_ON_DC_WIRE = true`, so UI `amp` is the DC component and `amp_ac` is the
  AC RMS component.
- `ACS_SENSITIVITY` is derived from `ACS_VCC` and `ACS_OUTPUT_DIVIDER`
  (`1.0` = direct, `0.5` = 2:1 divider). Direct 5 V saturates around 9 A; full
  30 A needs a divider. ACS712 requires a 4.5–5.5 V supply, so don't "fix" it by
  powering it from 3.3 V.
- `calibrateCurrentZero()` assumes no current at boot; `/api/sensors/recal`
  re-measures. `acs_zero_v` should be about VCC/2 (2.5 V direct, 1.25 V with a
  2:1 divider).
- The battery divider must be on the battery side of the Output1 relay. On the
  load side it reads ~0.7 V when DC is off.
- `sampleSensors()` blocks ~170 ms per second (3×1000 AC samples + 1000 AMP
  samples). Don't add long blocking work to `loop()`.

## API / behavior

- `/api/status` and `/api/sensors` are the source of truth. `/api/sensors` also
  exposes raw mV and calibration factors for tuning.
- `/api/power` POST body is `{master,dc}`. `/api/settings` rejects an empty
  SSID and persists to NVS; changing the AP password restarts the AP ~2.5 s
  later.
- The HTTP API has no authentication (prototype). Don't expose it to untrusted
  networks.
- Fallback setup AP: `PowerBox_AP` / `12345678` / http://192.168.4.1; mDNS is
  `powerbox.local`.

## References

- `PINOUT.txt` — wiring/pin map and sensor calibration notes.
- `esp32/README.md` — endpoints, full flash flow, and limitations.
- `.opencode/skills/esp32-flash/` — flash script and upload troubleshooting.
