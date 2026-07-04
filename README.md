# ATC Tower Simulator

A real-time air traffic control radio simulator built on the **Waveshare ESP32-P4-WIFI6-Nano** board. The tower hosts a secure WebSocket server over HTTPS, serves a web-based radio client to browser-connected participants, and provides a live audio push-to-talk channel with waveform visualisation on the onboard ILI9341 LCD.

---

## 1. Hardware Required

| Component | Details |
|---|---|
| **Microcontroller board** | Waveshare ESP32-P4-WIFI6-Nano (ESP32-P4 host + ESP32-C6 WiFi co-processor via SDIO) |
| **Display** | ILI9341 240×320 SPI LCD (connected to the board's SPI2 bus) |
| **Audio codec** | ES8311 (I2C control + I2S audio, connected as described below) |
| **Flash** | 16 MB (onboard) |
| **PSRAM** | 32 MB HEX (in-package, onboard) |

### Pin Assignments (do not change)

**SPI / LCD (SPI2)**

| Signal | GPIO |
|---|---|
| MOSI | 23 |
| MISO | 27 |
| SCK  | 26 |
| CS   | 20 |
| DC   | 22 |
| RST  | 21 |

**I2C (ES8311 codec control)**

| Signal | GPIO |
|---|---|
| SDA | 7 |
| SCL | 8 |

**I2S (ES8311 audio)**

| Signal | GPIO |
|---|---|
| MCLK | 13 |
| BCLK | 12 |
| WS   | 10 |
| DOUT | 9  |
| DIN  | 11 |

---

## 2. Prerequisites

- **ESP-IDF v6.0.1** — exact version required (the ESP32-P4 rev v1.0 silicon selectors used in `sdkconfig.defaults` are version-specific)
- **Visual Studio Code** with the [Espressif IDF Extension](https://marketplace.visualstudio.com/items?itemName=espressif.esp-idf-vscode-extension) installed and configured
- **OpenSSL** — to generate the TLS certificate/key pair before building:
  - macOS / Linux: pre-installed
  - Windows: use **Git Bash** (which ships with OpenSSL) or install OpenSSL for Windows separately

> **Build path:** This project is intended to be built exclusively via the **VS Code ESP-IDF extension** (the ▶ "Build, Flash and Monitor" button or the ESP-IDF command palette). Bare `idf.py` CLI usage is not documented or tested.

---

## 3. Required Setup Steps

Follow these steps **in order** after cloning. Steps (c) and (d) are mandatory — the project will not connect to WiFi or build without them.

### a. Clone the repository

```sh
git clone <repository-url>
cd atc_tower
```

### b. Open in VS Code

Open the `atc_tower` folder in VS Code. The ESP-IDF extension will detect the project automatically (via `CMakeLists.txt`). Allow it to load the IDF environment.

### c. REQUIRED EDIT 1 — WiFi credentials

Open `main/wifi_ap.h` and replace the two placeholder values with your router's credentials:

```c
/* ---- Router credentials ---- */
#define WIFI_STA_SSID "__ATC_WIFI_SSID__"   /* <-- replace with your SSID   */
#define WIFI_STA_PASS "__ATC_WIFI_PASSWORD__" /* <-- replace with your password */
```

The tower runs in **station mode** — it joins your existing router rather than hosting its own access point. The router's DHCP server assigns the tower an IP, which is shown on the serial monitor and on the LCD home screen.

**This edit is mandatory.** The tower cannot connect to WiFi without it.

### d. REQUIRED EDIT 2 — Generate your TLS certificate and private key

The project uses HTTPS (TLS) via an embedded self-signed certificate. The certificate and private key files are **intentionally excluded from the repository** (`main/server_cert.pem` and `main/server_key.pem` are listed in `.gitignore`) because a private key must never be committed to a public repository.

You must generate your own pair before building. Run the following command from the **project root** (`atc_tower/`) in a terminal:

```sh
openssl req -x509 -newkey rsa:2048 -nodes \
  -keyout main/server_key.pem \
  -out main/server_cert.pem \
  -days 3650 \
  -subj "/CN=tower.local"
```

On Windows, run this in **Git Bash** (not PowerShell or CMD).

This creates a self-signed certificate valid for 10 years, identifying the tower as `tower.local`. The two generated files are consumed at build time by the ESP-IDF toolchain (`EMBED_TXTFILES` in `main/CMakeLists.txt`) and baked directly into the firmware binary — no SD card or file system needed.

**This step is mandatory.** The build will fail with a missing-file error if `server_cert.pem` or `server_key.pem` are absent.

### e. Select COM port

In VS Code, click the port selector in the status bar (bottom of the window) and choose the COM port that corresponds to your ESP32-P4-NANO board. This is a per-machine setting and does not require any source code change.

### f. Set target to esp32p4

In VS Code, open the command palette (`Ctrl+Shift+P` / `Cmd+Shift+P`) and run:

```
ESP-IDF: Set Espressif Device Target
```

Select **esp32p4**.

### g. Build

Click the **Build** button in the VS Code status bar, or run `ESP-IDF: Build your Project` from the command palette.

### h. Flash and monitor

Click the **Flash** button (or **Build, Flash and Monitor**) in the VS Code status bar. The tower will boot, connect to your WiFi network, and print its assigned IP address to serial.

---

## 4. Accessing the Tower

After flashing, the tower connects to the WiFi network you configured in step (c). You can reach it in two ways:

- **mDNS hostname:** `https://tower.local/` (works on most operating systems without any additional setup)
- **Direct IP:** check the serial monitor output or the LCD home screen's IP field for the DHCP-assigned address, then navigate to `https://<ip-address>/`

### ⚠️ Expected Browser Security Warning

Because the certificate is self-signed (not issued by a recognised public authority), your browser **will** show a security warning on first visit — something like *"Your connection is not private"* or *"Warning: Potential Security Risk Ahead."*

**This is expected and safe for a local device you control.** It does not indicate anything is broken. Click through it once:

| Browser | How to proceed |
|---|---|
| **Chrome / Edge** | Click *"Advanced"*, then *"Proceed to tower.local (unsafe)"* |
| **Firefox** | Click *"Advanced"*, then *"Accept the Risk and Continue"* |
| **Safari** | Click *"Show Details"*, then *"visit this website"*, then confirm *"Visit Website"* in the popup |

The warning appears once per browser per device (not on every visit) unless the browser's cache or certificate store is cleared.

---

## 5. How It Works

- The tower hosts a **HTTPS + WebSocket server** (`wss://tower.local/ws`) directly on the ESP32-P4
- Up to 8 clients can connect simultaneously via a browser at `https://tower.local/`
- Clients select a role (pilot, ground, etc.) and use push-to-talk (PTT) to transmit 16 kHz PCM audio
- The tower relays audio frames between the appropriate clients in real time
- An **admin panel** is available at `https://tower.local/admin` — provides session logging and CSV export
- The LCD home screen shows current WiFi status, connected client count, IP address, and live mic/speaker waveforms

---

## 6. Known Limitations

- **Touch input:** The XPT2046 touch controller on this hardware revision is non-functional. All tower-side navigation uses the serial console (`p` = toggle PTT, `?` = help)
- **ADC:** Not calibrated; readings are uncorrected raw values
- **TLS:** The self-signed certificate will always produce a browser security warning (see section 4 above) — this is by design for local embedded use

---

## 7. Files You Should Not Modify

The following files are part of the deployed interface or boot experience and should not be edited without understanding their full role:

| File | Role |
|---|---|
| `main/web_client.html` | Browser radio client UI (embedded into firmware binary) |
| `main/admin.html` | Admin/logging panel UI (embedded into firmware binary) |
| `main/boot_logo.c` | Boot splash screen renderer |
| `main/boot_logo_assets.c` | Splash screen pixel data |

---

## 8. Project Structure

```
atc_tower/
├── CMakeLists.txt              # Root build file
├── sdkconfig.defaults          # Committed project-specific IDF config
├── partitions.csv              # Custom partition table (16 MB flash)
├── dependencies.lock           # IDF component manager lockfile
├── .gitignore
├── README.md
└── main/
    ├── CMakeLists.txt          # Component registration + embedded files
    ├── main.c                  # App entry point, LCD, audio capture/broadcast
    ├── wifi_ap.h               # ← EDIT YOUR WiFi SSID/PASSWORD HERE
    ├── wifi_ap.c               # WiFi STA init, mDNS, reconnect logic
    ├── web_server.c            # HTTPS server, WebSocket handler
    ├── web_server.h
    ├── tower_state.c           # Client table, PTT arbitration, session log
    ├── tower_state.h
    ├── audio_relay.c           # Binary audio frame validation and forwarding
    ├── audio_relay.h
    ├── boot_logo.c             # Boot splash renderer
    ├── boot_logo.h
    ├── boot_logo_assets.c      # Splash pixel data
    ├── boot_logo_assets.h
    ├── web_client.html         # Browser UI (embedded at build time)
    ├── admin.html              # Admin panel (embedded at build time)
    ├── server_cert.pem         # NOT in repo — generate with openssl (see step 3d)
    ├── server_key.pem          # NOT in repo — generate with openssl (see step 3d)
    └── idf_component.yml       # Component manager dependencies
```
