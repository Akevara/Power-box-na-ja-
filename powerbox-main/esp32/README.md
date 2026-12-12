# PowerBox — ESP32 firmware

Firmware that serves the PowerBox web UI straight from the ESP32 and exposes the
HTTP API the UI expects. No Node.js server, no LittleFS upload step.

## Detected hardware (this machine)

| Item | Value |
|---|---|
| Chip | ESP32-D0WD-V3 (rev v3.1), 240 MHz, dual core |
| USB bridge | Silicon Labs CP210x (`VID_10C4&PID_EA60`) |
| Port | **COM5** |
| MAC | `1c:c3:ab:b3:da:e8` |
| FQBN | `esp32:esp32:esp32:PartitionScheme=huge_app` |
| Arduino core | esp32 **3.3.10** |

## First-time use (no Wi-Fi configured)

The board starts its own setup hotspot:

- **SSID:** `PowerBox_AP`
- **Password:** `12345678`
- **URL:** <http://192.168.4.1>

1. Connect your phone/laptop to `PowerBox_AP`.
2. Open <http://192.168.4.1>.
3. Tap **ตั้งค่า (Settings) → ตั้งค่า Wi-Fi**, enter your home Wi-Fi SSID and password, then **บันทึกการตั้งค่า**.

The board joins your network and keeps the credentials in NVS. The setup AP
stays up, so you can always reach it at `192.168.4.1`. Once joined, the UI is
also available at the board's LAN IP and at <http://powerbox.local>.

> If a serial log says `connecting to "<old SSID>"`, that network was left in
> NVS by a previous firmware. Either save new Wi-Fi credentials via the setup
> AP, or wipe it: `esptool.exe -p COM5 -b 115200 erase_flash`, then re-upload.

> Snapshots of the old `PowerBox-C31C` AP are gone; the name is now fixed as
> `PowerBox_AP` (same as the upstream git repo). If your device remembers an
> old password for that name, choose **Forget network** and reconnect with
> `12345678`.

## Files

| File | Purpose |
|---|---|
| `powerbox_esp32.ino` | Firmware: Wi-Fi, HTTP server, AI proxy, settings, scan |
| `powerbox_assets.h` | **Auto-generated** — HTML + JS embedded as PROGMEM literals |
| `secrets.h` | Real default API settings (git-ignored) |
| `secrets.example.h` | Template committed to the repo |
| `../tools/embed_assets.py` | Regenerates `powerbox_assets.h` from the web files |

## Endpoints

