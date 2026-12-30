# GameDeck IoT — Standalone Retail Gaming Kiosk (ESP32-P4 + LVGL 9.5)

[![MCU](https://img.shields.io/badge/MCU-ESP32--P4%20%2B%20ESP32--C6-blue?style=flat-square)](https://www.espressif.com/)
[![Framework](https://img.shields.io/badge/ESP--IDF-5.4.2-orange?style=flat-square)](https://docs.espressif.com/projects/esp-idf/)
[![GUI](https://img.shields.io/badge/UI-LVGL%209.5%20(1024x600)-green?style=flat-square)](https://lvgl.io/)
[![3D Case](https://img.shields.io/badge/Enclosure-OpenSCAD%20%2B%20STL-purple?style=flat-square)](./case/)
[![License](https://img.shields.io/badge/License-MIT-lightgrey?style=flat-square)](./LICENSE)

**GameDeck IoT** is a production-deployed, **100% standalone 7-inch touchscreen retail kiosk** engineered for **BUG Holon Mall (Branch 40)**. Built on a dual-core 360 MHz **ESP32-P4** RISC-V SoC with an on-board **ESP32-C6** Wi-Fi 6 co-processor over SDIO, the device displays **206+ in-stock physical console games** (PS5, PS4, Nintendo Switch, Nintendo Switch 2, Xbox Series X) with live store pricing, real-time branch stock monitoring, cover art, Hebrew descriptions, accessibility zoom modes, and a custom screwless 3D-printed enclosure — **with zero PC or cloud backend required**.

<p align="center">
  <img src="docs/media/kiosk-store-3x3.jpg" alt="GameDeck IoT deployed in-store (3x3 view)" width="46%" />
  &nbsp;&nbsp;
  <img src="docs/media/kiosk-store-2x2.jpg" alt="GameDeck IoT deployed in-store (2x2 accessibility view)" width="35%" />
</p>
<p align="center">
  <em>Live retail deployment inside BUG Holon Mall — custom two-tone 3D-printed enclosure running standalone on store Wi-Fi (left: 3×3 default view, right: 2×2 accessibility view).</em>
</p>

---

## Why This Project Exists

Retail gaming shelves hold hundreds of boxed titles across five console generations, with prices changing weekly during promotions and inventory shifting daily. Customers frequently ask staff *"Do you have this game in stock right now, and what is today's price?"*

Rather than deploying an expensive tablet, Windows mini-PC, or cloud subscription, **GameDeck IoT** solves this on a **single embedded ESP32-P4 board** powered by a 5 V USB-C cable:

- **Zero-PC Autonomous Operation:** Connects directly to the store's 2.4 GHz Wi-Fi and talks straight to `https://www.bug.co.il` over TLS/HTTPS.
- **Instant Cold-Boot & Offline Resilience:** Boots straight to the full 206-game catalog, 206 cover images (SPIFFS), and 206 Hebrew descriptions (Flash RLE blob) in ~14 seconds — even if Wi-Fi is temporarily offline.
- **Live Pricing & Promotions:** Scrapes all 4 console categories (17+ paginated HTTPS pages) directly on the MCU every 60 minutes (and on-demand from the manager screen), updating sale prices and automatically reverting them when promotions end.
- **Live Store-Branch Stock Verification:** Politely checks `check-inventory` strictly for **Branch 40 (Holon Mall)** in the background (~13 req/min, respecting the site's 20 req/min rate limit with automatic 65 s backoff), hiding sold-out titles and restoring restocked ones live.
- **New Games Join by Themselves:** The hourly price sync also adds games that are on bug.co.il but not in the bundled catalog, up to 512 titles. They appear once Branch 40 confirms them. They have no cover or Hebrew description yet, because the image CDN blocks automated downloads.
- **Nothing Unconfirmed on Screen:** The bundled catalog is only a list of candidates. A game appears after Branch 40 confirms it, pre-orders stay hidden, and the last confirmed stock is saved to flash so a reboot starts from it. The very first boot fills up over ~15 minutes. Titles that are not on bug.co.il cannot be checked, so they stay hidden.
- **Honest When the Site Refuses It:** bug.co.il may answer the kiosk with HTTP 403. The kiosk then retries only every 15 minutes, lists the saved catalog, and shows a clear notice that stock and prices are unverified. It identifies itself as `GameDeck-IoT`, so the site can allow it.
- **Built-In Accessibility:** A header button enlarges covers, typography, and prices for visually impaired shoppers, with an automatic **2-minute inactivity reset** between customers.

---

## Live UI & Accessibility Modes (1024×600)

Hebrew, right-to-left interface. These pictures come from the [UI simulator](firmware/tools/ui-sim/), which runs the real `ui.c` on a PC; sale prices and descriptions in them are demo data. On the device, `:8080/screen.bmp` returns the live screen.

| Default view (9 games) | Larger view (6 games) | Largest view (4 games) |
| :---: | :---: | :---: |
| ![Default view](docs/media/ui-3x3.png) | ![Larger view](docs/media/ui-2x3.png) | ![Largest view](docs/media/ui-2x2.png) |
| **Game details** | **Search** | **Welcome screen** |
| ![Game details](docs/media/ui-details.png) | ![Search](docs/media/ui-search.png) | ![Welcome screen](docs/media/ui-welcome.png) |

- **Paging:** only the cards of the current page exist, so the catalog size does not affect the UI load. Use the side arrows or swipe.
- **Finding a game:** search by name, filter by console, sale or budget, sort by price or name.
- **Between customers:** after 2 minutes without touch, everything resets and the welcome screen opens, starting with the biggest discounts.
- **Manager screen:** hold the BUG logo for two seconds to see the most viewed games, searches that found nothing, the network state and the sync button. The counters are anonymous and restart at power-on.

![Manager screen](docs/media/ui-manager.png)

### Game Details Modal & Embedded RTL Hebrew Engine

The interface uses a Heebo subset with Hebrew letters (`firmware/main/fonts`). The long descriptions are bitmaps: to keep memory usage low and rendering instantaneous on the MCU, all **206 Hebrew game descriptions** are pre-rendered into `440×72` RGB565 bitmaps, RLE-compressed into a single `4.59 MB` binary blob (`descs.bin`), and stored in the unused upper region of the 8 MB `factory` flash partition (`0x210000`). When a customer taps any game card, the firmware streams and decompresses the exact Hebrew bitmap in milliseconds:

<p align="center">
  <img src="docs/media/dev-hebrew-modal.jpg" alt="Game details modal with crisp RTL Hebrew description" width="48%" />
  &nbsp;&nbsp;
  <img src="docs/media/dev-bench-board.jpg" alt="Bare 7-inch ESP32-P4 board on electronics bench" width="36%" />
</p>

---

## Key Engineering Highlights & Hard Problems Solved

1. **Direct 1 MB HTTPS Scraping on a Microcontroller (`mbedTLS` in PSRAM):**
   - Retail category pages on `bug.co.il` exceed `1.0 MB` uncompressed HTML. Standard ESP-IDF `mbedTLS` defaults to internal SRAM (`MBEDTLS_ERR_X509_ALLOC_FAILED`), failing TLS handshakes when LVGL + MIPI-DSI DMA buffers are active.
   - **Solution:** Enabled `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` + `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y` to move TLS buffers into the **32 MB stacked PSRAM** (`200 MHz`), paired with a custom zero-copy C HTML parser extracting `data-prodID`, `<div class="price">`, and sale `<ins>`/`<span>` prices across all 17 pages (`193/193` site titles matched).
2. **Rate-Limit-Aware Live Branch Inventory Monitor:**
   - Reverse-engineering the store inventory endpoint revealed a strict **20 requests/minute** ceiling (returning HTTP 200 with a Hebrew throttle notice instead of HTTP 429).
   - **Solution:** Built a polite state-machine poller (`poll_direct_holon_stock` in `firmware/main/net.c`) operating at 1 request per 4.5 seconds (~13 req/min), explicitly parsing `openBranchModal(40)` (ignoring national delivery stock), detecting Hebrew throttle messages for a 65-second backoff, and mutating `in_stock` counts and LVGL tabs live without blocking touch responsiveness.
3. **ESP-IDF 5.4.2 ESP32-P4 Kernel & Memory Patches:**
   - Stock ESP-IDF 5.4.2 exhibited stack assertion crashes on ESP32-P4 when allocating task stacks with capabilities (`xTaskCreateStaticPinnedToCoreWithCaps` treated byte counts as words, causing 4× over-allocation, and P4 TCM memory satisfied internal heap allocations).
   - **Solution:** Authored [`firmware/patches/esp-idf-5.4.2-p4-gamedeck.patch`](./firmware/patches/esp-idf-5.4.2-p4-gamedeck.patch) fixing TCM heap capability filtering, FreeRTOS stack byte-to-word conversion, and HTTP server cleanup task stack sizing.
4. **ESP-Hosted SDIO Wi-Fi Bring-Up (ESP32-P4 ↔ ESP32-C6):**
   - Diagnosed silent association drops (`WIFI_REASON_ASSOC_LEAVE / 8`) caused by unguarded reconnect timers interrupting active DHCP leases across multi-AP candidates.
   - **Solution:** Implemented boot-time active C6 RF scanning (`wifi_scan_diag`) to lock onto the strongest known 2.4 GHz store BSSID (`-43 dBm`), dedicated `WIFI_EVENT_STA_CONNECTED` association tracking, and a 30-second DHCP grace window.
5. **Custom Screwless Parametric 3D Enclosure (`OpenSCAD`):**
   - Designed a 3-piece, glue-free, screw-free enclosure (**Front Bezel**, **Vented Back Cover with PCB mounting pins**, and **15° Gravity Cradle Stand**) with right-side strain-relieved USB-C routing, printable support-free on a Bambu Lab P1S.

---

## System Architecture

<p align="center">
  <img src="docs/architecture.svg" alt="GameDeck IoT System Architecture" width="90%" />
</p>

> **Standalone & Companion Modes:** The production firmware runs **100% standalone** directly against `https://www.bug.co.il` over Wi-Fi (`firmware/main/net.c`). The repository also includes the optional Windows/Python companion backend (`server/gamedeck_app.py`) with UDP zero-config discovery (`4210`), HTTP catalog/thumbnail serving (`8000`), and hybrid SAP + Branch 40 stock caching for multi-kiosk deployments.

---

## Hardware Specifications & Pin Map

| Component | Specification |
| :--- | :--- |
| **Board** | VIEWE ESP32-P4-C6 7" Smart Display |
| **Primary MCU** | ESP32-P4 — Dual-Core RISC-V @ 360 MHz |
| **Memory** | 32 MB Stacked PSRAM (200 MHz XIP) · 16 MB QIO Flash (80 MHz) |
| **Display** | 7.0" IPS `1024×600`, JD9165 controller, 2-lane MIPI-DSI @ 750 Mbps |
| **Touchscreen** | Capacitive GT911 (I²C `SDA=GPIO7`, `SCL=GPIO8`, addr `0x5D`) |
| **Wi-Fi Co-Processor** | On-board ESP32-C6 (2.4 GHz) over 4-bit SDIO (`ESP-Hosted`) |
| **Power** | 5 V / 2 A via USB-C |

### GPIO Mapping
| Function | GPIO(s) |
| :--- | :--- |
| LCD Power Rails (`1.8 V` / `3.3 V`) | `GPIO4`, `GPIO5` |
| LCD Reset / Backlight (LEDC PWM) | `GPIO22`, `GPIO23` |
| Touch GT911 (`SDA` / `SCL`) | `GPIO7`, `GPIO8` |
| ESP32-C6 SDIO (`CLK`, `CMD`, `D0–D3`, `RESET`) | `18`, `19`, `14`, `15`, `16`, `17`, `54` |

### 16 MB Flash Partition & Asset Layout
| Offset | Size | Content |
| :--- | :--- | :--- |
| `0x002000` | 24 KB | 2nd-Stage Bootloader |
| `0x008000` | 3 KB | Custom Partition Table (`8 MB factory` + `7 MB SPIFFS`) |
| `0x010000` | ~1.74 MB | `gamedeck_p4.bin` (LVGL 9.5 UI + Direct HTTPS Sync + C6 Host) |
| `0x210000` | ~4.59 MB | `descs.bin` (RLE-compressed RGB565 Hebrew descriptions for all 206 titles) |
| `0x810000` | 7.00 MB | `spiffs_sap.bin` (`catalog.json` seed + 206 × `96×96` RGB565 game covers) |

---

## 3D-Printed Enclosure & CAD Model

Designed from scratch in **OpenSCAD** for the **VIEWE 7" ESP32-P4-C6** board and printed on a **Bambu Lab P1S** with **zero screws, zero glue, and zero supports**. The two enclosure halves press-fit with internal friction ribs, four printed alignment pins locate the PCB, and the 15° desk cradle holds the display by gravity while routing a right-angle USB-C power cable cleanly out the right side.

<p align="center">
  <img src="case/renders/model_views.png" alt="OpenSCAD 3D Enclosure Model — Front, Back Vents, and Screwless Exploded Assembly" width="96%" />
</p>
<p align="center">
  <em>Parametric OpenSCAD 3D model: front desk stand (left), rear convection vents &amp; USB-C cutout (center), and screwless snap-fit exploded assembly (right).</em>
</p>

### Printable 3D Model Files (Interactive STL Viewer on GitHub)

Click any `.stl` file below to inspect and rotate the 3D mesh directly in GitHub's built-in 3D viewer:

| File | Part | Dimensions (mm) | Print Orientation & Estimate |
| :--- | :--- | :---: | :--- |
| **[`01_bezel.stl`](./case/01_bezel.stl)** | Front Bezel / Display Frame (`160×92 mm` window) | `205.0 × 129.5 × 8.5` | Front face down · `5 mm` brim · ~1.5 h / 70 g |
| **[`02_back_cover.stl`](./case/02_back_cover.stl)** | Vented Back Shell + 4 PCB Alignment Pins | `210.6 × 135.1 × 25.0` | Back face down · no supports · ~3 h / 150 g |
| **[`03_stand.stl`](./case/03_stand.stl)** | 15° Gravity Cradle Stand | `224.8 × 120.0 × 145.3` | Base down · no supports · ~8–10 h / 500–650 g |
| **[`GameDeck_P4_Case.scad`](./case/GameDeck_P4_Case.scad)** | Full Parametric OpenSCAD Source | Editable | Custom board dimensions, tolerances &amp; `USB_SIDE` |

> **Recommended Print Profile (Bambu Lab P1S):** PETG (or PLA) · `0.4 mm` nozzle · `0.2 mm` layer height · 3 walls · 15% gyroid infill · **No supports**. Full assembly &amp; tolerance notes are in [`case/README.md`](./case/README.md).

### From 3D Model to Live In-Store Hardware

<p align="center">
  <img src="docs/media/kiosk-enclosure-angle.jpg" alt="3/4 view with USB-C side exit" width="32%" />
  <img src="docs/media/kiosk-enclosure-side.jpg" alt="Side profile of 15 degree gravity stand" width="32%" />
  <img src="docs/media/kiosk-enclosure-back.jpg" alt="Rear ventilation slots" width="32%" />
</p>
<p align="center">
  <img src="case/renders/usb_side_in_stand.png" alt="CAD detail of right-angle USB-C cutout in 15 degree stand" width="32%" />
  <img src="docs/media/kiosk-store-ps4.jpg" alt="In-store PS4 category" width="32%" />
  <img src="docs/media/kiosk-store-switch2.jpg" alt="In-store Nintendo Switch 2 category" width="32%" />
</p>

---

## Repository Structure

```text
├── firmware/                  # Standalone ESP32-P4 ESP-IDF 5.4.2 firmware (C)
│   ├── main/
│   │   ├── main.c             # Boot sequence, PSRAM init, display & LVGL bring-up
│   │   ├── ui.c               # LVGL 9.5 UI: paging, filters, search, details, welcome screen
│   │   ├── net.c              # C6 Wi-Fi scan/connect, direct BUG.co.il HTTPS sync & Branch 40 poller
│   │   ├── catalog.c          # JSON catalog parser, sorting, 80% corruption guard
│   │   ├── store.c            # SPIFFS catalog & 96x96 cover persistence
│   │   ├── debug.c            # LAN :8080/screen.bmp framebuffer capture & /view test API
│   │   └── wifi_secrets.h.example
│   ├── components/            # VIEWE 7" MIPI-DSI & GT911 BSP
│   ├── patches/               # Required ESP-IDF 5.4.2 ESP32-P4 stability patch
│   ├── partitions.csv         # 16 MB custom flash table
│   └── sdkconfig.defaults     # PSRAM XIP, LVGL 9.5, ESP-Hosted SDIO, mbedTLS in PSRAM
├── server/                    # Optional Python companion server (multi-kiosk / hybrid SAP+Branch)
│   ├── gamedeck_app.py
│   ├── config.example.json
│   ├── urls.txt
│   └── requirements.txt
├── case/                      # Screwless 3D-printable enclosure (OpenSCAD + STLs)
└── docs/                      # Architecture diagram, hardware captures, and store photos
```

---

## Build & Flash Quick Start

### Prerequisites
- **ESP-IDF v5.4.2** (`esp32p4` target installed)
- Python 3.12+

### 1. Apply the ESP32-P4 IDF Patch
```bash
cd /path/to/esp-idf
git apply /path/to/game-catalog/firmware/patches/esp-idf-5.4.2-p4-gamedeck.patch
```

### 2. Configure Wi-Fi Credentials (Local, Gitignored)
```bash
cp firmware/main/wifi_secrets.h.example firmware/main/wifi_secrets.h
# Edit firmware/main/wifi_secrets.h with your 2.4 GHz Wi-Fi SSID and password
```

### 3. Build & Flash
```bash
cd firmware
idf.py set-target esp32p4
idf.py build
idf.py -p COM6 -b 460800 flash monitor
```

### 4. Optional Companion Server
If you want to manage a fleet of kiosks or run the hybrid SAP + Branch 40 media cache on a LAN PC:
```bash
cd server
pip install -r requirements.txt
cp config.example.json config.json
python gamedeck_app.py --no-gui
```

---

## Security & Privacy

- **Zero Secrets Committed:** Store Wi-Fi credentials are excluded via `.gitignore` (`firmware/main/wifi_secrets.h`) and replaced with an example template.
- **Zero PII Collected:** The kiosk operates purely as a read-only retail catalog display — no accounts, cameras, microphones, or customer analytics.
- **EXIF Stripped:** All real-world hardware and store photos in `docs/media/` have EXIF/GPS metadata removed.

---

## Author

**Alon Berckovich** — Embedded Systems, IoT & Full-Stack Hardware Builder  
Built and deployed live at BUG Holon Mall (Branch 40).