| Method | Path | Description |
|---|---|---|
| GET | `/` | Web UI |
| GET | `/powerbox-control.js` | Client logic (handles `?v=` query) |
| POST | `/api/chat` | Proxies the request body to `AI_BASE_URL` with `Authorization: Bearer <key>` |
| POST | `/api/settings` | Stores Wi-Fi + AI settings in NVS and joins the Wi-Fi. Rejects an empty SSID with HTTP 400 so saved credentials are never wiped. Also accepts `apPassword` (8–63 chars; blank = keep). Blank `password` / `API_KEY` keeps the stored value (the browser never gets them back); `clearApiKey:true` removes the key. `reconnect:true` forces a join attempt even when nothing changed. Returns `{"ok":true,"wifi_changed":<bool>,"ap_restart":<bool>}` |
| GET | `/api/settings` | Non-secret settings from NVS: `ssid`, `api_url`, `api_model`, plus `has_pass` / `has_api_key` / `ap_pass_set` flags. Passwords and keys are never returned |
| GET | `/api/status` | Real state: `sta_up`, `sta_ssid` (only when connected), `sta_ip`, `rssi`, `configured`, `target_ssid`, `last_ok_ssid`, `retry_in_s`, `retry_paused`, `last_reason`, `sta_channel`, `ap_ip`, free heap, relay state `master` / `dc`, plus sharing state `napt`, `clients`, `sse` (connected event-stream clients), `upstream_dns` |
| GET | `:81/events` | **Server-Sent Events** stream of the same JSON as `/api/status`, pushed once per second and immediately on every relay change. Runs on its own `AsyncWebServer` so a blocking port-80 handler (`/api/chat` up to 45 s) cannot stall it. Send `Accept: text/event-stream` (browsers' `EventSource` does); the response carries `Access-Control-Allow-Origin: *` because the UI is served from port 80 |
| GET | `/api/power` | Current relay state: `{"ok":true,"master":<bool>,"dc":<bool>,"out1":<bool>,"out2":<bool>}` |
| GET | `/api/sensors` | Real ADC readings (`ac_v`, `dc_v`, `amp`, `amp_ac`, `amp_dc`, `bat`) plus raw mV (min/max/avg/pp per pin) and the active calibration factors — open this from a phone while tuning. `amp` follows `ACS_ON_DC_WIRE` (true on this box) |
| GET/POST | `/api/sensors/recal` | Re-measures the ACS712 zero point and returns `{"ok":true,"acs_zero_v":<float>}`. GET is accepted so it can be triggered from a phone browser. The zero is the mean of ~400 ms of samples, so an *AC* load running during calibration averages out and does not skew it |
| POST | `/api/power` | Body `{"master":<bool>,"dc":<bool>}` (either or both) → drives the relays, returns the new state. HTTP 400 if neither field is present |
| GET | `/api/wifi/scan` | Returns `[{ssid,rssi,sec}]`; HTTP 500 + `{"error":...}` if the scan fails (no silent empty list) |
| POST | `/api/wifi/reconnect` | Joins the saved network now (works even while an AP client is connected) |
| POST | `/api/wifi/forget` | Clears the saved uplink and stops retrying; the setup AP keeps running |

Android/iOS/Windows captive-portal probes (`/generate_204`, `/hotspot-detect.html`,
`/connecttest.txt`, `/ncsi.txt`) redirect to `http://192.168.4.1/`.

The firmware keeps the model calls server-side, so the API key never has to be
used directly by the browser. (The current UI still contains a default key of
its own — see the note below.)

## Rebuild & re-upload

The sketch needs two third-party libraries (installed once per build machine):

```powershell
$cli = "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
& $cli lib install "Async TCP"               # ESP32Async 3.6.1 (NOT "AsyncTCP" by dvarrel)
& $cli lib install "ESP Async Web Server"    # ESP32Async 3.12.x
```

If the registry only offers the old `1.2.4-fork` build, install the tagged zip
instead (`--zip-path` needs `library.enable_unsafe_install: true` in the
arduino-cli config file):

```powershell
Invoke-WebRequest "https://github.com/ESP32Async/ESPAsyncWebServer/archive/refs/tags/v3.12.1.zip" -OutFile "$env:TEMP\eas.zip"
& $cli --config-file $cfg lib install --zip-path "$env:TEMP\eas.zip"
```

Then build and upload:

```powershell
$fqbn = "esp32:esp32:esp32:PartitionScheme=huge_app"

# after editing powerbox-control.html / powerbox-control.js:
py tools/embed_assets.py

& $cli compile --fqbn $fqbn --output-dir esp32\build esp32\powerbox_esp32
& $cli upload  -p COM5 --fqbn $fqbn --input-dir esp32\build esp32\powerbox_esp32
```

`huge_app` is used because the 3 MB app partition leaves plenty of room for the
embedded UI. The sketch currently uses ~1.33 MB.

## Notes / limitations

- The UI makes **no external requests**. The Google Fonts `<link>` tags were
  removed because the setup AP has no internet, and a blocking font request
  made the page render blank until it timed out.
- HTML/JS are served in 1 KB chunks (`sendProgmemPage`) instead of one large
  write, which avoids truncated pages on slow clients.
- **Live updates:** the UI opens an `EventSource` at `http://<box>:81/events`
  (SSE). The stream pushes the `/api/status` payload once per second and
  immediately after every relay change, so several phones/tabs stay in sync
  without polling. If the stream cannot be established (old browser, blocked
  port, 3 failed reconnects) the UI falls back to polling `/api/status` every
  5 s. A hidden tab closes the stream and reopens it when visible again.
- The SSE server is a second, **asynchronous** server: it keeps running while
  a blocking port-80 handler (`/api/chat`, Wi-Fi scan, recalibration) holds the
  main loop. Keep that split in mind when adding endpoints — anything that
  blocks for seconds belongs on port 80, not on the event stream.
- TLS uses `setInsecure()` (no certificate pinning) — fine for a prototype,
  not for production.
- `/api/chat` forwards the body as-is; the model is whatever the UI sent.
- AI defaults are OpenCode Go (`https://opencode.ai/inference/go/openai/v1/chat/completions`,
  model `deepseek-v4.1-flash`). No API key is stored in the repo: save the key
  once in Settings and it lives in NVS only.
- The setup AP and home Wi-Fi run in `WIFI_AP_STA` mode at the same time.
- **AP stays joinable while the uplink is missing:** the core's own
  auto-reconnect is disabled and retries are driven by `loop()` only. Retries
  pause completely while an AP client is connected (`softAPgetStationNum() > 0`),
  because a join scans every channel on the single radio and makes the AP
  unreachable for a second or two. Once a channel/BSSID has been learned, later
  attempts connect straight to it without scanning. Backoff is 10 s → 5 min.
- **Last known-good network:** the SSID/password that actually connected is kept
  in NVS (`okSsid`/`okPass`). After three failed attempts on the newly saved
  network, the box tries that one instead, so a typo does not lock it out. The
  UI's "forget network" button clears both.
- **Settings live on the ESP32, not in the browser.** NVS is the only store for
  Wi-Fi, the API key, the API URL and the model. `GET /api/settings` returns the
  non-secret fields plus `has_pass` / `has_api_key` flags; passwords and keys are
  never sent back to the browser, and the form shows "blank = keep existing".
- **Internet sharing (AP → STA NAT):** always on whenever the uplink is up. The
  board runs lwIP NAPT (`WiFi.AP.enableNAPT`) so devices on `PowerBox_AP` get
  internet through the home Wi-Fi. The DHCP server hands out the uplink's DNS
  (`WiFi.STA.dnsIP(0)`, falling back to the gateway / 8.8.8.8) instead of
  `192.168.4.1`. There is no toggle in the UI and no NVS setting — sharing
  cannot be switched off by accident.
  - Single 2.4 GHz radio: AP and STA share one channel, so expect roughly
    2–8 Mbps and higher latency. Fine for chat/basic browsing, not for 4K video.
  - Max 8 AP clients; the DHCP pool has 10 addresses.
  - AP restarts briefly when the uplink changes channel.
  - Clients that were already connected before the uplink came up may need
    to toggle their Wi-Fi once to pick up the new DNS.
- **Power control (real relays):** Output 1 = GPIO 27 (DC circuit), Output 2 =
  GPIO 33 (master shut-off). Both are `OUTPUT_OPEN_DRAIN` and active-LOW. Output
  2 is inverted, so `applyPower()` drives the coil the opposite way. Boot state
  is master **OFF** (power cut) and DC off: `applyPower(false, false)` runs at
  the end of the relay init, so a reboot or power cut never energises the load
  by itself. Switch state is not persisted, so every boot starts with the box
  off until it is switched on from the UI. The UI drives it through
  `/api/power` and syncs back from `/api/status` every 5 s.
- The AP password is configurable from the UI (8–63 chars). Changing it restarts
  the AP ~2.5 s after the save response, so connected devices must rejoin.
- The Wi-Fi settings UI shows only real data: the status bar and the top-bar
  connection pill poll `/api/status` every 5 s, the scan list only shows results
  from `/api/wifi/scan` (no built-in fake networks), and "saved" is reported
  only after `/api/settings` returns `ok` and the board actually joins the
  network (up to 20 s wait).
- No authentication on the HTTP API: anyone on the same network can control the
  box or read the settings endpoint.
